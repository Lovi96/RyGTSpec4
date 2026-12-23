#include "video_core/renderer_vulkan/per_frame_shadow.h"
#include "video_core/renderer_vulkan/page_coverage.h"
#include "video_core/renderer_vulkan/page_watch_tracker.h"
#include "video_core/renderer_vulkan/descriptor_set_reserve.h"
#include "video_core/renderer_vulkan/prepared_descriptor_key.h"
#include "video_core/renderer_vulkan/optional_mirror_budget.h"
#include "ryty_gpu/native/prepared_sampled_view_proof.h"
#include "ryty_gpu/native/prepared_proof_context.h"
#include "ryty_gpu/native/prepared_lifetime.h"
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// NAT-100: native mode (SHADGT_NATIVE=1, ryGT builds); see vk_rasterizer_native.cpp.

#pragma once
#include "video_core/renderer_vulkan/native_mode.h"
#include "video_core/renderer_vulkan/occlusion_predication.h"
#include "video_core/renderer_vulkan/pipeline_owner.h"
#include "common/fast_hash.h"
#include "common/mapping_writeback_gate.h"
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <source_location>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include "ryty_gpu/native/image_registry.h"
#include "ryty_gpu/native/kept_set_table.h"
#include "ryty_gpu/native/slot_history.h"
#include "ryty_gpu/native/kept_set_users.h"
#include "ryty_gpu/native/recorder_binder.h"
#include "ryty_gpu/native/ordered_timing.h"
#include <vector>

#include <boost/container/static_vector.hpp>

#include "common/diagnostics.h"
#include "common/recorder_mutex.h"
#include "common/types.h"
#include "video_core/renderer_vulkan/binding_command_memo.h"
#include "ryty_gpu/native/same_texel.h"
#include "ryty_gpu/native/retired_snapshot_pool.h"
#include "ryty_gpu/native/poll_stride.h"
#include "ryty_gpu/native/writeback_plan.h"
#include "ryty_gpu/ryty_upscale.h"
#include "video_core/renderer_vulkan/pipeline_binding_state.h"
#include "video_core/renderer_vulkan/kept_texture_set.h"
#include "video_core/renderer_vulkan/descriptor_set_memo.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/resource.h"
#include "video_core/amdgpu/cb_db_extent.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_depth.h"
#include "video_core/amdgpu/regs_texture.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h" // SO-010

namespace AmdGpu {
union Regs;
}

namespace Shader {
struct ImageResource;
struct Info;
}

namespace VideoCore {
class Sampler;
class DirectMemory;
}

namespace Native {
class ImageEntry;
class ImageRegistry;
struct RememberedFillReceipt;
struct MadeImage;
namespace Rhi {
class Buffer;
class Image;     // FIX-GT7-133
class ImageView; // FIX-GT7-133
class CommandList;
class Device;
class Pipeline;
class PipelineLayout;
class Fence;
class Pipeline;
class PipelineLayout;
} // namespace Rhi
} // namespace Native

namespace Vulkan {

class AsyncCompute;
struct SubmitInfo;
class OneOffObserver;

#ifdef SHADGT_DIAGNOSTICS
// DIAG-208 (SHADGT_DIAG_SEQ): checked by SeqTraced before the range is read (PERF-SGT-368).
inline constinit Common::DiagSwitch g_seq_trace{[] {
    const char* env = Common::DiagEnv("SHADGT_DIAG_SEQ");
    return env && *env;
}};
#endif

template <class Buffer> class AsyncMirrorBuffer;

class Rasterizer;
struct GtsSceneImage;
struct GtsSceneBinding;
class GraphicsPipeline;
class ComputePipeline;

class NativeRenderer {
public:
    explicit NativeRenderer(Rasterizer& rasterizer);
    ~NativeRenderer();

    NativeRenderer(const NativeRenderer&) = delete;
    NativeRenderer& operator=(const NativeRenderer&) = delete;

    /// NAT-161: an indirect draw's arguments in memory (DRAW_INDIRECT, DRAW_INDEX_INDIRECT and
    /// their MULTI and COUNT_MULTI forms), as Rasterizer::DrawIndirect gets them.
    struct IndirectDraw {
        VAddr address = 0;            ///< the first draw's arguments
        u32 stride = 0;               ///< from one draw's arguments to the next
        u32 max_count = 0;            ///< draws (at most, with a count in memory)
        VAddr count_address = 0;      ///< the number of draws in memory, or 0
        u16 vertex_sgpr_offset = 0;   ///< where the CP writes the base vertex (0: nowhere)
        u16 instance_sgpr_offset = 0; ///< where it writes the first instance (0: nowhere)
    };
    /// `indirect` (NAT-161): the draw's counts and offsets are its arguments in memory.
    void Draw(bool is_indexed, u32 index_offset, const IndirectDraw* indirect = nullptr,
              bool world_hud = false);
    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);
    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    /// WRITE_DATA in command order: later work on the GPU reads the new value. False when the
    /// address can't be written by the GPU.
    bool InlineWrite(VAddr address, std::span<const u8> data);
    /// Guest memory is unmapped: textures over it are uploaded again when next used.
    void OnUnmap(VAddr address, u64 size);
    /// A successful mapping replaced the old guest pages at this address. FIX-GT7-077: no view of
    /// older memory is left there: textures over it are uploaded again when next used.
    void OnNewMapping(VAddr address, u64 size);
    /// NAT-105: the CPU wrote watched memory (a page fault on any thread): the textures there
    /// are uploaded again before their next use, and their pages are no longer watched.
    void OnCpuWrite(VAddr address, u64 size, u64 exact);
    void OnCpuStack(VAddr address, u64 size);
    u32 ReadGds(u32 gds_offset);

    /// Ends the command list recorded so far and runs it in the scheduler's current command
    /// buffer (called before anything else is recorded there or it is submitted).
    /// DIAG-SGT-023: `where` names the most frequent callers.
    void Splice(std::source_location where = std::source_location::current());

    /// FEAT-GT7-300 (vk_rasterizer_native_async.cpp), on the recorder's thread. Submits the compute
    /// list recorded so far.
    void SubmitAsync();
    /// A graphics submission waits for the compute lists before it.
    void WaitForAsync(SubmitInfo& info);
    /// The guest queue whose job runs waits for graphics value `tick`.
    void AsyncWaitsFor(u64 tick);
    /// The guest queue whose job runs, if its work may go to the compute queue, else 0.
    u32 AsyncQueueNow() const;
    /// The compute value a fence of that queue waits for; 0: it waits for the graphics work.
    u64 AsyncFenceValue();
    AsyncCompute* Async() const {
        return async.get();
    }

    /// FIX-SGT-266: queues the CPU write-backs recorded so far to run once `tick` is done.
    void QueueCpuWritebacks(u64 tick);

    // FIX-SGT-063: owned scratch images can outlive the slot that was resized.
    struct TemporalScratchImage : Native::ImageEntry {
        u64 presenter_tick{};
    };

    /// The picture at a display buffer, for the presenter (none when nothing drew there).
    struct Display {
        vk::Image image;
        vk::ImageView view;
        u32 width;
        u32 height;
#ifndef NDEBUG
        vk::Format capture_format{};
        bool capture_transfer_src{};
#endif
        vk::Format picture_format{}; ///< FEAT-GT7-300: the image's own (the view may swap red and blue)
        vk::ImageView output_view{};
        vk::ImageView ui_layer{};
        vk::Extent2D output_size{};
        bool dlss_scaled = false;
        float side_x0 = 0.0f, side_x1 = 1.0f; // WIDE-042: ambient sides outside these
        std::string upscaler;
        /// GT7-UW: the frame's HUD drawn over black and over white (both null without one).
        vk::ImageView hud_black{};
        vk::ImageView hud_white{};
        /// GT7-UW: the frame's HUD is a race's (its moved pieces apply; not to menus).
        bool hud_race = false;
        bool center_menu = false;
        /// DLSS-GT7-001: the frame's depth, motion vectors and jitter, when the game's temporal
        /// anti-aliasing pass was seen in it (RYGT_DLSS_TEMPORAL=1).
        std::optional<RytyUpscale::TemporalInputs> temporal;
        // Keep the views alive between FindDisplay and submission of the presenter's reads.
        std::array<std::shared_ptr<TemporalScratchImage>, 4> temporal_images{};
    };
    void NoteTemporalRead(const Display& display, u64 tick);
    std::optional<Display> FindDisplay(const VideoCore::ImageInfo& info, vk::Format view_format,
                                       vk::Extent2D output_size);

    /// FEAT-GT7-300: the newest drawn picture of at least two layers at the address (GT7's eyes).
    struct LayeredPicture {
        vk::Image image{};
        u32 width = 0;
        u32 height = 0;
        vk::Format format{};
        u64 version = 0; ///< later draws have higher ones, across pictures
    };
    std::optional<LayeredPicture> FindLayeredPicture(VAddr address);

    /// NAT-116: saves the render targets noted while the rasterizer collected a frame.
    void DumpFrame(const std::filesystem::path& dir);

    /// OPT-010 (SHADGT_NATIVE_PREPARE=1): whether game job threads prepare draws.
    static bool PrepareEnabled();
    /// Whether the prepared draws are used (the recorder takes them, the command thread trusts them).
    static bool PreparedOn();
    /// PERF-GT7-010 (on by default, PERF-419-GTS): whether the native threads run above normal priority.
    static bool BoostOn();
    /// PERF-GT7-013..016 (SHADGT_NATIVE_NEXT=1, A/B mode C): the draw path's next changes under test.
    static bool NextOn();
    /// PERF-GT7-018: whether new lists are recorded by the scheduler's command thread.
    static bool RingOn();
    /// PERF-GT7-008 (B): on the recorder when it runs out of work, the next list is begun.
    void BeginAhead();
    /// OPT-012: on the command thread, whether a job thread prepared the draw at the packet
    /// (with its stages): then the command thread doesn't select its pipeline.
    bool HasPrepared(const void* packet);
    /// FIX-GTS-492: whether a prepared draw ends with the command memory it was made from
    /// (SHADGT_PREPARED_LIFETIME=0: it stays until a draw takes it, as before).
    static bool PreparedLifetimeOn();
    /// FIX-GTS-492: what a job reads as it ends, while its command memory is certainly its own,
    /// for the walk that prepares its draws (now, or later on a prepare worker).
    u64 PreparedSerial() const {
        return retired_commands.Serial();
    }
    /// FIX-GTS-492: the calling thread walks a job that read `serial` as it ended.
    static void SetWalkSerial(u64 serial);
    /// FIX-GTS-492: an end-of-pipe interrupt is about to tell the game it has this command memory
    /// back (what the command thread decoded since the last one): the prepared draws kept under
    /// packets in it are dropped, and no walk begun before can publish there. Any thread;
    /// `ranges` comes back sorted and merged.
    void RetirePreparedDraws(std::vector<Native::CommandRange>& ranges);
    /// OPT-010: on a game job thread whose walk reached a draw (`regs` its state there) and
    /// found its built pipeline, the stage infos holding the draw's user data: the draw's
    /// bindings worked out ahead for the recorder (see PreparedDraw).
    void PrepareJobDraw(const void* packet, u32 epoch, const AmdGpu::Regs& regs,
                        const GraphicsPipeline& pipeline,
                        std::shared_ptr<const void> pipeline_keepalive,
                        std::span<const Shader::Info* const> stages, bool is_indexed,
                        u32 index_offset);

    /// FIX-SGT-357: the default when SHADGT_OCCLUSION_PREDICATION is not set (false on AMD).
    static void SetOcclusionPredicationDefault(bool on);
    /// FIX-SGT-314 (SHADGT_OCCLUSION_PREDICATION, on by default, off on AMD): whether the guest's
    /// occlusion queries are counted and its predication on them obeyed (see OcclusionQueryBook).
    static bool OcclusionPredicationOn();
    /// FIX-SGT-314: on the recorder, in order with the draws: a ZPASS_DONE event at `address`.
    void OnZpassDone(VAddr address);
    /// FIX-SGT-314: on the recorder, in order with the draws: SET_PREDICATION.
    void SetPredication(const GuestPredication& predication);

private:
    enum class ViewUse : u8 { Sampled, Storage, Attachment, CubeSampled };

    struct Chunk {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 retire_tick = 0;
    };

    /// FIX-208: the mips and layers a draw renders into (mips == 0: all of the picture).
    struct DrawnRange {
        u16 mip = 0;
        u16 mips = 0;
        u16 layer = 0;
        u16 layers = 0;
    };

    /// What a draw renders into (the scheduler's RenderState, in the general layout).
    struct Targets {
        RenderState state{};
        std::array<const Native::ImageEntry*, 8> colors{};
        std::array<vk::Format, 8> color_formats{};
        std::array<DrawnRange, 8> color_ranges{}; ///< FIX-208
        const Native::ImageEntry* depth = nullptr;
    };

    struct WritebackPlan;
    /// The bindings of one draw or dispatch.
    struct DrawBindings {
        Pipeline::DescriptorWrites writes;
        Pipeline::WriteSets write_sets; ///< SHD-002: the set of each write
        std::array<std::vector<vk::WriteDescriptorSet>, Shader::Backend::MaxDescriptorSets> grouped_storage;
        std::array<std::span<const vk::WriteDescriptorSet>, Shader::Backend::MaxDescriptorSets> grouped_writes{};
        bool groups_ready = false;
        void AppendStorageWrite(u32 slot, bool in_place);
        void PrepareWriteGroups();
        std::array<PreparedDescriptorKey, Shader::Backend::MaxDescriptorSets> descriptor_keys;
        vk::PipelineLayout key_layout{};
        void PrepareDescriptorKeys(const Pipeline& pipeline);
        boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS> buffers;
        boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES> images;
        Shader::PushData push{};
        std::vector<const Native::ImageEntry*> sampled;
        std::vector<const Native::ImageEntry*> stored;
        /// FIX-GT7-080: a compute stage's picture for each image descriptor, in the stage's order
        /// (null, or past the end, when bound empty).
        std::vector<const Native::ImageEntry*> image_entries;
        /// NAT-119: guest memory the draw or dispatch writes through storage buffers.
        boost::container::small_vector<std::pair<VAddr, u64>, 8> gpu_writes;
        /// NAT-120: the dispatch is GT Sport's fill shader: what it fills, with what.
        std::optional<std::array<u32, 2>> fill_pattern;
        std::optional<std::array<u32, 3>> fill_arguments_snapshot;
        VAddr fill_address = 0;
        u64 fill_size = 0;
        bool writes_buffers = false;
        bool failed = false;
        std::shared_ptr<WritebackPlan> region_writeback;
        /// DIAG-214 (diagnosis): a 144-byte-stride buffer this work reads (GT7's crowd records).
        VAddr diag_records = 0;
        /// Flat data the binder copies into its upload place (SHADGT_FLAT_ON_BINDER=1).
        struct FlatCopy {
            Shader::Info* from = nullptr;
            std::vector<u32> words;
            u8* to = nullptr;
            u32 size = 0;
        };
        std::array<FlatCopy, Shader::MaxStageTypes> flats{};
        u32 num_flats = 0;
        std::array<u8*, Shader::MaxStageTypes> right_eye{}; ///< PERF-GT7-714: where the right eye's flat words go
        void Clear();
    };

    /// DIAG-GT7-001 (SHADGT_DIAG_GPU_TIME=1): what the GPU ran between two timestamps of a list.
    struct GpuSegment {
        u32 draws = 0, dispatches = 0, uploads = 0;
        u64 upload_bytes = 0;
        u64 max_groups = 0, max_groups_cs = 0; ///< the largest direct dispatch and its program
        u64 max_prims = 0, max_prims_ps = 0;   ///< the largest draw (indices x instances), its PS
        u32 width = 0, height = 0, layers = 0; ///< FEAT-GT7-300: the last pass's target
        u32 opened = 0, closed = 0; ///< PERF-GT7-319: the lines of the barriers before and after it
        std::string note; ///< DIAG-GT7-749: what it held, in order (SHADGT_DIAG_GPU_FRAME=1)
    };
    /// DIAG-GT7-001: a list's timestamps (at its start, after each global barrier, at its end).
    struct GpuTiming {
        vk::QueryPool pool{};
        u32 used = 0;
        u64 tick = 0;
        u64 frame = 0;
        double cpu_s = 0.0;     ///< when the recorder began it
        double cpu_end_s = 0.0; ///< when the recorder ended it
        std::vector<GpuSegment> segments;
        u64 uploads_at = 0, upload_bytes_at = 0; ///< registry counters at the segment's start
    };
    /// OPT-014: what a list bound in one set of its last graphics pipeline layout.
    struct SetMemo {
        bool valid = false;
        u64 generation = 0;
        std::vector<u64> signature;
    };
    /// OPT-015: the small upload memory a stage's set last filled in a list.
    struct UploadMemo {
        u64 list = ~u64{0};
        vk::Buffer buffer{};
        u64 offset = 0;
        std::vector<u8> bytes;
    };

    struct LdsReader; ///< PERF-GT7-060

    // PERF-SGT-466
    template <size_t Slot>
    struct ImageUses {
        std::vector<const Native::ImageEntry*> entries;
        u64 epoch = 1;

        bool Contains(const Native::ImageEntry* entry, bool hud) const {
            if (!entry) {
                return false;
            }
            if (!hud && epoch != 0) {
                return entry->stream_epochs[Slot] == epoch;
            }
            return std::ranges::find(entries, entry) != entries.end();
        }
        bool Add(const Native::ImageEntry* entry, bool hud) {
            if (!entry || Contains(entry, hud)) {
                return false;
            }
            entries.push_back(entry);
            if (!hud && epoch != 0) {
                entry->stream_epochs[Slot] = epoch;
            }
            return true;
        }
        void Clear() {
            entries.clear();
            if (epoch != 0) {
                ++epoch;
            }
        }
    };

