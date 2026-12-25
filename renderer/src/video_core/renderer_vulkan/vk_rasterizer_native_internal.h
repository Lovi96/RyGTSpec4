// REFACTOR-SGT-308: private to the vk_rasterizer_native*.cpp files. The includes and the
// file-local helpers those files share, moved here from vk_rasterizer_native.cpp; what was in
// an anonymous namespace there is in NativeRendererShared, and its functions and variables are
// inline so every file uses one instance of each.
#pragma once

#include "common/read_once.h"
#include "ryty_gpu/ryty_dlss_layout.h"
#include "ryty_gpu/native/ordered_timing.h"
#include <exception>
#include "ryty_gpu/native/cpu_stack_registry.h"
#include "ryty_gpu/native/shadow.h"
#include "ryty_gpu/native/cube_view_policy.h"
#include "ryty_gpu/native/readable_binding.h"
#include "ryty_gpu/native/ahead_descriptor_pools.h"
#include "ryty_gpu/native/per_draw_view_proof.h"
#include "ryty_gpu/native/adaptive_xxh3.h"
#include "ryty_gpu/native/batch_view_walk.h"
#include "parallel_absent_sampled_image.h"
#include "ryty_gpu/native/parallel_mode_control.h"
#include "ryty_gpu/native/sync_owner_pins.h"
#include "ryty_gpu/native/rhi/completed_owner_release.h"
#include "ryty_gpu/native/prepared_direct_slot.h"
#include "ryty_gpu/native/readonly_hint.h"
#include "ryty_gpu/native/high_cpu_writeback.h"
#include "ryty_gpu/native/linear_image_download.h"
#include "ryty_gpu/native/parallel_direct_capability.h"
#include "ryty_gpu/native/parallel_gate_histogram.h"
#include "ryty_gpu/native/buffer_sizes.h"
#include "ryty_gpu/native/descriptor_dead_handles.h"
#include "core/emulator_settings.h"
#include "core/libraries/videoout/buffer.h"
#include "ryty_gpu/native/parallel_rotate_segment.h"
#include "ryty_gpu/native/natural_scope_boundary.h"
#include "ryty_gpu/native/attachment_alias.h"
#include "ryty_gpu/native/attachment_feedback.h"
#include "ryty_gpu/native/depth_snapshot_copies.h"
#include "ryty_gpu/native/prepared_index_bounds.h"
#include "ryty_gpu/native/prepared_direct_absent.h"
#include "ryty_gpu/native/per_draw_stage_proof.h"
#include "ryty_gpu/native/positive_handle_cache.h"
#include "parallel_submit_context.h"
#include "ryty_gpu/native/descriptor_alloc_metrics.h"
#include "a82_capture_gate.h"
#include "ryty_gpu/native/descriptor_pool_reuse.h"
#include "ryty_gpu/native/epoch_lookup_memo.h"
#include "ryty_gpu/native/descriptor_update_batch.h"
#include "ryty_gpu/native/upload_phase_trace.h"
#include "ryty_gpu/native/region_init_gaps.h"
#include "ryty_gpu/native/mapping_refresh.h"
#include "ryty_gpu/native/writeback_plan.h"
#include "ryty_gpu/native/page_download_ranges.h"
#include "ryty_gpu/native/safe_page_snapshot.h"
#include "ryty_gpu/native/gpu_write_pages.h"
#include "ryty_gpu/ryty_vr_ab.h"
#include "ryty_gpu/native/upload_cause.h"
#include "ryty_gpu/native/local_tiled_source.h"
#include "video_core/renderer_vulkan/async_mirror_buffer.h"
#include "video_core/renderer_vulkan/vk_async_compute.h"
#include "video_core/renderer_vulkan/descriptor_write_groups.h"
#include "video_core/renderer_vulkan/upload_bytes_equal.h"
#include "video_core/renderer_vulkan/immutable_upload_memo.h"
#include "ryty_gpu/native/snapshot_backing_protocol.h"
#include "video_core/renderer_vulkan/snapshot_protection_receipt.h"
#include "common/mapping_writeback_gate.h"
#include "common/scope_exit.h"
#include "common/lean_switch.h"
#include "video_core/renderer_vulkan/snapshot_source_hints.h"
#include "video_core/renderer_vulkan/freshness_range_search.h"
#include "video_core/renderer_vulkan/draw_preparation_options.h"
#include "video_core/renderer_vulkan/tess_lds_scratch.h"
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// NAT-100: native mode (SHADGT_NATIVE=1, ryGT builds). Draws, dispatches and copies are recorded
// with the native image registry and guest memory read in place, instead of the texture and
// buffer caches, which keep images and buffers in step with guest memory draw by draw and are
// most of the recorder's cost. Version 0 records on the recorder thread, in GPU order, into a
// secondary command buffer; before anything else goes into the scheduler's command buffer (a
// submit, a flip) that list is ended and run there, so fences, labels and presenting work as
// before. Images stay in the general layout. Synchronisation is by global memory barriers: when
// a pass starts with other targets, before a draw reads a picture written since the last
// barrier, and around dispatches and copies. Later versions record the game's render jobs on its
// own threads with this code (ryty_gpu/native/DESIGN.md, N4).

#include "video_core/renderer_vulkan/build_queue.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#include "video_core/amdgpu/guest_dispatch.h"
#include "common/geometry_trace.h"
#include "video_core/renderer_vulkan/pipeline_owner.h"
#include "video_core/buffer_cache/proto_import.h"
#include "video_core/renderer_vulkan/upload_memory_recovery.h"
#include "video_core/host_shaders/native_region_writeback_comp.h"
#include "video_core/renderer_vulkan/stable_region_bindings.h"
#include "video_core/renderer_vulkan/scene_region_scale.h"
#include "video_core/renderer_vulkan/upload_chunk_tail.h"
#include "ryty_gpu/native/whole_layer_clear.h"
#include "ryty_gpu/native/volume_fill.h"
#include "video_core/renderer_vulkan/native_chunk_policy.h"
#include "video_core/renderer_vulkan/upload_chunk_cache.h"
#include "video_core/renderer_vulkan/native_ring_policy.h"
#include "common/thread.h"
#include "common/native_thread_priority.h"
#include "common/game_title.h"
#include "common/learned_inplace.h" // FIX-SGT-329
#include "video_core/title_defaults.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

#include <fstream>
#include <numeric>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <fmt/ranges.h>
#include <magic_enum/magic_enum.hpp>
#include <vulkan/vulkan_format_traits.hpp>
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/packed_float.h"
#include <xxhash.h>

#include "ryty_gpu/ryty_upscaler_status.h"
#include "common/alignment.h"
#include "common/assert.h"
#include "common/diagnostics.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/elf_info.h"
#include "video_core/renderer_vulkan/one_off_regs.h"
#include "common/perf_monitor.h"
#include "common/thread.h"
#include "common/ryty_config.h"
// (ryty_config.h brings in windows.h, whose `near` and `far` macros would rename variables here.)
#undef near
#undef far
#include "core/libraries/kernel/process.h"
#include "core/debug_state.h"
#include "video_core/renderdoc.h"
#include "video_core/renderer_vulkan/skipped_picture_read.h"
#include "core/guest_hash.h"
#include "core/memory.h"
#include "ryty_gpu/native/committed_pages.h"
#include "ryty_gpu/native/image_registry.h"
#include "ryty_gpu/native/cpu_texture_staging.h"
#include "ryty_gpu/native/gpu_checkpoints.h"
#include "ryty_gpu/native/slow_call_trace.h"
#include "video_core/renderer_vulkan/kept_shadow_map.h"
#include "ryty_gpu/native/job_walker.h"
#include "ryty_gpu/native/rhi/rhi_vulkan.h"
#include "ryty_gpu/ryty_ghost.h"
#include "ryty_gpu/ryty_fsr3.h"
#include "ryty_gpu/ryty_diag.h"
#include "shader_recompiler/info.h"
#include "video_core/amdgpu/draw_pipe.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/direct_memory.h"
#include "video_core/renderer_vulkan/depth_attachment.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/resource_binding.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/hud_tall_layout.h"
#include "video_core/renderer_vulkan/vk_native_ui.h"
#include "ryty_gpu/native/writeback_run.h"
#include "shader_recompiler/direct_learning.h"
#include "video_core/renderer_vulkan/direct_table_scratch.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/texture_cache/image_descriptor.h"
#include "video_core/texture_cache/sampler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace VideoCore {
vk::ImageViewType ConvertImageViewType(AmdGpu::ImageType type);
}

#include "video_core/renderer_vulkan/scene_capture_trace.h"
#include "video_core/renderer_vulkan/gpu_markers.h" // DIAG-SGT-473
#include "video_core/renderer_vulkan/trace_mip_layout.h"
#include "video_core/renderer_vulkan/trace_residency.h"
#include "video_core/renderer_vulkan/resident_prt_view.h"
#ifdef _WIN32
#include <intrin.h> // DIAG-SGT-013: _ReturnAddress
#include <windows.h>
#endif

#if defined(NDEBUG)
#define NATIVE_DIAGNOSTIC(...) ((void)0)
#else
#define NATIVE_DIAGNOSTIC(...) __VA_ARGS__
#endif
// DIAG-GTS-423: snapshot-lease counters count in Release too; they only run on the opt-in
// lease path (SHADGT_NATIVE_SNAPSHOT_LEASE=1) and feed the Release lease summary in Report().
#define LEASE_COUNT(...) __VA_ARGS__
namespace Ryty::Camera {
bool RaceViewActive(); // ryty_camera_runtime.cpp (WIDE-003)
bool RaceViewFrozen(); // the race is paused (WIDE-005)
bool RaceFinished(); // the race has ended: results on screen (RACE-002)
bool ReplayOn();     // a replay runs, any camera (WIDE-051)
void EndReplay();    // the race session is over (WIDE-051)
bool RaceCameraShown(); // a driving camera is on screen (WIDE-005)
bool RaceCarStopped();  // the car stands still (WIDE-005)
}