    /// The command list being recorded and its state.
    /// PERF-GT7-422: what the descriptor binds of one list need. The binder's jobs point at it, not at the
    /// stream, so a list can end and the streams can be swapped while the binder is still behind: the part
    /// stays with its jobs (LeaveBindPart) and the stream goes on with another.
    struct BindPart {
        BindingCommandMemo<vk::PipelineLayout, vk::DescriptorSet, Shader::PushData,
                           Shader::Backend::MaxDescriptorSets> binding_commands;
        DescriptorSetMemo<vk::DescriptorSet> descriptor_sets;
        DescriptorSetReserve<u64, vk::DescriptorSet> descriptor_reserve;
        std::vector<vk::DescriptorPool> pools; ///< for pipelines without push descriptors
        u64 serial = 0;                        ///< diagnosis: tells the lists apart
    };
    struct Stream {
        std::unique_ptr<BindPart> bind = std::make_unique<BindPart>(); ///< never null (PERF-GT7-422)
        std::unique_ptr<Native::Rhi::CommandList> wrapped_list;
        Native::Rhi::CommandList* list = nullptr;
        /// PERF-GT7-018: into the command thread's ring for a list it records (RingOn).
        CmdBuf cmd{};
        bool rendering = false;
        RenderState render{};
        DynamicState dynamic{};
        PipelineBindingState<vk::Pipeline> pipelines;
        bool so_known{};
        u64 so_epoch{};
        GraphicsPipeline::ShaderObjectState so_state{};
        std::array<vk::ShaderEXT, 4> so_shaders{};
        /// FEAT-SGT-022: binding_commands is to be forgotten at the next PushBindings (set by a
        /// shader-object bind; the binder may be using binding_commands meanwhile).
        bool binding_commands_stale = false;
        /// OPT-005: the vertex input layout, vertex buffers and index buffer last recorded in
        /// this list (the same ones are not recorded again).
        bool vertex_state_known = false;
        boost::container::static_vector<vk::VertexInputBindingDescription2EXT, 32> input_bindings;
        boost::container::static_vector<vk::VertexInputAttributeDescription2EXT, 32> attributes;
        boost::container::static_vector<vk::Buffer, 32> vertex_buffers;
        boost::container::static_vector<vk::DeviceSize, 32> vertex_offsets;
        boost::container::static_vector<vk::DeviceSize, 32> vertex_sizes;
        boost::container::static_vector<vk::DeviceSize, 32> vertex_strides;
        vk::Buffer index_buffer{};
        u64 index_offset = 0;
        vk::IndexType index_type = vk::IndexType::eUint32;
        ImageUses<0> written; ///< since the last barrier
        /// PERF-GT7-043: `foreign` says something else than a dispatch wrote them.
        struct WrittenFlag {
            bool value = false;
            bool foreign = false;
            WrittenFlag& operator=(bool written) {
                value = foreign = written;
                return *this;
            }
            WrittenFlag& operator|=(bool written) {
                value |= written;
                foreign |= written;
                return *this;
            }
            operator bool() const {
                return value;
            }
        };
        WrittenFlag buffers_written;                    ///< by shaders since the last barrier
        /// PERF-GTS-365: ranges GatherOnGpu copied into a buffer of this list, by (address,
        /// size), for later binds of the same range in it. Forgotten with the list, when a draw
        /// writes guest memory in place, and after the game unmaps memory (`gather_unmaps`).
        std::map<std::pair<u64, u64>, vk::Buffer> gathers;
        u64 gather_unmaps = 0;
        u64 gather_max = 0; ///< largest size in `gathers`, to bound the overlap scan
        u64 gather_bytes = 0; ///< FIX-SGT-282: video memory this list's gathers hold
        /// PERF-GT7-043: the program of the last dispatch, if it is the last command so far.
        u64 run_program = 0;
        u32 run_commands = 0;
        /// PERF-SGT-245: the guest queue of the last dispatch, and the recording serial right
        /// after it (~0u: no dispatch in this list yet).
        u32 run_queue = ~0u;
        u64 run_serial = 0;
        /// PERF-GT7-057: what the run's same-texel dispatches stored since the last barrier:
        /// (picture, mip << 32 | layer), what they sampled elsewhere (FIX-GT7-087), or that one
        /// stored without a key (FIX-GT7-081).
        Native::SameTexelRun run_texels;
        /// PERF-GT7-758: the sky cube's faces stored since the barrier before the first of them (0: no such run).
        u32 sky_faces = 0;
        const Native::ImageEntry* sky_cube = nullptr;
        u64 resource_recording_serial = 0;
        /// PERF-SGT-447: where the command ring stood right after this list's last full barrier
        /// (~0: none yet in this list). Nothing recorded since: the next one has nothing to order.
        u64 full_barrier_mark = ~u64{0};
        const void* full_barrier_ring = nullptr; ///< the ring that mark is in
        /// PERF-SGT-448: the last feedback draw's pictures are still in the feedback-loop layout;
        /// fb_restore puts them back in GENERAL (recorded before the ring's next command, unless
        /// the next feedback draw on the same pictures takes them as they are).
        bool fb_held = false;
        /// PERF-GT7-426: the open pass drew with its depth attached for reading only and sampled. The next draw
        /// like it goes into the same pass; the end of the pass (EndRendering) turns this into fb_held.
        bool fb_open = false;
        boost::container::static_vector<vk::ImageMemoryBarrier2, 9> fb_restore;
        /// NAT-140: attachments drawn since the last pass or global barrier, and pictures
        /// sampled since the last global barrier: what a new pass has to wait for.
        ImageUses<2> attach_dirty;
        ImageUses<1> read;
        std::vector<Chunk> chunks;
        u64 chunk_used = 0;
        u64 upload_incarnation = 1;
        // Flattened user data is read-only. Keep the last immutable upload for each
        // stage until this command list retires; compare bytes, never just addresses.
        struct FlatUpload {
            std::vector<u8> bytes; // CPU-cached reference; never read back upload memory
            vk::DescriptorBufferInfo binding{};
        };
        std::array<FlatUpload, Shader::MaxStageTypes> flat_uploads{};
        std::vector<std::unique_ptr<Native::Rhi::Buffer>> keep; ///< alive until the list ran
        std::vector<std::shared_ptr<void>> imported_view_leases;
        std::vector<std::shared_ptr<void>> writeback_plan_leases;
        /// PERF-GT7-007: FIX-203 copies this list reads, back to the pool when it ran.
        std::vector<std::unique_ptr<Native::Rhi::Buffer>> pooled_snapshots;
        std::vector<std::shared_ptr<Native::RememberedFillReceipt>> remembered_fill_receipts;
        u32 commands = 0;
        std::unique_ptr<GpuTiming> gpu_timing; ///< DIAG-GT7-001
        /// OPT-014: the sets and push constants this list bound for its last graphics pipeline
        /// layout (a draw binding the same ones binds nothing again).
        vk::PipelineLayout memo_layout{};
        bool push_known = false;
        Shader::PushData last_push{};
        std::array<SetMemo, 5> set_memos{};
        /// OPT-015: which list the upload memos belong to (moves on when a list begins or ends).
        u64 serial = 0;
        std::array<UploadMemo, 5 * 3> upload_memos{};
        /// PERF-GT7-060: FIX-227 draws of the current pass whose writer pass is recorded and
        /// whose reader pass waits for the run's one barrier (FlushLdsReaders), and their scratch.
        std::vector<LdsReader> lds_readers;
        u64 lds_bytes = 0;
        /// FIX-SGT-314: a HUD list (GT7-UW, DLSS-GT7-001): no occlusion query nor predication
        /// in it, as it runs apart from the scene's list. Set as it is swapped in.
        bool hud = false;
    };

    struct ViewRecord {
        VideoCore::ImageViewInfo info;
        ViewUse use;
        vk::UniqueImageView view;
    };

    Native::MadeImage MakeImage(const VideoCore::ImageInfo& info, bool render_target);

    /// GT7-UW: with a wider-than-16:9 screen (GPU.aspect_ratio), the draws into a display
    /// buffer after the frame's first one (the picture of the 3D scene) are the HUD. They go
    /// to two pictures of the display's layout instead, one cleared black and one white, so the
    /// presenter can stretch the scene over the window and lay the HUD over it at 16:9.
    struct HudLayer {
        std::shared_ptr<TemporalScratchImage> black;
        std::shared_ptr<TemporalScratchImage> white;
        u64 composite_frame = ~u64{0}; ///< the frame the scene was drawn in
        u64 hud_frame = ~u64{0};       ///< the frame HUD draws went to the layer in
        bool clear_pending = false;    ///< the next HUD draw clears both pictures first
        u64 race_frame = ~u64{0};      ///< the frame its HUD showed a race's maps
        u32 scale = 1;                 ///< DLSS-GT7-001: the pictures' size over the display's
    };
    /// GT7-UW: small pictures drawn with a depth buffer, and the frame (a race HUD's track
    /// and course maps are drawn so every frame; menus' HUDs take none).
    std::unordered_map<VAddr, u64> hud_depth_drawn; ///< by address
    std::unordered_map<VAddr, HudLayer> hud_layers;
    static bool HudSplitOn();

    /// DLSS-GT7-001 (temporal DLSS): what GT7's temporal anti-aliasing pass
    /// read in the frame being drawn, for the presenter's DLSS pass (ryty_upscale.h).
    struct RetiredTemporalPicture {
        std::shared_ptr<TemporalScratchImage> picture;
        u64 native_tick{}; ///< assigned after the native and HUD lists have been spliced
    };
    struct TemporalCapture {
        const Native::ImageEntry* depth = nullptr;
        const Native::ImageEntry* motion = nullptr;
        u64 frame = ~u64{0}; ///< the frame the pass was last seen in
        bool reset = true;   ///< the frame before that one had none
        float jitter[2]{};
        float mvec_scale[2]{};
        /// The pass's result is replaced with this colour before the next draw into it or into
        /// a display buffer (after the game's bloom and exposure passes read it).
        const Native::ImageEntry* pending_color = nullptr;
        const Native::ImageEntry* pending_out = nullptr;
        u64 seen = 0;     ///< passes noted
        u64 replaced = 0; ///< results replaced with the un-resolved colour
        u64 refused = 0;  ///< passes whose inputs or constants did not fit
        /// The frame a draw into a display buffer last showed a race's HUD maps; the pass is
        /// only taken in a race (NoteTemporalDraw).
        u64 race_hud_frame = ~u64{0};
        /// The frame a draw last sampled a display picture (the interface reading it back).
        u64 display_read_frame = ~u64{0};
        /// Outside a race the game's pictures are left as it draws them, and the tone-mapped
        /// un-resolved scene DLSS needs is drawn beside them (NoteTemporalDraw).
        bool mirror = false;        ///< the frame being drawn is such a frame
        bool white_inline = false;  ///< else: the HUD's record over white runs in place
        u64 run_start = 0;          ///< the frame the pass came back in after frames without it
        u64 seen_frame = ~u64{0};   ///< the last frame the pass was seen in, taken or not
        bool left = false;          ///< the last pass seen was left to the game (logged)
        u32 left_changes = 0;       ///< logged
        const Native::ImageEntry* result = nullptr; ///< the pass's result picture
        u64 replaced_frame = ~u64{0}; ///< the frame the result was last replaced in place
        u64 through_frame = ~u64{0};  ///< the last menu frame whose interface goes through DLSS
        u64 scene_draw_frame = ~u64{0}; ///< the frame the first draw into a display was seen in
        bool through = false;         ///< logged
        u32 through_changes = 0;      ///< logged
        /// The display as it was before its interface, in such frames (two, by frame parity:
        /// the presenter may still read the last one while the next frame draws).
        std::array<std::shared_ptr<TemporalScratchImage>, 2> ui_scene{};
        u64 ui_scene_frame = ~u64{0}; ///< the frame the last one was taken in
        u32 ui_scene_slot = 0;        ///< which
        VAddr ui_scene_address = 0;   ///< the display buffer it was taken from
        bool hud_batch_open = false;  ///< HUD records wait in the HUD lists
        bool display_draw_now = false; ///< the draw being recorded goes into a display buffer
        u64 batches = 0;              ///< batches closed
        u64 batched_draws = 0;        ///< HUD draws recorded so
        u64 mirror_frame = ~u64{0}; ///< the last such frame
        std::shared_ptr<TemporalScratchImage> kept;        ///< the pass's own result, while swapped
        std::shared_ptr<TemporalScratchImage> raw_display; ///< the display as DLSS is to see it
        /// DLSS-GT7-003: the un-resolved colour with the game's draws into the result since the
        /// pass (motion blur, glows), while the result itself stays resolved for the game.
        std::shared_ptr<TemporalScratchImage> raw_result;
        u64 raw_result_frame = ~u64{0}; ///< the frame it was last started in
        u32 beside_logged = 0;          ///< logged
        /// The result picture, while it holds the un-resolved colour.
        const Native::ImageEntry* swapped_out = nullptr;
        u64 raw_frame = ~u64{0}; ///< the frame raw_display was last drawn in
        VAddr raw_address = 0;   ///< the display buffer it stands for
        u64 mirrored = 0;        ///< frames drawn so
        std::vector<RetiredTemporalPicture> retired;
        bool race = false;    ///< as of the last pass seen
        u32 race_changes = 0; ///< logged
        /// The pass's result was replaced but its size is not the display's (a picture cropped
        /// or scaled before it is shown): DLSS could not take the inputs, so the pass is left
        /// to the game for the rest of the run (FindDisplay).
        bool size_refused = false;
        u32 size_mismatches = 0; ///< frames in a row so, before it is refused
    };
    TemporalCapture temporal;
    std::mutex temporal_read_mutex; ///< orders release of a Display pin after publishing its tick
    /// Called at the end of a draw: notes the pass's inputs and replaces its result.
    void NoteTemporalDraw(const GraphicsPipeline& pipeline, const Targets& targets,
                          const DrawBindings& b);
    void ApplyTemporalReplace();
    /// DLSS-GT7-001, frames left as the game draws them: the pass's result is put aside and
    /// holds the un-resolved colour until the tone mapping has been drawn for DLSS; then back.
    bool TemporalSwapIn();
    void TemporalSwapOut();
    /// DLSS-GT7-003: the result stays resolved until the tone mapping (default; off with
    /// SHADGT_DLSS_TEMPORAL_BLOOM=0 or 1).
    static bool TemporalKeepsResolved();
    void CopyPicture(const Native::ImageEntry& from, const Native::ImageEntry& to);
    /// A picture of the prototype's own like another, made again when the size changes.
    /// size: the picture's size, when not like's.
    Native::ImageEntry* TemporalPicture(std::shared_ptr<TemporalScratchImage>& slot,
                                        const Native::ImageEntry& like, vk::Extent2D size = {});
    void RetireTemporalPicture(std::shared_ptr<TemporalScratchImage>& slot);
    void SealTemporalPictures(u64 tick);
    void CollectTemporalPictures(u64 completed);
    void ReleaseTemporalPicture(std::shared_ptr<TemporalScratchImage>& picture);
    void ClearTemporalPictures();
    /// DLSS-GT7-001: the HUD split for this frame: a wide screen's, or a frame with the pass.
    bool HudSplitNow() const;
    void Gt7ShowMiddle(DrawBindings& b, bool hud, u64 dw, u64 dh); // FEAT-GT7-204 (F01b)
    /// DLSS-GT7-001: how many times the display's size the prototype's HUD pictures are.
    u32 HudScale() const;
    std::shared_ptr<TemporalScratchImage> MakeHudPicture(const Native::ImageEntry& like, vk::Extent2D size);
    vk::ImageView View(const Native::ImageEntry& entry, const VideoCore::ImageViewInfo& info,
                       ViewUse use);
    /// explicit_lod (FIX-GT7-182): the shader reads this S# at a level it chose, which must not
    /// get the DLSS texture bias (DLSS-GT7-002).
    vk::Sampler SamplerFor(const AmdGpu::Sampler& sharp, AmdGpu::BorderColorBuffer border,
                           bool is_depth, bool explicit_lod);
    /// The sampler for an S# as SamplerFor adjusted it (FIX-GT7-002's lookup and pool), with the
    /// DLSS texture bias SamplerFor chose for it.
    vk::Sampler MakeSampler(const AmdGpu::Sampler& sharp, AmdGpu::BorderColorBuffer border,
                            bool is_depth, float resolution_bias);

    void AcquireList(Stream& s);
    bool RingEnabled();
    void ApplyRingPriority(bool enabled);
    CmdBuf CmdOf(Native::Rhi::CommandList& list) const;
    Stream& Begin();
    std::chrono::steady_clock::time_point ring_ab_start{};
    u64 ring_ab_window{};
    bool command_priority_boosted{};
    /// DIAG-GTS-460: Diagnostics builds count the rendering scopes ended by the line that ended them.
    void EndRendering(u32 reason = 0,
                      std::source_location where = std::source_location::current());
    bool ContinueSmallParallelPass(const RenderState& target, u32 reason, bool safe);
    void BeginRendering(const RenderState& state);
    /// DIAG-GTS-451: Diagnostics builds count full barriers by the line that asked for them.
    void GlobalBarrier(std::source_location where = std::source_location::current());
    /// PERF-SGT-447: a full barrier and these image barriers in one command.
    void GlobalBarrierWith(std::span<const vk::ImageMemoryBarrier2> images,
                           std::source_location where = std::source_location::current());
    /// PERF-SGT-448: records a held feedback draw's change back to GENERAL (the ring's hook).
    static void FlushFeedbackHold(void* stream);
    /// PERF-SGT-448: the same, from the recorder (a list's end, eviction).
    static void ReleaseFeedbackHold(Stream& s);
    static void HoldOpenFeedback(Stream& s); // PERF-GT7-426
    /// NAT-140: attachment writes before it finish before attachment access after it (a pass
    /// drawing into what an earlier pass drew), without waiting for anything else.
    void PassBarrier(std::source_location where = std::source_location::current());
    // PERF-109, PERF-SGT-467
    void PrepareImages(std::span<const Native::ImageEntry* const> sampled = {},
                       std::span<const Native::ImageEntry* const> stored = {});
    const Native::ImageEntry* CropDisplay(const Native::ImageEntry& entry, vk::Extent2D visible);
    void CopyDisplayCrop(const Native::ImageEntry& source, Native::ImageEntry& crop,
                         vk::Extent2D visible);
    void ChunkFlushCheck();

    /// Upload memory of the stream's list: (buffer, offset, CPU pointer).
    /// FIX-SGT-140: may_fail, a null buffer and pointer when device memory has run out.
    std::tuple<vk::Buffer, u64, u8*> Allocate(u64 size, u64 align, bool* backing_proven = nullptr,
                                              bool may_fail = false);
    Chunk TakeChunk(u64 size, bool may_fail = false);
    bool RelieveDeviceMemory(); // FIX-SGT-140
    void TrimIdleChunks();
    vk::DescriptorBufferInfo UploadFlatData(u32 stage, const u8* source, u32 size, bool* backing_proven = nullptr);
    vk::DescriptorPool TakeDescriptorPool();
    /// PERF-GTS-399: a list for the recorder to go on in after a parallel pass (not begun): one
    /// recorded through the command ring when the ring is on for parallel recording, else a
    /// secondary of this thread. And the command stream of a list of either kind.
    Native::Rhi::CommandList* AcquireReplacementList();
    CmdBuf StreamCmdOf(Native::Rhi::CommandList& list) const;
    /// PERF-GTS-375: descriptor sets with dynamic buffer offsets kept across command lists.
    /// Recorder thread only. An entry goes when a handle it holds is about to be destroyed
    /// (Native::DeadHandles); its set stays unused in its pool until the next Flush.
    struct LongSets {
        /// PERF-GTS-376: a dropped entry's set, written again once the GPU ran the lists
        /// that may have bound it.
        struct Retired {
            u64 tick;
            u64 layout;
            vk::DescriptorSet set;
        };
        Native::KeptSetTable<vk::DescriptorSet> entries;                ///< by 128-bit key hash
        /// FIX-SGT-044: handle -> the kept sets that hold it (DropLongSets).
        Native::KeptSetUsers users;
        std::deque<Retired> retired;
        std::unordered_map<u64, std::vector<vk::DescriptorSet>> spare;  ///< by layout
        std::vector<vk::DescriptorPool> pools;
        u64 unused_sets = 0; ///< sets whose layout was destroyed, still in the pools
        u64 hits = 0, made = 0, dropped = 0, flushes = 0, rewritten = 0;
        /// PERF-GTS-398: the handles DropLongSets was given, in order (a ring; `dead_count`
        /// is how many in all). A set made late for a draw recorded before one of its
        /// handles died is not kept.
        std::array<u64, 4096> dead_ring{};
        u64 dead_count = 0;
        u64 late_hits = 0, late_made = 0, late_not_kept = 0;
    };
    LongSets long_sets;
    static constexpr size_t LongSetLimit = 200000;
    alignas(64) std::atomic<bool> long_sets_over_limit{false};
    bool skip_empty_long_sets_upkeep = false;
    /// PERF-GTS-398: with parallel recording the pass workers look sets up and make them too:
    /// then everything of `long_sets` is read and changed under this.
    alignas(64) std::mutex long_sets_mutex;
    /// The recorder: dead handles' sets dropped, the table flushed when it is too large.
    void LongSetsUpkeep();
    /// PERF-GTS-377: upload memory the job threads copy a prepared draw's constants into, so
    /// the recorder only binds them. One buffer used as a ring; positions only grow (the offset
    /// is the position modulo the capacity). A draw's bytes hold until the head is a whole
    /// capacity past them (checked at commit), and no thread writes into a 1 MB segment before
    /// the GPU ran the lists that bound bytes of it.
    struct AheadArena {
        static constexpr u64 SegmentBits = 20;
        static constexpr u64 Align = 64;
        /// A segment's mark: the lap in the high bits, the GPU tick in the low ones.
        static constexpr u64 TickBits = 44;
        static constexpr u64 TickMask = (u64{1} << TickBits) - 1;
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        vk::Buffer handle{};
        u64 capacity = 0;
        std::atomic<u8*> mapped{nullptr}; ///< set last: the job threads' sign that it is there
        std::atomic<u64> head{0};
        std::unique_ptr<std::atomic<u64>[]> busy; ///< by segment: its mark (lap and GPU tick)
        std::atomic<u64> copied{0}, refused{0};   ///< by the job threads
        u64 bound = 0, stale = 0;                 ///< by the recorder
        bool tried = false;
    };
    AheadArena ahead_arena;
    void EnsureAheadArena();
    /// A job thread: space for `size` bytes. False when there is none now.
    bool AheadAllocate(u32 size, u64& position, u8*& data);
    /// The recorder: the bytes at `position` are still the draw's, and stay until the GPU ran
    /// the list being recorded. False when they were written over.
    bool AheadCommit(u64 position, u32 size, vk::DescriptorBufferInfo& info);
    vk::DescriptorSet MakeLongSet(vk::DescriptorSetLayout layout);
    /// FIX-GTS-503: false (the set not kept) when it holds a sampler dropped since its handles
    /// were looked up: the drop's note may already have been taken, and nothing would drop it.
    bool StoreLongSet(u64 hash, u64 check, vk::DescriptorSetLayout layout, vk::DescriptorSet set,
                      std::span<const u64> handles);
    void DropLongSets(std::span<const u64> dead_handles);
    void FlushLongSets();