namespace Vulkan {


#ifdef SHADGT_DIAGNOSTICS
// DIAG-237 (SHADGT_DIAG_STALE_FLATS): checked where each flattened constant buffer is bound,
// before NoteStaleFlats is called (PERF-SGT-367: the call cost 0.6 % of the recorder thread in a
// GT7 replay with the switch unset).
inline constinit Common::DiagSwitch g_note_stale_flats{[] {
    return Common::DiagEnv("SHADGT_DIAG_STALE_FLATS") != nullptr;
}};

// PERF-SGT-257 (diagnostics builds only): binds of slots translated without the direct path that
// the page table would have read in place, by how they were bound: 0 one imported view, 1 a span
// alias, 2 neither (left to GuestBuffer, which may copy). A line every 10 s while any happen.
inline void NoteNoDirectBind(Shader::SwStage stage, u32 how, u64 size) {
    static std::atomic<u64> counts[3]{}, bytes[3]{}, fragment{}, vertex_copied{};
    static std::atomic<s64> last_ms{};
    // PERF-SGT-369: counted on the thread, and added to the shared counts with the stride's poll:
    // four locked adds a note were 0.5 % of the recorder thread in a GT7 replay. A thread's last
    // notes (fewer than the stride) reach the line after the next.
    struct Local {
        u64 counts[3]{}, bytes[3]{}, fragment{}, vertex_copied{};
    };
    static thread_local Local local;
    ++local.counts[how];
    local.bytes[how] += size;
    local.fragment += stage == Shader::SwStage::Fragment;
    local.vertex_copied += stage == Shader::SwStage::Vertex && how == 2;
    // PERF-SGT-366: one note in a stride looks at the clock for the 10 s line (PERF-SGT-337).
    static thread_local Native::PollStride poll{Native::DefaultClockPollDraws};
    if (!poll.Due()) {
        return;
    }
    for (u32 i = 0; i < 3; ++i) {
        counts[i].fetch_add(std::exchange(local.counts[i], 0), std::memory_order_relaxed);
        bytes[i].fetch_add(std::exchange(local.bytes[i], 0), std::memory_order_relaxed);
    }
    fragment.fetch_add(std::exchange(local.fragment, 0), std::memory_order_relaxed);
    vertex_copied.fetch_add(std::exchange(local.vertex_copied, 0), std::memory_order_relaxed);
    const s64 now = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    s64 last = last_ms.load(std::memory_order_relaxed);
    if (now - last < 10000 || !last_ms.compare_exchange_strong(last, now)) {
        return;
    }
    u64 c[3], b[3];
    for (u32 i = 0; i < 3; ++i) {
        c[i] = counts[i].exchange(0, std::memory_order_relaxed);
        b[i] = bytes[i].exchange(0, std::memory_order_relaxed);
    }
    LOG_WARNING(Render_Vulkan,
                "PERF-SGT-257 (10 s): no-direct slots read in place by descriptor: {} in one view "
                "({} MB), {} through a span alias ({} MB), {} left to GuestBuffer ({} MB); {} of "
                "them fragment; vertex left to GuestBuffer {}",
                c[0], b[0] >> 20, c[1], b[1] >> 20, c[2], b[2] >> 20,
                fragment.exchange(0, std::memory_order_relaxed),
                vertex_copied.exchange(0, std::memory_order_relaxed));
}
#endif

struct NativeRenderer::PendingLinearDownload {
    std::vector<VideoCore::DirectMemory::LeasedPart> imports;
    std::vector<Native::LinearDownloadCopy> copies;
};
inline namespace NativeRendererShared {

enum MirrorDiagnosticReason : u32 { MirrorCandidateNew,MirrorCandidateSameFrame,MirrorCandidateDynamic,
    MirrorCandidateQueued,MirrorPromotionRegion,MirrorPromotionDynamic,MirrorPromotionBudget,
    MirrorSourceNotCalled,MirrorAcquireQueued,MirrorAcquireBusy,MirrorAcquirePending,MirrorAcquireReady,
    MirrorAcquireReused,MirrorDiscardSize,MirrorDiscardGeneration,MirrorCpuDrop,MirrorUnmapDrop,
    MirrorPromotionSuccess,MirrorPromotionCapacity,MirrorNoDirect,MirrorAcquireInvalid };
inline bool MirrorDiagnosticEnabled() {
#if !defined(NDEBUG)
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {const char* p=std::getenv("SHADGT_NATIVE_MIRROR_DIAG");return p && p[0]=='1' && !p[1];});
    return enabled;
#else
    return false;
#endif
}
struct AheadVulkanBackend {
    using Pool=vk::DescriptorPool;using Layout=vk::DescriptorSetLayout;using Set=vk::DescriptorSet;
    static constexpr std::size_t MaxSetsPerPool=256;
    static constexpr std::array<std::size_t,4> MaxDescriptorsPerPool{4096,4096,512,2048};
    vk::Device device;
    Pool Create() noexcept {try {
        const std::array<vk::DescriptorPoolSize,4> sizes{{{vk::DescriptorType::eStorageBuffer,4096},{vk::DescriptorType::eSampledImage,4096},{vk::DescriptorType::eStorageImage,512},{vk::DescriptorType::eSampler,2048}}};
        const auto [result,pool]=device.createDescriptorPool(vk::DescriptorPoolCreateInfo{.maxSets=u32(MaxSetsPerPool),.poolSizeCount=u32(sizes.size()),.pPoolSizes=sizes.data()});
        return result==vk::Result::eSuccess?pool:Pool{};
    } catch(...) {return {};}}
    bool Reset(Pool pool) noexcept {try{return device.resetDescriptorPool(pool)==vk::Result::eSuccess;}catch(...){return false;}}
    bool Allocate(Pool pool,std::span<const Layout> layouts,std::span<Set> sets) noexcept {try {
        const vk::DescriptorSetAllocateInfo a{.descriptorPool=pool,.descriptorSetCount=u32(layouts.size()),.pSetLayouts=layouts.data()};
        return device.allocateDescriptorSets(&a,sets.data())==vk::Result::eSuccess;
    } catch(...) {return false;}}
    void Destroy(Pool pool) noexcept {device.destroyDescriptorPool(pool);}
};
using AheadPools=Native::Parallel::AheadDescriptorPools<AheadVulkanBackend,4,Shader::Backend::MaxDescriptorSets>;
struct AheadContext {
    AheadPools pools;std::atomic<bool> closing{},mode{};std::atomic<u64> active{},attempts{},ready{},used{},unused{},used_sets{},unused_sets{},failures{},capacity{};
    explicit AheadContext(vk::Device device):pools(AheadVulkanBackend{device}){}
};
struct AheadLease {
    std::shared_ptr<AheadContext> context;AheadPools::LeasePtr lease;
    std::array<vk::DescriptorSet,Shader::Backend::MaxDescriptorSets> sets{};
    std::array<vk::DescriptorSetLayout,Shader::Backend::MaxDescriptorSets> layouts{};
    vk::PipelineLayout pipeline_layout{};std::shared_ptr<const void> pipeline_owner;std::size_t prepared_sets{},used_sets{};bool used{};
    ~AheadLease(){if(context && lease){if(!used)context->unused.fetch_add(1,std::memory_order_relaxed);context->unused_sets.fetch_add(prepared_sets-used_sets,std::memory_order_relaxed);}}
};
inline std::atomic<u32> ahead_enabled_contexts{};
inline void SetAheadMode(AheadContext& c,bool enabled) noexcept {
    const bool old=c.mode.exchange(enabled,std::memory_order_acq_rel);if(old==enabled)return;
    c.pools.SetEnabled(enabled);if(enabled)ahead_enabled_contexts.fetch_add(1,std::memory_order_release);else ahead_enabled_contexts.fetch_sub(1,std::memory_order_release);
}
inline std::mutex ahead_context_mutex;
inline std::unordered_map<const NativeRenderer*,std::shared_ptr<AheadContext>> ahead_contexts;
inline bool AheadRequested() noexcept {static const bool enabled=[] {const char* p=std::getenv("SHADGT_PARALLEL_PRODUCER_DESCRIPTORS");return !p || (p[0]=='1' && !p[1]);}();return enabled;}
// Experimental sidecar: enabled only by SHADGT_PARALLEL_RECORDING=1. The
// renderer's recursive mutex serializes access to each sidecar; workers only
// consume immutable pass packets and RHI device/instance handles.
struct ParallelBindingCapture {
    std::array<vk::DescriptorSet,Shader::Backend::MaxDescriptorSets> sets{};
    // FIX-GTS-394: as Native::Parallel::Draw's.
    std::array<u8,Shader::Backend::MaxDescriptorSets> dynamic_counts{};
    boost::container::static_vector<u32,128> dynamic_offsets{};
    AheadLease* ahead{};bool ahead_used{},write_structure_proven{},counts_proven{};
    std::size_t ordinary_writes{},ordinary_buffers{},ordinary_images{};
};
inline thread_local ParallelBindingCapture* parallel_binding_capture=nullptr;
struct ProofPhaseStats {u64 count{},wall_ns{},wall_max{};};
struct RecordPartitionMetric {u64 count{},wall_ns{};};
inline bool BatchViewWalkRequested() noexcept {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {const char* p=std::getenv("SHADGT_PARALLEL_BATCH_VIEW_WALK");return p && p[0]=='1' && !p[1];});
    return enabled;
}
inline bool TransferPassesRequested() noexcept {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {const char* p=std::getenv("SHADGT_PARALLEL_TRANSFER_PASSES");return p && p[0]=='1' && !p[1];});
    return enabled;
}
inline bool PreparedSampledProofRequested() noexcept {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {const char* p=std::getenv("SHADGT_PARALLEL_PREPARED_VIEW_PROOF");return p && p[0]=='1' && !p[1];});
    return enabled;
}
inline Native::Parallel::ProofProducerRegistry prepared_proof_contexts;
// Recorder-owned host update batch. Storage never moves while any write points into it.
struct PendingDescriptorUpdates {
    PendingDescriptorUpdates()=default;
    PendingDescriptorUpdates(const PendingDescriptorUpdates&)=delete;
    PendingDescriptorUpdates& operator=(const PendingDescriptorUpdates&)=delete;
    PendingDescriptorUpdates(PendingDescriptorUpdates&&)=delete;
    PendingDescriptorUpdates& operator=(PendingDescriptorUpdates&&)=delete;
    static_assert(256*sizeof(vk::WriteDescriptorSet)+1024*sizeof(vk::DescriptorBufferInfo)+
                  1024*sizeof(vk::DescriptorImageInfo)<=64*1024);
    enum Reason : u32 { EndPass, Serial, Abandoned, Capacity, Unsupported, Exception, ReasonCount };
    enum class Admission { Yes, Capacity, Unsupported };
    std::array<vk::WriteDescriptorSet,256> writes{};
    std::array<vk::DescriptorBufferInfo,1024> buffers{};
    std::array<vk::DescriptorImageInfo,1024> images{};
    std::size_t nw{},nb{},ni{};
    u64 logical_draws{},actual_calls{},staged_rows{},immediate_draws{},overflow_draws{},unsupported_draws{},high_rows{};
    std::array<u64,ReasonCount> flushes{};
    template<bool Proven=false,class Groups>
    Admission Check(const Groups& groups,u32 push,std::span<const vk::DescriptorBufferInfo> source_buffers,
                    std::span<const vk::DescriptorImageInfo> source_images) const noexcept {
        std::size_t w=nw,b=nb,i=ni;
        for(u32 set=0;set<groups.size();++set) if(set!=push) for(const auto& row:groups[set]) {
            if constexpr(Proven) {
                if(row.pBufferInfo) {if(row.descriptorCount>buffers.size()-b)return Admission::Capacity;b+=row.descriptorCount;}
                else {if(row.descriptorCount>images.size()-i)return Admission::Capacity;i+=row.descriptorCount;}
            } else {
                if(row.pNext || row.pTexelBufferView || !row.descriptorCount)return Admission::Unsupported;
                const bool buffer=row.descriptorType==vk::DescriptorType::eUniformBuffer || row.descriptorType==vk::DescriptorType::eStorageBuffer;
                const bool image=row.descriptorType==vk::DescriptorType::eSampler || row.descriptorType==vk::DescriptorType::eSampledImage;
                if(buffer) {if(row.pImageInfo || !DescriptorSnapshot::BufferSliceValid(row.pBufferInfo,row.descriptorCount,source_buffers))return Admission::Unsupported;
                    if(row.descriptorCount>buffers.size()-b)return Admission::Capacity;b+=row.descriptorCount;}
                else if(image) {if(row.pBufferInfo || !DescriptorSnapshot::ImageSliceValid(row.pImageInfo,row.descriptorCount,source_images))return Admission::Unsupported;
                    if(row.descriptorCount>images.size()-i)return Admission::Capacity;i+=row.descriptorCount;}
                else return Admission::Unsupported;
            }
            if(w==writes.size())return Admission::Capacity;++w;
        }
        return Admission::Yes;
    }
    Admission CheckCounts(std::size_t w,std::size_t b,std::size_t i) const noexcept {
        return Native::DescriptorCountsFit(w,b,i,writes.size()-nw,buffers.size()-nb,images.size()-ni) ? Admission::Yes : Admission::Capacity;
    }
    template<class Rows> void Stage(const Rows& rows,vk::DescriptorSet set) noexcept {
        for(const auto& source:rows) {
            auto row=source;row.dstSet=set;
            if(row.pBufferInfo) {if(row.descriptorCount==1)buffers[nb]=*row.pBufferInfo;else std::copy_n(row.pBufferInfo,row.descriptorCount,buffers.data()+nb);row.pBufferInfo=buffers.data()+nb;nb+=row.descriptorCount;}
            else {if(row.descriptorCount==1)images[ni]=*row.pImageInfo;else std::copy_n(row.pImageInfo,row.descriptorCount,images.data()+ni);row.pImageInfo=images.data()+ni;ni+=row.descriptorCount;}
            writes[nw++]=row;NATIVE_DIAGNOSTIC(++staged_rows);
        }
        NATIVE_DIAGNOSTIC(high_rows=std::max<u64>(high_rows,nw));
    }
    void Flush(vk::Device device,Reason reason) noexcept {
        if(!nw)return;
        device.updateDescriptorSets(vk::ArrayProxy<const vk::WriteDescriptorSet>{static_cast<u32>(nw),writes.data()},{});
        NATIVE_DIAGNOSTIC(++actual_calls);NATIVE_DIAGNOSTIC(++flushes[reason]);nw=nb=ni=0;
    }
};
struct PassClosureStats {
    // origin: split, preclosed serial scope, other boundary.
    std::array<std::array<std::array<u64,7>,2>,3> sizes{};
    // other/default, fast, ineligible, not-rendering, target, full, missing sets.
    std::array<std::array<u64,7>,3> reasons{};
    std::array<u64,3> empty_aborts{};
    u32 origin=2;
    static std::size_t Bucket(std::size_t n) noexcept {
        return n==0?0:n==1?1:n<4?2:n<8?3:n<32?4:n<256?5:6;
    }
    void Close(std::size_t draws,bool queued,u32 mask) noexcept {
#if !defined(NDEBUG)
        ++sizes[origin][queued?0:1][Bucket(draws)];
        if(!mask)++reasons[origin][0];
        for(u32 i=0;i<6;++i)if(mask & (u32{1}<<i))++reasons[origin][i+1];
#endif
    }
};
struct ParallelRuntime {
    // Mode at Draw's record-phase entry; every metric uses the existing 1/16 sample.
    std::array<std::array<RecordPartitionMetric,5>,2> record_partition{};
    Native::Parallel::RotationDiag rotation_diag{};
    std::array<u64,9> pass_size_hist{};
    PassClosureStats pass_closure{};
    Native::Rhi::CommandList* active_list{};
    vk::CommandBuffer active_cmd{};
    u64 inline_continuations{};
    u64 small_admission_exceptions{},large_admission_exceptions{};
    u64 serial_split_attempts{},serial_split_success{},serial_split_first_draws{};
    PendingDescriptorUpdates descriptor_updates;
    u64 producer_structure_hits{},producer_vertex_hits{},producer_snapshot_hits{};
    u64 producer_action_hits{},producer_upload_lookup_hits{},producer_stage_schema_hits{},producer_stage_lookup_hits{},clip_fast_hits{},direct_table_cache_hits{};
    std::unique_ptr<Native::Parallel::PassCoordinator> coordinator;
    std::unique_ptr<Native::Parallel::ModeController> mode_controller;
    Native::Parallel::AppliedMode applied_mode{true};bool mode_initial_logged{};
    std::shared_ptr<Native::Parallel::ProofProducerContext> prepared_proof_context;
    std::unique_ptr<Native::Parallel::ModeController> transfer_mode_controller;
    Native::Parallel::AppliedMode transfer_applied_mode{TransferPassesRequested()};bool transfer_mode_initial_logged{};
    std::unique_ptr<Native::Parallel::ModeController> view_mode_controller;
    Native::Parallel::AppliedMode view_applied_mode{BatchViewWalkRequested()};bool view_mode_initial_logged{};
    u64 whole_seq{},whole_samples{},whole_wall_ns{},whole_cpu_samples{},whole_cpu_100ns{},whole_max_ns{};
    ParallelGateHistogram gates;
    std::shared_ptr<Native::Parallel::Pass> active;
    Native::Parallel::PassCoordinator::StreamTicket draw_stream;
    bool stream_attempted{};
    Native::Parallel::SyncOwnerPins<> sync_pins;
    std::size_t pin_slot=Native::Parallel::SyncOwnerPins<>::Invalid;
    std::vector<Native::Parallel::Draw> scratch_draws;
    std::shared_ptr<const void> lease;
    u64 epoch{};
    std::array<u64,11> descriptor_fail_reasons{};u32 descriptor_samples{};u64 descriptor_readonly_attempts{},descriptor_readonly_regions{},descriptor_readonly_imports{},descriptor_readonly_uncontained{},descriptor_readonly_unmatched{},descriptor_clip_nulls{},readonly_range_hint_hits{},readonly_range_hint_misses{},readonly_region_hint_hits{},readonly_region_hint_misses{};
    u64 image_batch_draws{},image_batch_infos{},image_batch_fallbacks{},image_batch_invalidations{};
    u64 image_bitmap_draws{},image_bitmap_rows{};
    u64 native_vi_attempts{},native_vi_accepts{},native_vi_fallbacks{},native_vi_skipped{};
    u64 native_upload_attempts{},native_upload_accepts{},native_upload_fallbacks{},native_upload_skipped{};
    u64 buffer_prefix_attempts{},buffer_prefix_accepts{},buffer_prefix_fallbacks{},buffer_prefix_coherence_misses{},buffer_prefix_invalidations{};
    // Readonly attempt failures, not draw failures: another descriptor proof may succeed.
    std::array<u64,7> readonly_guard_failures{};
    std::array<u64,9> readonly_special_kinds{};
    std::array<ProofPhaseStats,9> proof_phases{};
    std::array<ProofPhaseStats,8> whole_phases{};
    Native::Parallel::PositiveHandleCache<vk::Sampler> sampler_proof;
    u64 sampler_proof_drops{}; ///< FIX-GTS-503: samplers dropped when it was last cleared
    u64 sampler_proof_hits{},sampler_proof_misses{},sampler_scan_steps{},sampler_scan_positives{};
    u64 natural_preclosed{},natural_captured{},natural_serial_fallback{},natural_binding_skip{};
    u64 absent_mode0_attempts{},absent_mode0_accepted{},absent_mode0_rejected{};
    u64 sampled_null_view{},sampled_nonnull_sampler{},sampled_nongeneral{},sampled_canonical_null{};
    u64 absent_sampled_attempts{},absent_sampled_accepted{},absent_sampled_rejected{};
    u64 prepared_view_attempts{},prepared_view_accepted{},prepared_view_fallbacks{};
    std::array<u64,7> captured_vertex_counts{};u64 captured_vertex_sum{};
    Native::Parallel::ViewProofStats view_proof_stats{};
    struct ViewSample {u64 sequence{},draws{},queried_draws{},image_infos{},sampled_entries{};std::array<u64,10> cardinality{};Native::Parallel::ViewProofStats proof{};} view_sample;
    struct AheadFlight {std::shared_ptr<AheadLease> lease;std::function<void()> release;u64 tick{};};
    std::array<AheadFlight,2048> ahead_flights{};std::size_t ahead_cursor{},ahead_live{};std::shared_ptr<AheadContext> ahead_context;
    u64 proof_table_builds{},proof_table_hits{},extended_clear_rejected{},fast_rejected{},no_pass_room_rejected{},serial_scope_bypassed{},owner_slot_pressure{},eligible_in_serial_scope{},eligible_in_active_scope{},eligible_at_boundary{},vertex_candidates{},vertex_preflight_draws{},vertex_backing_pass{},vertex_bad_structure{},vertex_bad_binding{},vertex_bad_pnext{},vertex_unknown_backing{},vertex_direct_ranges{},vertex_direct_attempts{},vertex_direct_matches{},direct_slot_attempts{},direct_slot_accepted{},passes{},draws{},queued{},synchronous{},considered{},eligible{},unknown_resource_key{},buffer_rejected{},alias_rejected{},descriptor_rejected{},missing_sets{},preflight_seq{},preflight_samples{},preflight_wall_ns{},preflight_cpu_100ns{},preflight_cpu_samples{},drain_ns{},coordinator_cpu_100ns{},coordinator_cpu_samples{};
    u64 serial_eligible_run{},serial_eligible_run_max{};std::array<u64,4> serial_eligible_runs{};
    void FinishSerialEligibleRun() noexcept {
#if !defined(NDEBUG)
        if(!serial_eligible_run)return;
        const auto n=serial_eligible_run;++serial_eligible_runs[n==1?0:n<4?1:n<8?2:3];serial_eligible_run=0;
#endif
    }
    void NoteSerialEligible() noexcept {
#if !defined(NDEBUG)
        if(serial_eligible_run!=UINT64_MAX)++serial_eligible_run;
        serial_eligible_run_max=std::max(serial_eligible_run_max,serial_eligible_run);
#endif
    }
    bool closing{};
};
inline std::mutex parallel_sidecars_mutex;
inline std::unordered_map<const NativeRenderer*,std::unique_ptr<ParallelRuntime>> parallel_sidecars;
inline std::atomic<u64> parallel_sidecars_generation{1};
bool ParallelRecordingRequested();
inline ParallelRuntime* FindParallelRuntime(const NativeRenderer* renderer) {
    if(!ParallelRecordingRequested())return nullptr;
    struct Cache {const NativeRenderer* owner{};ParallelRuntime* sidecar{};u64 generation{};};
    static thread_local Cache cache;
    const u64 generation=parallel_sidecars_generation.load(std::memory_order_acquire);
    if(cache.owner==renderer && cache.generation==generation)return cache.sidecar;
    std::lock_guard lock(parallel_sidecars_mutex);
    const auto it=parallel_sidecars.find(renderer);
    cache={renderer,it==parallel_sidecars.end()?nullptr:it->second.get(),parallel_sidecars_generation.load(std::memory_order_relaxed)};
    return cache.sidecar;
}
/// FEAT-SGT-088: a part of a draw's set-up, timed for the draws RecordDraw picks.
struct SetupClock {
    Native::MemoCounter counter;
    u64 from;
    SetupClock(bool timed, Native::MemoCounter counter_)
        : counter{counter_}, from{timed ? __rdtsc() : 0} {}
    SetupClock(const SetupClock&) = delete;
    ~SetupClock() {
        if (from) Native::MemoCount(counter, __rdtsc() - from);
    }
};
inline bool ParallelRecordingRequested() {
    static constinit Common::ReadOnce<bool> requested_once;
    const bool requested = requested_once([] {const char* p=std::getenv("SHADGT_PARALLEL_RECORDING");return p&&p[0]=='1'&&p[1]=='\0';});return requested;
}
inline bool ParallelReadonlyDescriptorEnabled() {static const bool yes=[] {const char* p=std::getenv("SHADGT_PARALLEL_READONLY_DESCRIPTOR");return p && p[0]=='1' && p[1]=='\0';}();return yes;}
inline bool ParallelProofPhaseEnabled() {
#if !defined(NDEBUG)
static const bool enabled=[] {const char* p=std::getenv("SHADGT_PARALLEL_PROOF_PHASE_DIAG");return p && p[0]=='1' && !p[1];}();return enabled;
#else
    return false;
#endif
}
inline bool ParallelGateDiagEnabled() {
#if !defined(NDEBUG)
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {const char* p=std::getenv("SHADGT_PARALLEL_GATE_DIAG");return p&&p[0]=='1'&&p[1]=='\0';});return enabled;
#else
    return false;
#endif
}
struct ParallelEligibilityStats {
    u64 observed{}, eligible{}, race{}, nonindexed{}, single_color{}, no_clear{}, no_depth{}, no_descriptors{}, no_storage{}, no_feedback{}, eligible_draws_in_runs[7]{}, runs[7]{}, current{};
    void Flush() { if (!current) return; unsigned bucket=0; u64 value=current; while(value>1 && bucket<6){value>>=1;++bucket;} ++runs[bucket]; eligible_draws_in_runs[bucket]+=current;current=0; }
};
inline thread_local ParallelEligibilityStats parallel_eligibility_stats;
inline thread_local const NativeRenderer* parallel_eligibility_owner=nullptr;
inline bool ParallelEligibilityEnabled() {
#if !defined(NDEBUG)
 static constinit Common::ReadOnce<bool> enabled_once;
 const bool enabled = enabled_once([] {const char* p=std::getenv("SHADGT_PARALLEL_ELIGIBILITY_DIAG");return p&&p[0]=='1';});return enabled;
#else
    return false;
#endif
}
inline thread_local Native::DescriptorAllocMetrics descriptor_alloc_metrics;
inline thread_local u64 descriptor_bind_sets[2]{}, descriptor_bind_runs[2]{}, descriptor_bind_multi[2]{};
inline thread_local const NativeRenderer* descriptor_alloc_owner = nullptr;
inline bool DescriptorAllocDiagEnabled() {
#if !defined(NDEBUG)
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] { const char* e=std::getenv("SHADGT_DESC_ALLOC_DIAG"); return e && e[0]=='1'; });
    return enabled;
#else
    return false;
#endif
}
inline bool DescriptorThreadCpu100ns(u64& result) {
#if defined(_WIN32) && !defined(NDEBUG)
    FILETIME created{}, exited{}, kernel{}, user{};
    if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
        result=(u64(kernel.dwHighDateTime)<<32 | kernel.dwLowDateTime) + (u64(user.dwHighDateTime)<<32 | user.dwLowDateTime);
        return true;
    }
#endif
    result=0; return false;
}
} // namespace NativeRendererShared

struct SceneIndirectArgs {u64 id,address,offset;};
inline std::unique_ptr<Native::Rhi::Buffer> scene_indirect_buffer;
inline std::vector<SceneIndirectArgs> scene_indirect_args;

bool RytyGtsInRace();
bool RytyGt7MenuActive();
u64 RytyGt7ScreenExtent(); // FEAT-GT7-204 (F02), ryty_game_patch.cpp
bool RytyGt7NativeDlssMenu();
bool RytyRaceRunning(); // GAME-006, ryty_game_patch.cpp
bool PrepareScope(); // PERF-GTS-450: races, or menus with SHADGT_NATIVE_PREPARE_MENUS=1
bool RytyGtsRaceSession(); // WIDE-015
int RytyGtsMenuScreen();   // WIDE-020
float RytyDisplayAspect(); // GTS-009 (ryty_game_patch.cpp)
extern std::atomic<u64> g_prepared_frames;
inline namespace NativeRendererShared {

inline bool A82CaptureAfterRace() {
#if !defined(NDEBUG)
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] { const char* p=std::getenv("SHADGT_A82_CAPTURE_AFTER_RACE"); return p && p[0]=='1'; });
    if (!enabled) return true;
    static A82RaceGate gate;
    static std::atomic<bool> logged_race{}, logged_armed{};
    const auto state=gate.Observe(RytyGtsInRace());
    if (state==A82RaceGate::SawRace && !logged_race.exchange(true))
        LOG_WARNING(Render_Vulkan,"DIAG-A82 gate observed race; capture budget remains untouched");
    if (state==A82RaceGate::Armed && !logged_armed.exchange(true))
        LOG_WARNING(Render_Vulkan,"DIAG-A82 gate armed after race; capture enabled");
    return state==A82RaceGate::Armed;
#else
    return false;
#endif
}
inline thread_local u64 descriptor_hash_reused = 0;
inline thread_local u64 descriptor_hash_refreshed = 0;

using FlatUploadMemo = ImmutableUploadMemo<vk::DescriptorBufferInfo, Shader::MaxStageTypes>;
inline std::atomic<u64> sampler_cache_epoch{1};

inline FlatUploadMemo& UploadMemoFor(const NativeRenderer* renderer) {
    struct Local { const NativeRenderer* owner{}; FlatUploadMemo memo; };
    static thread_local Local local;
    if (local.owner != renderer) { local.memo.Clear(); local.owner = renderer; }
    return local.memo;
}


constexpr bool IsSceneCompositionShader(u64 hash) {
    // Race composition and the transmission-selection menu variant, captured at 540p.
    return hash == 0xb33ec4df || hash == 0xcc4e73c3;
}
inline std::atomic<u64> g_menu_region_address{0};
// WIDE-056: when the scene was last composed from a letterboxed corner (the replay's 1920x780).
inline std::atomic<u64> g_letterbox_ms{0};
// WIDE-018: the smoothing pass's history atlas (16-bit float, the interior on the left, the car
// right of it), the image the copy reads on the other turns.
inline std::atomic<u64> g_taa_history{0};

// WIDE-013: the menus' composition (cc4e73c3) last sampled the whole scene (the pre-race
// screen's overhead view) rather than a region of it (the colour selection's pictures).
inline std::atomic<bool> g_menu_composition_full{false};

inline bool IsWideRaceComposition(u64 hash) {
    // Only the race renderer's composition: the menus' variant (cc4e73c3, colour and transmission
    // selection) draws its scene into a part of the screen and flickered when redirected.
    if (!UiHires::Wide()) {
        return false;
    }
    // WIDE-013: while a race project runs (its cameras widened, ryty_game_patch.cpp), the
    // menus' composition of the whole scene fills the output too.
    if (hash == 0xcc4e73c3) {
        // WIDE-041: the livery editor (screen 3) is shown like the main menu now (16:9, blurred
        // sides), so its scene is no longer composed full width.
        const bool wide = RytyWideViews() && RytyGtsRaceSession() &&
                          g_menu_composition_full.load(std::memory_order_relaxed);
        return wide;
    }
    if (hash != 0xb33ec4df) {
        return false;
    }
    // WIDE-004 widens the race renderer's views (race cameras, pre-race and result screens), so
    // its composition fills the output while a race runs. Menu scenes (car selection) keep their
    // 16:9 projection and stay in the middle. Without WIDE-004 (GPU.wide_views=false) only race
    // cameras are wide (WIDE-003).
    const bool wide = Ryty::Camera::RaceViewActive() ||
                      (RytyWideViews() && RytyGtsRaceSession()); // WIDE-041: not screen 3
    return wide;
}

// WIDE-005: a race HUD draw is recorded once per HUD region (UiHires::HudPieces) it can reach,
// with the region as its scissor, so each part of it lands in exactly one place.