    /// NAT-114: a range shaders write that no single imported view holds lives in a buffer of
    /// its own on the GPU (a region), filled from guest memory when made; every later binding
    /// over it uses the region, and CPU writes to its pages are copied in before the next use.
    struct Region {
        VAddr begin = 0;
        VAddr end = 0;
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        std::vector<VAddr> dirty_pages; ///< written by the CPU since the last use
        /// PERF-GT7-720: pictures written back since the last use, sorted: the region has their bytes already.
        /// Needed when the CPU wrote such a page too: they are copied in again over its bytes.
        std::vector<std::pair<VAddr, VAddr>> held_downloads;
        /// FIX-194: pages the CPU wrote, with the frame of the last write, whose bytes in
        /// guest memory are what the region holds except for the CPU's new writes (what
        /// FIX-173's compare needs). Pages not here are copied in whole at the next write.
        std::unique_ptr<std::unordered_map<VAddr, u64>> cpu_pages = std::make_unique<std::unordered_map<VAddr, u64>>(); ///< last refresh after a CPU write
        /// FIX-GT7-033: of those, the pages the GPU wrote since their last copy.
        std::unique_ptr<std::unordered_set<VAddr>> gpu_pages = std::make_unique<std::unordered_set<VAddr>>(); ///< recently CPU-written pages changed by GPU work
        bool dirty_sorted = true;
        struct DownloadPageGroup {
            VAddr number{};
            u64 bits{};
        };
        std::array<DownloadPageGroup, 4> recent_downloads{};

        /// PERF-GT7-720: whether a held picture lies in the pages of the range.
        bool HeldOver(VAddr address, u64 size) const {
            if (held_downloads.empty()) return false;
            const VAddr from = address & ~VAddr{4095}, to = (address + size + 4095) & ~VAddr{4095};
            if (held_downloads.front().first >= to || held_downloads.back().second <= from) return false;
            // Sorted and apart: the first one ending past the start decides (asked at every memo hit).
            return std::ranges::partition_point(held_downloads, [&](const auto& held) {
                       return held.second <= from;
                   })->first < to;
        }

        void MarkDownloadPage(VAddr page, bool deduplicate) {
            if (deduplicate) {
                const VAddr number = page >> 18;
                const u64 bit = u64{1} << ((page >> 12) & 63);
                auto& group = recent_downloads[number % recent_downloads.size()];
                if (group.number == number && (group.bits & bit)) return;
                dirty_pages.push_back(page);
                if (group.number != number) group = {number, 0};
                group.bits |= bit;
            } else {
                dirty_pages.push_back(page);
            }
            dirty_sorted = false;
        }
    };
    bool read_clean_sources = false;
    bool dedup_download_pages{};
    std::map<VAddr, Region> regions; ///< by begin; guarded by mutex
    /// PERF-SGT-046: `regions` as flat sorted arrays for RegionOver (about 230 regions in a GT7
    /// race fit in L1; the tree's nodes are scattered). Rebuilt after every change of `regions`,
    /// with buffer_map_mutex held exclusively.
    /// PERF-GT7-390: by 64 MB of address, how many regions begin before it (RegionOver searches only there).
    static constexpr u32 RegionGranuleBits = 26;
    std::vector<u32> region_first;
    std::vector<VAddr> region_begins;
    std::vector<VAddr> region_ends;
    std::vector<Region*> region_ptrs;
    void RebuildRegionIndex();
    std::pair<VAddr, VAddr> region_being_made{}; ///< FIX-GT7-794: written with buffer_map_mutex held alone; second 0: none
    std::atomic<u32> region_make_snapshots{};    ///< pages kept meanwhile
    u32 region_make_pictures = 0;
    u64 regions_taken_in{}; ///< recorder: incremented whenever region storage is replaced
    std::mutex region_dirty_mutex;   ///< pending_region_writes (CPU write faults: any thread)
    std::vector<std::pair<VAddr, VAddr>> pending_region_writes;
    std::vector<std::pair<VAddr, VAddr>> pending_stack_retirements;
    std::atomic<bool> has_pending_region_writes{false};
    /// FIX-173: region pages as guest memory held them before the CPU's first write since they
    /// were last copied in (taken at the write fault; guarded by region_dirty_mutex).
    tsl::robin_map<VAddr, std::unique_ptr<std::array<u8, 4096>>, Common::AddressHash> page_snapshots; // PERF-GT7-721
    std::unordered_map<VAddr, u64> cpu_recent_pages; ///< under region_dirty_mutex
    std::unordered_set<VAddr> ahead_pages; ///< under region_dirty_mutex
    std::unordered_set<VAddr> remapped_pages; ///< complete newly mapped pages awaiting refresh
    /// DIAG-GTS-411: pages marked as written in 10 s, by what marked them: 0 a CPU write fault,
    /// 1 the pages unwatched ahead of one, 2 a new mapping, 3 a picture copied back to memory,
    /// 4 a picture's memory over a region, 5 those of 0 and 1 that fell in a region.
    std::array<std::atomic<u64>, 6> diag_region_marks{};
    struct DiagRegionRefresh {
        VAddr end = 0;
        u64 pages = 0, refreshes = 0;
    };
    std::unordered_map<VAddr, DiagRegionRefresh> diag_region_refresh; ///< recorder, by begin
    std::unordered_map<VAddr, u64> fault_chunks; ///< under region_dirty_mutex
    tsl::robin_map<VAddr, std::vector<std::pair<VAddr, VAddr>>, Common::AddressHash> downloaded_ranges; // PERF-GT7-721
    void FaultAhead(VAddr begin, VAddr end);
    struct WrittenBefore {
        VAddr address{}, begin{}, end{};
        u64 size{};
        std::unique_ptr<Native::Rhi::Buffer> copy;
        Native::Rhi::Buffer* recorded_copy{};
        bool pooled = false; ///< PERF-GT7-007: goes back to the pool
    };
    struct WritebackPlan {
        struct PageMark {
            VAddr region_begin{};
            std::unordered_set<VAddr>::node_type node;
        };
        struct Part {
            VAddr region_begin{}, page{};
            u64 region_offset{}, before_offset{}, guest_offset{}, size{};
            Native::Rhi::Buffer* region_buffer{};
            std::unique_ptr<Native::Rhi::Buffer> guest;
            std::shared_ptr<void> lease;
            std::size_t before_index{};
        };
        std::vector<WrittenBefore> before;
        std::vector<Part> parts;
        std::vector<std::pair<VAddr, VAddr>> forget_pages;
        bool skipped_listed{};
        u64 region_generation{};
        std::vector<PageMark> marks;
        bool shader{};
    };
    bool PrepareRegionWriteback(WritebackPlan& plan,
        std::span<const std::pair<VAddr, u64>> writes, bool shader);
    bool PrepareRegionWritebackRange(WritebackPlan& plan,
        std::span<const std::pair<VAddr, u64>> writes, bool shader);
    void RecordRegionSnapshots(const std::shared_ptr<WritebackPlan>& plan);
    void RecordRegionWriteback(const std::shared_ptr<WritebackPlan>& plan);
    void RetainRegionPlan(const std::shared_ptr<WritebackPlan>& plan);
    bool RegionPlanValid(const WritebackPlan& plan) const;
    void ValidateRegionPlan(const WritebackPlan& plan);
    void ApplyRegionWritebackFallback(WritebackPlan& plan);
    // FIX-SGT-266: GPU results written to guest memory by the CPU (host imports refused).
    struct CpuWritebackItem {
        VAddr address{};
        u64 offset{}, size{};
        bool shader{}; ///< the bytes before the work lie at offset, those after it follow
        Common::MappingWritebackGate::Token token;
    };
    struct CpuWritebackBatch {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        std::vector<CpuWritebackItem> items;
    };
    bool CpuWriteback() const;
    void RecordCpuWriteback(WritebackPlan& plan);
    void CompleteCpuWriteback(CpuWritebackBatch& batch);
    std::mutex cpu_writeback_mutex;
    std::vector<CpuWritebackBatch> cpu_writebacks;
    std::vector<std::unique_ptr<Native::Rhi::Buffer>> free_readbacks;
    std::unique_ptr<Native::Rhi::PipelineLayout> writeback_layout;
    std::unique_ptr<Native::Rhi::Pipeline> writeback_pipeline;
    std::atomic<u32> logged_partial{};
    void SortRegionWrites();
    bool HasImageBacking(VAddr address, u64 size);
    /// PERF-GT7-052: small textures in per-frame memory, checked each frame (not watched).
    bool PolledFrameTexture(VAddr address, u64 size);
    std::mutex polled_mutex;
    std::vector<std::pair<VAddr, u64>> polled_textures;
    Region* RegionOver(VAddr address, u64 size);
    /// PERF-SGT-284: GT7's occlusion-pass binding redirected to its video-memory copy (buffer,
    /// offset); a null stage writes the pending pass back to guest memory.
    std::optional<std::pair<vk::Buffer, u64>> GridScratch(const Shader::Info* stage, VAddr base,
                                                          u64 size);
    /// FIX-GT7-184: no committed page, no region and no picture of the GPU's in the texture's
    /// guest range.
    bool NothingToRead(const VideoCore::ImageInfo& info);
    Region* MakeRegion(VAddr address, u64 size, bool write);
    void RefreshRegion(Region& region, VAddr address, u64 size);
    /// PERF-GT7-720 (SHADGT_HELD_DOWNLOADS: 1 on; c on, and what is left out is compared; 0 off, but counted).
    enum class HeldMode : u8 { Off, Count, On, Compare };
    static HeldMode HeldDownloads();
    static bool HeldDownloadsOn() {
        return HeldDownloads() >= HeldMode::On;
    }
    struct HeldStats {
        u64 since = 0, report_at = 0; ///< frames
        u64 pages = 0;                ///< copied in by RefreshRegion
        u64 pictures = 0;             ///< of them, under a whole picture and not written by the CPU
        u64 left_out = 0, again = 0;  ///< held pages: not copied; copied again over the CPU's bytes
        u64 late = 0;                 ///< refreshes with a picture still waiting to go back: there must be none
        u64 same = 0, written = 0, unread = 0; ///< compared pages: equal, written meanwhile, not looked at
        u64 differ = 0;                        ///< since the start
    } held_stats;
    /// The region's bytes of a part left out, then guest memory's, as the GPU saw them.
    struct HeldCheck {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 tick = 0, frame = 0;
        VAddr address = 0;
        u64 size = 0;
        std::vector<VAddr> written; ///< pages the CPU wrote since
    };
    struct HeldPicture {
        VAddr address = 0;
        u64 size = 0, frame = 0;
        u32 width = 0, height = 0;
    };
    std::vector<HeldCheck> held_checks;
    std::vector<std::unique_ptr<Native::Rhi::Buffer>> held_check_buffers;
    std::array<HeldPicture, 256> held_pictures{}; ///< the last ones written back, for the report
    u64 held_picture_count = 0;
    void CheckHeldDownloads(const Region& region, std::span<const std::pair<VAddr, VAddr>> held,
                            std::span<const VAddr> copied);
    void ReadHeldChecks();
    void NoteHeldWrite(VAddr begin, VAddr end);
    void ReportHeldDownloads();
    /// FIX-198: whether a draw whose pipeline is still building must wait for it: it draws
    /// into a picture no recent frame drew into.
    bool DrawMustNotSkip(const AmdGpu::Regs& regs);
    /// DIAG-GT7-008 (SHARED_DIAG=1; SHADGT_DIAG_ONE_OFF_REDRAW=0 off): what became of the pictures
    /// FIX-198 made draws wait for: drawn again in a later frame (how soon), sampled in a later
    /// frame before that, or neither in 300 frames; by why they waited (never drawn, or not for
    /// 64 frames), with the draws that waited for each. Whether a new scene's first frame may skip
    /// them as later frames do.
    static bool OneOffDiagOn();
    static bool OneOffDiagAll(); ///< SHADGT_DIAG_ONE_OFF_REDRAW=1: draws with their pipeline too
    /// After a FIX-198 wait (or a draw PERF-GT7-023 skipped instead): from one_off_hits.
    void WatchOneOffs(const AmdGpu::Regs& regs, bool skipped);
    /// FIX-SGT-048: notes the pictures a draw or dispatch reads in a frame whose draws into them
    /// were all skipped (their skipped draws' pipelines are built first from then on).
    void NoteSkippedReads(const DrawBindings& b, const Shader::Info* reader);
    void CheckOneOffs();     ///< each frame
#ifdef SHADGT_DIAGNOSTICS
    /// PERF-GTS-493: one-off pictures skipped in a race and not drawn since (end-of-race report;
    /// DIAG-SGT-071: diagnostics builds only, its writers with it).
    void NoteRaceMissing(const AmdGpu::Regs& regs);
    void CheckRaceMissing(); ///< each frame
#endif
    std::string OneOffText(); ///< the window's counts, then cleared
    /// What the draw that first waited for a picture says of it: is it a colour target (and
    /// which) or the depth buffer, its pitch, height, slices, samples, format and tiling.
    struct OneOffHit {
        VAddr address = 0;
        bool never = false;
        bool depth = false;
        u32 cb = 0;
        u32 pitch = 0, height = 0, slices = 0, samples = 0;
        u32 format = 0, number_format = 0, tile = 0;
    };
    struct OneOffWatch {
        OneOffHit hit;
        u64 frame = 0;     ///< the frame of the first wait
        u64 ps_hash = 0;   ///< that draw's pixel shader
        u32 draws = 0;     ///< draws into it in the frame of the first wait (with a wait)
        u32 waits = 0;
        bool skipped = false; ///< PERF-GT7-023: every draw into it so far skipped, none waited
    };
    std::vector<OneOffHit> one_off_hits; ///< of the last DrawMustNotSkip
    /// FIX-GT7-135: the last DrawMustNotSkip waits for a never-drawn level of a texture.
    bool one_off_texture_level = false;
    /// FIX-SGT-049: the editor needs the first colour draw into this new or freshly filled photo target.
    bool one_off_photo_output = false;
    bool one_off_never_drawn = false; // FIX-SGT-307
    /// FIX-GT7-153: the last DrawMustNotSkip's depth target is a circuit's shadow map (see
    /// kept_shadow_map.h): its draw waits, without a deadline when `first` (the map not drawn
    /// within the last frames) or out of play.
    bool one_off_kept_shadow = false;
    bool one_off_kept_shadow_first = false;
    /// FIX-GT7-135: the texture (address, level >= 1) whose level `target` is; {0, -1}: none.
    std::pair<VAddr, s32> TextureLevelOf(const VideoCore::ImageInfo& target);
    /// FIX-GT7-102: time the current frame's draws waited for one-off pipelines; past the
    /// budget (SHADGT_ONE_OFF_BUDGET_MS, 250 by default, 0 no limit) the frame's other one-off
    /// draws are skipped as other draws are, and still watched.
    bool OneOffBudgetLeft();
    /// FIX-GT7-109: the deadline of a one-off draw's wait (max: no bound).
    std::chrono::steady_clock::time_point OneOffDeadline();
    /// FIX-GT7-121: a picture of the last DrawMustNotSkip's hits is of a kind (or at a place)
    /// already seen sampled before its redraw (PERF-GT7-023): its draw waits whatever the budget.
    bool OneOffKnownHarmful() const;
    std::chrono::steady_clock::time_point one_off_rate_since{};
    u64 one_off_rate_frames = 0;
    bool one_off_interactive = false;
    u64 one_off_budget_frame = ~u64{0};
    u64 one_off_wait_ns_frame = 0;
    std::unordered_map<VAddr, OneOffWatch> one_off_watch;
#ifdef SHADGT_DIAGNOSTICS
    struct RaceMissing {
        OneOffHit hit{};
        u64 frame = 0;
        u64 ps_hash = 0;
        u64 skips = 0;
        u64 last_skip = 0;  ///< DIAG-SGT-071: the frame of its last skip
        u64 first_read = 0; ///< DIAG-SGT-071: first frame seen reading it, from the last skip's on
        u64 last_read = 0;  ///< and the last one
        u64 read_frames = 0; ///< frames seen reading it (each report pass counts a change once)
    };
    std::unordered_map<VAddr, RaceMissing> race_missing; ///< PERF-GTS-493
    struct {
        bool in_race = false;
        bool running = false;
        std::chrono::steady_clock::time_point last{};
    } race_missing_state; ///< PERF-GTS-493
#endif
    struct {
        /// [never drawn, not lately][redrawn after 1, 2-4, 5-16, 17-64, 65-300 frames; sampled
        /// in a later frame first; neither in 300 frames]: pictures, and the draws that waited.
        std::array<std::array<u64, 7>, 2> pictures{};
        std::array<std::array<u64, 7>, 2> waits{};
    } one_off_stats;
    /// PERF-GT7-023: FIX-198's waits learned by kind of picture (colour or depth, pitch, height,
    /// slices, samples, format, tiling). A kind whose pictures were redrawn after a wait, without
    /// being sampled before, at least 8 times, no longer waits: its draws are skipped while their
    /// pipeline builds, as other draws are. One picture of the kind sampled before its redraw makes
    /// it wait again. Kept from run to run (<cache folder>/<serial>.one_off_kinds.txt).
    /// SHADGT_ONE_OFF_LEARN=0: every one-off picture waits, as before.
    struct OneOffKind {
        bool depth = false;
        u32 pitch = 0, height = 0, slices = 0, samples = 0;
        u32 format = 0, number_format = 0, tile = 0;
        bool operator==(const OneOffKind&) const = default;
    };
    struct OneOffKindHash {
        size_t operator()(const OneOffKind& kind) const noexcept;
    };
    struct OneOffKindStats {
        u32 safe = 0;    ///< pictures redrawn after a wait, not sampled before
        u32 harmful = 0; ///< pictures sampled in a later frame before any redraw
    };
    /// A kind of picture at one address (GT7 keeps its per-frame targets at fixed addresses): such
    /// a place no longer waits after 4 redraws, none sampled first, even when its kind was sampled
    /// first elsewhere (the 256x256 depth pool at 0x100a0e8000 against the probes of that size).
    /// A family, the pictures of one format at one address whatever their size (a place with no
    /// pitch, height, slices or samples), after 8 (0x100a0b0000 holds pictures of 21 sizes).
    struct OneOffPlace {
        VAddr address = 0;
        OneOffKind kind{};
        bool operator==(const OneOffPlace&) const = default;
    };
    struct OneOffPlaceHash {
        size_t operator()(const OneOffPlace& place) const noexcept;
    };
    static OneOffKind KindOf(const OneOffHit& hit);
    static bool OneOffLearnOn();
    static bool OneOffTrackOn(); ///< PERF-GT7-023 or DIAG-GT7-008
    bool OneOffExempt(const OneOffHit& hit) const;
    void LoadOneOffKinds();
    void SaveOneOffKinds(bool wait); ///< when changed; wait: on this thread
    std::unordered_map<OneOffKind, OneOffKindStats, OneOffKindHash> one_off_kinds;
    std::unordered_map<OneOffPlace, OneOffKindStats, OneOffPlaceHash> one_off_places;
    /// DIAG-GT7-010 (with SHARED_DIAG): the pages CPU write faults hit, by frame, to find the ones
    /// the game writes every frame (watched again and faulted again each frame: 4-7 ms a frame of
    /// faults on the game's threads in a heavy scene) and what they hold.
    struct FaultPage {
        u64 last_frame = 0;
        u32 frames = 0; ///< bit n: written n frames before last_frame
        u32 faults = 0;
    };
    std::mutex fault_pages_mutex;
    std::unordered_map<VAddr, FaultPage> fault_pages;
    void NoteFaultPages(VAddr begin, VAddr end);
    /// PERF-GT7-030: after a write fault in a region page (its copy kept, FIX-173), the other
    /// still watched pages of its 64 KB chunk and region are opened too, when the chunk faulted
    /// within the last 8 frames: GT7 writes such chunks whole, a page at a time, every ~4 frames.
    /// FIX-GT7-006 (under region_dirty_mutex): the regions' cpu_pages as FaultAhead may read
    /// them from any thread (page: frame the CPU last wrote it), and the pages it opened that no
    /// refresh has copied in yet.
    std::atomic<u64> fault_ahead_faults{};
    std::atomic<u64> fault_ahead_pages{};
    std::atomic<u64> fault_ahead_pictures{}; ///< FIX-GT7-018: pages left shut for a picture
    /// FIX-GT7-020 (under region_dirty_mutex): region pages a picture's download writes, copied
    /// in whole at their next refresh; of them (recorder), those that had a copy from before,
    /// and those PERF-GT7-030 had opened.
    std::unordered_set<VAddr> downloaded_pages;
    u64 downloaded_with_copy = 0;
    u64 downloaded_ahead = 0;
    u64 draws_at_frame = 0; ///< DIAG-GT7-011: stats.draws at the last frame's end
    std::string FaultPagesText(); ///< the window's pages, then cleared
    bool one_off_kinds_changed = false;
    /// DIAG-176 (diagnosis, SHADGT_DIAG_WRITEBACK_RACE=1): FIX-194's write-backs recorded and not
    /// yet run by the GPU (guest range, GPU tick), and CPU writes that met one.
    struct PendingWriteback {
        VAddr begin;
        VAddr end;
        u64 tick;
        u64 frame;
    };
    std::mutex writeback_race_mutex;
    std::deque<PendingWriteback> pending_writebacks;
    std::atomic<u64> writeback_race_hits{0};
    std::atomic<u64> writeback_race_faults{0};
    static bool WritebackRaceDiag();
    /// FIX-194: how long (frames) a page the CPU wrote counts as one it writes.
    static constexpr u64 RegionRecentFrames = 600;
    /// NAT-150: copies in video memory of guest memory the GPU reads as vertices and indices
    /// and the CPU leaves alone (meshes), instead of reading it over PCIe at every draw. A range
    /// bound in a second frame is copied at the start of the next list; CPU writes to its pages
    /// are copied in before its next use; 64 KiB granules the CPU writes in two frames (rings of
    /// per-frame data) are read in place again for a while. Mirrors never overlap regions or
    /// each other. SHADGT_NATIVE_MIRRORS=0 turns them off; SHADGT_NATIVE_MIRROR_MB is the budget.
    struct Mirror {
        VAddr begin = 0;
        VAddr end = 0;
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        std::vector<VAddr> dirty_pages; ///< written by the CPU (or written back) since copied
        u64 used_frame = 0;
        u64 filled = 0; ///< FIX-GT7-778: the last list that copied into it
        std::vector<u64> hashes; ///< FIX-176: guest memory per 64 KB granule when last verified
    };
    static constexpr u64 MirrorGranule = u64{64} * 1024; ///< FIX-176
    VAddr mirror_verify_cursor = 0;            ///< FIX-176
    static u64 MirrorVerifyBudget();
    static bool MirrorKind(char kind); ///< FIX-177
    /// FIX-179 (diagnosis): a vertex range bound from a mirror, copied out with guest memory.
    struct MirrorCheck {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 tick;
        u64 size;
        VAddr base;
        u64 frame;
        VAddr mirror_begin;
        u64 mirror_size;
        u64 mirror_used;
        u64 dirty;
    };
    std::vector<MirrorCheck> mirror_checks;
    u64 mirror_check_counter = 0;
    void CheckMirrorBind(Mirror& mirror, VAddr base, u64 size);
    /// FIX-181 (diagnosis): how far a draw reads past its vertex V#s and their mirrors.
    void CheckVertexReach(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs,
                          bool is_indexed, u32 index_offset);
    u64 reach_check_counter = 0;
    void VerifyMirrors();
    struct MirrorCandidate {
        VAddr end = 0;
        u64 frame = 0; ///< when last considered
    };
    std::map<VAddr, Mirror> mirrors; ///< by begin; guarded by mutex
    /// PERF-SGT-046: `mirrors` as flat sorted arrays for MirrorHolding (about 100 in a GT7 race),
    /// rebuilt after every change of `mirrors`.
    std::vector<VAddr> mirror_begins;
    std::vector<VAddr> mirror_ends;
    std::vector<Mirror*> mirror_ptrs;
    void RebuildMirrorIndex();
    u64 mirror_bytes = 0;
    std::unordered_map<VAddr, MirrorCandidate> mirror_candidates; ///< by page of the range start
    std::vector<std::pair<VAddr, VAddr>> pending_mirrors;          ///< made at a list's start
    VAddr mirror_promotion_resume = 0; ///< fairness hint for merged pending ranges
    OptionalMirrorBudget mirror_promotion_budget{
        OptionalMirrorBudget::FromEnvironment()}; ///< shared across lists of this frame (PERF-GTS-525)
    std::unordered_map<u64, u64> mirror_writes;    ///< granule -> frame the CPU wrote a mirror there
    std::unordered_map<u64, u64> dynamic_granules; ///< granule -> frame it was found CPU-written
    /// PERF-GTS-386: granule -> how often a mirror over it was dropped as CPU-written.
    std::unordered_map<u64, u32> dynamic_strikes;
    /// The first mirror that may overlap memory from `begin` on.
    std::map<VAddr, Mirror>::iterator FirstMirror(VAddr begin);
    /// PERF-SGT-031: the first region that may overlap memory from `begin` on (regions never
    /// overlap, so the ones over a range follow it in order).
    std::map<VAddr, Region>::iterator FirstRegion(VAddr begin);
    /// FIX-SGT-042: logs a CP copy or fill written in place under a region (8 lines at most).
    void NoteInPlaceDma(VAddr address, u64 size, const char* what);
    /// The mirror holding all of the range, if any.
    Mirror* MirrorHolding(VAddr address, u64 size);
    bool IsDynamic(VAddr begin, VAddr end, u64* blocked_granule = nullptr, u64* blocked_age = nullptr);
    std::optional<std::pair<vk::Buffer, u64>> MirrorBuffer(VAddr address, u64 size);
    bool RefreshMirror(Mirror& mirror);
    bool CopiedMirrors() const; // PERF-SGT-265
    void MakePendingMirrors();
    void DropMirrors(VAddr address, u64 size, u32 diagnostic_reason = ~u32{0});
    void NoteMirrorDiagnostic(u32 reason,u64 requested_begin,u64 requested_end,
                              u64 expanded_begin,u64 expanded_end,u64 generation,
                              u64 granule = ~u64{0},u64 age = ~u64{0});
    /// NAT-146, FIX-GT7-086: regions and mirrors over the range go (with `mutex` held); how many.
    u32 DropRegionsOver(VAddr address, u64 size, u32 mirror_reason = ~u32{0});
    /// FIX-SGT-329: keeps [address, address + size) in guest memory as the listed in-place ranges
    /// are (GT7's occlusion blocks outside them); the regions over it go. Whether it was new.
    bool LearnInplaceRange(VAddr address, u64 size, const char* what);
    /// FIX-GT7-122: a range starting in GT7's per-frame memory and ending past its known end
    /// moves the end there (at most 64 MB past the listed end, through mapped memory).
    void NotePerFrameRange(VAddr address, u64 size);
    /// FIX-GT7-122: a region found inside GT7's per-frame memory: the regions there go before the
    /// next draw or dispatch binds anything (DropDuePerFrameRegions), not while one binds.
    void NotePerFrameRegion(const Region& region);
    /// FIX-GT7-122: drops the regions inside the per-frame memory when NotePerFrameRegion asked
    /// for it (with `mutex` held, before a draw's or dispatch's first binding).
    void DropDuePerFrameRegions();
    bool per_frame_drop_due = false; ///< FIX-GT7-122
    u64 per_frame_drop_frame = 0;    ///< FIX-GT7-122: the frame of the last drop
    /// NAT-150: what the last GuestBuffer bound (for the NAT-142 counters).
    enum class Bound : u8 { InPlace, Region, Mirror };
    /// OPT-003: what a guest range resolved to the last time (a region, a mirror, or imported
    /// guest memory read in place), valid while no region or mirror was made or dropped and no
    /// memory unmapped since (buffer_generation); a region or mirror with pages to copy in takes
    /// the full lookup.
    /// PERF-SGT-018: one cache line an entry. The table is far larger than the CPU's caches, so a
    /// lookup's first read of its entry waits for memory: that one compare was 3.7% of the
    /// recorder's time in a GT7 race (Nsight Systems, GuestBuffer). The entry was 88 bytes, which
    /// lay across two lines for most slots. The region and the mirror are never both set and share
    /// one pointer; the flags, what was bound and which of the two the pointer is sit in the
    /// offset's unused top bits (an offset into a buffer is far below 2^48).
    struct alignas(64) BufferMemo {
        static constexpr u64 OffsetMask = (u64{1} << 48) - 1;
        VAddr address = 0;
        u64 size = 0;
        u64 generation = ~u64{0};
        u64 hard_generation = 0; ///< PERF-GT7-047
        u64 log_seq = 0;
        vk::Buffer buffer{};
        u64 offset_meta = 0; ///< offset | flags << 48 | bound << 50 | owner kind << 52
        void* owner = nullptr; ///< the Region or the Mirror, by the owner kind

        u32 Flags() const { return u32(offset_meta >> 48) & 3; }
        Bound BoundAs() const { return Bound((offset_meta >> 50) & 3); }
        u64 Offset() const { return offset_meta & OffsetMask; }
        Region* RegionOf() const {
            return ((offset_meta >> 52) & 3) == 1 ? static_cast<Region*>(owner) : nullptr;
        }
        Mirror* MirrorOf() const {
            return ((offset_meta >> 52) & 3) == 2 ? static_cast<Mirror*>(owner) : nullptr;
        }
        bool Matches(VAddr at, u64 bytes, u32 flags) const {
            return address == at && size == bytes && Flags() == flags;
        }
        static u64 Pack(u64 offset, u32 flags, Bound bound, Region* region, Mirror* mirror) {
            return offset | u64(flags & 3) << 48 | u64(u8(bound) & 3) << 50 |
                   u64(region ? 1 : mirror ? 2 : 0) << 52;
        }
    };
    static_assert(sizeof(BufferMemo) == 64);
    u64 buffer_generation = 0;
    u64 buffer_hard_generation = 0; ///< PERF-GT7-047: what the change log doesn't tell
    /// OPT-003: what the last lookup can be remembered as (set by GuestBufferLookup).
    enum class MemoKind : u8 { None, Region, Mirror, InPlace };
    /// OPT-004: the mirror the last GuestBuffer bound from (none when it bound anything else).
    /// FIX-170 (diagnosis): SHADGT_NATIVE_SNAPSHOT_BELOW, 0 when off.
    static u64 SnapshotBelow();
    /// A copy of the range as it is now (NAT-106 zeros where the CPU can't read).
    std::optional<std::pair<vk::Buffer, u64>> SnapshotRange(VAddr address, u64 size);
    /// PERF-GT7-303: the video-memory copy of GT7's per-frame memory, when on and `address` is in it.
    PerFrameShadow* FrameShadow(VAddr address);
    void NoteNotCopied(VAddr address, u64 size);
    void ClearCullCounters(const Shader::Info& stage, u64 program, Stream& s); ///< FIX-GT7-785
    PerFrameShadow* RewrittenShadow(VAddr address); // PERF-GT7-307
    void DropGathers(VAddr address, u64 size); // PERF-GTS-365, FIX-SGT-282
    std::optional<std::pair<vk::Buffer, u64>> GuestBufferLookup(VAddr address, u64 size, bool write,
                                                                bool mirror, bool copy_small);
    /// OPT-002: what a T# resolved to the last time (picture and views), by the T# and how the
    /// shader reads it, valid while the registry made or dropped no picture and no memory was
    /// unmapped since.
    /// PERF-GT7-012: up to 4 views again. PERF-GT7-009's 16 (for storage images indexed by mip)
    /// found GT7's compute slots at 1.3 views and doubled the table (3 MB), whose first touch
    /// at each texture slot was then the recorder's costliest line of BindTextures.
    static constexpr u32 TextureMemoViews = 4;
    template <u32 Views>
    struct TextureMemoOf {
        std::array<u64, 4> sharp{};
        u32 flags = 0;
        u64 generation = ~u64{0};
        Native::ImageEntry* entry = nullptr;
        std::array<vk::ImageView, Views> views{};
        u64 registry_generation = 0; ///< PERF-GT7-047
        u64 unmap_generation = 0;
        VAddr range_begin = 0;
        VAddr range_end = 0;
    };
    using TextureMemo = TextureMemoOf<TextureMemoViews>;
    using JobTextureMemo = TextureMemoOf<4>; ///< OPT-010's, per job thread (thread-local)
    size_t TextureMemoSlot(const std::array<u64, 4>& raw_sharp, u32 memo_flags) const;
    std::atomic<u64> unmap_generation{0}; ///< (OPT-010: read by job threads)
    /// NAT-107: a guest range gathered on the GPU from the imported views holding it, into a
    /// buffer of the list (none when part of it is not imported).
    std::optional<std::pair<vk::Buffer, u64>> GatherOnGpu(VAddr address, u64 size);
    /// A guest range as a buffer the GPU can bind: imported guest memory read and written in
    /// place, else (reads only) a copy in upload memory.
    /// `mirror`: read-only data worth a copy in video memory (NAT-150: vertices, indices).
    /// copy_small (PERF-SGT-462): a read that is not in a region is copied into the list's
    /// upload memory.
    std::optional<std::pair<vk::Buffer, u64>> GuestBuffer(VAddr address, u64 size, bool write,
                                                          bool mirror = false,
                                                          bool copy_small = false);

    /// OPT-013: the targets the previous draw resolved, by the registers that name them, while
    /// the registry made or dropped no picture and no memory was unmapped. Clears, rewrites,
    /// depth twins and last uses are still done at every draw.
    struct TargetsMemo {
        bool valid = false;
        u64 generation = 0;
        u32 mrt_mask = 0;
        u32 color_mode = 0;
        u32 target_mask = 0;
        u32 num_colors = 0;
        std::array<AmdGpu::ColorBuffer, 8> color_buffers{};
        std::array<AmdGpu::CbDbExtent, 8> cb_extents{};
        bool depth_used = false;
        u32 depth_flags = 0; ///< depth and stencil enable, depth write enable
        AmdGpu::DepthBuffer depth_buffer{};
        AmdGpu::DepthView depth_view{};
        VAddr htile = 0;
        AmdGpu::CbDbExtent db_extent{};
        std::array<VAddr, 8> cmasks{};
        bool htile_meta = false; ///< the depth image has HTILE (FIX-156)
        Targets targets{};
    };
    bool TargetsFromMemo(const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline, Targets& out);
    bool ResolveTargets(const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline, Targets& out);
    bool PrepareUiTarget(Targets& targets, const GraphicsPipeline& pipeline);
    GtsSceneImage TemporalImage(const Native::ImageEntry& entry);
    void CaptureNativeFsr(const GraphicsPipeline& pipeline, const Targets& targets,
                          const DrawBindings& bindings);
    bool BeginNativeFsr(const GraphicsPipeline& pipeline, Targets& targets, DrawBindings& bindings,
                        GtsSceneBinding& scene_binding);
    bool FinishNativeFsr(const Targets& targets);
    void RecordDraw(bool is_indexed, u32 index_offset, const IndirectDraw* indirect, bool world_hud,
                    bool& use_game_taa);
    struct FsrComposition;
    std::unique_ptr<FsrComposition> fsr_composition;
    u64 fsr_display_frame = ~u64{};
    VAddr fsr_display_address{};
    std::string fsr_display_backend;
    bool fsr_wide_full = false; ///< WIDE-001: the composition being reconstructed is a race scene
    /// WIDE-063: the race composition is drawn at the DLSS scene's size into the reconstruction's
    /// input (the wide scene is wider than the game's display buffer); the game's size it was
    /// set up for, which its viewports are scaled from.
    bool fsr_wide_drawn = false;
    vk::Extent2D fsr_game_extent{};
    /// WIDE-005: this draw is race HUD drawn in pieces; the 16:9 HUD rectangle in the proxy.
    bool hud_spread = false;
    bool menu_ui = false; // WIDE-019 (diagnosis): a menu UI draw, outside races
    bool widen_flat = false; // WIDE-030: a menu 3D draw, its flattened cameras widened
    bool widen_3d = false; // WIDE-031: a menu 3D draw, drawn into a narrowed viewport
    vk::Rect2D hud_rect{};
    vk::Image hud_image{};      // WIDE-022: the proxy a menu draw goes into (null: the UI layer)
    vk::Extent2D hud_size{};
    void SeedWideUi(const Native::ImageEntry& target, bool full);