// WIDE-008: the race HUD's side elements moved to the screen's edges, whole.
// - A draw with its own scissor (most HUD boxes, the pause and pit menus' items): the scissor
//   says where it is. Inside a side zone: moved to that edge; elsewhere: left in the middle; a
//   strip across the whole width at the top or bottom (the pit stop's black bars): not drawn.
// - A draw over the whole HUD (text, icons, overlays): drawn once per zone of the HUD, each part
//   moved with its zone (as WIDE-005 did), with an occlusion query per zone counting where its
//   pixels fall. A few frames later that tells what it was: a strip across the whole width with
//   nothing in the middle height (black bars) is not drawn any more; something covering the whole
//   HUD (the pause menu's darkening) is stretched over the whole screen. Such draws are told
//   apart by their shaders, index count and order among equal ones, and the verdict only holds
//   while that order is unchanged (as many equal draws as when it was measured).
namespace WideHud {
enum class Place : u8 { Split, Left, Middle, Right, Bar, Fill, Count };
struct Zone {
    float u0, v0, u1, v1;
    s32 side;         // which third of the HUD it is: what a whole-HUD draw covers
    s32 move;         // where it goes: -1 to the left edge, 0 stays, 1 to the right edge
    bool middle_band; // 20..80% of the height
};
constexpr u32 kZones = 12;
constexpr u32 kMaxDraws = 2048;
constexpr u32 kSlots = 6;
constexpr std::array<Zone, kZones> Zones = [] {
    std::array<Zone, kZones> zones{};
    constexpr float rows[5]{0.0f, 0.2f, 0.7f, 0.8f, 1.0f};
    for (u32 r = 0; r < 4; ++r) {
        // The race HUD's layout (UiHires::HudPieces): sides 30% wide at the top, the gauges
        // between 17% and 80% at the bottom.
        // WIDE-049 moved this to 14% too, which cut the replay's "Camera target selection"
        // hint (one text draw over the whole HUD) in two.
        const float a = r < 2 ? 0.30f : 0.17f;
        const float b = r < 2 ? 0.70f : 0.82f; // WIDE-040: was 0.80
        const float cols[4]{0.0f, a, b, 1.0f};
        for (u32 c = 0; c < 3; ++c) {
            // WIDE-065: the bottom rows (lap time, gauges, course map) stay in the middle.
            zones[r * 3 + c] = Zone{cols[c], rows[r], cols[c + 1], rows[r + 1], s32(c) - 1,
                                    r < 2 ? s32(c) - 1 : 0, r == 1 || r == 2};
        }
    }
    return zones;
}();
// FEAT-SGT-209: on a screen taller than 16:9 the zones are HudTall's regions (three columns, each
// with its top pieces, the middle band and the bottom row); `move` is then vertical: -1 up to the
// top edge, 1 down to the bottom edge.
constexpr std::array<Zone, kZones> TallZones = [] {
    std::array<Zone, kZones> zones{};
    static_assert(HudTall::Regions.size() == kZones);
    for (u32 z = 0; z < kZones; ++z) {
        const auto& r = HudTall::Regions[z];
        zones[z] = Zone{r.u0, r.v0, r.u1, r.v1, r.column, r.move, r.middle_band};
    }
    return zones;
}();
inline const std::array<Zone, kZones>& ActiveZones() {
    return UiHires::Tall() ? TallZones : Zones;
}
struct Verdict {
    Place place = Place::Split;
    u32 equals = 0; // draws with the same key in the measured frame
};
struct Slot {
    vk::QueryPool pool{};
    u64 tick = 0;
    u64 frame = 0;
    bool pending = false;
    std::vector<u64> ids, keys;
    std::vector<u16> issued; // zones drawn, a bit each
    std::unordered_map<u64, u32> equals;
};
struct State {
    std::mutex mutex;
    bool tried = false;
    std::array<Slot, kSlots> slots;
    u32 current = 0;
    u64 frame = ~0ull;
    u64 applied_frame = 0;
    bool measuring = false;
    double hud_area = 1.0;
    std::unordered_map<u64, u32> seen, last_seen; // whole-HUD draws per key: this, last frame
    std::unordered_map<u64, Verdict> verdicts;
    std::array<u32, u32(Place::Count)> counts{};
    u64 last_log_ms = 0;
    bool overlay = false; // a whole-screen darkening was drawn this frame (WIDE-012)
};
inline State& Get() {
    static State state;
    return state;
}
// The frame the HUD draws belong to (the UI's flip count, read with the draws).
inline u64 passes = 0;
// WIDE-025: the same for the menus' UI draws.
inline u64 menu_frame = 0;

inline void Apply(vk::Device device, State& st, Slot& slot) {
    slot.pending = false;
    if (slot.frame <= st.applied_frame) {
        return;
    }
    const u32 n = u32(slot.ids.size());
    std::vector<u64> data(size_t(n) * kZones * 2);
    if (n != 0) {
        const auto result = device.getQueryPoolResults(
            slot.pool, 0, n * kZones, data.size() * sizeof(u64), data.data(), 2 * sizeof(u64),
            vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
        if (result != vk::Result::eSuccess && result != vk::Result::eNotReady) {
            return;
        }
    }
    std::unordered_map<u64, Verdict> verdicts;
    for (u32 o = 0; o < n; ++o) {
        const u16 issued = slot.issued[o];
        u64 side[3]{}, band = 0, total = 0;
        bool ok = issued != 0;
        for (u32 z = 0; z < kZones && ok; ++z) {
            if (!((issued >> z) & 1)) {
                continue;
            }
            const u64* q = &data[(size_t(o) * kZones + z) * 2];
            if (q[1] == 0) {
                ok = false;
                break;
            }
            const auto& zone = ActiveZones()[z]; // FEAT-SGT-209: the tall zones there
            side[zone.side + 1] += q[0];
            band += zone.middle_band ? q[0] : 0;
            total += q[0];
        }
        if (!ok || total == 0) {
            continue;
        }
        const u64 small = std::max<u64>(total / 50, 1);
        const bool l = side[0] > small, m = side[1] > small, r = side[2] > small;
        Place place = Place::Split;
        if (l && m && r && double(total) >= 0.85 * st.hud_area) {
            place = Place::Fill;
        } else if (!UiHires::Tall() && l && r && band * 100 <= total &&
                   double(total) >= 0.04 * st.hud_area) {
            // FEAT-SGT-209: not on a taller screen, whose regions' middle band is not 20..80% of
            // the height (the lap timer is in a top region there): a draw with only the timer
            // in the middle would come out a bar and not be drawn. There a draw across the whole
            // width is cut into the regions like any other (the pit stop's black bars go to the
            // top and bottom edges); bars told by their scissor are still left out.
            place = Place::Bar;
        }
        if (place != Place::Split) {
            const auto found = slot.equals.find(slot.keys[o]);
            verdicts[slot.ids[o]] = Verdict{place, found != slot.equals.end() ? found->second : 0};
        }
    }
    st.verdicts = std::move(verdicts);
    st.applied_frame = slot.frame;
}

inline void BeginFrame(const Instance& instance, Scheduler& scheduler, State& st, u64 frame,
                const vk::Rect2D& rect) {
    if (st.frame == frame) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    if (st.frame != ~0ull && st.measuring) {
        // Its draws are in secondary lists submitted with the frame: by the next HUD pass the
        // frame has been flipped, so they are in the batch this tick names or an earlier one.
        auto& done = st.slots[st.current];
        done.pending = true;
        done.tick = scheduler.CurrentTick();
        done.equals = st.seen;
    }
    st.frame = frame;
    if (!st.tried) {
        st.tried = true;
        for (auto& slot : st.slots) {
            const auto [result, pool] = device.createQueryPool(vk::QueryPoolCreateInfo{
                .queryType = vk::QueryType::eOcclusion,
                .queryCount = kMaxDraws * kZones,
            });
            if (result == vk::Result::eSuccess) {
                slot.pool = pool;
            }
        }
        std::fprintf(stderr, "[wide] HUD elements: occlusion queries %s\n",
                     st.slots[0].pool ? "ready" : "not available");
    }
    std::array<Slot*, kSlots> order{};
    for (u32 i = 0; i < kSlots; ++i) {
        order[i] = &st.slots[i];
    }
    std::sort(order.begin(), order.end(),
              [](const Slot* a, const Slot* b) { return a->frame < b->frame; });
    for (Slot* slot : order) {
        if (slot->pending && scheduler.IsFree(slot->tick)) {
            Apply(device, st, *slot);
        }
    }
    st.current = (st.current + 1) % kSlots;
    auto& slot = st.slots[st.current];
    st.measuring = slot.pool && !slot.pending;
    if (st.measuring) {
        device.resetQueryPool(slot.pool, 0, kMaxDraws * kZones);
        slot.ids.clear();
        slot.keys.clear();
        slot.issued.clear();
        slot.frame = frame;
    }
    st.last_seen = std::move(st.seen);
    st.seen.clear();
    st.hud_area = double(rect.extent.width) * double(rect.extent.height);
    st.counts = {};
    st.overlay = false;
}

// Where a draw with its own scissor goes, from the scissor (fractions of the HUD).
inline Place FromScissor(float x0, float x1, float y0, float y1, float slack = 0.005f) {
    if (x1 - x0 >= 0.98f && y1 - y0 <= 0.20f && (y0 <= 0.01f || y1 >= 0.99f)) {
        return Place::Bar;
    }
    // WIDE-065: the bottom row (lap time, gauges, course map) stays in the 16:9 middle; only
    // the top spreads to the edges. (It moved its sides too: under 14% and from 82% of the width.)
    if (y1 > 0.70f) {
        return Place::Middle;
    }
    if (x1 <= 0.30f + slack) {
        return Place::Left;
    }
    if (x0 >= 0.70f - slack) {
        return Place::Right;
    }
    return Place::Middle;
}
} // namespace WideHud

// WIDE-023/030: the 3D cameras of the wide menu screens (Home, the livery editor's car, helmet
// and suit) widened where their matrices reach the GPU. A perspective (view-)projection matrix
// has rows 0, 1 and 3 (x, y, w) perpendicular, with |row0| / |row1| = P00 / P11 = 9 / 16 for a
// 16:9 view, whatever scale an object's own matrix adds (WIDE-030: |row3| is not required to be
// 1, so per-object world-view-projection matrices count). Scaling row0 by 16:9 / the screen's
// aspect widens the view to the screen's shape. The UI's matrices (w = 2000 x |row3|) and
// anything not finite are left alone. found(offset in floats, rows, |row0|, |row1|, |row3|).
template <typename Found>
void FindCameraMatrices(const float* data, size_t count, Found&& found, float ratio = 0.5625f) {
    for (size_t o = 0; o + 16 <= count; o += 4) {
        const float* a = data + o;
        bool finite = true;
        for (int i = 0; i < 16; ++i) finite &= std::isfinite(a[i]);
        if (!finite) continue;
        for (const bool rows : {true, false}) {
            const auto at = [&](int r, int c) { return rows ? a[r * 4 + c] : a[c * 4 + r]; };
            const auto len = [&](int r) {
                return std::sqrt(at(r, 0) * at(r, 0) + at(r, 1) * at(r, 1) + at(r, 2) * at(r, 2));
            };
            const auto dot = [&](int p, int q) {
                return at(p, 0) * at(q, 0) + at(p, 1) * at(q, 1) + at(p, 2) * at(q, 2);
            };
            const float l0 = len(0), l1 = len(1), l3 = len(3);
            if (!(l1 > 1e-6f) || !(l3 > 1e-6f) || std::abs(at(3, 3)) > 100.0f * l3) continue;
            if (std::abs(l0 / l1 - ratio) > 1e-3f) continue;
            if (std::abs(dot(0, 1)) > 2e-3f * l0 * l1 || std::abs(dot(0, 3)) > 2e-3f * l0 * l3 ||
                std::abs(dot(1, 3)) > 2e-3f * l1 * l3) continue;
            found(o, rows, l0, l1, l3);
            break;
        }
    }
}

inline float WideFactor() {
    static const float aspect = RytyDisplayAspect();
    return aspect > 1.9f ? (16.0f / 9.0f) / aspect : 1.0f;
}

inline void LogWidened(const char* where, u64 hash, u64 offset, bool rows, float l0, float l1, float l3) {
    static std::mutex mutex;
    static std::unordered_set<u64> seen;
    const u64 key = (hash << 20) ^ (offset << 2) ^ (rows ? 1 : 0) ^ (u64(where[0]) << 56) ^
                    (u64(RytyGtsMenuScreen()) << 16);
    std::scoped_lock lock{mutex};
    if (seen.size() < 200 && seen.insert(key).second) {
        std::fprintf(stderr, "[wide] WIDE-030 screen %d camera widened (%s): vs %#llx at +%llu "
                     "(%s), |r0| %.3f |r1| %.3f |r3| %.3f\n", RytyGtsMenuScreen(), where,
                     static_cast<unsigned long long>(hash), static_cast<unsigned long long>(offset),
                     rows ? "rows" : "columns", l0, l1, l3);
    }
}


// The experimental scene leaves GT Sport's final composition T# at output size.
// Resolve that one sampled view against a matching, already-rendered physical target.
// False means a preparing worker must defer to the ordered recorder, where earlier
// draws have registered their targets. No descriptor or registry entry is mutated.
inline bool MatchExperimentalCompositionTexture(AmdGpu::Image& sharp, const Shader::Info& stage,
                                         const Shader::ImageResource& resource,
                                         Native::ImageRegistry& registry) {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_EXPERIMENTAL_SCENE_VIEWPORT");
        return (env && std::strcmp(env, "1") == 0) || RytyWideScene(); // WIDE-001
    });
    static const u32 scene_width = RytySceneSize().width; // WIDE-001
    static const u32 scene_height = RytySceneSize().height;
    if (scene_width < 320 || scene_width > 7680 || scene_height < 180 || scene_height > 2160 ||
        (scene_width == 1920 && scene_height == 1080)) return true;
    // WIDE-018: the colour selection's car flashed black every other frame. The game smooths
    // it into one of two history images in turn; with the wide scene the second one is never
    // made (its texture descriptor has address 0, likely the game's menu memory pool running
    // out at 5120x1440), so on those turns the pass writes into the scene image itself and the
    // copy that follows (5589ec47) read nothing. That copy now reads the scene image the pass
    // just wrote.
    if (sharp.Address() == 0 && stage.pgm_hash == 0x5589ec47 && sharp.width + 1 == scene_width &&
        sharp.height + 1 == scene_height) {
        // The copy reads the atlas then: on these turns it holds the car smoothed on the
        // previous turn, laid out exactly as the copy expects (it reads it on the other turns).
        if (const u64 history = g_taa_history.load(std::memory_order_relaxed)) {
            sharp.base_address = history >> 8;
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 5) {
                std::fprintf(stderr, "[wide] WIDE-018 missing history image read from the atlas %#llx\n",
                             static_cast<unsigned long long>(history));
            }
        }
    }
    if (enabled && IsSceneCompositionShader(stage.pgm_hash) && !resource.is_written && !resource.is_depth &&
        sharp.GetType() == AmdGpu::ImageType::Color2D && sharp.width + 1 == scene_width &&
        sharp.height + 1 == scene_height) {
        // Already-correct descriptors need no resolution fix, but still identify the
        // actual scene separately from the full-resolution composition attachment.
        const auto format = LiverpoolToVK::TrySurfaceFormat(sharp.GetDataFmt(), sharp.GetNumberFmt());
        const auto* observed = registry.FindExisting(sharp.Address(), [&](const Native::ImageEntry& entry) {
            return !entry.from_cpu && !entry.info.props.is_depth &&
                entry.info.pixel_format == format && entry.info.size.width == scene_width &&
                entry.info.size.height == scene_height && entry.info.pitch == sharp.Pitch();
        }, true);
        if (observed) RytyUpscalerStatus::ObserveScene(observed->info.size.width, observed->info.size.height);
    }
    const bool full_scene = sharp.width == 1919 && sharp.height == 1079;
    if (stage.pgm_hash == 0xcc4e73c3 && !resource.is_written) {
        // WIDE-013: only the scene's own image counts (the menus also compose other pictures,
        // like the 500x500 one elsewhere, with this shader).
        static std::atomic<u64> scene_address{0};
        if (full_scene) {
            scene_address.store(sharp.Address(), std::memory_order_relaxed);
            g_menu_composition_full.store(true, std::memory_order_relaxed);
        } else if (sharp.Address() == scene_address.load(std::memory_order_relaxed)) {
            g_menu_composition_full.store(false, std::memory_order_relaxed);
        }
    }
    // This menu path builds sampled T# dimensions in 1080p logical coordinates.
    // Its scene setter already scales the viewport; repair only the sampled region,
    // and only after finding the known physical scene allocation below.
    const bool menu_region = stage.pgm_hash == 0xcc4e73c3 &&
        sharp.width < 1920 && sharp.height < 1080;
    // WIDE-050: the replay renders its letterboxed picture as 1920x780 (DIAG-129) and the race
    // composition reads that corner, which was not repaired: it showed the left half of the
    // wide picture, enlarged. Scaled like the menus' regions (3840x780 of the 3840x1080 scene).
    // WIDE-053: not only the composition: the replay's other passes (depth of field, motion
    // blur) read the same 1920x780 corner of the scene and got a stale copy of memory instead
    // of the rendered picture (TV and track cameras all blurred or grey). Any shader reading
    // that corner is linked to the rendered scene the same way; only where a scene-sized
    // rendered image sits at that address (found below), otherwise nothing changes.
    const bool replay_region = sharp.width + 1 == 1920 &&
        sharp.height + 1 < 1080 && sharp.height + 1 >= 540;
    const bool scaled_region = menu_region || replay_region;
    if (!enabled || (!IsSceneCompositionShader(stage.pgm_hash) && !replay_region) ||
        resource.is_written || resource.is_depth ||
        sharp.GetType() != AmdGpu::ImageType::Color2D || (!full_scene && !scaled_region) ||
        sharp.NumLevels() != 1 ||
        sharp.NumLayers() != 1 || sharp.base_level != 0) {
        return true;
    }
    const auto format = LiverpoolToVK::TrySurfaceFormat(sharp.GetDataFmt(), sharp.GetNumberFmt());
    const auto tile_mode = sharp.GetTileMode();
    const auto* target = registry.FindExisting(sharp.Address(), [&](const Native::ImageEntry& entry) {
        const auto& info = entry.info;
        return !entry.from_cpu && !info.props.is_depth && info.pixel_format == format &&
               info.size.width == scene_width && info.size.height == scene_height && info.size.depth == 1 &&
               info.pitch == sharp.Pitch() && info.tile_mode == tile_mode && info.num_samples == 1 &&
               info.resources.levels == 1 && info.resources.layers == 1;
    }, true);
    // Auxiliary menu textures are not scene regions. Leave them untouched when
    // there is no matching physical scene allocation at their address.
    if (!target) {
        return scaled_region && !full_scene;
    }
    const u32 used_width = scene_width;
    const auto extent = scaled_region
        ? ScaleSceneRegion(sharp.width + 1, sharp.height + 1, used_width, scene_height)
        : SceneRegionExtent{used_width, scene_height};
    const auto [width, height] = extent;
    if (!width || !height || width > target->info.size.width || height > target->info.size.height) {
        return false;
    }
    if (replay_region && stage.pgm_hash == 0xb33ec4df) {
        g_letterbox_ms.store(GetTickCount64(), std::memory_order_relaxed); // WIDE-056
    }
    if (menu_region) {
        g_menu_region_address.store(sharp.Address(), std::memory_order_relaxed); // WIDE-017
    }
    // Keep the real tiled row pitch. ImageRegistry::PlaceOf links this corner crop
    // to the rendered target, rather than uploading a second interpretation of RAM.
    sharp.width = width - 1;
    sharp.height = height - 1;
    RytyUpscalerStatus::ObserveScene(target->info.size.width, target->info.size.height);
    static std::mutex log_mutex;
    static std::unordered_set<u64> logged_regions;
    {
        std::scoped_lock lock{log_mutex};
        const u64 key = (u64(width) << 32) | height;
        if (logged_regions.size() < 32 && logged_regions.insert(key).second) {
            LOG_WARNING(Render_Vulkan,
                "RES-COMP: shader {:#x} sampled region {}x{} in allocation {}x{}, pitch {} at {:#x}",
                stage.pgm_hash, width, height, scene_width, scene_height,
                target->info.pitch, sharp.Address());
        }
    }
    return true;
}

/// FEAT-SGT-087: whether MatchExperimentalCompositionTexture may change a T# of the stage or note
/// something from one (its conditions, without the T#'s): its pictures then depend on more than
/// their T#s.
inline bool CompositionReads(const Shader::Info& stage) {
    static const bool never = [] {
        const u32 width = RytySceneSize().width, height = RytySceneSize().height;
        return width < 320 || width > 7680 || height < 180 || height > 2160 ||
               (width == 1920 && height == 1080);
    }();
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_EXPERIMENTAL_SCENE_VIEWPORT");
        return (env && std::strcmp(env, "1") == 0) || RytyWideScene();
    });
    return !never && (enabled || stage.pgm_hash == 0x5589ec47 || stage.pgm_hash == 0xcc4e73c3);
}

inline std::pair<u32, u64> DiagnosticPassOptions(u64 frame) {
    static const char* path = Common::DiagEnv("SHADGT_DIAG_PASS_FILE");
    static u64 last_frame = ~u64{0};
    static unsigned flags = 0;
    static unsigned long long skip = 0;
    if (path && last_frame != frame) {
        last_frame = frame;
        if (auto* file = std::fopen(path, "r")) {
            std::fscanf(file, "%u %llx", &flags, &skip);
            std::fclose(file);
        }
    }
    return {flags, skip};
}

/// DIAG-193 (diagnosis, SHADGT_DIAG_HW_WATCH=<hex address>,<seconds>): a hardware write watch over
/// that address from that many seconds on, dumped when DIAG-184 meets a texture there.
inline u64 HwWatchAddress() {
    static const u64 address = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_HW_WATCH");
        return env && *env ? u64(std::strtoull(env, nullptr, 16)) : u64{0};
    }();
    return address;
}

/// Logs the first few times and then every 1000th.
inline bool Sample(std::atomic<u32>& counter) {
    const u32 n = ++counter;
    return n <= 8 || n % 1000 == 0;
}

// As vk_rasterizer.cpp's MakeUserData.
inline Shader::PushData UserData(const AmdGpu::Regs& regs) {
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    push_data.quad_sample_mask = RytyGhost::DrawSampleMask(regs);
    return push_data;
}

// As vk_rasterizer.cpp's GetDrawOffsets.
inline std::pair<u32, u32> DrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                const Shader::Gcn::FetchShaderData& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (!fetch_shader.Empty()) {
        if (vertex_offset == 0 && fetch_shader.vertex_offset_sgpr != -1) {
            vertex_offset = info.user_data[fetch_shader.vertex_offset_sgpr];
        }
        if (fetch_shader.instance_offset_sgpr != -1) {
            instance_offset = info.user_data[fetch_shader.instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

template <typename T>
T* Handle(u64 handle) {
    return reinterpret_cast<T*>(handle);
}

/// NAT-110: adds the time until the end of the scope to a counter.
// OPT-001: the phase timers read the clock on one draw in 16 (reading it in every phase of every
// draw was 7% of the recorder's time); the report divides by the draws timed.
#if !defined(NDEBUG)
inline thread_local bool t_timed = true;
struct PhaseClock {
    u64* total;
    std::chrono::steady_clock::time_point start{};
    explicit PhaseClock(u64& total_) : total{t_timed ? &total_ : nullptr} {
        if (total) {
            start = std::chrono::steady_clock::now();
        }
    }
    ~PhaseClock() {
        if (total) {
            *total += std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now() - start)
                          .count();
        }
    }
};
// Diagnostic-only nested interval. Finish permits a precise boundary while
// the destructor also records early returns; a completed sample is added once.
struct RecordPartitionClock {
    RecordPartitionMetric* metric{};
    std::chrono::steady_clock::time_point start{};
    explicit RecordPartitionClock(RecordPartitionMetric* value) : metric{t_timed ? value : nullptr} {
        if(metric)start=std::chrono::steady_clock::now();
    }
    void Finish() noexcept {
        if(!metric)return;
        metric->wall_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
        ++metric->count;metric=nullptr;
    }
    ~RecordPartitionClock(){Finish();}
};
#else
inline constexpr bool t_timed = false;
struct PhaseClock {
    explicit constexpr PhaseClock(u64&) noexcept {}
};
struct RecordPartitionClock {
    explicit constexpr RecordPartitionClock(RecordPartitionMetric*) noexcept {}
    constexpr void Finish() noexcept {}
};
#endif

#if !defined(NDEBUG)
inline thread_local RecordPartitionMetric* t_record_partition_end=nullptr;
struct RecordPartitionEndGuard {
    RecordPartitionMetric* previous;
    explicit RecordPartitionEndGuard(RecordPartitionMetric* current) noexcept : previous{t_record_partition_end} {t_record_partition_end=current;}
    ~RecordPartitionEndGuard(){t_record_partition_end=previous;}
};
#else
inline constexpr RecordPartitionMetric* t_record_partition_end=nullptr;
struct RecordPartitionEndGuard {
    explicit constexpr RecordPartitionEndGuard(RecordPartitionMetric*) noexcept {}
};
#endif

// DIAG-GT7-004: a piece of a dispatch's recorder time, on every dispatch (nothing when `total`
// is null: the same code for a draw).
#if defined(NDEBUG)
// PERF-SGT-025: read only by the debug report, so nothing in Release.
struct PartClock {
    explicit PartClock(u64*) noexcept {}
};
#else
struct PartClock {
    u64* total;
    std::chrono::steady_clock::time_point start{};
    explicit PartClock(u64* total_) : total{total_} {
        if (total) {
            start = std::chrono::steady_clock::now();
        }
    }
    ~PartClock() {
        if (total) {
            *total += std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now() - start)
                          .count();
        }
    }
};
#endif

inline u64 ChunkSize() {
    static const u64 size = NativeChunkBytes(std::getenv("SHADGT_NATIVE_CHUNK_MB"),
                                             VideoCore::CurrentTitleDefaults().native_chunk_mb);
    return size;
}
} // namespace NativeRendererShared


constexpr size_t SnapshotMemoMaxBytes = 1_MB;
struct NativeRenderer::SnapshotUploadMemo {
    ImmutableUploadMemo<std::pair<vk::Buffer, u64>, 1, 8, SnapshotMemoMaxBytes> memo;
    std::unique_ptr<u8[]> scratch;
    SnapshotSourceHints<8> hints;
    SnapshotLease::RuntimePoison poison;
    SnapshotLease::StateTable<SnapshotLease::RuntimePoison> leases{poison};
    SnapshotLease::ListTokens tokens;
    struct FailedProof { u64 address{}, size{}, epoch{}; };
    std::array<FailedProof, 64> failed{};
    u32 failed_cursor{};
    // DIAG-GTS-423: the lease counters exist in Release too (LEASE_COUNT).
    u64 lease_hits{}, lease_bytes{}, lease_armed{}, lease_rejected{};
    u64 lease_unavailable{}, lease_poisoned{}, lease_mapping_rejected{}, lease_stack_rejected{};
    u64 lease_protection_rejected{}, lease_capacity_rejected{}, lease_first_use_deferred{}, lease_idle_retired{};
    u64 lease_backing_reused{}, lease_backing_queries{};
#ifndef NDEBUG
    std::array<u64, 9> poison_cause_calls{}, poison_cause_bytes{};
#endif
    void Clear() { memo.Clear(); hints.Clear(); tokens.Reset(); }
};

inline bool SkipRedundantDescriptorWork() {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* value = std::getenv("SHADGT_DESCRIPTOR_KEY_WORK"); // PERF-SGT-218
        return !(value && std::strcmp(value, "0") == 0);
    });
    return enabled;
}

struct NativeRenderer::FsrComposition {
    std::unique_ptr<Native::Rhi::Image> image;
    vk::UniqueImageView view;
    vk::Extent2D size{};
    vk::Format format{};
};

bool IsDisplayAddress(VAddr address);

// PERF-GT7-130: whether the range is not imported yet and starts in a guest mapping of at most
// SHADGT_UPLOAD_COPY_KB (default 1024; 0 turns the copies off): GT7's streamed textures, in
// 64 KB mappings that would each be imported as a view of their own.
inline bool InSmallUnimportedMapping(const VideoCore::DirectMemory& direct, VAddr address,
                                     u64 size) {
    static const u64 copy_below = [] {
        const char* env = std::getenv("SHADGT_UPLOAD_COPY_KB");
        return (env && *env ? std::strtoull(env, nullptr, 10) : 1024) << 10;
    }();
    if (copy_below == 0 ||
        direct.ForEachPart(address, size, [](const VideoCore::Buffer&, u64, u64, u64) {})) {
        return false;
    }
    const VAddr mapping = VideoCore::GuestViewBase(address);
    if (mapping == 0) {
        return false;
    }
    const VAddr mapping_end = VideoCore::GuestViewEnd(mapping, copy_below);
    return mapping_end > address && mapping_end - mapping <= copy_below;
}

void DecideGtsCpuWritebackNow();

// FIX-SGT-140: out-of-memory lines: the first 16, then one in 256.
inline bool OutOfMemoryLogDue(std::atomic<u32>& logged) {
    const u32 n = logged.fetch_add(1, std::memory_order_relaxed);
    return n < 16 || n % 256 == 0;
}

const Native::Rhi::Buffer* GridUploadSource(VAddr address, u64 size,
                                                   u64 frame); // PERF-SGT-284, below

bool ParallelRingOn(); // PERF-GTS-399, below
/// PERF-GT7-133: moves on when a region or mirror goes in or out of its map, and when a renderer
/// goes, so that no thread keeps a stale set of the handles the renderer owns.
inline std::atomic<u64> g_lds_owned_epoch{1};
inline void NoteOwnedMapChange() { g_lds_owned_epoch.fetch_add(1, std::memory_order_acq_rel); }

inline bool FaultAheadEnabled() {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_FAULT_AHEAD");
        return env && env[0] == '1';
    });
    return enabled;
}
inline namespace NativeRendererShared {

struct DisplaySlot {
    std::atomic<VAddr> address{};
    vk::Extent2D extent{};
    u32 pitch{};
    bool pq{}; // FIX-GT7-303: protected by g_display_slots_mutex, like pitch.
};
inline std::array<DisplaySlot, Libraries::VideoOut::MaxDisplayBuffers> g_display_slots{};
inline std::atomic<std::size_t> g_display_slot_count{};
inline std::mutex g_display_slots_mutex;
} // namespace NativeRendererShared


inline bool IsDisplayAddress(VAddr address) {
    const auto count = g_display_slot_count.load(std::memory_order_acquire);
    for (std::size_t i = 0; address && i < count; ++i) {
        if (g_display_slots[i].address.load(std::memory_order_relaxed) == address) {
            return true;
        }
    }
    return false;
}

float RytyDisplayAspect(); // ryty_game_patch.cpp (GTS-009)

// Merge (shadGT): GT7's temporal DLSS (DLSS-GT7-001: NoteTemporalDraw and what hangs on it) is
// GT7's only; GT Sport's is GtsDlssPass (CaptureNativeFsr), which GT7 does not take.
inline bool Gt7TemporalRequested() {
    return Common::IsGt7() && RytyUpscale::TemporalRequested();
}
inline bool Gt7TemporalActive() {
    return Common::IsGt7() && RytyUpscale::TemporalActive();
}

// DLSS-GT7-001: with the temporal prototype the HUD is only split in a frame that had the game's
// temporal pass (a race). Menus keep their pictures as they are drawn: split, their 2D pages
// came out wrong (seen by the user on 2026-11-11).
// FEAT-GT7-204 (F01b) (RYGT_GT7_WIDE_MENUS=1, outside a race): with the track's layout in the menus the
// screen is the whole wide scene, and GT7's interface is laid out for a 16:9 screen. Everything
// the interface makes from the screen (the frosted fill of a button, the picture behind a text
// box, a dialog or a menu book, World Circuits' globe) is the whole wide picture laid over that
// 16:9 space: squeezed, and not where the scene has it. A draw that shows such a picture gets
// the middle 16:9 part of it instead, from an image of its own, so what is behind the interface
// is what the scene has there.
inline bool Gt7WideMenusOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        // On by itself on a 32:9 screen, the only shape it is made and tested for; 0 = off.
        const char* env = std::getenv("RYGT_GT7_WIDE_MENUS");
        return Common::IsGt7() && !(env && env[0] == '0') && RytyDisplayAspect() > 3.4f;
    });
    return on;
}
// FEAT-GT7-204 (F04): the title is a 16:9 screen, shown as one (the 16:9-base build's M02 and M05). Its
// artwork is a copy of the screen that the game keeps in the title's first frame; with the
// interface split off the screen that copy held the bare map, and the title stood over the map
// without its artwork. On a title frame the HUD is not split off: the display holds the game's
// own picture (its 16:9 screen drawn over the whole wide target), so what the game keeps of it is
// whole, and the presenter shows that picture at its own shape in the middle (black sides; M02's
// ambient sides are not part of this build). The game's layout does not change.
// A title frame: from the start until the title's logo (a file texture, 1520x559 on 1440 rows) is first drawn
// (the opening screens and the artwork before the title's page: the screen the game keeps is
// made there), and afterwards every frame that follows one with the logo, held for two frames.
// Without a logo in the first 5400 frames the start counts as over.
inline u64 g_gt7_title_frame = ~0ull; // the last frame that drew the logo
inline bool g_gt7_title_page = false; // the frame being drawn is a title frame
bool Gt7WideMenusNow();
// The wide menus' own handling: outside a race project, and not while the game has the menus'
// 16:9 layout (Rewards), where the screen is one 16:9 picture.
inline bool Gt7WideMenusNow() {
    return Gt7WideMenusOn() && !RytyGtsInRace() && !RytyGt7MenuActive();
}
// FEAT-GT7-204 (F06): the frame in which a display got such a later scene draw. What the interface drew
// before it lies under the scene; the HUD pictures are cleared by the next HUD draw (clear_pending).
// Where no HUD draw follows in that frame (the livery editor's Preview: a black fill, then the
// scene, nothing else), the HUD pictures still hold what lies under the scene and are not shown
// with that frame: F03 showed the black fill over the car, to the screen's edges.
inline std::unordered_map<u64, u64> g_gt7_scene_over;

inline bool Gt7WidePicture(const Native::ImageEntry* e) {
    if (!e || !e->image || e->from_cpu) {
        return false;
    }
    const float aspect = RytyDisplayAspect();
    if (aspect < 1.9f) {
        return false;
    }
    const auto& si = e->info;
    const float w = static_cast<float>(si.size.width);
    const float h = static_cast<float>(si.size.height);
    if (w < 240.0f || h < 64.0f || w > 8191.0f || h > 8191.0f || si.props.is_depth ||
        si.props.is_block || si.props.is_volume) {
        return false;
    }
    return w >= h * aspect * 0.95f && w <= h * aspect * 1.05f;
}

bool ListedInPlace(VAddr address, u64 size);

// PERF-SGT-021 (SHADGT_RECYCLE_FRAME_TEXTURES=0: as before): GT7 writes a few small lookup
// textures (30x17x16 and 4x4x48 R32G32Uint, a 512x256 R32Sfloat with mips) at a new address
// of its per-frame memory in most frames. Each got a new image and view, so every draw that
// samples one needed a new descriptor set: 30% of a race's sets, 15,000 a second, and the old
// ones were dropped when the old texture went two seconds later (DIAG-SGT-019). Such a
// texture now goes after an idle frame, and its image and views are kept for the next
// one of the same shape: the view handle is the same and the kept sets are found again.
inline bool RecycleFrameTextures() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_RECYCLE_FRAME_TEXTURES");
        return !(env && env[0] == '0');
    });
    return on;
}
inline namespace NativeRendererShared {

inline bool NextMemoEnabled() {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_NEXT");
        return env && env[0] == '1';
    });
    return enabled;
}
inline u64 MemoHash(const u64* words, size_t count, u64 seed) {
    u64 h = seed ^ 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < count; ++i) {
        h = (h ^ words[i]) * 0xFF51AFD7ED558CCDULL;
        h ^= h >> 32;
    }
    h *= 0xC4CEB9FE1A85EC53ULL;
    return h ^ (h >> 29);
}
inline AmdGpu::Sampler ReadBindingSampler(const Shader::SamplerResource& resource,
                                          const Shader::Info& stage, bool copy_literals) {
    const auto& fetch = resource.sharp_fetch;
    using Summary = Shader::SharpFetch<AmdGpu::Sampler>::Summary;
    if (copy_literals && fetch.summary == Summary::MultiLoad && fetch.load_mask == 0 &&
        resource.post_op == Shader::SharpFetchPostOp::None && !resource.is_cube) {
        AmdGpu::Sampler result;
        std::memcpy(&result, fetch.immediates.data(), sizeof(result));
        return result;
    }
    return resource.GetSharp(stage);
}
} // namespace NativeRendererShared


// PERF-GTS-399 (SHADGT_PARALLEL_RING=1, with SHADGT_PARALLEL_RECORDING=1): the recorder's own lists
// go through the command ring with parallel recording too. The ring was off in that mode, so
// every command the recorder still records itself was a driver call on its thread (13% of its
// CPU time in a race at Tokyo, the command thread at 12% of a core): the pass code took raw
// handles of the recorder's lists (the list after a pass, a pass the recorder records itself,
// the lists run at a splice), which a ring-recorded list does not have on this thread. Those
// now take the list's command stream. The pass workers' own lists stay raw; they are run in
// order by commands the recorder puts on the ring once the workers have ended them.
inline bool ParallelRingOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_PARALLEL_RING");
        return env && env[0] == '1' && env[1] == '\0' && ParallelRecordingRequested();
    });
    return on;
}

// PERF-SGT-284 (GT7; SHADGT_GT7_GRID_VRAM=1 turns it on, off by default since FIX-SGT-357):
// GT7's occlusion pass works on one
// 855 KB block of its per-frame memory (two places, used every other frame). Eight compute
// programs use it in a row: 0x5ddb85fd clears the depth grid at its start, 0x1efca59c rasterizes
// triangles into it with atomicMin/Max, 0x02fd4648 reduces it into the upper part, three write a
// few hundred bytes at its end and 0xebdbf166 copies the block out. In host memory every atomic
// crossed PCIe: 0x1efca59c alone took 7% of the GPU's PCIe reads at 4 GB/s. Nothing else writes
// the block between its uses, so the programs bind a video-memory copy, filled from guest memory
// when a place is first used, and the block goes back to guest memory once after 0xebdbf166 (or
// when the list ends, or another place starts).
// PERF-SGT-288: the write-back sends only the 16-byte words that changed since the last one
// (FIX-203's write-back shader against a copy of what guest memory holds), not all 855 KB.
void NoteGpuWrite(u64 frame, VAddr address, u64 size); // PERF-SGT-247
inline namespace NativeRendererShared {

/// GT7's 512x256 depth grid and its mips, at the block's start.
constexpr u64 GridTextureSize = 0xaae00;
/// 0 off (the default: FIX-SGT-357, it hitched GT7 races on an RTX 5070 Ti, RyGT #244), 1 on with
/// changed-word write-backs, 2 on with whole-block write-backs.
inline int GridVramMode() {
    static constinit Common::ReadOnce<int> mode_once;
    const int mode = mode_once([] {
        const char* env = std::getenv("SHADGT_GT7_GRID_VRAM");
        if (env && *env) return std::atoi(env);
        return 0;
    });
    return mode;
}
/// The copies, by the guest address of the block they hold (recorder thread only).
struct GridState {
    struct Entry {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 used_frame = 0;
        /// PERF-SGT-288: what guest memory holds (the block as last written back or filled).
        std::unique_ptr<Native::Rhi::Buffer> before;
        bool before_valid = false;
    };
    std::unordered_map<VAddr, Entry> places;
    VAddr pending = 0; ///< written in video memory, not yet in guest memory
};
inline GridState& Grid() {
    static GridState state;
    return state;
}
} // namespace NativeRendererShared


/// PERF-SGT-284: the grid texture (GT7 samples its depth grid and mips) is uploaded from the copy
/// while that holds the newest bytes, not from guest memory over PCIe. Only the grid texture
/// itself, at the block's start: other textures over a place are other data (GT7's post-race
/// rewards screen keeps CPU-written textures in memory a place used before; from the copy, which
/// can be frames old, the driver's lighting flickered).
inline const Native::Rhi::Buffer* GridUploadSource(VAddr address, u64 size, u64 frame) {
    if (GridVramMode() == 0) return nullptr;
    const auto& places = Grid().places;
    const auto it = places.find(address);
    if (it == places.end() || size > GridTextureSize || !it->second.buffer ||
        frame - it->second.used_frame > 1) {
        return nullptr;
    }
    return it->second.buffer.get();
}