    void ResolveUiDisplay(VAddr address, bool keep);
    void SyncUiReads(std::span<const Shader::Info* const> stages);
    void SyncUiRange(VAddr address, u64 size, bool keep);
    /// DIAG-GT7-001: GPU timestamps of the main stream's lists.
    static bool GpuTimeOn();
    void GpuTimeBegin(Stream& s);
    void GpuTimeMark(Stream& s, u32 line = 0);
    /// DIAG-GT7-749: a word about what is recorded now, for the frame's list of steps; make(std::string&) writes it.
    template <typename F>
    static void GpuNote(Stream& s, F&& make) {
        static const bool on = std::getenv("SHADGT_DIAG_GPU_FRAME") != nullptr;
        if (!on || !s.gpu_timing || s.gpu_timing->segments.empty()) return;
        std::string& note = s.gpu_timing->segments.back().note;
        if (note.size() < 600) make(note);
    }
    void GpuTimeEnd(Stream& s, u64 tick);
    void GpuTimeCollect();
    GpuSegment* GpuSeg() {
        auto* t = Ctx().stream.gpu_timing.get();
        return t && !t->segments.empty() ? &t->segments.back() : nullptr;
    }
    static constexpr u32 GpuTimeQueries = 1024;
    std::deque<std::unique_ptr<GpuTiming>> gpu_timing_pending;
    std::vector<vk::QueryPool> gpu_timing_pools;
    u64 gpu_timing_prev_end = 0;
    double gpu_timing_prev_cpu_end = 0.0;
    std::chrono::steady_clock::time_point gpu_timing_start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point gpu_timing_report = std::chrono::steady_clock::now();
    struct GpuTimeStats {
        u64 lists = 0, slow = 0;
        double busy_ms = 0.0, max_list_ms = 0.0, max_gap_ms = 0.0;
    } gpu_time_stats;
    /// FEAT-GT7-300 (SHADGT_DIAG_GPU_TIME=1): the GPU's time by kind of segment, over a report.
    struct GpuKind {
        double ms = 0.0;
        u64 count = 0, draws = 0, dispatches = 0;
    };
    std::map<std::array<u64, 3>, GpuKind> gpu_time_kinds;
    u64 gpu_time_first_frame = 0;
    u32 gpu_time_trace = 0;
    /// OPT-013..015 (SHADGT_NATIVE_REUSE=0 turns them off): work the previous draws of the list
    /// already did is not done again.
    static bool ReuseOn();
    /// DIAG-GT7-003 (SHADGT_NATIVE_AB=1): the change under test alternates with the defaults
    /// every 10 s report window (A the defaults without PERF-GT7-018, B with it), each window's
    /// cost logged.
    static bool AbOn();
    u32 AbMode() const;
    /// DIAG-GT7-004: the window's dispatch costs by part and piece.
    std::string DispatchPartsText() const;
    u64 ab_window = 0;
    u64 ab_frame = 0;
    /// OPT-014: the list's binding memos are no longer what is bound.
    static void ForgetBindings(Stream& s);
    /// OPT-015: upload memory of the list holding `data` (an earlier draw's with the same bytes).
    std::pair<vk::Buffer, u64> UploadBytes(u32 slot, const void* data, u32 size, u64 align);
    /// Everything OPT-014 depends on: pictures made or dropped, memory unmapped, regions or
    /// mirrors made or dropped.
    u64 ReuseGeneration() const;
    void BindStages(std::span<const Shader::Info* const> stages, const AmdGpu::Regs& regs,
                    bool compute, DrawBindings& b);
    /// PERF-GT7-384: the last draw recorded, for the next one if that is the same draw with other
    /// user data. In stereo GT7 draws each mesh twice in a row, once for each eye.
    struct RepeatedDraw {
        const GraphicsPipeline* pipeline = nullptr; ///< null: nothing to repeat
        DrawBindings* bindings = nullptr;
        const void* list = nullptr;
        u64 stream_serial = 0, recording_serial = 0, job = 0, frame = 0, generation = 0;
        u32 index_offset = 0, num_indices = 0;
        u64 index_base = 0; ///< PERF-GT7-404: other indices are bound anew
        bool is_indexed = false;
        bool moved_viewports = false; ///< drawn with `viewports`, not the dynamic state's
        boost::container::static_vector<vk::Viewport, 16> viewports, own_viewports;
        std::array<const u32*, Shader::MaxStageTypes> flat{}; ///< while binding: its flat words
        const u32* stage_flat = nullptr;
        u32 stage_buffers = 0;
        std::array<const Native::ImageEntry*, 9> targets{}; ///< PERF-GT7-389: no picture of the next one
        CmdBuf::DrawNumbers* numbers = nullptr; ///< PERF-GT7-714: of its draw command, which the other eye's can go into
        u64 numbers_at = 0;
        IndirectDraw indirect{}; ///< PERF-GT7-761: its numbers' place, if in the card's memory
        bool is_indirect = false;
    } repeated;
    /// Records the draw from the one before; false: nothing was done, the full way it is.
    bool RepeatDraw(bool is_indexed, u32 index_offset, const IndirectDraw* indirect);
    /// PERF-GT7-714: puts the draw into the one before, the same for the other eye; false: nothing was done.
    bool JoinDraw(const GraphicsPipeline& pipeline, bool is_indexed, u32 index_offset);
    bool OcclusionIdle() const;
    struct IndirectBuffers;
    void CheckRepeat(const DrawBindings& b, const IndirectBuffers* arguments);
    const RepeatedDraw* repeating = nullptr; ///< BindBuffers takes unchanged buffers from it
    /// FIX-GT7-090: BindStages again when a region made while binding took in one an earlier
    /// binding of the same draw or dispatch was given (its writes would go to the old buffer).
    void BindStagesStable(std::span<const Shader::Info* const> stages, const AmdGpu::Regs& regs,
                          bool compute, DrawBindings& b);
    u64 stage_rebinds = 0;    ///< FIX-GT7-090: BindStages done again for that
    void BindBuffers(const Shader::Info& stage, const AmdGpu::Regs& regs, bool compute,
                     Shader::Backend::Bindings& binding, DrawBindings& b);
    void BindTextures(const Shader::Info& stage, const AmdGpu::Regs& regs,
                      Shader::Backend::Bindings& binding, DrawBindings& b);
    /// Records the draw's push constants and descriptor binds; with the binder on
    /// (FEAT-SGT-022), hands them to the binder thread and records a placeholder for them.
    void PushBindings(const Pipeline& pipeline, vk::PipelineBindPoint bind_point,
                      DrawBindings& b);
    /// FEAT-SGT-022: what PushBindings reads of the recorder's state that later draws change,
    /// as it was when the draw recorded its binds.
    struct BindInputs {
        u64 generation = 0;     ///< the regions', images', samplers' and mappings' generations
        u64 pipeline_epoch = 0; ///< the list's pipeline bind epoch
        bool invalidate = false; ///< a shader-object bind forgot the list's binds (FIX-GTS-420)
        bool on_binder = false;
        u32 flats = 0; ///< DrawBindings::flats to copy before the binds
#if !defined(NDEBUG)
        bool timed = false; ///< PERF-SGT-335: the recorder times this draw (one in 16)
#endif
        Shader::PushData push{};
    };
    BindInputs TakeBindInputs(Stream& s, const DrawBindings& b);
    /// PushBindings' work, into `cmdbuf`, from `inputs` instead of the recorder's state.
    void PushBindingsWith(const Pipeline& pipeline, vk::PipelineBindPoint bind_point,
                          DrawBindings& b, BindPart& s, const CmdBuf& cmdbuf,
                          const BindInputs& inputs);
    /// A draw's vertex and index buffers: looked up before its pass starts (a lookup may gather
    /// on the GPU, outside rendering) and bound inside it.
    struct VertexIndexState {
        boost::container::static_vector<vk::VertexInputAttributeDescription2EXT, 32> attributes;
        boost::container::static_vector<vk::VertexInputBindingDescription2EXT, 32> input_bindings;
        boost::container::static_vector<vk::Buffer, 32> buffers;
        boost::container::static_vector<vk::DeviceSize, 32> offsets;
        boost::container::static_vector<vk::DeviceSize, 32> sizes;
        boost::container::static_vector<vk::DeviceSize, 32> strides;
        vk::Buffer index_buffer{};
        u64 index_offset = 0;
        vk::IndexType index_type = vk::IndexType::eUint32;
        u32 index_count = 0;
    };
    /// PERF-GT7-060: a FIX-227 draw's reader pass, recorded after its run's barrier: what it
    /// binds and draws.
    struct LdsReader {
        const GraphicsPipeline* pipeline = nullptr;
        std::shared_ptr<const void> pipeline_owner;
        DynamicState dynamic{};
        VertexIndexState vertices{};
        DrawBindings bindings;
        std::vector<std::pair<u32, u32>> infos;
        u64 address = 0;       ///< its scratch
        const Native::Rhi::Buffer* scratch = nullptr; // owned by stream.keep
        u64 tail_offset = 0, tail_size = 0;
        bool indexed = false;
        u32 count = 0, instances = 0, vertex_offset = 0, first_instance = 0;
    };
    /// PERF-GT7-060 (on; SHADGT_NATIVE_LDS_BATCH=0 off): the FIX-227 draws of a
    /// run share one barrier.
    static bool LdsBatchOn();
    static bool CaptureLdsReader(LdsReader& reader, const DrawBindings& bindings);
    void BindGraphics(Stream& s, const GraphicsPipeline& pipeline,
                      const std::shared_ptr<const void>& owner);
    /// PERF-GT7-060: the stream's waiting reader passes, after one full barrier, in their pass
    /// (reason: 0 another draw, 1 the pass ends, 2 the run's limit).
    void FlushLdsReaders(u32 reason);
    void ResolveVertexBuffers(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs,
                              VertexIndexState& v);
    bool ResolveIndices(const AmdGpu::Regs& regs, bool is_indexed, u32 index_offset,
                        bool quad_triangles, VertexIndexState& v);
    void RecordVertexIndex(const VertexIndexState& v);
    /// NAT-161: the buffers an indirect draw reads its arguments (and count) from.
    struct IndirectBuffers {
        vk::Buffer args{};
        u64 args_offset = 0;
        vk::Buffer count{}; ///< none: max_count draws
        u64 count_offset = 0;
        u32 max_count = 0; ///< the draw's max_count, less when its arguments end sooner
    };
    /// NAT-161: none when the device can't draw it as the GPU would, or its arguments are not
    /// where the GPU can read them (each case logged once).
    std::optional<IndirectBuffers> ResolveIndirect(const IndirectDraw& indirect, bool is_indexed);
    /// NAT-161: the draw commands, counts and offsets read from the arguments by the GPU.
    void RecordIndirect(const IndirectDraw& indirect, const IndirectBuffers& buffers,
                        bool is_indexed);
    bool NeedsBarrierFor(const DrawBindings& b) const;
    // PERF-GT7-043; PERF-136: `cs` decides whether an unlisted program's run may go on too.
    bool ComputeBarrier(Stream& s, bool recorded); // PERF-GT7-319
    bool RunNeedsBarrier(const Stream& s, const DrawBindings& b, const Shader::Info& cs,
                         bool recorded,
                         std::optional<u64> texel = std::nullopt) const; // PERF-GT7-057: texel
    void NoteWrites(const Targets* targets, const DrawBindings& b, bool depth_only_read = false);
    /// NAT-105: CPU writes to the pages of a range fault (once) from now on.
    void WatchPages(VAddr address, u64 size);
    /// NAT-105, FIX-153: the watched pages of [begin, end) (page aligned) are watched no more.
    void UnwatchPages(VAddr begin, VAddr end);
    /// Retired resources must not leave write protection on memory reused by the CPU.
    std::vector<std::pair<VAddr, VAddr>> retired_watch_ranges;
    void ReleaseUnusedWatches();
    /// NAT-112: small render targets drawn into are written back to guest memory (GT Sport's
    /// CPU reads its brightness chain there for auto exposure).
    void FlushWritebacks();
    /// FIX-156 (diagnosis): reads back the pictures at SHADGT_NATIVE_WATCH_TEXTURE now and then.
    void ProbeWatchedPictures();
    /// FIX-157 (diagnosis): a T# at a watched address and the picture it resolved to.
    void WatchBind(const Native::ImageEntry& entry, const AmdGpu::Image& tsharp, bool storage,
                   bool memo, u64 program);
    /// DIAG-208 (diagnosis): whether the work on this picture is logged in this frame.
    /// PERF-SGT-368: while SHADGT_DIAG_SEQ is unset, a load and a branch where it is asked (a
    /// call and a thread-safe static before: 0.7 % of the recorder thread in a GT7 replay, asked
    /// for each colour target of each draw).
    bool SeqTraced(const Native::ImageEntry* entry) const {
#ifdef SHADGT_DIAGNOSTICS
        return g_seq_trace.On() && SeqTracedIn(entry);
#else
        return false; // SeqTracedIn's range is empty: Common::DiagEnv reads no switch in Release
#endif
    }
    /// DIAG-208: the picture is in SHADGT_DIAG_SEQ's range, in a logged frame.
    bool SeqTracedIn(const Native::ImageEntry* entry) const;
    void SeqBind(const Native::ImageEntry& entry, const AmdGpu::Image& tsharp, bool storage,
                 u64 program);
    struct Probe {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 tick;
        u64 size;
        u64 frame;
        u64 version;
        u32 width, height;
        bool target;
        VAddr address;
        bool packed_r11g11b10 = false; // FIX-171
        u32 mips = 0, layers = 0;      // FIX-171: an untiled copy of every mip and layer
    };
    std::vector<Probe> probes;
    /// FIX-175 (diagnosis): rectangles of presented pictures on their way back from the GPU.
    std::vector<Probe> display_probes;
    /// DIAG-226: copies of watched colour targets taken at each new pass of a dumped frame.
    struct PassSnap {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        std::string name;
    };
    std::vector<PassSnap> pass_snaps;
    std::array<const Native::ImageEntry*, 3> last_snap_key{};
    u32 pass_snap_index = 0;
    void SnapPass(const Targets& targets);
    void NoteStaleFlats(const Shader::Info& stage);
    void CheckStaleFlats();
    void SnapProgramMips(std::span<const Shader::Info* const> stages, const DrawBindings& b);
    /// DIAG-170 (diagnosis): blocks of a watched draw's target read back right after it.
    struct DrawProbe {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 tick;
        u64 frame;
        u32 draw;          ///< the watched draw's number in its frame
        VAddr sampled;     ///< what it sampled (DIAG-169's match)
        u32 sampled_width, sampled_height;
        VAddr target;
        u32 width, height, bits;
        std::array<u32, 2> y; ///< the rows probed (at x SHADGT_PROBE_AT's)
        std::string bound;    ///< the draw's images (views, empty ones)
        std::string recorded; ///< hashes of its buffers' bytes when it was recorded
        u32 extra = 0;        ///< bytes after the blocks: its buffers, then the texture's
        std::array<u32, 2> lengths{}; ///< of its buffers' copies
        u32 texture_bytes = 0;
        std::array<u32, 2> vertex_lengths{}; ///< of its vertex buffers' copies
        bool depth = false; ///< 16x16 floats of its depth buffer at the end
    };
    struct ProbeVertex {
        VAddr base;
        u64 size;
        vk::Buffer buffer;
        u64 offset;
        u64 hash; ///< of guest memory's bytes when the draw was recorded
        u32 how;  ///< Bound (or 9: near a mirror, OPT-004)
        std::array<u32, 4> head; ///< its first bytes then
    };
    std::vector<ProbeVertex> probe_vertices; ///< DIAG-170: the draw's vertex buffers
    std::string probe_bound;
    std::vector<std::pair<VAddr, u64>> probe_buffers; ///< DIAG-170: the draw's buffers
    std::string probe_bound_hashes;
    std::vector<DrawProbe> draw_probes;
    const Native::ImageEntry* probe_sampled = nullptr; ///< DIAG-169's match for this draw
    u32 probe_draw = 0;
    u64 probe_frame = 0;
    void ProbeDraw(const Targets& targets, const AmdGpu::Regs& regs);
    /// DIAG-173 (diagnosis): one frame's pixel history along a strip of rows of one target.
    struct StripProbe {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 tick;
        u32 draw;
        std::string what; ///< the draw's shaders and images
    };
    std::vector<StripProbe> strip_probes;
    u64 strip_frame = ~u64{0}; ///< the frame being recorded with strips
    u64 strip_written = 0;     ///< strips of that frame written out
    bool strip_screenshot = false;
    std::string strip_what;    ///< BindStages: the current draw's shaders and images
    void StripDraw(const Targets& targets);
    /// DIAG-178 (diagnosis): the work of one frame that writes or samples a watched address.
    std::string diag_what;
    u32 diag_lines = 0;
    static VAddr DiagWritesAt();
    bool DiagFrame() const;
    void DiagWrites(const Targets* targets, const DrawBindings& b);
    void StripDispatch(const DrawBindings& b);
    void StripImage(const Native::ImageEntry& target, bool dispatch);
    void StripFrameEnd();
    /// DIAG-175 (diagnosis): one texel of every layer of a dispatch's stored image, before and
    /// after it.
    struct DispatchProbe {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 tick;
        u32 layers;
        u32 mips;
        VAddr address;
        std::string what;
    };
    std::vector<DispatchProbe> dispatch_probes;
    void ProbeDispatch(const Shader::Info& stage, const DrawBindings& b, bool after);
    /// DIAG-179 (diagnosis): a traced R32F texture read back right after its sources were
    /// copied in (SHADGT_DIAG_REFRESH_READ=<width>x<height>).
    struct RefreshProbe {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 tick;
        u64 frame;
        std::string what;
    };
    std::vector<RefreshProbe> refresh_probes;
    void ProbeRefresh(const Native::ImageEntry& texture, const std::string& what);
    void ReadRefreshProbes();
    /// DIAG-211 (diagnosis): a watched shader's buffer bound from a region, as the GPU holds it
    /// at the draw, against guest memory when the draw was recorded.
    struct RegionCompare {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 tick;
        u64 frame;
        VAddr address;
        u64 size;
        u32 stride;
        std::vector<u8> cpu;
        std::string what;
        bool always = false; ///< indirect arguments: logged, the first draws' words too
    };
    std::vector<RegionCompare> region_compares;
    void CompareRegion(VAddr base, u64 size, u32 stride, vk::Buffer buffer, u64 offset,
                       u64 program, bool always = false);
    /// DIAG-211: a watched shader's flattened user data against what the regions it was read
    /// from hold at the draw (GPU-written constants the CPU walk could not see).
    void CompareFlatSources(const Shader::Info& stage);
    /// DIAG-212 (diagnosis): a target right before a given program first draws into it, and the
    /// frame's display picture, written out raw (where a glitch enters a frame).
    struct Capture {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 tick;
        u64 frame;
        std::string what;
        u32 width;
        u32 height;
        u32 format;
    };
    std::vector<Capture> captures;
    u64 capture_frame = ~u64{0};
    void CaptureImage(const Native::ImageEntry& entry, u64 at_frame, const std::string& what);
    void WriteCaptures();
    void ReadRegionCompares();
    /// DIAG-180 (diagnosis, SHADGT_DIAG_VOLUME=<hex address>): an RGBA16F volume read back every
    /// 300 frames, summarized per slice.
    std::unique_ptr<Native::Rhi::Buffer> volume_probe;
    u64 volume_tick = 0;
    u32 volume_width = 0, volume_height = 0, volume_depth = 0;
    void ProbeVolume();
    /// DIAG-182 (diagnosis, SHADGT_DIAG_STALE_SMALL=1): small textures in use whose guest bytes
    /// differ from what was last uploaded while nothing asks for an upload.
    void CheckSmallTextures();
    /// DIAG-184 (diagnosis, SHADGT_DIAG_PROGRAM_TEXTURES=<hex hash>): the small textures that
    /// program samples, and every 120 frames what memory holds there against what was uploaded.
    std::vector<Native::ImageEntry*> diag_program_textures;
    void NoteProgramTextures(u64 program, const DrawBindings& b);
    void ReportProgramTextures();
    /// DIAG-185 (diagnosis): writes over the DIAG-184 textures' memory.
    void NoteProgramTextureWrites(const Targets* targets, const DrawBindings& b);
    void NoteProgramTextureWrite(VAddr address, u64 size, const char* kind);
    u32 diag185_lines = 0;
    /// DIAG-187 (diagnosis, SHADGT_DIAG_WRITE_HISTORY=1): GPU writes, region events and CPU write
    /// faults in a ring; DIAG-184 prints those over each of its textures when it first sees it.
    struct WriteNote {
        VAddr begin = 0;
        u64 size = 0;
        u64 frame = 0;
        u64 program = 0;
        u32 kind = 0;
    };
    std::vector<WriteNote> write_history;
    std::vector<WriteNote> kept_history; ///< over SHADGT_DIAG_HISTORY_RANGES, from the start
    u64 write_history_count = 0;
    std::mutex write_history_mutex;
    u64 history_program = 0;
    void NoteHistory(VAddr begin, u64 size, u32 kind, u64 program);
    void PrintHistory(VAddr begin, u64 size);
    static const std::vector<std::pair<VAddr, VAddr>>& HistoryRanges();
    void WatchHistoryRanges();
    void ReadDispatchProbes();
    void ReadDrawProbes();
    std::array<double, 3> display_last_part{}; ///< FIX-182
    std::vector<u8> display_last_bytes;        ///< FIX-182
    u32 display_glitch_dumps = 0;              ///< FIX-182
    void ProbeDisplay(const Native::ImageEntry& entry);
    /// FIX-157: bytes of pictures kept past their idle time.
    u64 kept_bytes = 0;
    /// PERF-GTS-450: idle textures kept past their idle time. The registry is walked a few
    /// shards per frame; a full walk chooses the set again. Pointers are keys only.
    struct KeptTextureCandidate {
        const Native::ImageEntry* entry;
        u64 last_use;
        u64 size;
        VAddr address;
    };
    KeptTextureSet kept_texture_cache;
    std::vector<KeptTextureCandidate> kept_texture_scan;
    u32 kept_texture_shard = 0;
    u64 kept_texture_bytes = 0;
    /// FIX-GT7-153: bytes of circuit shadow maps kept past their idle time (a budget of their own).
    u64 kept_shadow_bytes = 0;
    std::vector<Native::ImageEntry*> writebacks;
    struct PendingLinearDownload;
    std::unordered_map<const Native::ImageEntry*, std::shared_ptr<PendingLinearDownload>> pending_linear_downloads;
    // Caller holds the renderer mutex; a mapping change cancels only overlapping plans.
    void CancelLinearDownloads(VAddr address, u64 size);
    /// PERF-GT7-044: the small pictures drawn this frame, written back when it ends.
    std::vector<Native::ImageEntry*> frame_writebacks;
    void QueueWriteback(const Native::ImageEntry* entry);
    void WritebackForCpu(const Native::ImageEntry* entry); ///< FIX-GT7-041
    bool SendWritebacksDue(); ///< FIX-GT7-040
    /// PERF-GT7-044: pictures waiting for the frame's end go back before work over their memory.
    void WritebacksBefore(VAddr address, u64 size);
    void WritebacksBefore(DrawBindings& b);
    bool writebacks_due = false; ///< some of them wait for the next global barrier
    std::vector<const Native::ImageEntry*> dump_entries; // NAT-116
    /// NAT-123: GPU-written images the dumped frame sampled, by texture key.
    std::vector<std::pair<std::string, const Native::ImageEntry*>> dump_textures;
    /// NAT-120: depth images by the address of their stencil plane (fills clear it there).
    std::unordered_map<VAddr, boost::container::small_vector<Native::ImageEntry*, 2>>
        stencil_owners;
    /// NAT-120: GPU work wrote guest memory (targets there get a pending rewrite).
    void GpuWrote(VAddr address, u64 size, const std::array<u32, 2>* pattern, bool exact);
    /// NAT-120: a target's pending rewrite, before it is used: a clear, or an upload.
    /// PERF-GT7-703: `copied_next`: RefreshSources follows for the same picture. True: a clear was left out since that
    /// copy overwrites all of it; pass it on to RefreshCleared.
    bool ApplyRewrite(Native::ImageEntry& entry, bool copied_next = false);
    bool NextCopyCovers(Native::ImageEntry& entry);
    void RefreshCleared(Native::ImageEntry& entry, bool skipped);
    /// PERF-GT7-702: one view for a depth target, whether the draw writes depth or only tests it.
    static bool OneDepthView();
    /// NAT-132: fills the picture with a 32-bit pattern on the GPU (rows != 0: only those rows
    /// of the first mip and layer); false when it can't (compressed, multisampled).
    /// FIX-SGT-072 (review): `out_of_memory` is set when only the pattern buffer was missing.
    bool FillImage(Native::ImageEntry& entry, u32 lo, u32 hi, u32 rows, u32 first_layers = 1,
                   bool* out_of_memory = nullptr);
    /// NAT-134: a device buffer holding the pattern (lo, hi, lo, hi...), at least `bytes` long.
    const Native::Rhi::Buffer* PatternBuffer(u32 lo, u32 hi, u64 bytes);
    /// FIX-GT7-123: a pattern's buffer and when it was last asked for (pattern_clock).
    struct FillPattern {
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 used = 0;
    };
    std::unordered_map<u64, FillPattern> fill_patterns;
    u64 pattern_clock = 0;
    u64 pattern_bytes = 0; ///< FIX-GT7-123: the kept buffers' bytes
    /// NAT-120: GT Sport's fill shader (cs 0x8aa6e00c): its pattern and range, from the
    /// arguments it reads from memory.
    void ReadFillShader(const Shader::Info& cs, DrawBindings& b);
    /// NAT-104: the picture was written now (in GPU order).
    /// `at` != 0: the version is that clock value (NAT-148: a rewrite applied late).
    void Written(const Native::ImageEntry* entry, u64 at = 0);
    /// FIX-208: as Written, for a draw into some mips and layers only (their versions).
    void WrittenRange(const Native::ImageEntry* entry, const DrawnRange& range);
    void WrittenSubresources(const Native::ImageEntry* entry, u64 at, const DrawnRange* range);
    /// FIX-208: the version of one subresource (the picture's when it keeps none of its own).
    static u64 SubVersion(Native::ImageEntry& entry, u32 mip, u32 layer);
    static bool SubVersionsOn();
    /// NAT-104: copies the newer pictures of the render targets a texture is made of into it.
    void RefreshSources(Native::ImageEntry& texture);
    void CheckAndRefreshSources(Native::ImageEntry& texture);
    /// FIX-212: a depth target and a colour target of its layout at its address (D16/R16,
    /// D32/R32) are one picture: the other's newer one is copied in before either is used
    /// (SHADGT_NATIVE_DEPTH_TWINS=0 off).
    void SyncDepthTwin(Native::ImageEntry& entry);
    /// PERF-GT7-734 (SHADGT_VR_SHADOW_TILE): the R16 picture holds only these tiles newer than its depth twin;
    /// the rest of it is old. Any other use of it first brings the depth picture up to date.
    struct ShadowTiles {
        const Native::ImageEntry* color = nullptr;
        Native::ImageEntry* depth = nullptr;
        u64 version = 0; ///< the R16 picture's after the last tile
        u32 uploads = 0;
        u32 count = 0;
        std::array<vk::Rect2D, 4> rects{};
    };
    std::array<ShadowTiles, 4> shadow_tiles{};
    bool tile_dispatch = false; ///< the dispatch being bound writes one tile and reads nothing of its target
    static int ShadowTileMode();
    Native::ImageEntry* DepthTwinOf(const Native::ImageEntry& entry, u32* candidates = nullptr);
    ShadowTiles* PendingTiles(const Native::ImageEntry& color);
    bool ShadowTileReady(const Native::ImageEntry& color);
    void NoteShadowTile(const Native::ImageEntry& color, const vk::Rect2D& rect);
    void CarryShadowTiles(Native::ImageEntry& depth, Native::ImageEntry& color, ShadowTiles& tiles);
    /// FIX-210: before a draw into a target that is mips or layers of a larger one (FIX-197),
    /// the subresources of the drawn view that the larger one holds newer pictures for are
    /// copied in (SHADGT_NATIVE_PART_SYNC=0 off).
    void SyncPartFromWholes(Native::ImageEntry& part, const DrawnRange& range);
    static bool PartSyncOn();
    /// FIX-207: textures made of targets made of targets (SHADGT_NATIVE_WHOLE_SOURCES=0 off), and
    /// the version of such a whole: that of its newest part.
    static bool WholeSourcesOn();
    static u64 WholeVersion(Native::ImageEntry& source);

    void ResolveDraw(const AmdGpu::Regs& regs);
    bool MetaClearDispatch(const Shader::Info& cs);
    void Report();

    /// OPT-010: a draw's bindings worked out on the game job thread that recorded it, before
    /// the command processor reaches it: BindStages' lookups (buffers bound from regions or
    /// guest memory, textures from existing pictures and their views, samplers) with nothing
    /// done that must happen in GPU order (no picture or region made, nothing copied, uploaded
    /// or rewritten; upload memory is filled later). The recorder takes it by the draw packet's
    /// address and uses it when it was made for the same pipeline and user data and no
    /// picture, region or mirror over what it binds was made or dropped since (and no memory
    /// unmapped); then it does the ordered part (pending rewrites, copies in, upload memory).
    struct PreparedDraw {
        const void* packet = nullptr;
        u32 epoch = 0;
        /// FEAT-SGT-022: the last binder job binding from this draw's bindings (0: none); the
        /// draw is given back only once that job has run.
        u64 binder_job = 0;
        const GraphicsPipeline* pipeline = nullptr;
        std::shared_ptr<const void> pipeline_keepalive;
        std::atomic<std::shared_ptr<void>> ahead_descriptor_lease;
        // Producer-only metadata, published by the existing prepared-draw shard.
        struct CpuProof {
            struct StageSchema { u64 identity{}; size_t count{}; size_t table_local{SIZE_MAX}; size_t table_upload{SIZE_MAX}; };
            std::array<StageSchema, Shader::MaxStageTypes - 1> stages{};
            const void* prepared_identity{}; const void* pipeline_identity{}; vk::PipelineLayout pipeline_layout{};
            const void* writes_data{}; size_t writes_size{}; const void* buffers_data{}; size_t buffers_size{}; const void* images_data{}; size_t images_size{};
            const void* vertex_identity{}; const void* vertex_buffers_data{}; size_t vertex_buffers_size{};
            bool descriptor_structure{},vertex_shape{},vertex_bindings{},vertex_pnext{};
            std::array<u64,2> image_seal_mask{}; u64 image_seal_infos{},image_seal_rows{},image_seal_epoch{}; const void* image_seal_owner{};
            std::array<const void*, Shader::Backend::MaxDescriptorSets> group_data{};
            std::array<size_t, Shader::Backend::MaxDescriptorSets> group_sizes{};
            size_t ordinary_writes{}, ordinary_buffers{}, ordinary_images{};
            u32 counts_push{}; bool counts_valid{};
            u32 push_index{}; const void* push_data{}; size_t push_size{}, push_buffer_first{}, push_buffer_count{};
            std::shared_ptr<void> push_snapshot;
        } cpu_proof;
        // Bounded producer action plan; capacity is retained when the draw is recycled.
        struct DescriptorAction {
            u32 upload_size{};
            u16 buffer_first{}, stage_local{};
            u8 range_hint{255}, region_hint{255};
            u8 stage_index{255};
            // 0: no matching upload, 1: unique matching upload, 2: use the original scan.
            u8 upload_match{2};
            bool is_buffer{};
        };
        static_assert(sizeof(DescriptorAction)==16);
        std::vector<DescriptorAction> descriptor_actions;
        // Factory-proven buffer prefix; any failed guard retains the original loop.
        bool buffer_prefix_sealed{}, buffer_prefix_clip{};
        const VideoCore::DirectMemory* buffer_prefix_direct{};
        u64 buffer_prefix_l1{}, buffer_prefix_zero{};
        boost::container::small_vector<std::pair<VAddr,VAddr>,4> buffer_prefix_ranges;

        std::array<u64, Shader::MaxStageTypes> stage_hashes{};
        u64 image_generation = 0;
        u64 buffer_seq = 0;
        u64 unmap_gen = 0;
        u64 sampler_drops = 0; ///< FIX-GTS-503
        DrawBindings bindings;
        // Private heap packet metadata; no NativeRenderer layout change.
        std::vector<Native::Parallel::SampledViewProof<vk::ImageView>> sampled_view_proofs;
        std::shared_ptr<Native::Parallel::ProofProducerContext> proof_context;
        u64 proof_mode_state{};
        struct RegionUse {
            Region* region;
            VAddr address;
            u64 size;
            bool operator==(const RegionUse& other) const { return region == other.region && address == other.address && size == other.size; }
        };
        boost::container::small_vector<RegionUse, 4> regions;
        std::vector<std::pair<VAddr, VAddr>> image_ranges;
        /// PERF-GTS-404: the own range (address and size) of every picture held in
        /// bindings.sampled and bindings.stored, as the registry logs it when it evicts one.
        std::vector<std::pair<VAddr, VAddr>> picture_ranges;
        /// PERF-GTS-405: the ranges of the mirrors held in `mirrors`.
        boost::container::small_vector<std::pair<VAddr, VAddr>, 4> mirror_ranges;
        std::vector<std::pair<VAddr, VAddr>> buffer_ranges;
        /// Upload memory (flattened user data, clip planes, D3 tables): bytes copied at commit
        /// into the list's upload memory, and the buffer info that binds them.
        struct Upload {
            u32 info = 0;
            u32 offset = 0;
            u32 size = 0;
            s32 flat_stage = -1; ///< >= 0: that stage's flattened user data, the recorder's
            /// PERF-GTS-377: where the job thread already copied the bytes in the ahead arena
            /// (NoAhead: not there; copied at commit as before).
            u64 ahead = ~u64{0};
        };
        std::vector<u8> upload_bytes;
        boost::container::small_vector<Upload, 4> uploads;
        u64 upload_receipt_incarnation = 0;
        u32 null_images = 0;
        /// OPT-011: vertex inputs and buffers and the index buffer (not for quad lists), as
        /// ResolveVertexBuffers and ResolveIndices work them out; the V#s they came from (a
        /// hash), the mirrors bound (copied in at commit) and the ranges read in place (mirror
        /// candidates, noted at commit).
        bool native_vertex_receipt = false, native_index_receipt = false;
        bool has_vertices = false;
        std::unique_ptr<VertexIndexState> vertex_index;
        u64 vertex_hash = 0;
        bool indexed = false;
        u32 index_offset = 0;
        VAddr index_address = 0;
        boost::container::small_vector<Mirror*, 4> mirrors;
        boost::container::small_vector<std::pair<VAddr, u64>, 4> in_place;
        /// OPT-012: the stages as the job thread matched them (what the command thread's
        /// selection would copy): the recorder installs them when the command thread didn't
        /// select (HasPrepared).
        struct StageCopy {
            bool present = false;
            VAddr pgm_base = 0;
            u32 num_user_data = 0;
            std::array<u32, 16> user_data{};
            std::vector<u32> flattened;
        };
        std::array<StageCopy, Shader::MaxStageTypes> stage_copies;
        struct SamplerOrigin { size_t slot{}; vk::Sampler handle{}; };
        boost::container::static_vector<SamplerOrigin,Shader::NUM_SAMPLERS*(Shader::MaxStageTypes-1)> sampler_origins;
        u64 sampler_origins_epoch{};
        bool sampler_origins_valid{true};
        /// PERF-GTS-392: given back without Reset; NewPrepared resets it on the thread that
        /// takes it (written and read under prepared_pool_mutex's ordering).
        bool reset_pending = false;
        /// PERF-GTS-398 (set by the recorder when the draw goes into a pass packet): how many
        /// handles had died by then, and the tick after which a set made for it may be reused.
        u64 late_dead_seq = 0, late_retire_tick = 0;
        /// PERF-GTS-403: sampled pictures the job thread did not find (they are made in GPU
        /// order): where their views go in bindings.images, and what the recorder looks them
        /// up and views them with at commit.
        struct MissingPicture {
            u32 first = 0;
            u32 constant_mip = 0;
            u8 bindings = 0;
            u8 fallback = 0;
            bool cube = false;
            VideoCore::ImageInfo info;
            VideoCore::ImageViewInfo view_info;
        };
        std::vector<MissingPicture> missing_pictures;
        void Reset();
    };
    /// OPT-010: the guest ranges whose region or mirror was made or dropped, by sequence number
    /// (written and checked by the recorder; job threads read the sequence before looking up).
    class ChangeLog {
    public:
        /// `mirror`: the range of a mirror made or dropped (PERF-GTS-405); else a region's.
        void Note(VAddr begin, VAddr end, bool mirror = false);
        /// PERF-GTS-405: as Untouched, for work that holds mirrors by pointer: a mirror made
        /// or dropped counts only when its range meets one of `held`, the ranges of the
        /// mirrors held. A region made or dropped over `ranges` counts as before.
        bool UntouchedHolding(u64 since, std::span<const std::pair<VAddr, VAddr>> ranges,
                              std::span<const std::pair<VAddr, VAddr>> held) const;
        /// Whether none of the ranges changed after `since` (false when the log no longer
        /// reaches back that far).
        bool Untouched(u64 since, std::span<const std::pair<VAddr, VAddr>> ranges) const;
        u64 Seq() const {
            return seq.load(std::memory_order_acquire);
        }

    private:
        struct Entry {
            u64 seq = 0;
            VAddr begin = 0;
            VAddr end = 0;
            bool mirror = false;
        };
        std::array<Entry, 1024> entries{};
        std::atomic<u64> seq{0};