#if !defined(NDEBUG)
// DIAG-GTS-451: full barriers by the source line that asked for them, and the draw-path ones by
// rule and vertex program (recorder thread; the 10-second report prints and clears them).
inline namespace NativeRendererShared {
inline std::map<u32, u64> g_barrier_sites;
inline std::map<std::pair<u32, u64>, u64> g_barrier_draws; // (rule, vs hash) -> count
inline u64 g_barrier_draw_vs = 0;
inline u32 g_barrier_draw_rule = 0; // 1 reads written, 2 indirect args, 3 pass into read, 4 sources, 5 draw barrier
inline std::array<u64, 8> g_run_barrier_reasons{}; // DIAG-GTS-452
// DIAG-GTS-456: shader buffer paths by sw stage: [0] D3 binds [1] D3 bytes [2] mirror binds
// [3] mirror bytes [4] first-use binds [5] first-use bytes [6] D3 written [7] D3 mirror-eligible
inline std::array<std::array<u64, 8>, 8> g_stage_buffer_paths{};
inline std::array<u64, 4> g_dispatch_work{}; // DIAG-GTS-452: image init, uploads, serial, all
inline std::map<u32, u64> g_dispatch_work_sites; // last barrier line when the serial changed
inline u32 g_last_barrier_line = 0;
inline std::mutex g_barrier_stats_mutex;

// DIAG-GTS-460: every barrier recorded through a CmdBuf and every rendering scope ended, by the
// source line that asked for it, and how often compute work follows graphics work or the other
// way round (each switch makes the GPU drain). Any thread may record, so a mutex guards them.
struct DiagSite {
    std::string_view file;
    u32 line;
    auto operator<=>(const DiagSite&) const = default;
};
inline std::mutex g_drain_mutex;
inline std::map<DiagSite, u64> g_cmd_barrier_sites;
inline std::map<DiagSite, u64> g_pass_end_sites;
inline u64 g_cmd_barriers = 0, g_pass_ends = 0, g_dispatches = 0;
inline u64 g_to_compute = 0, g_to_graphics = 0;
inline u32 g_last_work = 0; // 0 none, 1 graphics (a rendering scope), 2 compute

inline DiagSite ToDiagSite(const std::source_location& where) {
    std::string_view file = where.file_name();
    if (const auto slash = file.find_last_of("/\\"); slash != std::string_view::npos) {
        file.remove_prefix(slash + 1);
    }
    return {file, where.line()};
}

inline std::string DiagTopSites(const std::map<DiagSite, u64>& sites, size_t count) {
    std::vector<std::pair<u64, DiagSite>> sorted;
    for (const auto& [site, n] : sites) sorted.emplace_back(n, site);
    std::ranges::sort(sorted, std::greater{});
    std::string text;
    for (size_t i = 0; i < sorted.size() && i < count; ++i) {
        text += fmt::format(" {}:{}={}", sorted[i].second.file, sorted[i].second.line,
                            sorted[i].first);
    }
    return text;
}
} // namespace
#endif

VAddr InplaceFrom();
void NoteGpuWrite(u64 frame, VAddr address, u64 size); // PERF-SGT-247

// FIX-GTS-528: in a fresh GT Sport game (no save data yet), a small picture in the memory the CPU
// reads (0xf0'0000'0000 and up, the game's own heap) goes back in this submission, before the
// fence the CPU waits for, and not at the frame's end. On a fresh game GT Sport makes its first car
// thumbnails after the intro: it draws a 32x32 float picture into a heap buffer, waits for the GPU,
// reads it and frees the buffer within the frame; written back at the frame's end, the picture
// landed in the freed block, over the heap's free-list links, and the next allocation crashed
// (GTSport.exe+0x1c3a01d, RyGT #53 and #87; 4 of 5 fresh starts). A game with save data
// (user\savedata\CUSA03220\_sd\sce_sdmemory\<user>\memory.dat) and GT7 keep PERF-GT7-044 as it
// is. SHADGT_GTS_CPU_WRITEBACK_NOW=0: as before; 1: in every GT Sport session.
inline bool GtsFreshGame() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path memory = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "savedata" /
                            std::string(Common::GtSportSerial) / "_sd" / "sce_sdmemory";
    for (fs::directory_iterator it{memory, ec}, end; !ec && it != end; it.increment(ec)) {
        if (fs::exists(it->path() / "memory.dat", ec)) {
            return false;
        }
    }
    return true;
}

// FIX-GTS-529: decided when the native renderer starts, before the game runs. FIX-GTS-528 decided
// at the first small picture, but GT Sport sets up its save memory (and so creates memory.dat) at
// boot, before its first auto exposure picture, so a fresh game always looked like one with save
// data and the fix never came on (2 of 4 fresh starts still crashed).
inline std::atomic<bool> gts_cpu_writeback_now{false};

inline void DecideGtsCpuWritebackNow() {
    if (Common::IsGt7()) {
        return;
    }
    bool on = false;
    const char* env = std::getenv("SHADGT_GTS_CPU_WRITEBACK_NOW");
    if (env && (env[0] == '0' || env[0] == '1')) {
        on = env[0] == '1';
    } else {
        on = GtsFreshGame();
    }
    gts_cpu_writeback_now.store(on, std::memory_order_relaxed);
    if (on) {
        LOG_INFO(Render_Vulkan, "FIX-GTS-528: no GT Sport save data yet, small pictures in "
                                "CPU-read memory go back before the fence this session");
    }
}

bool NativeRegionWritebackEnabled();
bool NativeInplaceWritebackEnabled();
const std::vector<std::pair<VAddr, VAddr>>& NativeInplaceRanges();

// FIX-150: GT Sport's small buffers from 0xf000000000 up are ones the GPU writes for the CPU
// to read back. SHADGT_NATIVE_INPLACE_FROM=<hex address> moves the limit
// (ffffffffffffffff: every written range gets a region, as before).
inline VAddr InplaceFrom() {
    static const VAddr from = [] {
        const char* env = std::getenv("SHADGT_NATIVE_INPLACE_FROM");
        return env ? static_cast<VAddr>(std::strtoull(env, nullptr, 16)) : VAddr{0xf000000000};
    }();
    return from;
}

inline bool FlatUploadReuseEnabled() {
    // Diagnostic A/B control, sampled once at startup; reuse remains on by default.
    static const bool reuse_enabled = [] {
        const char* value = std::getenv("SHADGT_FLAT_UPLOAD_REUSE");
        return !value || value[0] != '0' || value[1] != '\0';
    }();
    return reuse_enabled;
}

// DIAG-GTS-524: why the last MirrorBuffer call gave no mirror (1 off or over 64 MB, 2 refresh
// refused, 3 first sighting, 4 seen this frame already, 5 rewritten memory, 6 queued).
inline thread_local u8 g_mirror_miss = 0;

inline const std::vector<std::pair<VAddr, VAddr>>& NativeInplaceRanges() {
    static const auto ranges = [] {
        std::vector<std::pair<VAddr, VAddr>> result;
        const char* configured = Common::NativeInplaceRangesSetting(); // FIX-SGT-261
        const char* extra = std::getenv("SHADGT_NATIVE_INPLACE_EXTRA");
        // FIX-GT7-034 (port): the listed ranges whose GPU writes go back under a region include
        // FIX-GT7-029's per-frame tail, as InplaceRanges() does (shadgt7 used one list for both).
        // Without it a neighbour's region grown over the tail kept the GPU's writes there from
        // the CPU. Only with a list (GT7's launcher sets one; GT Sport has none).
        if (!extra && configured) {
            extra = "208000000+800000";
        }
        for (const char* source : {configured, extra}) {
            for (const char* at = source; at && *at;) {
                char* end = nullptr;
                const VAddr begin = std::strtoull(at, &end, 16);
                if (end == at || *end != '+') break;
                at = end + 1;
                const u64 length = std::strtoull(at, &end, 16);
                if (end == at || begin > UINT64_MAX - std::max<u64>(length, 1)) break;
                result.emplace_back(begin, begin + std::max<u64>(length, 1));
                at = *end == ',' ? end + 1 : end;
            }
        }
        return result;
    }();
    static Common::LearnedInplaceCache learned; // FIX-SGT-329
    return Common::WithLearnedInplace(ranges, learned);
}

// FIX-SGT-329 (GT7 with listed ranges; SHADGT_GT7_LEARN_CULLING=0: as before).
inline bool LearnCullingOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_GT7_LEARN_CULLING");
        return Common::IsGt7() && Common::NativeInplaceRangesSetting() != nullptr &&
               !(env && env[0] == '0');
    }();
    return on;
}

/// Whether [address, address + size) is one to learn: not yet in a listed or learned range.
inline bool CullingRangeToLearn(VAddr address, u64 size) {
    if (!LearnCullingOn() || size == 0) return false;
    const VAddr end = address + size;
    return !std::ranges::any_of(NativeInplaceRanges(), [&](const auto& range) {
        return range.first <= address && end <= range.second;
    });
}

inline bool NativeInplaceWritebackEnabled() {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_INPLACE_WRITEBACK");
        return !env || env[0] != '0';
    });
    return enabled;
}

inline bool NativeRegionWritebackEnabled() {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_REGION_WRITEBACK");
        return !env || env[0] != '0';
    });
    return enabled;
}

// DIAG-GTS-509 (PS4 Pro mode only, with DIAG-GTS-507's switch): what the checkerboard needs to be
// rebuilt right on a GPU with a 1x1 sample-location grid (RECHERCHE-DAMIER-PRO.md section 6). A
// checkerboard draw is a 2-sample draw whose quad pixels ask for different positions. For each
// distinct one (64 lines at most): its shaders, the pixel-shader input and control registers,
// DB_EQAA and the AA masks, its colour and depth targets, whether a hull shader runs. For the first
// 60 frames that have such draws: the frame and its pattern (A: sample 0 left on even rows). And
// every shader that binds as a texture an image a checkerboard draw wrote (64 at most).
namespace CheckerboardDiag {
inline std::mutex mutex;
inline std::vector<std::array<u64, 16>> seen;
inline std::unordered_set<VAddr> targets;
inline std::vector<std::pair<VAddr, u64>> readers;
inline u64 last_frame = ~u64{0};
inline u32 frames = 0;
} // namespace CheckerboardDiag

#if defined(NDEBUG)
// PERF-SGT-025: DIAG-GTS-509/510 took a lock per draw and per texture bind in Pro mode, for log
// lines; Release builds leave them out.
constexpr bool CheckerboardDiagOn() {
    return false;
}
#else
inline bool CheckerboardDiagOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_SAMPLE_LOCS_DIAG");
        return Libraries::Kernel::sceKernelIsNeoMode() != 0 && !(env && env[0] == '0');
    });
    return on;
}
#endif

const std::vector<std::pair<VAddr, VAddr>>& InplaceRanges();
bool InPerFrameMemory(VAddr address, u64 size);

/// FIX-GT7-122: where SHADGT_NATIVE_INPLACE_EXTRA's ranges start in InplaceRanges().
inline size_t g_inplace_extra_from = ~size_t{0};
/// FIX-SGT-329: how many of InplaceRanges() are listed (the learned ones come after them).
inline size_t g_inplace_listed_count = 0;

/// FIX-172 (diagnosis, SHADGT_NATIVE_INPLACE_RANGES=<hex address>+<hex size>,...): written ranges
/// meeting one of these stay in guest memory too.
inline const std::vector<std::pair<VAddr, VAddr>>& InplaceRanges() {
    static const std::vector<std::pair<VAddr, VAddr>> inplace_ranges = [] {
        std::vector<std::pair<VAddr, VAddr>> list;
        // FIX-GT7-029: GT7's per-frame memory ends at 0x208600000 or 0x208800000, past the range
        // the launcher lists. A compute write there makes a small region; the unbounded reads,
        // which all end at that limit, meet it and grow it over most of the per-frame memory
        // (NAT-114): every CPU write then faults, ~100,000 protection calls in 2 s, and the frame
        // rate drops for the rest of the session. With a list (GT7's launcher), the tail stays in
        // guest memory too; SHADGT_NATIVE_INPLACE_EXTRA, in the same form, replaces it (empty: none).
        const char* const ranges = Common::NativeInplaceRangesSetting(); // FIX-SGT-261
        const char* extra = std::getenv("SHADGT_NATIVE_INPLACE_EXTRA");
        if (!extra && ranges) {
            extra = "208000000+800000";
        }
        for (const char* source : {ranges, extra}) {
            if (source == extra) {
                g_inplace_extra_from = list.size(); // FIX-GT7-122
            }
            for (const char* at = source; at && *at;) {
                char* end = nullptr;
                const VAddr begin = std::strtoull(at, &end, 16);
                if (end == at || *end != '+') {
                    break;
                }
                at = end + 1;
                const u64 length = std::strtoull(at, &end, 16);
                list.emplace_back(begin, begin + std::max<u64>(length, 1));
                at = *end == ',' ? end + 1 : end;
            }
        }
        g_inplace_listed_count = list.size();
        return list;
    }();
    // FIX-SGT-329: the learned ranges come after the listed and extra ones (g_inplace_extra_from
    // still points at the first extra one).
    static Common::LearnedInplaceCache learned;
    return Common::WithLearnedInplace(inplace_ranges, learned);
}

// FIX-GT7-122: GT7's per-frame memory as listed: FIX-GT7-029's tail (the first range of
// SHADGT_NATIVE_INPLACE_EXTRA) and the listed ranges it continues ({0, 0}: no tail, or
// SHADGT_NATIVE_PERFRAME_GUARD=0). Its end moves: past the tail, to 0x209800000, on 2026-11-08, and
// FIX-GT7-029's sequence came back: a compute write past the tail made a region, the unbounded
// reads grew it over the per-frame memory, the regions there were refreshed a hundred times more
// (2.8-4 s of the recorder's time in 10 s) and the game ran at 25 FPS until it was closed.
inline std::pair<VAddr, VAddr> PerFrameListed() {
    static const std::pair<VAddr, VAddr> listed = [] {
        const char* env = std::getenv("SHADGT_NATIVE_PERFRAME_GUARD");
        const auto& ranges = InplaceRanges();
        if ((env && env[0] == '0') || g_inplace_extra_from >= ranges.size()) {
            return std::pair<VAddr, VAddr>{0, 0};
        }
        auto [begin, end] = ranges[g_inplace_extra_from];
        for (bool grew = true; grew;) {
            grew = false;
            for (const auto& [listed_begin, listed_end] : ranges) {
                if (listed_end == begin && listed_begin < begin) {
                    begin = listed_begin;
                    grew = true;
                }
            }
        }
        return std::pair{begin, end};
    }();
    return listed;
}

/// FIX-GT7-122: the end of GT7's per-frame memory as seen so far (0: the listed end).
inline std::atomic<VAddr> g_per_frame_end{0};

inline VAddr PerFrameEnd() {
    const VAddr end = g_per_frame_end.load(std::memory_order_relaxed);
    return end != 0 ? end : PerFrameListed().second;
}

/// FIX-GT7-122: whether [address, address + size) is inside GT7's per-frame memory as seen.
inline bool InPerFrameMemory(VAddr address, u64 size) {
    const VAddr begin = PerFrameListed().first;
    return begin != 0 && address >= begin && address + size <= PerFrameEnd();
}

/// FIX-GT7-122: whether [address, address + size) meets a listed range or the per-frame memory.
inline bool ListedInPlace(VAddr address, u64 size) {
    if (std::ranges::any_of(InplaceRanges(), [&](const auto& range) {
            return address < range.second && address + size > range.first;
        })) {
        return true;
    }
    const VAddr begin = PerFrameListed().first;
    return begin != 0 && address < PerFrameEnd() && address + size > begin;
}

/// FIX-GT7-195 (RyGT #99, SHADGT_PERFRAME_READ_CUT=0: as before): a read that starts in GT7's
/// per-frame memory and reaches more than 64 MB past its listed end is cut at the per-frame
/// memory's end. These are GT7's unbounded reads (sized to the end of the mapping): they end where
/// the per-frame memory does while nothing is mapped after it. After about half an hour of play
/// the game mapped more memory right after it (to 0x23f800000), the same reads became 1016 MB
/// (0x200000000+0x3f800000), no span view could alias that ("not all shared views"), and they fell
/// back to a 1 GiB region refreshed every frame: heavy stutter, then 0 FPS until a restart.
/// FIX-GT7-122 already refuses such a range as the per-frame memory's end; its binding now stops
/// there too. Writes keep their size.
inline u64 PerFrameReadCut(VAddr base, u64 size, bool written) {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_PERFRAME_READ_CUT");
        return !(env && env[0] == '0');
    });
    if (!on || written || size == 0) {
        return size;
    }
    const auto [begin, listed_end] = PerFrameListed();
    const VAddr end = PerFrameEnd();
    if (begin == 0 || base < begin || base >= end || base + size <= listed_end + 64_MB) {
        return size;
    }
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_WARNING(Render_Vulkan,
                    "FIX-GT7-195: read {:#x}+{:#x} cut at the end of GT7's per-frame memory "
                    "({:#x})",
                    base, size, end);
    }
    return end - base;
}