    public:
        /// DIAG-GTS-401: why Untouched said no: a change over the ranges, or the log too short.
        mutable std::atomic<u64> no_changed{0}, no_lost{0};
    };
    ChangeLog buffer_log;
    /// PERF-GTS-405: whether no region or mirror the prepared draw depends on changed after
    /// `since` (SHADGT_PREPARED_MIRROR_EXACT=1: a mirror only when the draw holds it).
    bool PreparedBuffersUntouched(const PreparedDraw& p, u64 since) const;
    /// OPT-010: regions and mirrors are added and removed under it (exclusive); job threads
    /// look regions up under it (shared).
    std::shared_mutex buffer_map_mutex;
    struct PreparedShard {
        std::mutex mutex;
        /// PERF-SGT-034: a flat map (the node map's find and erase were about 2.5% of the GT7
        /// recorder with prepared draws, the command thread looks each draw up too).
        tsl::robin_map<const void*, PreparedDraw*, Common::PointerHash> draws;
    };
    std::array<PreparedShard, 64> prepared_shards;
    /// FIX-GTS-492: the command memory the game took back at the last end-of-pipe interrupts.
    Native::RetiredCommandMemory retired_commands;
    /// FIX-GTS-492: prepared draws dropped with their command memory, dropped by age (their
    /// job's commands never reached the command thread), publications refused (the walk ran
    /// after its frame ended, or a newer one was there), ones taken for another draw, and
    /// ones published over one still in the table (left by a job never decoded, or a second
    /// walk of the same commands).
    std::atomic<u64> prepared_retired{0}, prepared_aged{0}, prepared_refused{0},
        prepared_mismatched{0}, prepared_replaced{0};
    /// FIX-GTS-492: whether the prepared draw was made for the draw the registers describe
    /// (Native::PreparedStagesAreTheDraws).
    static bool PreparedIsForDraw(const PreparedDraw& p, const AmdGpu::Regs& regs);
    PreparedShard& ShardFor(const void* packet) {
        return prepared_shards[(reinterpret_cast<u64>(packet) * 0x9E3779B97F4A7C15ULL) >> 58];
    }
    std::mutex prepared_pool_mutex;
    std::vector<std::unique_ptr<PreparedDraw>> prepared_all;
    std::vector<PreparedDraw*> prepared_free;
    PreparedDraw* NewPrepared();
    void FreePrepared(PreparedDraw* draw);
    /// PERF-GTS-398: whether every set of the draw that is not pushed can be looked up late (a
    /// long-lived set with a complete key), and its keys are made for the pipeline.
    bool CanBindLate(const Pipeline& pipeline, DrawBindings& b);
    /// PERF-GTS-398: any thread that records the prepared draw: its sets from the long-lived
    /// table (made and written when not there), their dynamic buffer counts and offsets.
    void BindLate(PreparedDraw& p,
                  std::array<vk::DescriptorSet, Shader::Backend::MaxDescriptorSets>& sets,
                  std::array<u8, Shader::Backend::MaxDescriptorSets>& counts,
                  boost::container::static_vector<u32, 128>& offsets);
    static void BindLateThunk(void* owner, void* prepared,
                              std::array<vk::DescriptorSet, Shader::Backend::MaxDescriptorSets>& sets,
                              std::array<u8, Shader::Backend::MaxDescriptorSets>& counts,
                              boost::container::static_vector<u32, 128>& offsets);
    /// Prepared draws a pass packet points at: given back once the passes of the list have
    /// been recorded (Splice, after the coordinator was drained).
    std::vector<PreparedDraw*> late_bound_prepared;
    std::vector<PreparedDraw*> late_bound_done; ///< recorded: given back at the next draw
    /// FEAT-SGT-022 (recorder): prepared draws whose binds the binder still makes, and the
    /// prepared draw the current draw binds from.
    std::vector<PreparedDraw*> binder_held;
    PreparedDraw* binding_prepared = nullptr;
    void ReleaseBinderHeld();
    /// FIX-GTS-393: the recorder, for parallel recording: whether `info` (buffer info
    /// `info_index` of the prepared draw) binds bytes of the arena that hold until the GPU ran
    /// the list being recorded (their segments are marked for it again).
    bool AheadRetained(const PreparedDraw& p, size_t info_index,
                       const vk::DescriptorBufferInfo& info);
    /// The prepared draw for the packet, taken out of the table (none if there is none).
    PreparedDraw* TakePrepared(const void* packet);
    bool PrepareBuffers(const Shader::Info& stage, const AmdGpu::Regs& regs,
                        Shader::Backend::Bindings& binding, PreparedDraw& p);
    bool PrepareTextures(const Shader::Info& stage, const AmdGpu::Regs& regs,
                         Shader::Backend::Bindings& binding, PreparedDraw& p);
    bool PrepareVertices(PreparedDraw& p, const AmdGpu::Regs& regs,
                         const GraphicsPipeline& pipeline, const Shader::Info& vs,
                         bool is_indexed, u32 index_offset);
    /// A vertex or index range from a region, a mirror or guest memory read in place (none
    /// when it would need ordered work).
    std::optional<std::pair<vk::Buffer, u64>> JobVertexBuffer(VAddr address, u64 size,
                                                              PreparedDraw& p,
                                                              Mirror** mirror_out,
                                                              bool* native_receipt);
    bool CommitPreparedVertices(PreparedDraw& p, const GraphicsPipeline& pipeline,
                                const AmdGpu::Regs& regs, bool is_indexed, u32 index_offset,
                                bool quad_triangles, bool trusted);
    static u64 VertexHash(const GraphicsPipeline& pipeline, const Shader::Info& vs,
                          u32 step_rate_0, u32 step_rate_1);
    /// GuestBufferLookup's lookups without its side effects: none when it would make a region,
    /// gather or copy.
    std::optional<std::pair<vk::Buffer, u64>> JobGuestBuffer(VAddr address, u64 size, bool write,
                                                             PreparedDraw& p);
    /// Recorder: whether the prepared draw holds for the draw being recorded (its ordered part
    /// is then done).
    bool CommitPrepared(PreparedDraw& p, const GraphicsPipeline& pipeline,
                        const AmdGpu::Regs& regs, bool trusted);
    /// OPT-012: installs the prepared draw's stages for its pipeline (nullptr if they don't
    /// fit it).
    const GraphicsPipeline* InstallPrepared(PreparedDraw& p);
    static u64 StageHash(const Shader::Info& info);
    std::atomic<u64> shared_frame{0}; ///< OPT-010: `frame`, for job threads
    std::atomic<u32> recorder_epoch{0};
    struct PrepareStats {
        std::atomic<u64> made{0}, failed{0}, replaced{0}, stale{0}, ns{0};
        /// DIAG-GTS-401: why a job thread could not prepare a draw: 0 a buffer kind the
        /// recorder binds, 1 a buffer cut short, 2 a region that must grow, 3 a written buffer
        /// without a region, 4 a buffer not imported, 5 a composition texture, 6 a long array
        /// or the grass shader, 7 the depth stand-in not made yet, 8 a picture not made yet,
        /// 9 a storage picture that cannot be bound as one.
        std::array<std::atomic<u64>, 10> why{};
        std::atomic<u32> missing_logged{0};
        std::atomic<u64> left_missing{0}; ///< PERF-GTS-403: pictures left for the recorder
        /// DIAG-GTS-402: the pictures job threads did not find, by address: how often, the
        /// last size asked for, how many different sizes, and one program that asked.
        struct Missing {
            u64 count = 0, bytes = 0, program = 0;
            u32 width = 0, height = 0, layers = 0, levels = 0, sizes = 0, first_frame = 0;
            u32 last_frame = 0;
            bool depth = false;
        };
        std::mutex missing_mutex;
        std::unordered_map<u64, Missing> missing;
        /// DIAG-GTS-402 (the recorder): prepared draws turned down for their pictures, by
        /// where the change began.
        std::unordered_map<u64, u64> turned_down_at;
    } prepare_stats;

    Rasterizer& r;
    const bool in_place_storage_writes;
    std::unique_ptr<Native::Rhi::Device> device;
    std::shared_ptr<OneOffObserver> one_off_observer;
    std::unique_ptr<AsyncMirrorBuffer<Native::Rhi::Buffer>> mirror_preparation;
    std::unique_ptr<Native::Rhi::Fence> timeline;
    // FEAT-GT7-300
    std::unique_ptr<AsyncCompute> async;
    std::unique_ptr<Native::Rhi::Fence> async_timeline;
    bool in_async = false;
    bool async_same_queue = false; ///< PERF-GT7-342
    u64 async_wait = 0;   ///< graphics value the open compute list waits for
    u64 async_waited = 0; ///< the latest one a submitted list waits for
    std::array<u64, 32> async_after{}; ///< by guest queue: graphics value its work comes after
    struct {
        u64 submits, taken, pictures, region, writeback, after, fences, graphics_fences, ends,
            copies, held;
    } async_stats{};
    const char* async_why = ""; ///< why the last piece of work stayed with the graphics
    // PERF-GT7-318: the ring's frame now and the one before, with the graphics value that was being
    // recorded at their first work: all graphics work of earlier frames has that value or a lower one.
    std::array<std::pair<u64, u64>, 2> async_frames{};
    /// What the ring writes outside GT7's per-frame memory, and the last graphics value that used it.
    struct AsyncRange {
        VAddr begin, end;
        u64 used;
    };
    std::vector<AsyncRange> async_ranges;
    VAddr async_lowest = ~VAddr{0}, async_highest = 0;
    /// PERF-GT7-766: a bit for each 256 KB block of them (the block's number modulo 4096): most buffers a draw
    /// binds lie between the ranges, and each was compared with all 48.
    static constexpr u32 AsyncBlockShift = 18;
    std::array<u64, 64> async_blocks{};
    bool MayMeetAsync(VAddr address, u64 size) const {
        const u64 first = address >> AsyncBlockShift, last = (address + std::max<u64>(size, 1) - 1) >> AsyncBlockShift;
        if (last - first > 16) return true;
        for (u64 block = first; block <= last; ++block) {
            if ((async_blocks[(block >> 6) & 63] >> (block & 63)) & 1) return true;
        }
        return false;
    }
    void NoteGraphicsUse(VAddr address, u64 size) {
        if (address < async_highest && address + size > async_lowest && !in_async && MayMeetAsync(address, size)) {
            NoteGraphicsUseIn(address, size);
        }
    }
    void NoteGraphicsUseIn(VAddr address, u64 size);
    bool AsyncWriteOk(VAddr address, u64 size, u64& wait);
    bool AsyncPictureOk(const Shader::ImageResource& image, const Shader::Info& cs, u64& wait);
    /// What the graphics list copied from guest memory into regions, until the GPU is past it: the
    /// renderer's own work, which the guest's labels know nothing of.
    struct RegionCopy {
        u64 tick;
        VAddr begin, end;
    };
    std::vector<RegionCopy> async_region_copies;
    void NoteRegionCopy(VAddr begin, VAddr end);
    void StartAsync();
    Stream& BeginAsync();
    void SwapAsync(bool to_async);
    bool AsyncRangeOk(VAddr address, u64 size, u64& wait);
    bool AsyncShaderOk(const Shader::Info& cs, u64& wait);
    /// Around one dispatch or fill: recorded into the compute list where that is possible.
    class AsyncScope {
    public:
        AsyncScope(NativeRenderer& native, const Shader::Info* cs, VAddr address = 0, u64 size = 0);
        ~AsyncScope();
        AsyncScope(const AsyncScope&) = delete;
        AsyncScope& operator=(const AsyncScope&) = delete;

    private:
        NativeRenderer& native;
        u32 queue = 0;
        bool entered = false;
    };
    std::unique_ptr<Native::ImageRegistry> registry;
    std::unique_ptr<Native::Rhi::Buffer> gds;
    std::unique_ptr<Native::Rhi::Buffer> lds;
    std::unique_ptr<Native::Rhi::Buffer> lds_async; // PERF-GT7-318: the compute queue's
    /// FIX-SGT-314: the guest's occlusion queries, one Vulkan query and one 32-bit predicate
    /// word per slot of the book; `predicate` is the slot the next draws are predicated on.
    struct OcclusionPredication {
        static constexpr u32 Slots = 1024;
        OcclusionQueryBook book{Slots};
        vk::QueryPool pool{};
        std::unique_ptr<Native::Rhi::Buffer> words;
        std::vector<OcclusionQueryBook::Flush> flushes;
        std::vector<u32> resets; ///< PERF-GT7-351: queries copied without a wait, reset by the next flush
        u32 predicate = OcclusionQueryBook::NoSlot;
        bool inverted = false; ///< draws if nothing passed (GNM's action 0)
    };
    std::unique_ptr<OcclusionPredication> occlusion; ///< null: off or not supported
    void FlushOcclusion();
    /// FIX-SGT-314: around one issue of a draw: its Vulkan occlusion query when a guest query
    /// counts it, and conditional rendering when it is predicated.
    class OcclusionScope;
    std::unique_ptr<Native::Rhi::Image> composition_scratch;
    bool composition_scratch_initialized = false;

    Common::RecorderMutex mutex; ///< v0: the recorder thread records; flips may come from others (PERF-GT7-722)
    /// PERF-GTS-368: game threads waiting for `mutex` to change mappings; the recorder steps
    /// aside for them before its next draw or dispatch (it took the lock back first every time).
    std::atomic<u32> mapping_waiters{};
    void YieldToMappingChanges();
    struct SnapshotUploadMemo;
    static bool HudStreamOn();
    void BeginHudStream();
    void SpliceHudStream(u64 tick);
    void SpliceStream(Stream& s, u64 tick);
    /// DLSS-GT7-001: the open batch of HUD draws runs (main list first, then the HUD lists).
    void CloseHudBatch();
    static bool HudBatchOn();
    // PERF-SGT-468
    struct alignas(64) BufferBindMemo {
        u64 base = 0, key = 0, epoch = 0, cut = 0;
        vk::DescriptorBufferInfo info{};
        u32 adjust = 0;
        u32 frame_try = 0; // frame's low 31 bits; top bit: the full path tried a mirror
    };
    static constexpr u32 BindMemoSets = 256; // two ways each, 32 KB

    /// FEAT-SGT-022 step 1: what a recorder thread keeps for itself. The two recorder threads of
    /// the dual recorder each get one; until then there is one, so Ctx() is a plain member read.
    /// Lists and their memos (the streams), the snapshot upload memo, the per-draw bindings
    /// scratch, the buffer, texture and targets memos and GuestBuffer's out-parameters.
    struct RecordContext {
        RecordContext();
        ~RecordContext();
        Stream stream;
        /// GT7-UW: the HUD draws over white, recorded in a list of their own that runs right
        /// after the main one (which draws them over black): neither list switches between the
        /// two pictures, so consecutive HUD draws stay in one pass without barriers between them.
        Stream hud_stream;
        /// DLSS-GT7-001: in a frame left as the game draws it, the HUD draws over black, in a list
        /// of their own too (the main list then draws them into the display as the game does).
        Stream hud_black_stream;
        /// FEAT-GT7-300: the list for the compute queue, swapped with `stream` while it is
        /// recorded (AsyncScope), and its snapshot memo.
        Stream async_stream;
        std::unique_ptr<SnapshotUploadMemo> async_snapshot_memo;
        std::unique_ptr<SnapshotUploadMemo> snapshot_upload_memo;
        /// FEAT-SGT-022: the per-draw bindings scratch, one slot per draw whose binds the
        /// binder may still be making (one slot is used while the binder is off).
        static constexpr u32 BindingSlots = 96; ///< PERF-GT7-386, 415: with 8 the recorder waited 2 % of its time for the binder
        std::array<DrawBindings, BindingSlots> binding_slots;
        std::array<u64, BindingSlots> binding_jobs{}; ///< each slot's last binder job
        u32 binding_next = 0;
        std::unique_ptr<BufferBindMemo[]> bind_memos;
        std::array<BufferMemo, 16384> buffer_memos{}; ///< OPT-006: 2048 thrashed
        /// PERF-SGT-120: the frame before's GuestBuffer results in call order, this frame's so
        /// far, the next one expected, and a range's hash -> its place in order_last (~0u: none).
        std::vector<BufferMemo> order_last, order_now;
        size_t order_cursor = 0;
        std::vector<u32> order_index;
        std::array<TextureMemo, 16384> texture_memos{}; ///< OPT-006
        Native::SlotHistory<16384> texture_order;       ///< PERF-GT7-421
        Native::SlotHistory<16384> buffer_memo_order;   ///< PERF-GT7-423: of those not in order_last
        TargetsMemo targets_memo;
        Bound last_bound = Bound::InPlace;
        MemoKind memo_kind = MemoKind::None;
        Region* memo_region = nullptr;
        Mirror* memo_mirror = nullptr;
        Mirror* last_mirror = nullptr;
    };
    /// A plain member, not behind a pointer: Ctx() then compiles to what the members did (a
    /// unique_ptr adds a load on every access and keeps the members out of registers).
    RecordContext main_record_context;
    /// FEAT-SGT-022: the bindings scratch for the next draw or dispatch (a slot no binder job
    /// still reads).
    DrawBindings& NextBindings();
    /// FEAT-SGT-022: one PushBindings for the binder thread.
    struct BindJob {
        const Pipeline* pipeline = nullptr;
        vk::PipelineBindPoint bind_point{};
        DrawBindings* bindings = nullptr;
        BindPart* bind = nullptr;
        CmdBuf cmd{};
        BindInputs inputs{};
    };
    static void RunBindJob(void* owner, BindJob& job, CommandRing& ring);
    /// FEAT-SGT-022 (SHADGT_RECORDER_BINDER=1): the binder thread; null when off.
    std::unique_ptr<Native::RecorderBinder<BindJob>> binder;
    /// FEAT-SGT-022: waits until the binder made every bind handed to it (before the recorder
    /// changes what its jobs read: splices, stream swaps, evictions, dropped samplers).
    void DrainBinder() const {
        if (!binder) return;
        namespace OT = Native::OrderedTiming;
        const std::uint64_t from = OT::Enabled() ? OT::Ticks() : 0;
        binder->Drain();
        if (OT::Enabled()) {
            OT::NoteBinder(OT::BinderDrains);
            OT::NoteBinder(OT::BinderWaitTicks, OT::Ticks() - from);
        }
    }
    /// FEAT-SGT-022: 1 binder thread, 2 the same with a drain after every job (serial, to tell
    /// a wrong hand-off from a race), 0 off.
    int binder_mode = 0;
    RecordContext& Ctx() {
        return main_record_context;
    }
    static bool BufferOrderOn(); ///< PERF-SGT-120
    static u64 BufferOrderHash(const std::array<u64, 3>& key);
    void BufferOrderFrame(); ///< PERF-SGT-120: at the frame's end
    const RecordContext& Ctx() const {
        return main_record_context;
    }
    bool center_wide_menu = false;
    u64 frame = 0;
    u64 timing_tick = 0; ///< OPT-001
    u64 ui_draws = 0;
    u64 ui_resolves = 0;
    u64 smooth_ghost_draws = 0;
    /// NAT-142: guest memory the GPU reads or writes in place (64 KB pages, every 8th frame):
    /// vertex buffers, indices, read-only storage through the page table, other storage
    /// buffers read, storage buffers written; NAT-150: then what is bound from video memory
    /// instead (mirrors, regions).
    struct InPlace {
        std::array<PageCoverage, 7> pages;
        std::array<u64, 7> total{};
        u64 frames = 0;
        void Note(u32 kind, VAddr address, u64 size) {
#if !defined(NDEBUG)
            pages[kind].Add(address, size);
#endif
        }
    } in_place;
    bool InPlaceSampled() const {
#if !defined(NDEBUG)
        // PERF-GT7-001: collecting per-binding page coverage is opt-in.
        static const bool on = [] {
            const char* env = Common::DiagEnv("SHADGT_NATIVE_INPLACE_STATS");
            return env && env[0] == '1';
        }();
        return on && (frame & 7) == 0;
#else
        return false;
#endif
    }
    /// NAT-150: the counter for a binding of that kind, by what GuestBuffer bound.
    u32 BoundKind(u32 kind) const {
        return Ctx().last_bound == Bound::Mirror ? 5 : (Ctx().last_bound == Bound::Region ? 6 : kind);
    }