/// FIX-SGT-191 (RyGT #120, SHADGT_PERFRAME_WRITE_CUT=0: as before): a written range that starts in
/// GT7's per-frame memory and reaches more than 64 MB past its listed end is cut where the memory
/// stops being committed, and at the per-frame memory's end at most. GT7's weather radar in rain
/// (PS4 Pro mode) binds a 310 MB written buffer (0x13681180 bytes, from 0x2008xxxxx-0x205axxxxx)
/// over a per-frame memory committed to 0x206000000: no span view could alias it ("not all shared
/// views", two or three failed tries a draw), and it fell back to a 310-550 MB video-memory region
/// refreshed every frame: heavy stutter, then the GPU device was lost. FIX-GT7-195 cuts only
/// reads. The shader's writes past the cut are dropped (robust buffer access), as the GPU could
/// not write memory that isn't there.
inline u64 PerFrameWriteCut(VAddr base, u64 size, bool written) {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_PERFRAME_WRITE_CUT");
        return !(env && env[0] == '0');
    });
    if (!on || !written || size == 0) {
        return size;
    }
    const auto [begin, listed_end] = PerFrameListed();
    const VAddr end = PerFrameEnd();
    if (begin == 0 || base < begin || base >= end || base + size <= listed_end + 64_MB) {
        return size;
    }
    const u64 cut = Native::ReadablePrefix(reinterpret_cast<const void*>(base), end - base);
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-191: written range {:#x}+{:#x} cut to {:#x} (GT7's per-frame memory "
                    "ends at {:#x}, committed to {:#x})",
                    base, size, cut, end, base + cut);
    }
    return cut;
}

/// FIX-GT7-196 (RyGT #99, SHADGT_LISTED_READ_CUT=0: as before): a read over one of the other listed
/// in-place ranges (GT7's culling block at 0x1020000000) that reaches more than 64 MB past that
/// range's end is cut there. It is FIX-GT7-195's read outside the per-frame memory: an unbounded
/// buffer from 0x1015603260, sized to the end of the mapping, grew from 690 MB to 2.6 GB over a
/// session of License Test retries as the game mapped more after it. Each growth retired its span
/// view and imported a bigger one (150-180 ms each), and past 1 GiB (FIX-SGT-041) no span view could
/// hold it and it fell back to a region: freezes, then 0 FPS until a restart. The 64 MB keeps
/// FIX-SGT-014's rain read (77-85 MB from 0x101d8d9490, ending about 34 MB past the block) whole.
/// Writes keep their size.
inline u64 ListedReadCut(VAddr base, u64 size, bool written) {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_LISTED_READ_CUT");
        return !(env && env[0] == '0');
    });
    if (!on || written || size == 0) {
        return size;
    }
    const VAddr per_frame = PerFrameListed().first;
    const VAddr per_frame_end = PerFrameEnd();
    // FIX-SGT-329: listed ranges only; a learned occlusion block sits in course memory, where
    // the course's own long reads cross it.
    const auto& ranges = InplaceRanges();
    for (const auto& [range_begin, range_end] :
         std::span{ranges}.first(std::min(ranges.size(), g_inplace_listed_count))) {
        if (per_frame != 0 && range_begin >= per_frame && range_end <= per_frame_end) {
            continue; // FIX-GT7-195's
        }
        const VAddr limit = range_end + 64_MB;
        if (base >= range_end || base + size <= limit) {
            continue;
        }
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-GT7-196: read {:#x}+{:#x} cut 64 MB past the listed range "
                        "{:#x}-{:#x}",
                        base, size, range_begin, range_end);
        }
        return limit - base;
    }
    return size;
}
inline namespace NativeRendererShared {

enum BindKind : u8 {
    BindRegionRead = 1, BindRegionWrite = 2, BindInPlaceRead = 4, BindInPlaceWrite = 8,
    BindDirectRead = 16, BindDirectWrite = 32,
};
inline thread_local u64 g_bind_hash = 0;
inline bool BindSplitDiagOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_DIAG_BIND_SPLIT");
        return env && env[0] == '1';
    });
    return on;
}
inline std::string BindKinds(u8 m) {
    std::string out;
    const auto add = [&](u8 bit, const char* name) {
        if (m & bit) out += out.empty() ? std::string{name} : std::string{","} + name;
    };
    add(BindRegionRead, "region read");
    add(BindRegionWrite, "region write");
    add(BindInPlaceRead, "in place read");
    add(BindInPlaceWrite, "in place write");
    add(BindDirectRead, "direct read");
    add(BindDirectWrite, "direct write");
    return out.empty() ? std::string{"none"} : out;
}
} // namespace NativeRendererShared


inline void NoteBindSplit(VAddr address, u64 size, u8 kind, u64 frame, u64 hash) {
    struct Granule {
        u64 frame = 0;
        u8 now = 0, before = 0;
        u64 hash_region = 0, hash_other = 0;
        u64 logged_frame = 0;
    };
    static std::mutex mutex;
    static std::unordered_map<u64, Granule> granules;
    static u64 splits = 0, logged = 0;
    static auto since = std::chrono::steady_clock::now();
    if (size == 0) return;
    std::scoped_lock lock{mutex};
    const u64 first = address >> 16, last = (address + size - 1) >> 16;
    for (u64 g = first; g <= last && g - first < 4096; ++g) {
        Granule& e = granules[g];
        if (e.frame != frame) {
            e.before = e.frame + 1 == frame ? e.now : 0;
            e.now = 0;
            e.frame = frame;
        }
        e.now |= kind;
        if (kind & (BindRegionRead | BindRegionWrite)) {
            e.hash_region = hash;
        } else {
            e.hash_other = hash;
        }
        const u8 m = e.now | e.before;
        const bool region = (m & (BindRegionRead | BindRegionWrite)) != 0;
        const bool other =
            (m & (BindInPlaceRead | BindInPlaceWrite | BindDirectRead | BindDirectWrite)) != 0;
        const bool written = (m & (BindRegionWrite | BindInPlaceWrite | BindDirectWrite)) != 0;
        if (!(region && other && written)) continue;
        ++splits;
        if (e.logged_frame != 0 && frame - e.logged_frame < 3600) continue;
        e.logged_frame = frame;
        if (logged++ < 400) {
            LOG_INFO(Render_Vulkan,
                     "DIAG-SGT-003: {:#x} (64 KiB) bound two ways in frames {}-{}: this frame {}; "
                     "frame before {}; region by shader {:#x}, other by shader {:#x}; this bind "
                     "{:#x}+{:#x}",
                     g << 16, frame - 1, frame, BindKinds(e.now), BindKinds(e.before),
                     e.hash_region, e.hash_other, address, size);
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - since >= std::chrono::seconds{5}) {
        if (splits) {
            LOG_INFO(Render_Vulkan, "DIAG-SGT-003: {} split binds of 64 KiB granules in 5 s",
                     splits);
        }
        splits = 0;
        since = now;
        if (granules.size() > (1u << 20)) granules.clear();
    }
}

inline bool MirrorOutsideCpuStacks(VAddr begin, VAddr end) {
    static thread_local Native::CpuStackRegistry::PointQuery query{Native::CpuStacks()};
    return query.Allowed(begin, end);
}

// PERF-SGT-247: GT7's compute shaders read the first kilobyte of 8-9 buffers in its per-frame
// memory (0x200000000-0x208600000) ~35-41 million times a frame (Tokyo replay, broadcast cameras),
// each read through the page table and over PCIe from guest memory; ~150 KB of distinct data. The
// PERF-GTS-461 prefix snapshot (the first 4 KB copied into the list's upload memory when the
// dispatch is recorded) takes ~90-95% of those reads off the bus, but GT7 had it off in races:
// such a buffer may hold what the GPU wrote. Here a prefix is snapshotted only when no GPU work
// bound or wrote that memory in the last four frames (write binds, direct writes, write-backs).
// Frame time in the heavy first minute -5.7%; 0 mismatches in ~22,000 snapshots compared with
// what the dispatch read in place (harness verify mode). SHADGT_COMPUTE_PREFIX_SNAPSHOT=0: off;
// 1: on in every game; unset: on in GT7.
inline bool ComputePrefixSnapshotOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([] {
        const char* env = std::getenv("SHADGT_COMPUTE_PREFIX_SNAPSHOT");
        if (env && env[0] == '0' && env[1] == ' ') return false;
        if (env && env[0] == '1' && env[1] == ' ') return true;
        return Common::IsGt7();
    });
    return on;
}
inline namespace NativeRendererShared {

// By 16 KiB page, the last frame GPU work wrote it; writes over 16 MiB are kept as ranges.
inline std::mutex gpu_writes_mutex;
inline std::unordered_map<u64, u64> gpu_write_pages;
inline std::vector<std::tuple<u64, VAddr, VAddr>> gpu_write_ranges;
inline u64 gpu_writes_pruned = 0, gpu_pages_pruned = 0;
// PERF-SGT-463: the latest frame + 1 that wrote any page whose number hashes to a slot, and the
// latest frame + 1 of a kept range. Only raised, by writers holding the mutex. A slot can say
// "lately" for a page that was not written (the record above is asked then), never the reverse.
// PERF-GT7-390: the frame + 1 in the upper half, the page that raised it in the lower one: when it is the
// page asked for, the answer is a certain "lately" and needs no record either (GT7's Tokyo: the mutex was
// 5 % of the recorder's time).
inline std::array<std::atomic<u64>, 65536> gpu_write_stamps{};
inline std::atomic<u64> gpu_write_range_stamp{0};
// PERF-GT7-387: the kept ranges, read without the mutex (GT7's Tokyo has one every frame, so the range stamp
// alone sent every ask to the record: 5 % of the recorder's time). Changed by writers holding the mutex: the
// stamp goes to 0 before a slot's range changes and is set after it. More ranges than slots: the stamp above.
struct GpuWriteRange {
    std::atomic<u64> stamp{0}, begin{0}, end{0};
};
inline std::array<GpuWriteRange, 32> gpu_write_range_slots{};
inline size_t GpuWriteSlot(u64 page) {
    return size_t((page * 0x9E3779B97F4A7C15ull) >> 48);
}
// PERF-GT7-721: the frame + 1 of the last write of every 16 KiB page below 2^40, in blocks of 1,024 pages made
// at their first write and never freed. In place of gpu_write_pages and gpu_write_stamps, which cost a hash map
// look-up for each page of each written buffer, under the mutex. Nothing has to be pruned: a stamp is compared
// with the frame that asks. SHADGT_GPU_WRITE_TABLE=0 (or SHADGT_GPU_WRITE_STAMPS=0): the record above.
constexpr u64 GpuWriteTableEnd = u64{1} << 40;
constexpr u64 GpuWriteBlockPages = 1024;
// PERF-GT7-885: beside the stamp (upper half) the first byte and the end of what was written in the page. Two words a page,
// for even and odd spells of eight frames, so that one wide write is forgotten after 16 at most. A small table of the game's that shares its page with a list the card writes each frame
// counted as just written: it was read over PCIe, not copied (the drops on GT7's windscreen, 0.4 to 0.8 ms a frame, only
// in starts where the game put the two side by side). SHADGT_GPU_WRITE_EXACT=0: the page is all there is.
inline std::array<std::atomic<std::atomic<u64>*>, (GpuWriteTableEnd >> 14) / GpuWriteBlockPages> gpu_write_blocks{};
#ifdef RYGT_VR_DEV
inline std::array<std::atomic<u64>, 2> gpu_write_asked{}; ///< small reads: written lately, only beside what was
#endif
inline bool GpuWriteExact() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_GPU_WRITE_EXACT");
        return !(env && env[0] == '0');
    }();
    return on && RytyVr::Ab::Side('z');
}
inline bool InGpuWriteTable(VAddr address, u64 size) {
    static const bool on = [] {
        const char* const table = std::getenv("SHADGT_GPU_WRITE_TABLE");
        const char* const stamps = std::getenv("SHADGT_GPU_WRITE_STAMPS");
        return !(table && table[0] == '0') && !(stamps && stamps[0] == '0');
    }();
    return on && address < GpuWriteTableEnd && size <= GpuWriteTableEnd - address;
}
inline std::atomic<u64>* GpuWriteBlock(u64 page) {
    auto& place = gpu_write_blocks[page / GpuWriteBlockPages];
    if (auto* const block = place.load(std::memory_order_acquire)) return block;
    std::scoped_lock lock{gpu_writes_mutex};
    if (auto* const block = place.load(std::memory_order_relaxed)) return block;
    auto* const block = new std::atomic<u64>[GpuWriteBlockPages * 2]{};
    place.store(block, std::memory_order_release);
    return block;
}
// PERF-SGT-472: the pages again, each in a place of its own: noted and asked without the mutex, a
// hash or an allocation. A note cost a node of the map and a line of the stamps a page, both
// scattered: 0.18 ms of the recorder's frame in GT7's Tokyo cockpit replay. The ranges above are
// kept as before. The pages and stamps above are for SHADGT_LEAN=0.
inline Native::GpuWritePages gpu_write_table;
/// Frames before this one note and ask both ways: after a switch neither record alone knows the
/// last four frames (NativeRenderer::SetLean). From the second one on, the answers are compared.
/// FEAT-SGT-094: moves on with every note of a GPU write.
inline std::atomic<u64> gpu_write_notes{0};
inline std::atomic<u64> gpu_notes_both_until{0};
inline std::atomic<u64> gpu_notes_checked_from{~u64{0}};
} // namespace NativeRendererShared

inline void NoteGpuWrite(u64 frame, VAddr address, u64 size) { // PERF-SGT-247
    gpu_write_notes.fetch_add(1, std::memory_order_release); // FEAT-SGT-094
#ifdef RYGT_VR_DEV
    static std::atomic<u64> told{0};
    if (u64 was = told.load(std::memory_order_relaxed); frame >= was + 600 && told.compare_exchange_strong(was, frame)) {
        const double frames = was ? double(frame - was) : 600.0;
        std::fprintf(stderr, "[exact] small reads a frame: %.1f of what the card wrote lately, %.1f only beside it\n", gpu_write_asked[0].exchange(0) / frames,
                     gpu_write_asked[1].exchange(0) / frames);
    }
#endif
    if (g_frame_copy) g_frame_copy->Written(address, size); // PERF-GT7-303
    if (!ComputePrefixSnapshotOn() || size == 0) return;
    const bool ranged = size > 16_MB || !Native::GpuWritePages::Covers(address, size);
    if (!ranged) { // PERF-SGT-472
        const bool lean = Common::LeanOn(); // (asked first: SetLean sets it last)
        const bool both = frame < gpu_notes_both_until.load();
        if (lean || both) gpu_write_table.Note(address, size, frame);
        if (lean && !both) return;
    }
    if (!ranged && InGpuWriteTable(address, size)) { // PERF-GT7-721: in place of the pages below
        const u32 now = u32(frame + 1);
        const u64 last = (address + size - 1) >> 14;
        for (u64 page = address >> 14; page <= last;) {
            std::atomic<u64>* const block = GpuWriteBlock(page);
            const u64 end = std::min(last + 1, (page / GpuWriteBlockPages + 1) * GpuWriteBlockPages);
            for (; page < end; ++page) {
                auto& place = block[page % GpuWriteBlockPages * 2 + (now >> 3 & 1)];
                const u64 from = std::max(address, page << 14) - (page << 14), to = std::min(address + size, (page + 1) << 14) - (page << 14);
                u64 was = place.load(std::memory_order_relaxed);
                while (true) { // the stamp is only raised; the same spell's writes stay in (PERF-GT7-885)
                    const u32 stamp = u32(was >> 32);
                    const bool together = was != 0 && stamp >> 3 >= now >> 3;
                    const u64 next = u64{std::max(stamp, now)} << 32 | (together ? std::min(from, was >> 16 & 0xffff) : from) << 16 |
                                     (together ? std::max(to, was & 0xffff) : to);
                    if (next == was || place.compare_exchange_weak(was, next)) break;
                }
            }
        }
        return;
    }
    std::scoped_lock lock{gpu_writes_mutex};
    if (frame != gpu_writes_pruned) { // drop what is older than four frames
        // The pages now and then (not every 64 frames: the turns of SHADGT_LEAN_AB repeat after 64).
        if (frame >= gpu_pages_pruned + 61 || frame < gpu_pages_pruned) {
            gpu_pages_pruned = frame;
            std::erase_if(gpu_write_pages, [&](const auto& p) { return p.second + 4 < frame; });
        }
        gpu_writes_pruned = frame;
        std::erase_if(gpu_write_ranges, [&](const auto& w) { return std::get<0>(w) + 4 < frame; });
    }
    const u64 stamp = frame + 1;
    if (ranged) {
        gpu_write_ranges.emplace_back(frame, address, address + size);
        GpuWriteRange* place = nullptr;
        for (auto& slot : gpu_write_range_slots) {
            const u64 was = slot.stamp.load(std::memory_order_relaxed);
            if (was != 0 && slot.begin.load(std::memory_order_relaxed) == address &&
                slot.end.load(std::memory_order_relaxed) == address + size) {
                if (was < stamp) slot.stamp.store(stamp);
                return;
            }
            if (!place && was + 8 < stamp) place = &slot;
        }
        if (place) {
            place->stamp.store(0);
            place->begin.store(address);
            place->end.store(address + size);
            place->stamp.store(stamp);
        } else if (gpu_write_range_stamp.load(std::memory_order_relaxed) < stamp) {
            gpu_write_range_stamp.store(stamp);
        }
        return;
    }
    for (u64 page = address >> 14; page <= (address + size - 1) >> 14; ++page) {
        gpu_write_pages[page] = frame;
        auto& slot = gpu_write_stamps[GpuWriteSlot(page)];
        if ((slot.load(std::memory_order_relaxed) >> 32) < stamp) {
            slot.store(stamp << 32 | u32(page));
        }
    }
}