    std::mutex chunk_mutex;
    /// FIX-SGT-140: the frame RelieveDeviceMemory last waited in.
    std::atomic<u64> oom_relief_frame{~u64{0}};
    std::vector<Chunk> free_chunks;
    size_t free_chunks_low = 0; // FIX-GT7-046: the fewest free since the last trim
    Native::RetiredSnapshotPool<Native::Rhi::Buffer> snapshot_pool;
    Native::RetiredWritebackPlans retired_writeback_plans;
    PipelineOwnerRetirement retired_pipeline_owners;
    std::deque<Chunk> retiring_chunks;
    std::vector<vk::DescriptorPool> free_pools;
    std::deque<std::pair<u64, vk::DescriptorPool>> retiring_pools;
    /// PERF-GT7-422: parts of ended lists the binder may still be using (up to its job `seq`), and cleared
    /// ones for the lists to come. The recorder's thread only.
    struct LeftBindPart {
        std::unique_ptr<BindPart> part;
        u64 seq = 0;
        u64 tick = 0; ///< the pools may be reset once the GPU passed it
    };
    std::deque<LeftBindPart> left_bind_parts;
    std::vector<std::unique_ptr<BindPart>> spare_bind_parts;
    /// A list ends at `tick`: its descriptor pools retire, and the stream gets a clean part.
    void LeaveBindPart(Stream& s, u64 tick);
    void ReclaimBindPart(BindPart& part, u64 tick);

    std::mutex sampler_mutex;
    /// FIX-GT7-002: by the state the device sees; sampler_lookup by the raw S# (to that state).
    /// FIX-GTS-503: each with the sampler epoch it was last handed out in.
    struct SamplerEntry {
        std::unique_ptr<VideoCore::Sampler> sampler;
        u64 epoch = 0;
        std::array<u64, 2> state{}; ///< the state it was made from (for a stand-in)
        bool depth = false;
    };
    std::unordered_map<u64, SamplerEntry> samplers;
    /// FIX-GTS-503: straight to the entry (a table's elements stay where they are); the lines
    /// of a dropped entry go with it, in the same pass.
    std::unordered_map<u64, SamplerEntry*> sampler_lookup;
    /// FIX-GTS-503: with the table full of samplers in use, the sampler of the same kind (plain
    /// or compare, and then the same comparison) that reads most like the state asked for; with
    /// none of its kind, one made for it and kept apart, one a kind at most (sampler_mutex held).
    vk::Sampler StandInSampler(const AmdGpu::Sampler& state, AmdGpu::BorderColorBuffer border,
                               bool is_depth);
    std::array<std::unique_ptr<VideoCore::Sampler>, 9> spare_samplers;
    /// The stand-in a raw S# got, for the epoch it was chosen in (with the recycling on, two
    /// seconds at most: the state gets a sampler of its own as soon as there is room).
    struct StandInLine {
        vk::Sampler sampler;
        u64 epoch = 0;
    };
    std::unordered_map<u64, StandInLine> sampler_stand_in_lines;
    /// FIX-GTS-503: near the limit, the samplers not handed out for a whole epoch (two seconds
    /// or more) are dropped, and destroyed once the GPU passed the tick. The thread caches and
    /// MakeSampler's memo count for the epoch they were filled in only.
    std::atomic<u64> sampler_epoch{1};
    std::chrono::steady_clock::time_point sampler_epoch_start{};
    std::deque<std::pair<u64, std::unique_ptr<VideoCore::Sampler>>> retired_samplers;
    /// Samplers dropped in all: binding memos and prepared draws made before a drop are not
    /// used after it.
    std::atomic<u64> samplers_dropped{0};
    u64 samplers_made = 0;
    u64 sampler_stand_ins = 0;
    std::atomic<u64> samplers_refused{0}; ///< lookups of an S# with reserved bits
    std::array<u64, 4> sampler_report{}; ///< made, dropped, stand-ins, refused at the last report
    u32 SamplerLimit() const;
    void RecycleSamplers();
    void DestroyRetiredSamplers();
    /// FIX-GTS-503: one of these handles is a dropped sampler not yet destroyed.
    bool HoldsDroppedSampler(std::span<const u64> handles);

    std::mutex views_mutex;
    /// PERF-GT7-721: an insert moves the lists, so a reference to one ends with the lock.
    tsl::robin_map<const Native::ImageEntry*, std::vector<ViewRecord>, Common::PointerHash> views;
    /// PERF-SGT-021: the images of small textures in the game's per-frame memory, kept with
    /// their views when their texture goes and given to the next texture of the same shape.
    struct RecycledImage {
        std::unique_ptr<Native::Rhi::Image> image;
        std::vector<ViewRecord> records;
        u32 usage = 0;
        u64 features = 0;
    };
    std::mutex recycle_mutex; ///< taken after views_mutex when both are held
    std::unordered_map<u64, u64> recycle_keys; ///< image handle -> shape key
    /// shape key -> its free images, oldest first: taken in the order they came back, so the
    /// images of a shape go round in a fixed order (and those of several shapes in step).
    std::unordered_map<u64, std::deque<RecycledImage>> recycle_pool;
    u32 recycle_free = 0;
    /// image handle -> the views of an image taken from the pool, until its texture asks for one
    std::unordered_map<u64, std::vector<ViewRecord>> recycle_views;
    std::vector<const Native::ImageEntry*> recycle_live; ///< textures with such an image (views_mutex)
    u64 recycle_taken = 0, recycle_made = 0, recycle_pooled = 0, recycle_early = 0;
    /// NAT-108: views of evicted images, destroyed once the GPU passed the tick.
    std::deque<std::pair<u64, vk::UniqueImageView>> retired_views;
    void EvictImages();
    struct ReportBase {
        u64 uploads = 0, upload_bytes = 0, evicted = 0;
        std::array<u64, 3> stale{};
    } report_base;

    /// NAT-104: the write clock, and which version of its sources each subresource of a
    /// texture holds (by mip << 16 | layer).
    u64 write_clock = 0;
    /// PERF-GT7-721: a std map still: a refresh keeps its texture's entry while others are added.
    std::unordered_map<const Native::ImageEntry*, std::unordered_map<u32, u64, Common::AddressHash>, Common::PointerHash>
        held_versions;

    /// NAT-105: the pages native textures watch (each watched once in the page manager, which
    /// counts at most 255 watchers a page; many textures share pages).
    PageWatchTracker page_watches;
    // Serializes fill-journal publication with page-unwatch and CPU fault invalidation.
    std::mutex fill_watch_mutex;
    std::vector<std::pair<VAddr, VAddr>> fill_watched_ranges;

    /// CMASK / HTILE addresses the game cleared: the next pass into their target clears it.
    tsl::robin_set<VAddr, Common::AddressHash> cleared_meta; // PERF-GT7-721
    /// FIX-GT7-133: a 1x1 depth image at 1.0 that stands in for an empty T# sampled with a
    /// depth comparison (2D and 2D-array views), so that the sampler's border still applies.
    std::unique_ptr<Native::Rhi::Image> depth_stand_in;
    std::array<std::unique_ptr<Native::Rhi::ImageView>, 2> depth_stand_in_views;
    std::array<std::atomic<VkImageView>, 2> depth_stand_in_handles{};
    /// FIX-GT7-133: the stand-in's view (made, and the image cleared, on the recorder only when
    /// `may_create`); none when off or not made yet.
    vk::ImageView DepthStandIn(bool array, bool may_create);
    /// FIX-GT7-133: SHADGT_NATIVE_DEPTH_STAND_IN is not 0. A prepared draw that needs the stand-in
    /// before the recorder made it goes to the recorder.
    static bool DepthStandInOn();
    /// Color targets by their CMASK address, depth targets by their HTILE address (so a clear
    /// of the metadata can be told from a clear of a picture).
    tsl::robin_set<VAddr, Common::AddressHash> known_meta; // PERF-GT7-721

#ifndef NDEBUG
    u64 stats_reset_generation{};
#endif
    struct Stats {
#ifndef NDEBUG
        u64 snapshot_memo_hits = 0, snapshot_memo_misses = 0, snapshot_upload_bytes_saved = 0;
        u64 snapshot_direct_attempts = 0, snapshot_direct_hits = 0, snapshot_direct_faults = 0, snapshot_direct_bytes = 0;
#endif
        u64 rewrite_clears = 0, rewrite_uploads = 0, fill_shaders = 0; ///< NAT-120
        u64 rewrite_partial = 0; ///< NAT-124
        u64 pass_barriers = 0, passes_unblocked = 0; ///< NAT-140
        u64 region_refresh_pages = 0, region_refresh_ns = 0; ///< NAT-145
        u64 region_partial_pages = 0, region_partial_bytes = 0; ///< FIX-173
        u64 region_whole_pages = 0, region_writebacks = 0;       ///< FIX-194
        u64 region_writeback_bytes = 0, region_pages_forgotten = 0;
        u64 mirror_untrapped = 0;                               ///< FIX-176
        u64 mirror_checks = 0, mirror_check_differ = 0;         ///< FIX-179
        u64 reach_checks = 0, reach_past_sharp = 0, reach_past_mirror = 0; ///< FIX-181
        u64 guest_buffer_calls = 0, guest_buffer_ns = 0;     ///< NAT-145
        u64 rewrite_fills = 0;   ///< NAT-132
        u64 timed_draws = 0;     ///< OPT-001
        u64 vertex_near = 0;     ///< OPT-004
        u64 vertex_skipped = 0;  ///< OPT-005
        /// OPT-013..015: targets from the memo, sets bound again without a new one, sets
        /// written, pushed sets and push constants not pushed again, uploads reused.
        u64 targets_reused = 0, sets_reused = 0, sets_written = 0, pushes_skipped = 0,
            push_constants_skipped = 0, uploads_reused = 0;
        /// OPT-010: draws bound from a prepared draw, without one, and prepared draws not used:
        /// another pipeline, other user data, memory unmapped, pictures or buffers changed.
        u64 flat_upload_hits = 0, flat_upload_bytes_saved = 0, flat_upload_misses = 0;
        u64 flat_upload_bytes_hashed = 0, flat_upload_reference_bytes = 0, flat_upload_bytes_uploaded = 0;
        u64 descriptor_allocate_calls = 0, descriptor_reserve_hits = 0;
        u64 descriptor_async_updates = 0; ///< PERF-GTS-371
        /// DIAG-GTS-372: where the bindings and prepared-draw commits of timed draws spend time.
        std::array<uint64_t, 9> bind_phase_ns{};
        std::array<uint64_t, 8> commit_phase_ns{};
        uint64_t bind_phase_calls = 0, commit_phase_calls = 0;
        /// DIAG-GTS-379: the per-picture checks of a prepared draw's commit, by check.
        std::array<uint64_t, 7> image_check_ns{};
        uint64_t image_check_calls = 0, image_check_pictures = 0;
        /// DIAG-GTS-373: allocated graphics sets whose key, with buffer offsets left out, was
        /// seen before in the same list, in the same frame, or in the last 10 s.
        uint64_t reuse_diag_sets = 0, reuse_diag_exact = 0, reuse_diag_list = 0,
                 reuse_diag_frame = 0, reuse_diag_window = 0;
        uint64_t reuse_diag_serial = ~uint64_t{0}, reuse_diag_frame_number = ~uint64_t{0};
        std::unordered_set<uint64_t> reuse_diag_in_list, reuse_diag_in_frame, reuse_diag_in_window;
        /// DIAG-SGT-019: graphics sets by how their lookup went (not cacheable, no dynamic
        /// buffers, kept set found, kept set not found), and for the not found ones which
        /// kinds of key words differ from the nearest of the layout's last 64 new keys
        /// (bit 0 buffer, 1 offset, 2 range, 3 write header, 4 sampler, 5 view, 6 layout).
        std::array<uint64_t, 4> miss_diag_counts{};
        std::array<uint64_t, 128> miss_diag_by_kinds{};
        uint64_t miss_diag_first = 0, miss_diag_words = 0, miss_diag_remade = 0;
        uint64_t miss_diag_new_view_sets = 0, miss_diag_new_buffer_sets = 0;
        uint64_t miss_diag_new_range_sets = 0;
        std::string miss_diag_samples;
        uint32_t miss_diag_sampled = 0;
        /// Kept sets dropped for a destroyed view, buffer, or other handle.
        std::array<uint64_t, 3> miss_diag_drops{};
        /// What each view shows (by handle), and the not found sets by the view that differs.
        std::unordered_map<uint64_t, std::string> miss_diag_view_names;
        std::unordered_map<std::string, uint32_t> miss_diag_view_misses;
        /// Evicted pictures by kind, size and format, and all of them by address.
        std::unordered_map<std::string, uint32_t> miss_diag_evicted, miss_diag_evicted_at;
        struct MissDiagRecent {
            std::vector<std::vector<uint64_t>> keys;
            size_t next = 0;
        };
        std::unordered_map<uint64_t, MissDiagRecent> miss_diag_recent;
        std::unordered_set<uint64_t> miss_diag_keys, miss_diag_views, miss_diag_buffers_seen,
            miss_diag_ranges;
        u64 prepared_used = 0, prepared_missing = 0;
        std::array<u64, 5> prepared_rejected{};
        /// DIAG-GTS-401: prepared draws turned down for their pictures (log too short, a
        /// picture made, pictures evicted, a picture reused) and for their buffers (a
        /// range changed, log too short).
        u64 prepared_image_no[4]{}, prepared_buffer_no[2]{};
        u64 prepared_vertices = 0, prepared_vertices_rejected = 0; ///< OPT-011
        u64 prepared_installed = 0; ///< OPT-012: pipelines from a job thread's selection
        u64 prepared_pictures_made = 0; ///< PERF-GTS-403: missing pictures filled in at commit
        /// OPT-011: the record phase's parts: barrier choice, pass begin, dynamic state, vertex
        /// and index binds, pipeline bind, descriptors and push constants, the draw, write notes.
        std::array<u64, 8> record_ns{};
        u64 descriptor_reuses = 0, descriptor_allocations = 0;
        u64 texture_memo_hits = 0, texture_lookups = 0; ///< OPT-002
        u64 buffer_memo_hits = 0;                        ///< OPT-003
        /// DIAG-GTS-387: mirrors made over existing ones, the bytes those held, and the
        /// largest mirror made.
        u64 mirrors_regrown = 0, mirror_retaken_bytes = 0, mirror_largest = 0;
        u64 mirror_binds = 0, mirrors_made = 0, mirror_made_bytes = 0, mirrors_dropped = 0,
            mirror_cross_address_reuses = 0,
            mirrors_evicted = 0, mirror_over_budget = 0, mirror_refresh_pages = 0; ///< NAT-150
        u64 indirect_draws = 0, indirect_skipped = 0; ///< NAT-161: recorded, and not
        u64 one_off_waits = 0; ///< FIX-198: draws that waited for their new pipeline
        u64 one_off_exempt = 0; ///< PERF-GT7-023: draws into exempt pictures, skipped
        u64 one_off_budget_skips = 0; ///< FIX-GT7-102: skipped once the frame's budget was spent
        u64 one_off_race_skips = 0; ///< PERF-GTS-493: skipped in a race, never waited for
        u64 one_off_harmful_waits = 0; ///< FIX-GT7-121: waited whatever the budget
        u64 kept_shadow_waits = 0, kept_shadow_wait_ns = 0, kept_shadow_wait_max_ns = 0,
            kept_shadow_skips = 0; ///< FIX-GT7-153
        u64 writeback_befores = 0, precise_writebacks = 0; ///< FIX-203
        /// DIAG-188: a direct dispatch's recorder time by part (pipeline, bindings, images,
        /// barrier with write-backs, recording, notes), and the write-backs' share.
        std::array<u64, 6> dispatch_part_ns{};
        u64 writeback_ns = 0;
        /// DIAG-GT7-004: a direct dispatch's bindings part by piece (list begin, buffers,
        /// textures, FIX-203 copies before the work, fill shader read; the rest is the
        /// difference), its notes' region write-backs and GPU-write notes, and the region
        /// refreshes inside its bindings.
        std::array<u64, 5> dispatch_bind_ns{};
        std::array<u64, 2> dispatch_note_ns{};
        u64 dispatch_refresh_ns = 0;
        /// PERF-GT7-007: FIX-203 copies by bytes, and their buffers made and reused.
        u64 snapshot_bytes = 0, snapshots_made = 0, snapshots_reused = 0;
        u64 lists_ahead = 0; ///< PERF-GT7-008: lists begun while the recorder waited
        /// PERF-GT7-009: compute stages' image slots looked up, from the memo, and bindings.
        u64 compute_texture_lookups = 0, compute_texture_hits = 0, compute_texture_bindings = 0;
        u64 small_rewrites = 0; ///< FIX-202: small textures uploaded again after big writes
        u64 lds_emulated_draws = 0; // FIX-227
        /// PERF-GT7-060: FIX-227 draws whose reader pass waited for their run's barrier, runs
        /// by length (1, 2, 3-4, 5-8, 9-16, 17-32, 33+) and the longest, runs ended by another
        /// draw / the pass's end / the run's limit; draws that ran alone (switch off,
        /// not eligible), and the runs these would have made (nothing between them).
        u64 lds_batched = 0, lds_runs = 0, lds_run_max = 0;
        std::array<u64, 7> lds_run_lengths{};
        std::array<u64, 3> lds_run_ends{};
        u64 lds_alone = 0, lds_alone_runs = 0, lds_alone_run_max = 0;
        std::array<u64, 7> lds_alone_lengths{};
        u64 lds_alone_run = 0;                       ///< the current one's length
        std::array<u64, 4> lds_alone_marker{};       ///< barriers, passes, draws, dispatches after it
        u64 draws = 0, dispatches = 0, skipped = 0, no_pipeline = 0, passes = 0, barriers = 0,
            splices = 0, copied_reads = 0, copied_bytes = 0, unbound = 0, null_images = 0,
            fills = 0, copies = 0, meta_clears = 0, inline_writes = 0, source_copies = 0,
            draw_ns = 0, dispatch_ns = 0, gathers = 0, gathered_bytes = 0, writebacks = 0,
            region_binds = 0, regions_made = 0, region_refreshes = 0;
        /// Images bound empty: no address or format, not mapped for the GPU, format the
        /// device lacks, bad geometry, outside guest memory, FIX-081, no image made, nothing
        /// to read (FIX-GT7-184).
        std::array<u64, 8> null_reasons{};
        /// NAT-110: time in the draw's phases: pipeline, targets, buffers, textures, sources,
        /// vertices, prepare (inits and uploads), record.
        std::array<u64, 8> phase_ns{};
        std::atomic<u64> cpu_writes{0}; // NAT-105 (faults come from any thread)
    } stats;
    // Accessed only by paths holding the existing renderer mutex, including OnUnmap.
    struct MirrorDiagnostic {
        struct Example {u32 reason{};u64 requested_begin{},requested_end{},expanded_begin{},expanded_end{},generation{},granule{},age{};};
        std::array<u64,21> counts{};
        std::array<Example,16> examples{};
        u32 example_count{};
        std::array<u64, 3> source_outcomes{}; // missing, busy, invalid probe
        u64 warm_attempts{}, warm_queued{};
    } mirror_diagnostic;
#if !defined(NDEBUG)
    std::chrono::steady_clock::time_point last_report = std::chrono::steady_clock::now();
#else
    std::chrono::steady_clock::time_point last_report{};
#endif
    Native::PollStride report_poll{Native::ClockPollDraws()}; ///< PERF-SGT-337: Report's clock
    bool copy_literal_samplers = false;
};

} // namespace Vulkan