inline bool GpuWroteLatelyByMap(u64 frame, VAddr address, u64 size) { // PERF-SGT-247
    // PERF-SGT-463: PERF-SGT-462 asks this for every small read-only buffer a draw binds
    // (8,000 times a frame in GT7's paused Tokyo cockpit replay), and taking the mutex each time
    // was over a quarter of what the copy cost the recorder. The stamps answer "no" without it;
    // one ask in five goes on to the record. SHADGT_GPU_WRITE_STAMPS=0: the record every time.
    static const bool stamps = [] {
        const char* env = std::getenv("SHADGT_GPU_WRITE_STAMPS");
        return !(env && env[0] == '0');
    }();
    if (InGpuWriteTable(address, size)) { // PERF-GT7-721
        for (u64 page = address >> 14; page << 14 < address + size; ++page) {
            const auto* const block = gpu_write_blocks[page / GpuWriteBlockPages].load(std::memory_order_acquire);
            if (!block) {
                page |= GpuWriteBlockPages - 1; // nothing wrote any page of this block
                continue;
            }
            bool lately = false;
            u64 from = 0, to = 0;
            for (u64 spell = 0; spell < 2; ++spell) {
                const u64 place = block[page % GpuWriteBlockPages * 2 + spell].load(), stamp = place >> 32;
                if (stamp == 0 || stamp + 4 <= frame) continue;
                lately = true;
                from = (page << 14) + (place >> 16 & 0xffff), to = (page << 14) + (place & 0xffff);
                if ((from < address + size && address < to) || !GpuWriteExact()) {
#ifdef RYGT_VR_DEV
                    if (size <= 4_KB) gpu_write_asked[0].fetch_add(1, std::memory_order_relaxed);
#endif
                    return true;
                }
            }
            if (!lately) continue;
#ifdef RYGT_VR_DEV
            if (const u64 n = gpu_write_asked[1].fetch_add(1, std::memory_order_relaxed); n < 6 || n % 200000 == 0) {
                std::fprintf(stderr, "[exact] %llu: %llx + %llx lies beside what the card wrote, %llx to %llx\n", (unsigned long long)n, (unsigned long long)address,
                             (unsigned long long)size, (unsigned long long)from, (unsigned long long)to);
            }
#endif
        }
        for (const auto& slot : gpu_write_range_slots) {
            if (slot.stamp.load() + 4 > frame && slot.begin.load() < address + size && address < slot.end.load()) return true;
        }
        if (gpu_write_range_stamp.load() + 4 <= frame) {
            return false; // every range written lately has a slot
        }
    } else if (stamps) {
        bool maybe = gpu_write_range_stamp.load() + 4 > frame; // a stamp is its frame + 1
        for (u64 page = address >> 14; !maybe && page <= (address + size - 1) >> 14; ++page) {
            const u64 stamp = gpu_write_stamps[GpuWriteSlot(page)].load();
            if ((stamp >> 32) + 4 > frame) {
                if (u32(stamp) == u32(page) && page >> 32 == 0) return true;
                maybe = true;
            }
        }
        for (size_t i = 0; !maybe && i < gpu_write_range_slots.size(); ++i) {
            const auto& slot = gpu_write_range_slots[i];
            // As the record says it: a range that changes meanwhile can only make a "no" a "lately".
            if (slot.stamp.load() + 4 > frame && slot.begin.load() < address + size && address < slot.end.load()) return true;
        }
        if (!maybe) {
            return false;
        }
    }
    std::scoped_lock lock{gpu_writes_mutex};
    for (u64 page = address >> 14; page <= (address + size - 1) >> 14; ++page) {
        const auto it = gpu_write_pages.find(page);
        if (it != gpu_write_pages.end() && it->second + 4 >= frame) return true;
    }
    return std::ranges::any_of(gpu_write_ranges, [&](const auto& w) {
        return std::get<0>(w) + 4 >= frame && std::get<1>(w) < address + size &&
               address < std::get<2>(w);
    });
}

inline bool GpuWroteLately(u64 frame, VAddr address, u64 size) { // PERF-SGT-472
    const auto by_table = [&] {
        if (gpu_write_table.WroteLately(address, size, frame, 4)) return true;
        for (const auto& slot : gpu_write_range_slots) { // PERF-GT7-387: a range has a slot, or raised the stamp below
            if (slot.stamp.load() + 4 > frame && slot.begin.load() < address + size && address < slot.end.load()) return true;
        }
        if (gpu_write_range_stamp.load() + 4 <= frame) return false; // a stamp is its frame + 1
        std::scoped_lock lock{gpu_writes_mutex};
        return std::ranges::any_of(gpu_write_ranges, [&](const auto& w) {
            return std::get<0>(w) + 4 >= frame && std::get<1>(w) < address + size &&
                   address < std::get<2>(w);
        });
    };
    const bool lean = Common::LeanOn(); // (asked first: SetLean sets it last)
    if (frame >= gpu_notes_both_until.load()) {
        return lean ? by_table() : GpuWroteLatelyByMap(frame, address, size);
    }
    const bool table = by_table(), map = GpuWroteLatelyByMap(frame, address, size);
    if (frame >= gpu_notes_checked_from.load()) {
        Native::MemoCount(Native::MemoLeanAsked);
        // (Asked again: another thread may have noted a write between the two. The table knows whole pages only, PERF-GT7-885.)
        if (map && !table && !by_table()) {
            Native::MemoCount(Native::MemoLeanDiffered);
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1) < 16) {
                LOG_WARNING(Render_Vulkan,
                            "PERF-SGT-472: write notes differ: {:#x}+{:#x} in frame {}: by table {}, by "
                            "map {}", address, size, frame, table, map);
            }
        }
    }
    return table || map;
}

/// PERF-SGT-472: adds a scope's ticks to this thread's sums (the paired phase) and to a count.
struct LeanTimer {
    u64 Native::DrawTicks::*part;
    Native::MemoCounter counter;
    const u64 from = Native::MemoCountsOn() ? __rdtsc() : 0;
    ~LeanTimer() {
        if (!from) return;
        const u64 ticks = __rdtsc() - from;
        Native::t_draw_ticks.*part += ticks;
        Native::MemoCount(counter, ticks);
    }
};

// PERF-SGT-462: in races and replays small read-only shader buffers (constants) were read by the
// GPU in place, from imported guest memory in system RAM: GT7 rewrites most of them every frame,
// so they never get a mirror in video memory, and each draw's reads went over PCIe. Buffers up
// to this many bytes are copied into the list's upload memory when the draw is recorded, as the
// menus already do (FIX-170), unless GPU work bound or wrote their memory in the last four
// frames (PERF-SGT-247's record) or a region holds them. GT7's paused Tokyo cockpit replay,
// RTX 4070 Laptop: GPU 78-87% -> 69-79% busy at 2-3 W less, 630 in-place binds a frame left,
// for 3.9 MB copied a frame (frame rate on against off not timed on this form). Larger limits
// cost the CPU more than they save (8 KB: 21 MB a frame, 16 KB: 69 MB). SHADGT_SMALL_BUFFER_COPY=<bytes>: the limit (0: off, at most 64 KiB);
// unset: 4 KiB in GT7, off elsewhere. Needs PERF-SGT-247's record.
inline u64 SmallBufferCopyBytes() {
    static const u64 bytes = [] {
        const char* env = std::getenv("SHADGT_SMALL_BUFFER_COPY");
        if (env && *env) return std::min<u64>(std::strtoull(env, nullptr, 0), 64_KB);
        return Common::IsGt7() ? u64{4_KB} : u64{0};
    }();
    return ComputePrefixSnapshotOn() ? bytes : 0;
}

inline VAddr NativeInplaceFrom() {
    static const VAddr from = [] {
        const char* env = std::getenv("SHADGT_NATIVE_INPLACE_FROM");
        return env ? static_cast<VAddr>(std::strtoull(env, nullptr, 16)) : VAddr{0xf000000000};
    }();
    return from;
}

inline bool WriteHistoryOn() {
    static constinit Common::ReadOnce<bool> on_once;
    const bool on = on_once([&] { return Common::DiagEnv("SHADGT_DIAG_WRITE_HISTORY") != nullptr; });
    return on;
}

#if !defined(NDEBUG)
// DIAG-208: purple pixels of the garage cockpit view, and what each draw left there.
// FIX-GTS-422: restored; the shadgt7 merge dropped these, which broke Debug builds only.
inline namespace NativeRendererShared {
constexpr VAddr TracedTarget = 0x1005000000;
constexpr std::array<std::pair<s32, s32>, 4> TracedPixels{
    {{266, 190}, {538, 306}, {273, 195}, {571, 322}}};
constexpr u64 PixelTraceDraws = 8192;
struct PixelTrace {
    std::unique_ptr<Native::Rhi::Buffer> buffer;
    std::vector<std::pair<u64, u64>> hashes;
    // DIAG-GTS-429: a pixel-trace.txt next to GTSport.exe ("<target hex> <x> <y> <w> <h>"),
    // read when a dump starts, traces that rectangle of that target after each draw instead.
    bool armed{};
    bool rect{};
    VAddr target{};
    s32 x{}, y{};
    u32 w{}, h{};
    u64 capacity{};
    u64 buffer_size{};
};
// FIX-SGT-336: one object for every file that includes this header. REFACTOR-SGT-308 moved the
// definition here from vk_rasterizer_native.cpp, and the build without NDEBUG stopped linking
// (duplicate symbol in each of the split files).
inline PixelTrace g_pixel_trace;
} // namespace
#endif

// PERF-GTS-450 (SHADGT_NATIVE_PREPARE_MENUS=1): draws are prepared on the game's job threads
// (OPT-010) outside races too. In the garage menu the recorder spent most of each car-body
// draw resolving buffers and textures (~15-19 us a draw for ~1,900 draws a frame).
inline bool PrepareOutsideRaces() {
    static constinit Common::ReadOnce<bool> enabled_once;
    const bool enabled = enabled_once([] {
        const char* env = std::getenv("SHADGT_NATIVE_PREPARE_MENUS");
        return env && env[0] == '1' && env[1] == '\0';
    });
    return enabled;
}
inline bool PrepareScope() {
    return RytyGtsInRace() || PrepareOutsideRaces();
}

bool InPlaceDmaWritebackKept(); // FIX-SGT-042, below

// FIX-SGT-042 (SHADGT_IN_PLACE_DMA_WRITEBACK=1: as before): a CP copy or fill whose destination
// GuestBuffer bound in place (a listed in-place range, FIX-SGT-004) writes guest memory, yet
// PrepareRegionWriteback(..., false) planned for it the FIX-GT7-034 write-back of a region over the
// range, a plain copy of the region's bytes to guest memory after the write: it put the region's old
// bytes back over what had just been written. GT7 copies its GPU culling's GDS counters to
// 0x1020000d40 each frame; whenever a region covered that block (in the Tokyo rain, the one a 563 MB
// unbounded read makes when FIX-SGT-014's span view refuses it) the CPU read old counters back and
// objects flickered for the whole race. Such a write now plans no write-back and gives a region over
// the range the same bytes, as InlineWrite does (NAT-146).
inline bool InPlaceDmaWritebackKept() {
    static const bool kept = [] {
        const char* env = std::getenv("SHADGT_IN_PLACE_DMA_WRITEBACK");
        return env && env[0] == '1';
    }();
    return kept;
}

// DIAG-194: where a CPU write fault's time goes (snapshot, unwatch, registry, the rest).
inline std::array<std::atomic<u64>, 5> g_fault_part_ns{};
inline std::atomic<u64> g_fault_count{};

/// PERF-GT7-351: copying a query's count with a wait on the card (VK_QUERY_RESULT_WAIT_BIT) hung the
/// card in every dark race (headlight glares are counted there) while the particles' ring had a queue of its
/// own (SHADGT_VR_PARTICLE_QUEUE). SHADGT_OCCLUSION_MODE: 0 with the wait (the default without the ring);
/// 1 without it, behind a full barrier, and a count that is not there draws (the default with the ring or PERF-SGT-496);
/// for tests 2 counts only, no conditional rendering, and 3 conditional rendering only, no queries.
inline int OcclusionMode() {
    static const int mode = [] {
        const char* env = std::getenv("SHADGT_OCCLUSION_MODE");
        if (env && *env) return std::atoi(env);
        return AsyncCompute::Asked() != '0' || SecondQueueMode() != 0 ? 1 : 0;
    }();
    return mode;
}

// FIX-SGT-314: one issue of a draw in the scene's list: a Vulkan occlusion query around it when
// an open guest query counts it, conditional rendering when it is predicated. Defined here
// as the other nested types (_draw issues it).
class NativeRenderer::OcclusionScope {
public:
    OcclusionScope(NativeRenderer& native, const AmdGpu::Regs& regs) {
        auto* o = native.occlusion.get();
        const Stream& s = native.Ctx().stream;
        if (!o || s.hud) {
            return;
        }
        cmd = s.cmd;
        // DB_COUNT_CONTROL (context register 1): ZPASS_INCREMENT_DISABLE (bit 0) leaves the
        // draw out of the count.
        constexpr u32 DbCountControl = AmdGpu::Regs::ContextRegWordOffset + 1;
        if (o->book.IsOpen() && (regs.reg_array[DbCountControl] & 1) == 0) {
            query = o->book.CountDraw(s.rendering);
            if (OcclusionMode() == 3) query = OcclusionQueryBook::NoSlot;
            if (query != OcclusionQueryBook::NoSlot) {
                pool = o->pool;
                cmd.beginQuery(pool, query);
            }
        }
        if (o->predicate != OcclusionQueryBook::NoSlot && OcclusionMode() != 2) {
            predicated = true;
            cmd.beginConditionalRenderingEXT(
                vk::Buffer{Handle<VkBuffer_T>(o->words->NativeHandle())},
                u64(o->predicate) * sizeof(u32),
                o->inverted ? vk::ConditionalRenderingFlagBitsEXT::eInverted
                            : vk::ConditionalRenderingFlagsEXT{});
        }
    }
    ~OcclusionScope() {
        if (predicated) {
            cmd.endConditionalRenderingEXT();
        }
        if (query != OcclusionQueryBook::NoSlot) {
            cmd.endQuery(pool, query);
        }
    }
    OcclusionScope(const OcclusionScope&) = delete;
    OcclusionScope& operator=(const OcclusionScope&) = delete;

private:
    CmdBuf cmd{};
    vk::QueryPool pool{};
    u32 query = OcclusionQueryBook::NoSlot;
    bool predicated = false;
};

} // namespace Vulkan
