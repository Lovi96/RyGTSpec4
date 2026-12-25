#include "video_core/renderer_vulkan/per_frame_shadow.h"
#include "common/read_once.h"
#include "shader_recompiler/gt7_map.h"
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
#include "video_core/renderer_vulkan/stage_contents.h"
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

#include "common/alignment.h"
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
#include "video_core/amdgpu/frame_turns.h"
#include "video_core/amdgpu/guest_dispatch.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_depth.h"
#include "video_core/amdgpu/regs_texture.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/renderer_vulkan/frame_copy.h"
#include "video_core/renderer_vulkan/second_queue.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h" // SO-010

namespace Vulkan {
class BindlessHeap; // FEAT-SGT-085
}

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
    /// PERF-GT7-837: an indexed draw known for the other eye's of the one before; false: nothing was done.
    bool JoinNext(u32 index_offset);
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
    /// PERF-SGT-496: and behind this value of the second queue, whose list has gone out.
    void AsyncAfterSide(u64 value);
    /// The guest queue whose job runs, if its work may go to the compute queue, else 0.
    u32 AsyncQueueNow() const;
    /// PERF-SGT-500: whose signals the running job's stand in line with: that queue's, or the depth grid's lane for its ring
    /// while it goes with the graphics; 0: only the graphics'.
    u32 AsyncOrderQueue() const;
    /// The compute value a fence of that queue waits for; 0: it waits for the graphics work.
    u64 AsyncFenceValue();
    AsyncCompute* Async() const {
        return async.get();
    }

    /// FIX-SGT-266: queues the CPU write-backs recorded so far to run once `tick` is done.
    void QueueCpuWritebacks(u64 tick);

    /// PERF-SGT-496: what the card's second queue has to signal before a signal of this one of the game's queues may go out
    /// (GuestDispatch::queue; 0: nothing).
    u64 SideOf(u32 guest_queue);
    /// PERF-SGT-496: whether a list for the second queue is being recorded.
    bool SideOpen() const {
        return Ctx().side.open;
    }
    /// PERF-SGT-496: another of the game's queues waited for a signal behind the second queue's `value`, which has not gone out
    /// yet: what the main queue gets from now on waits for it on the card. Between two jobs.
    void MainAfterSide(u64 value);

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
        std::array<vk::ImageView, Shader::Gt7Map::MaxPlanes> hud_map_coefficients{};
        std::array<std::array<u32, 4>, Shader::Gt7Map::MaxMaps> hud_map_rects{};
        /// GT7-UW: the frame's HUD is a race's (its moved pieces apply; not to menus).
        bool hud_race = false;
        bool pause_backdrop = false; // FIX-GT7-855: the dialog's blur is already in the scene.
        bool pause_overlay = false; // FIX-GT7-861: last plane pair holds the dialog, not a map.
        bool center_menu = false;
        /// DLSS-GT7-001: the frame's depth, motion vectors and jitter, when the game's temporal
        /// anti-aliasing pass was seen in it (RYGT_DLSS_TEMPORAL=1).
        std::optional<RytyUpscale::TemporalInputs> temporal;
        // Keep the views alive between FindDisplay and submission of the presenter's reads.
        std::array<std::shared_ptr<TemporalScratchImage>, 4 + Shader::Gt7Map::MaxPlanes> temporal_images{};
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
        /// FEAT-SGT-091: its device address (0: not asked yet) and its last known heap slot
        /// (0: none; good while the heap says the buffer owns it).
        u64 address = 0;
        u32 slot = 0;
    };

    /// FIX-208: the mips and layers a draw renders into (mips == 0: all of the picture).
    struct DrawnRange {
        u16 mip = 0;
        u16 mips = 0;
        u16 layer = 0;
        u16 layers = 0;
    };

    /// PERF-GT7-867: a level and face of a cube, bound in place of the small picture over its memory.
    struct CubePart {
        Native::ImageEntry* entry = nullptr;
        DrawnRange range{};
        vk::ImageView view{};
        s32 stored = -1; ///< its index in DrawBindings::stored (-1: only read)
    };

    /// What a draw renders into (the scheduler's RenderState, in the general layout).
    struct Targets {
        RenderState state{};
        std::array<const Native::ImageEntry*, 8> colors{};
        std::array<vk::Format, 8> color_formats{};
        std::array<DrawnRange, 8> color_ranges{}; ///< FIX-208
        const Native::ImageEntry* depth = nullptr;
        /// PERF-GT7-869: the target of one level that colors[0], the texture with that level, is drawn in place of.
        Native::ImageEntry* level = nullptr;
        // Members never stand behind RYGT_VR_DEV: it is set for some files only, and the class would differ between them.
        vk::ImageView level_view{}; ///< its own view, where the draw is made a second time to compare (CheckLevel)
        DrawnRange level_range{};
    };

    struct WritebackPlan;
    /// FEAT-SGT-094: what a pixel stage's bind took from besides its input: buffers, pictures made and
    /// changed, samplers, the border colours' address, GPU writes, pictures to be written back, the CPU's
    /// writes sorted into regions and mirrors.
    using PixelStamps = std::array<u64, 8>;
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
        /// FEAT-SGT-082 (bindless): each buffer's table row source, by buffers index: {base lo,
        /// base hi, size, 1} read in place through the page table, or {adjust, 0, 0, 2} bound.
        boost::container::static_vector<std::array<u32, 4>, Shader::NUM_BUFFERS> bindless_rows;
        /// FEAT-SGT-085 (bindless): the stage tables, their words written by the bind itself
        /// (writes, write_sets and bindless_rows then stay empty, but in the verify phase). Which
        /// way is chosen once, as the bind begins.
        bool direct_tables = false;
        bool verify_tables = false; ///< made both ways, compared at the push
        bool TablesOnly() const {
            return direct_tables && !verify_tables;
        }
        u32 table_sets = 0;                                             ///< the sets with a table
        std::array<u32, Shader::Backend::MaxDescriptorSets> table_next{}; ///< the next buffer row
        std::array<std::vector<u32>, Shader::Backend::MaxDescriptorSets> tables;
        /// Where a heap slot was written: word | set << 16 | kind << 24. By `buffers` index (0: the
        /// row has none) and by `images` index, there with the handle the slot is of: a picture
        /// swapped after the bind gets its own slot at the push.
        struct ImagePlace {
            u64 handle; ///< (no value of their own: UsePictureSet makes room for a set's and then fills it)
            u32 place;
        };
        boost::container::static_vector<u32, Shader::NUM_BUFFERS> buffer_places;
        boost::container::static_vector<ImagePlace, Shader::NUM_IMAGES> image_places;
        BindlessHeap* heap = nullptr;
        u64 slot_sequence = 0; ///< the heap's drop sequence before the first look-up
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
        bool joins_writeback = false; ///< PERF-GT7-833: no plan made, the open one of its round has all it writes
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
        boost::container::static_vector<CubePart, 8> cube_parts; ///< PERF-GT7-867: of `sampled` and `stored`
        mutable u64 noted_job = 0; ///< PERF-SGT-503: the job NoteJob left these for (0: bound anew since)
        /// FEAT-SGT-094: the pixel stage's part of all this, always the first of each list.
        struct Pixel {
            u64 run = 0; ///< SelectedStage::run (0: nothing to keep)
            const Shader::Info* stage = nullptr;
            u64 identity = 0;
            u64 job = 0;
            u64 frame = 0;
            PixelStamps stamps{};
            u32 buffers = 0, images = 0, sampled = 0;
            std::array<u8, 16> offsets{}; ///< its part of push.buf_offsets
            /// Where its table was uploaded: the list, and the push block's word.
            u64 list = 0;
            const Native::Rhi::CommandList* commands = nullptr;
            u64 table = 0;
            bool kept = false; ///< bound by the draw before
        } pixel;
        void Clear();
    };

    /// DIAG-GT7-001 (SHADGT_DIAG_GPU_TIME=1): what the GPU ran between two timestamps of a list.
    struct GpuSegment {
        u32 draws = 0, dispatches = 0, uploads = 0;
        u64 upload_bytes = 0;
        u64 max_groups = 0, max_groups_cs = 0; ///< the largest direct dispatch and its program
        u64 max_prims = 0, max_prims_ps = 0;   ///< the largest draw (indices x instances), its PS
        u32 width = 0, height = 0, layers = 0; ///< the target of that draw; of the last pass where there is none (FEAT-GT7-300)
        u32 opened = 0, closed = 0; ///< PERF-GT7-319: the lines of the barriers before and after it
        std::string note; ///< DIAG-GT7-749: what it held, in order (SHADGT_DIAG_GPU_FRAME=1)
    };
    /// DIAG-GT7-001: a list's timestamps (at its start, after each global barrier, at its end).
    struct GpuTiming {
        bool compute = false; ///< a list of the compute queue (DIAG-GT7-819)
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
        u32 vertex_layout = 0; ///< FEAT-SGT-090: input_bindings and attributes are this one (0: ?)
        vk::Buffer index_buffer{};
        u64 index_offset = 0;
        vk::IndexType index_type = vk::IndexType::eUint32;
        std::shared_ptr<WritebackPlan> open_writeback; ///< PERF-GT7-833: of the round's jobs so far, still to be recorded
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
        /// PERF-GT7-867: what a run of jobs of one program read and wrote of cubes since the barrier before the first of
        /// them (empty: no such run).
        boost::container::static_vector<CubePart, 48> cube_run;
        u64 resource_recording_serial = 0;
        /// PERF-SGT-447: where the command ring stood right after this list's last full barrier
        /// (~0: none yet in this list). Nothing recorded since: the next one has nothing to order.
        u64 full_barrier_mark = ~u64{0};
        const void* full_barrier_ring = nullptr; ///< the ring that mark is in
        /// PERF-GT7-860: clears and whole-picture copies recorded one straight after the other since a full barrier: which
        /// pictures they wrote and read, and where the ring stood after the last. The next one, of other pictures, needs no
        /// barrier of its own.
        struct FillRun {
            boost::container::static_vector<const Native::ImageEntry*, 32> written, read;
            u64 mark = ~u64{0};
            const void* ring = nullptr;
        } fills;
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
        /// PERF-GT7-869: textures that only draws of their levels wrote since the full barrier that began `epoch` of `written`.
        struct LevelRun {
            std::vector<const Native::ImageEntry*> entries;
            u64 epoch = 0;
        } level_run;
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
        /// FEAT-SGT-089: passes begun in this stream. Every barrier ends the pass, so while this
        /// stays the same, what the pass's draws noted (written, attach_dirty) is still noted.
        u64 pass_serial = 0;
        /// FEAT-SGT-089: the targets the last draw noted its writes of, and when: a draw with the
        /// same ones, with nothing written since, has nothing to look up, bring up to date or note.
        struct KeptPass {
            u64 registers = 0; ///< RegVersions::Targets of that draw (0: nothing kept)
            u64 frame = 0;
            u64 list = 0;      ///< serial
            u64 pass = 0;      ///< pass_serial
            u64 written = 0;   ///< image_epoch
            u64 memo = 0;      ///< TargetsMemo::serial
            const Native::ImageEntry* depth = nullptr;
            std::array<const Native::ImageEntry*, 8> colors{};
            std::array<DrawnRange, 8> color_ranges{};
        } kept_pass;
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
        std::array<std::shared_ptr<TemporalScratchImage>, Shader::Gt7Map::MaxPlanes> map_coefficients;
        std::array<vk::Rect2D, Shader::Gt7Map::MaxMaps> map_rects{};
        u32 map_count{};
        bool pq_display = false; // FIX-GT7-303: encoding of this HUD layer at record time.
        u64 map_frame = ~u64{0};
        u64 composite_frame = ~u64{0}; ///< the frame the scene was drawn in
        u64 hud_frame = ~u64{0};       ///< the frame HUD draws went to the layer in
        bool clear_pending = false;    ///< the next HUD draw clears both pictures first
        u64 race_frame = ~u64{0};      ///< the frame its HUD showed a race's maps
        u64 pause_backdrop_frame = ~u64{0};
        // FIX-GT7-861: the paused race and its dialog have different anchors.
        std::array<std::shared_ptr<TemporalScratchImage>, 2> dialog;
        u64 dialog_frame = ~u64{0};
        u64 dialog_retry_frame = 0;
        bool dialog_clear_pending = false;
        u32 scale = 1;                 ///< DLSS-GT7-001: the pictures' size over the display's
    };
    /// GT7-UW: small pictures drawn with a depth buffer, and the frame (a race HUD's track
    /// and course maps are drawn so every frame; menus' HUDs take none).
    std::unordered_map<VAddr, u64> hud_depth_drawn; ///< by address
    std::unordered_map<VAddr, HudLayer> hud_layers;
    // FIX-GT7-855: the guest reuses its blur scratch image for individual buttons too.
    VAddr pause_blur_address{};
    u64 pause_blur_frame = ~u64{0};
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
    static bool TemporalRetirementEnabled();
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
    /// FEAT-SGT-511: our pictures for a pass into the wet road's mirror, and what the passes left in them.
    struct SmoothMirrorPictures {
        std::unique_ptr<Native::Rhi::Image> color, depth;
        vk::UniqueImageView color_view, depth_view;
        vk::UniqueDescriptorSetLayout set_layout;
        vk::UniquePipelineLayout layout;
        vk::UniqueSampler sampler;
        vk::UniqueDescriptorSetLayout copy_set_layout;
        vk::UniquePipelineLayout copy_layout;
        vk::UniquePipeline copy; ///< a level from the one above it, softer than the game's
        vk::UniquePipeline seed; ///< copies the game's picture into every sample; made last
        VAddr color_address = 0, depth_address = 0; ///< whose contents they hold
        u64 color_frame = ~u64{0};
        u64 depth_fill = 0; ///< the write clock of the last fill of the game's depth they have followed
    } smooth_mirror;
    bool MakeSmoothMirror(u32 samples);
    void SeedSmoothMirror(vk::ImageView game);
    /// After a draw of the game's that made a level of the mirror: made anew, softer.
    void SoftenMirrorLevel(const Targets& targets, const DrawBindings& b, const GraphicsPipeline& pipeline) noexcept;
    /// The samples the draw's pass is to have, 0: the game's own.
    u16 PrepareSmoothMirror(Targets& targets, const GraphicsPipeline& pipeline) noexcept;
    void AttachSmoothMirror(const RenderState& state, vk::RenderingAttachmentInfo& color, vk::RenderingAttachmentInfo& depth,
                            vk::RenderingAttachmentInfo& stencil) noexcept;
    /// DIAG-GTS-451: Diagnostics builds count full barriers by the line that asked for them.
    /// PERF-GT7-860: the barrier before a clear of `to` or a copy of whole pictures into it, left out where the same list has
    /// recorded nothing but such work on other pictures since the last. FillRecorded() straight after the commands. True: there was one.
    bool BarrierForFill(Stream& s, const Native::ImageEntry* to, std::span<const Native::ImageEntry* const> from);
    static void FillRecorded(Stream& s);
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
    u64 region_writes_sorted = 0; ///< FEAT-SGT-094: times SortRegionWrites had any
    /// FIX-173: region pages as guest memory held them before the CPU's first write since they
    /// were last copied in (taken at the write fault; guarded by region_dirty_mutex).
    tsl::robin_map<VAddr, std::unique_ptr<std::array<u8, 4096>>, Common::AddressHash> page_snapshots; // PERF-GT7-721
    std::atomic<u64> snapshots_taken{0}; ///< PERF-SGT-473: raised with each, before its page opens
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
        std::vector<std::pair<VAddr, u64>> writes; ///< what its jobs write, while held (PERF-GT7-833)
        bool shader{};
    };
    bool PrepareRegionWriteback(WritebackPlan& plan,
        std::span<const std::pair<VAddr, u64>> writes, bool shader);
    bool PrepareRegionWritebackRange(WritebackPlan& plan,
        std::span<const std::pair<VAddr, u64>> writes, bool shader);
    void RecordRegionSnapshots(const std::shared_ptr<WritebackPlan>& plan);
    /// PERF-GT7-833: jobs of one round write the same tables: one snapshot before the first, one write-back after the last.
    void HoldWriteback(Stream& s, DrawBindings& b);
    bool hold_round = false; ///< the job being bound is one of the culling's
    bool all_pages_recent = false; ///< PERF-GT7-861 (RYGT_TEST_LIST_WRITEBACK)
    void CloseWriteback(Stream& s);
    void CloseHeldWritebacks(); ///< PERF-GT7-833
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
    /// PERF-GT7-853 (SHADGT_VR_LEND_COUNTERS=0: off): the particles' counters lie in the game's own memory, which its CPU reads them
    /// from. These jobs count there once or twice for each living particle, each time a trip over the bus: up to 2.5 ms for the
    /// 17 groups of 8f9bc4ac, and the game waits for the list. In a compute list they count in the card's memory, with a copy
    /// before and after.
    struct LentCounters {
        struct Job {
            u64 program, size;       ///< of the written buffer
            u64 counted, counted_size; ///< what it adds to; the rest is the game's
        };
        static constexpr std::array<Job, 7> Jobs{{{0x8f9bc4ac, 0x30, 8, 8}, {0x4d1d94cf, 0x30, 8, 8}, {0x7ec96f86, 0x30, 8, 8},
                                                  {0x67aa3f3c, 0x30, 8, 8}, {0xe91f7a6f, 0x30, 8, 8}, {0x29b93734, 0x30, 8, 8},
                                                  {0x27914ee1, 0x10, 0, 4}}}; ///< the last one: the rain
        static const Job* Find(u64 program, u64 size) {
            for (const Job& job : Jobs) {
                if (job.program == program && job.size == size) return &job;
            }
            return nullptr;
        }
        static constexpr u32 Slots = 64; ///< 256 bytes each
        static constexpr u32 MinGroups = 4; ///< fewer make fewer trips than the copies cost (SUGO in daylight: -2.0 % +-1.0 with one or two groups)
        const Job* job = nullptr;        ///< of the job being bound
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u32 next = 0;
        bool lent = false; ///< for the job being bound
        vk::Buffer guest;
        u64 guest_offset = 0, offset = 0;
    } lent_counters;
    std::optional<std::pair<vk::Buffer, u64>> LendCounters(VAddr base, const LentCounters::Job& job);
    void FetchCounters(Stream& s);
    void ReturnCounters(Stream& s);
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
        /// PERF-GT7-880: a bit for each page the card was given to read since the mirror was made (then each user looks it up anew). The
        /// threads that prepare draws set them too. The other pages came in with the slack or the widening (FIX-180, PERF-GTS-388).
        std::unique_ptr<std::atomic<u64>[]> asked;
        u32 extra_writes = 0;   ///< frames in a row in which the CPU wrote much again that nobody asked for
        u64 extra_frame = 0;    ///< the last of them
        u32 extra_granules = 0; ///< how many granules so far in frame `extra_seen`
        u64 extra_seen = 0;
        void Ask(VAddr address, u64 size) {
            if (!asked || size == 0) return;
            const u64 first = (address - begin) >> 12, last = (address + size - 1 - begin) >> 12;
            for (u64 word = first >> 6; word <= last >> 6; ++word) {
                u64 bits = ~u64{0};
                if (word == first >> 6) bits &= ~u64{0} << (first & 63);
                if (word == last >> 6) bits &= ~u64{0} >> (63 - (last & 63));
                if ((asked[word].load(std::memory_order_relaxed) & bits) != bits) asked[word].fetch_or(bits, std::memory_order_relaxed);
            }
        }
        bool Asked(VAddr page) const {
            const u64 at = (page - begin) >> 12;
            return !asked || asked[at >> 6].load(std::memory_order_relaxed) >> (at & 63) & 1;
        }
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
    std::unordered_map<u64, u64> card_mirror_writes; ///< FIX-GT7-831: granule -> frame the card wrote a mirror there
    std::unordered_map<u64, u64> narrow_granules; ///< PERF-GT7-880: granule -> frame; no mirror is widened over it
    static bool NarrowMirrors();
    bool NarrowOver(VAddr begin, VAddr end) const;
    VAddr CutSlack(VAddr end, VAddr with_slack) const;
    bool NarrowMirror(Mirror& mirror, VAddr from, VAddr to, bool again);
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
    void DropMirrorsCardWrites(VAddr address, u64 size); ///< FIX-GT7-831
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
    /// FEAT-SGT-084: by 64 KB of guest memory (hashed, 4096 slots, 32 KB), the buffer_generation
    /// a region or mirror change over it made. Stamped before buffer_generation moves on, so a
    /// bind that read the generation sees every stamp up to it; collisions only say "changed".
    std::array<std::atomic<u64>, 4096> buffer_stamps{};
    static constexpr u32 BufferStampShift = 16;
    static constexpr u64 BufferStampSlot(u64 granule) {
        return (granule * 0x9E3779B97F4A7C15ull) >> 52;
    }
    void StampBuffers(VAddr begin, VAddr end) {
        const u64 next = buffer_generation + 1;
        const u64 first = begin >> BufferStampShift;
        const u64 last = (std::max(end, begin + 1) - 1) >> BufferStampShift;
        if (last - first >= buffer_stamps.size()) {
            for (auto& stamp : buffer_stamps) stamp.store(next, std::memory_order_release);
        } else {
            for (u64 g = first; g <= last; ++g) {
                buffer_stamps[BufferStampSlot(g)].store(next, std::memory_order_release);
            }
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    /// 1: nothing over [begin, end) changed after since; 0: something may have; -1: over 16
    /// granules (not checked).
    int BuffersUntouched(u64 since, VAddr begin, VAddr end) const {
        const u64 first = begin >> BufferStampShift;
        const u64 last = (std::max(end, begin + 1) - 1) >> BufferStampShift;
        if (last - first >= 16) return -1;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        for (u64 g = first; g <= last; ++g) {
            if (buffer_stamps[BufferStampSlot(g)].load(std::memory_order_acquire) > since) return 0;
        }
        return 1;
    }
    /// OPT-003: what the last lookup can be remembered as (set by GuestBufferLookup).
    enum class MemoKind : u8 { None, Region, Mirror, InPlace };
    /// OPT-004: the mirror the last GuestBuffer bound from (none when it bound anything else).
    /// FIX-170 (diagnosis): SHADGT_NATIVE_SNAPSHOT_BELOW, 0 when off.
    static u64 SnapshotBelow();
    /// A copy of the range as it is now (NAT-106 zeros where the CPU can't read).
    std::optional<std::pair<vk::Buffer, u64>> SnapshotRange(VAddr address, u64 size);
    /// PERF-GT7-303: the video-memory copy of GT7's per-frame memory, when on and `address` is in it.
    PerFrameCopies* FrameShadow(VAddr address);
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
    /// FEAT-SGT-085: and the views' heap slots. Two cache lines, the first with all a hit checks
    /// (it was 120 bytes, over two or three; their sum was kept beside the two generations).
    template <u32 Views>
    struct alignas(64) TextureMemoOf {
        std::array<u64, 4> sharp{};
        u32 flags = 0;
        u32 slot_sequence = ~0u; ///< the drop sequence `slots` is of (its low half; odd: none)
        Native::ImageEntry* entry = nullptr;
        u64 registry_generation = 0; ///< PERF-GT7-047
        u64 unmap_generation = 0;
        std::array<vk::ImageView, Views> views{};
        std::array<u32, Views> slots{};
        VAddr range_begin = 0;
        VAddr range_end = 0;
        u64 Generation() const {
            return registry_generation + unmap_generation;
        }
    };
    using TextureMemo = TextureMemoOf<TextureMemoViews>;
    static_assert(sizeof(TextureMemo) == 128);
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
        u64 serial = 0; ///< FEAT-SGT-089: moves on as other targets are remembered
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
    /// FEAT-SGT-089: whether this draw's targets are the memo's as they are: the registers name the
    /// ones the last draw noted, nothing was written since and nothing waits to be done to them.
    bool PassIsKept(const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline);
    /// FEAT-SGT-094, 095 (vk_rasterizer_native_keep.cpp).
    PixelStamps PixelStampsNow(const AmdGpu::Regs& regs) const;
    bool KeepAllowed() const;
    /// Leaves the last draw's pixel stage in `b`, all else emptied: false when it can't stay.
    bool KeepPixel(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs, DrawBindings& b);
    /// Bindings for a draw: emptied, or with the pixel stage kept.
    void StartBindings(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs, DrawBindings& b,
                       bool may_keep);
    void CheckKeptPixel(const DrawBindings& b);
    /// Whether a draw was recorded as a repeat of the last one; Check: it could have been, and is to
    /// be recorded in full and compared.
    enum class Repeat : u8 { No, Done, Check };
    Repeat RepeatDraw(const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline,
                      const std::shared_ptr<const void>& owner, bool is_indexed, u32 index_offset);
    /// The same later in the draw: `targets` are still the noted ones and nothing was written.
    bool PassStillKept(const Targets& targets);
    /// Whether the noted writes of them stand for this draw's too.
    bool WritesAlreadyNoted(const Targets& targets);
    /// This draw's targets are noted: keeps them for the next one (whole: and nothing about them
    /// has to be done again at each draw).
    void KeepPass(const Targets& targets, bool whole);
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
    /// PERF-GT7-837: this job's draw comes right after `repeated`, nothing it was recorded from changed.
    bool FollowsRepeated(bool is_indexed, bool indirect);
    bool OcclusionIdle() const;
    struct IndirectBuffers;
    void CheckRepeat(const DrawBindings& b, const IndirectBuffers* arguments);
    const RepeatedDraw* repeating = nullptr; ///< BindBuffers takes unchanged buffers from it
    /// FIX-GT7-090: BindStages again when a region made while binding took in one an earlier
    /// binding of the same draw or dispatch was given (its writes would go to the old buffer).
    void BindStagesStable(std::span<const Shader::Info* const> stages, const AmdGpu::Regs& regs,
                          bool compute, DrawBindings& b);
    u64 stage_rebinds = 0;    ///< FIX-GT7-090: BindStages done again for that
    /// (the stage's buffers from `first` on, up to `last`)
    void BindBuffers(const Shader::Info& stage, const AmdGpu::Regs& regs, bool compute,
                     Shader::Backend::Bindings& binding, DrawBindings& b, u32 first = 0,
                     u32 last = ~0u);
    /// FEAT-SGT-091 to 093: a draw's stage's buffers from its plan and the areas they lie in, and
    /// those that can't be, one by one, by BindBuffers. False: nothing bound (no plan).
    bool BindPlannedBuffers(const Shader::Info& stage, const AmdGpu::Regs& regs,
                            Shader::Backend::Bindings& binding, DrawBindings& b);
    struct BufferPlan;
    struct BufferArea;
    struct BufferAreas;
    /// How one buffer is bound, before it is written down.
    struct PlannedBuffer {
        u32 mode = 0; ///< its row's: 0 nothing, 1 page table (start: guest address), 2 address, 3 slot
        u32 slot = 0;
        u64 handle = 0, start = 0, size = 0;
        u64 address = 0;          ///< (mode 2) the device address of `start`
        const u8* copy = nullptr; ///< copied into the list's upload memory, here
    };
    static BufferPlan& BufferPlanOf(BufferAreas& areas, const Shader::Info& stage);
    /// Moves on with everything an area is made of: regions, mirrors, mappings, imported views, the
    /// end of the per-frame memory. For open-ended reads (`open`) also with the host's pages, which go
    /// up to 30 ms after the game's unmap was told: that is where such a read ends.
    u64 AreaStamp(bool open = false) const;
    /// The area of a buffer whose size is known, made from the regions, mirrors and views as they are
    /// (null: it lies across the edge of one, or in listed memory a region or mirror is over).
    BufferArea* MakeArea(BufferAreas& areas, u32 kind, VAddr base, u64 size, u64 stamp, u16& index);
    /// Which open-ended reads end where one from `base` does: [base, last], and where.
    bool OpenEnd(VAddr base, VAddr& last, VAddr& end) const;
    /// After a full bind of an open-ended buffer. `stamp`: from before that bind.
    void LearnOpenArea(BufferAreas& areas, u32 kind, VAddr base, const PlannedBuffer& bound, u64 stamp);
    /// What a buffer writes into its set's table (at `entry`), the push block and the draw's lists.
    struct PlannedRow {
        std::array<u32, 4> words{};
        u32 place = 0, adjust = 0;
        vk::DescriptorBufferInfo info{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
    };
    static PlannedRow RowOf(const PlannedBuffer& planned, u32 entry, u32 set, u64 alignment);
    /// What the last buffer of `b` was bound as.
    PlannedBuffer LastBuffer(const DrawBindings& b, u32 set, u32 adjust) const;
    /// (`same_row`: the full bind wrote what RowOf the planned one gives)
    void CheckPlannedBuffer(BufferAreas& areas, DrawBindings& b, const Shader::Info& stage, u32 at,
                            const PlannedBuffer& planned, const PlannedBuffer& bound, VAddr base,
                            bool same_row, bool moved);
    /// Upload memory for `size` bytes, with its slot or address (null: it has no address).
    u8* PlaceUpload(DrawBindings& b, u64 size, u64 alignment, PlannedBuffer& out);
    u64 BufferAddress(DrawBindings& b, vk::Buffer buffer); ///< its device address (0: none)
    void BufferAreasFrame();
    void SetLean(bool on, bool check); ///< PERF-SGT-472: Common::g_lean, between two frames ///< at the frame's end: the counts, and the paired phase's turns
    /// FEAT-SGT-087: what BindTextures says of a bind that a record may be made of.
    struct PictureNote {
        /// Why the result may change though no picture over the bound ones does (MemoCounters: it
        /// may not).
        Native::MemoCounter unfit = Native::MemoCounters;
        bool quiet = true; ///< no picture found in its memo had anything pending
        u64 bound = 0;     ///< the stage's pictures that are in b.sampled now, a bit each
        u64 generation = 0, unmap_generation = 0, sampler_state = 0; ///< as the bind began
    };
    void BindTextures(const Shader::Info& stage, const AmdGpu::Regs& regs,
                      Shader::Backend::Bindings& binding, DrawBindings& b,
                      PictureNote* note = nullptr);
    /// PERF-SGT-456: a sampled picture with nothing pending (ask_layers false: but for the change
    /// check of a large layered texture, which marks what it finds).
    bool QuietPicture(Native::ImageEntry& entry, bool ask_layers = true);
    /// What a bind does for a sampled picture that is not quiet.
    void SettlePicture(Native::ImageEntry& entry);
    /// FEAT-SGT-087: a stage's pictures and samplers for a draw: from the record of an earlier bind
    /// of the same T#s and S#s when it still holds, else by BindTextures (and recorded).
    bool BindPictures(const Shader::Info& stage, const AmdGpu::Regs& regs,
                      Shader::Backend::Bindings& binding, DrawBindings& b); ///< from a record, or none?
    struct PicturePlan;
    struct PictureSet;
    struct PictureSets;
    struct PictureKey {
        u64 lo = 0, hi = 0;
    };
    bool BindPictureSet(const Shader::Info& stage, const AmdGpu::Regs& regs,
                        Shader::Backend::Bindings& binding, DrawBindings& b); ///< from a record?
    static PicturePlan& PicturePlanOf(PictureSets& sets, const Shader::Info& stage);
    /// The words of a stage's T#s and S#s into sets.words, each brought to one form: 0 when it can't.
    u32 PictureWords(PictureSets& sets, const PicturePlan& plan, const Shader::Info& stage) const;
    void NoteMissedSet(const PictureSets& sets, const PicturePlan& plan, const Shader::Info& stage,
                       u32 count, bool missed);
    u64 SamplerState() const; ///< what SamplerFor's answers depend on besides the S#
    bool PicturesHold(PictureSet& set);
    bool PictureSetHolds(PictureSet& set, const AmdGpu::Regs& regs, const DrawBindings& b);
    /// The stage's pictures that move (`moving`, a bit each), each from its memo, into sets.moves (keep: what was
    /// found of a memo is noted in it): false when one can't be had so.
    bool FindMoves(PictureSets& sets, u64 moving, const Shader::Info& stage, const DrawBindings& b, bool keep);
    /// PERF-SGT-490: the same by the command thread's number of them, which most stages of a frame share.
    bool KnownMoves(PictureSets& sets, const StageContents& contents, const Shader::Info& stage,
                    const DrawBindings& b);
    bool UsePictureSet(PictureSet& set, const PictureSets& sets, const Shader::Info& stage,
                       const AmdGpu::Regs& regs, DrawBindings& b);
    void NotePictureSetUse(PictureSet& set) const;
    /// Where the bind being recorded began in b.images, b.sampled and its table.
    struct PictureStart {
        size_t image = 0, sampled = 0, word = 0;
    };
    /// After a full bind: which of the stage's pictures move, learnt over some frames (true: that
    /// changed, and so did the keys of its records).
    bool LearnMoves(PictureSets& sets, PicturePlan& plan, const PictureNote& note,
                    const DrawBindings& b, const PictureStart& from);
    void RecordPictureSet(PictureSets& sets, PictureSet* set, const PictureKey& key,
                          const PicturePlan& plan, const PictureNote& note, const Shader::Info& stage,
                          const AmdGpu::Regs& regs, const DrawBindings& b, const PictureStart& from);
    void VerifyPictureSet(const PictureSet& set, const PictureSets& sets, bool quiet,
                          const PictureNote& note, const Shader::Info& stage, const DrawBindings& b,
                          const PictureStart& from);
    /// Records the draw's push constants and descriptor binds; with the binder on
    /// (FEAT-SGT-022), hands them to the binder thread and records a placeholder for them.
    /// FEAT-SGT-082 (SHADGT_BINDLESS=1): a draw's stage tables and the heap, in place of sets.
    void PushBindless(const Pipeline& pipeline, vk::PipelineBindPoint bind_point, DrawBindings& b);
    /// FEAT-SGT-085: before the stages bind: whether they write the tables themselves, and the
    /// tables' first words made ready.
    void BeginTables(std::span<const Shader::Info* const> stages, DrawBindings& b);
    /// The next buffer's row (`row` as bindless_rows holds it) in its set's table.
    void TableBuffer(DrawBindings& b, u32 set, const std::array<u32, 4>& row,
                     const vk::DescriptorBufferInfo& info);
    /// The slot words of b.images from `first` on (`slots`: known already, else looked up).
    void TablePictures(DrawBindings& b, u32 set, u32 kind, u32 first, const u32* slots);
    /// A view's, sampler's or buffer's heap slot (0: none, or the heap is full).
    u32 HeapSlot(BindlessHeap& heap, u64 handle, u32 kind);
    u64 SettleHeap(BindlessHeap& heap);
    /// At the push: the slots looked up again when a handle was dropped since the bind, or a
    /// picture was swapped after it (true).
    bool SettleTables(DrawBindings& b);
    void VerifyTables(const DrawBindings& b, std::span<const std::vector<u32>> built, u32 used);
    /// The tables into the list's upload memory, their places into the push block.
    bool UploadTables(DrawBindings& b, std::span<const std::vector<u32>> tables, u32 used);
    /// DIAG-SGT-085 (verify phase): which slots of the draw `key` moved since the frame before.
    void NoteChangedSlots(const DrawBindings& b, std::span<const Shader::Info* const> stages, u64 key);
    std::once_flag bindless_pages_once;
    std::unique_ptr<Native::Rhi::Buffer> bindless_pages; ///< zero page, then the sink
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
    /// FEAT-SGT-090: what a draw's vertex and index buffers are found by: its V#s as the game
    /// stored them (their hash), the pipeline that reads them, and its indices.
    struct VertexKey {
        u64 lo = 0, hi = 0;
        u64 index = 0; ///< the indices' address, and their kind << 56 (0 none, 1 16-bit, 2 32-bit)
        u32 index_count = 0;
        u32 pipeline = 0;
        bool operator==(const VertexKey&) const = default;
    };
    /// A region or mirror a record binds from, and the part of it the draw's attributes (or
    /// indices) lie in.
    struct VertexSource {
        vk::Buffer buffer{};
        VAddr zero = 0;        ///< the guest address at the buffer's offset 0
        void* owner = nullptr; ///< the Region, or the Mirror | 1
        u32 hull = 0;          ///< from zero
        u32 hull_size = 0;
        VAddr Begin() const { return zero + hull; }
        VAddr End() const { return zero + hull + hull_size; }
        Region* RegionOf() const {
            return (reinterpret_cast<uintptr_t>(owner) & 1) ? nullptr : static_cast<Region*>(owner);
        }
        Mirror* MirrorOf() const {
            const auto bits = reinterpret_cast<uintptr_t>(owner);
            return (bits & 1) ? reinterpret_cast<Mirror*>(bits & ~uintptr_t{1}) : nullptr;
        }
    };
    /// FEAT-SGT-090: a draw's vertex and index buffers. Good for as long as a buffer memo is: no
    /// region or mirror over them made or dropped, nothing unmapped, no page of theirs to copy in.
    /// The first cache line is all a draw reads to find it, the second its first two sources.
    struct alignas(64) VertexRecord {
        static constexpr u32 MaxSources = 4;
        static constexpr u32 NullSource = 7;
        static constexpr u32 MaxAttributes = 21; ///< three bits each in source_map
        VertexKey key{};
        u64 epoch = 0; ///< the buffer_generation it was last known good at
        u64 cut = 0;   ///< VertexCut
        u64 source_map = 0;
        u32 layout = 0; ///< number of its VertexLayout
        u8 attributes = 0, sources = 0;
        u8 index_source = NullSource;
        bool fetch_offsets = false; ///< an attribute adds an offset to its V#'s address
        std::array<VertexSource, MaxSources> source{};
    };
    static_assert(sizeof(VertexRecord) == 192);
    struct VertexLayout {
        std::vector<vk::VertexInputAttributeDescription2EXT> attributes;
        std::vector<vk::VertexInputBindingDescription2EXT> bindings;
    };
    /// A recorder's records, read in the order of the last frame's draws.
    struct VertexRecords {
        static constexpr u32 Count = 8192;
        static constexpr u32 IndexSlots = Count * 2;
        static constexpr u32 None = ~0u;
        static constexpr size_t MaxOrder = 32768; ///< draws of a frame whose order is kept
        std::unique_ptr<VertexRecord[]> pool = std::make_unique<VertexRecord[]>(Count);
        /// PERF-GT7-907: draws no record can be made for (listed memory, read in place): not tried again for a while.
        struct Refused {
            u64 mixed = 0, until = 0;
        };
        std::array<Refused, 4096> refused{};
        /// The records of the last frame's draws and of this one's so far: tag << 32 | number.
        std::vector<u64> order_last, order_now;
        size_t cursor = 0; ///< the next in order_last
        std::vector<u32> index = std::vector<u32>(IndexSlots, None); ///< by VertexKey (hashed)
        std::vector<u32> used = std::vector<u32>(Count, 0);          ///< frame of the last use
        std::vector<u32> place = std::vector<u32>(Count, None);      ///< first one in order_last
        u32 made = 0, hand = 0;
        std::vector<std::unique_ptr<VertexLayout>> layouts; ///< number - 1
        tsl::robin_map<u64, u32> layout_numbers;            ///< by hash
        /// The draw being recorded: its V#s (read here into raw, or the command thread's), their addresses (on a match),
        /// its key.
        std::array<AmdGpu::Buffer, 32> raw{};
        const AmdGpu::Buffer* sharps = raw.data(); ///< PERF-SGT-491
        u32 given_turn = 0; ///< one draw of 256 has the given ones compared
        std::array<VAddr, 32> bases{};
        VertexKey key{};
        u64 mixed = 0;        ///< the key's hash: tag << 32 | slot of index
        u32 count = 0;        ///< V#s
        u32 stale = None;     ///< its record, which no longer holds
        bool key_known = false;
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
                              VertexIndexState& v, const AmdGpu::Buffer* raw = nullptr);
    /// FEAT-SGT-090: the draw's record, if it has one that still holds; v then has the indices, and
    /// its arrays are not filled (FillVertexState). Otherwise null, and MakeVertexRecord makes one
    /// of what the full lookup found.
    const VertexRecord* FindVertexRecord(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs,
                                         bool is_indexed, u32 index_offset, VertexIndexState& v);
    void MakeVertexRecord(const GraphicsPipeline& pipeline, const VertexIndexState& v);
    void FillVertexState(const VertexRecord& record, VertexIndexState& v);
    /// RecordVertexIndex from a record (the one FindVertexRecord gave this draw).
    void BindVertexRecord(const VertexRecord& record, const VertexIndexState& indices);
    void RecordIndexBuffer(const VertexIndexState& v, bool known);
    /// The V#s FindVertexRecord read for this draw (null: none).
    const AmdGpu::Buffer* RawVertexSharps();
    bool OwnsSource(VertexSource& source); ///< finds a source's region or mirror
    u64 VertexCut() const;
    u32 VertexLayoutNumber(const VertexIndexState& v);
    void VertexRecordsFrame(); ///< at the frame's end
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
    void VerifyNotedWrites(const Targets& targets); ///< FEAT-SGT-089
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
    /// Whether it is queued (not one the game's CPU never reads).
    bool QueueWriteback(const Native::ImageEntry* entry);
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
    /// PERF-GT7-867: the cube's level and face over the memory of `part`, the small picture a T# resolved to, ready to be
    /// bound in its place and noted in b.cube_parts; none: the small picture is bound, as before.
    std::optional<CubePart> CubePartOf(Native::ImageEntry& part, const AmdGpu::Image& tsharp,
                                       const Shader::ImageResource& desc, u32 num_bindings, DrawBindings& b);
    void LeaveCube(Native::ImageEntry& part);
    /// PERF-GT7-869: a draw into the target of one level of a larger texture goes into that level; where anything does not
    /// match, `targets` stay as they are.
    void DrawLevelInPlace(Targets& targets, const DrawBindings& b, u64 program);
    /// PERF-GT7-870: a draw over all of a corner of its target goes into the texture of just that size at the target's address.
    /// True: the draw leaves nothing of what was there (in that texture, or in the target where it covers it whole).
    bool DrawCornerInPlace(Targets& targets, const DrawBindings& b, const AmdGpu::Regs& regs, const Shader::Info* fs);
#ifdef RYGT_VR_DEV
    void CheckLevel(const Targets& targets, u64 program);
    void CheckCubeJob(const ComputePipeline& pipeline, const AmdGpu::Regs& regs, std::span<const CubePart> parts,
                      u32 x, u32 y, u32 z);
#endif
    bool cube_plain = false; ///< the job being bound is CheckCubeJob's second one

    void ResolveDraw(const AmdGpu::Regs& regs);
    bool MetaClearDispatch(const Shader::Info& cs);
    /// PERF-GT7-872: the draw lays spray over the picture, and surely none was drawn: it would leave every pixel out.
    bool NothingSprayed(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs);
    /// PERF-GT7-871: tells the sharp view what the constants of the full-screen step about to be drawn are.
    void NoteStepConstants(const GraphicsPipeline& pipeline, const DrawBindings& b, const CmdBuf& cmdbuf);
#ifdef RYGT_VR_DEV
    void CheckNoSpray(Native::ImageEntry& entry);
#endif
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
        /// FEAT-SGT-083: a retained draw (kept by its identity tag across frames, never put in
        /// the shards): the tag, the frame it last drew, the sampler border colour base it was
        /// worked out with, and its images and push block as committed (RecordDraw changes both
        /// in place: feedback layouts, depth snapshots, sample locations).
        u64 retained_tag = 0;
        u64 retained_frame = 0;
        u64 retained_border = 0;
        /// What its in-place buffer answers also stood on, as PERF-SGT-457's memo has it: the
        /// imported views' epoch and the end of the game's per-frame memory (the cuts).
        u64 retained_views = 0;
        u64 retained_cut = 0;
        boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES> retained_images;
        Shader::PushData retained_push{};
        /// FEAT-SGT-083: its stage tables and flattened user data in kept memory (blocks of
        /// the retained arena, ~0u: none), where the push block points (a stage set's window
        /// slot and offset), the table words and flat bytes written there, and the heap's drop
        /// sequence its slots were looked up at. A table a list read is never written again: a
        /// change makes a new block, and the old one goes once the GPU ran that list.
        u32 kept_tables = ~0u;
        u32 kept_flats = ~0u;
        u32 kept_sets = 0;
        std::array<u64, Shader::Backend::MaxDescriptorSets> kept_places{};
        std::vector<u32> kept_words;
        std::vector<u8> kept_flat;
        u64 kept_drop = ~u64{0};
        std::array<u64, 3> kept_inputs{}; ///< what the tables were built from: buffers, rows, images
        /// FEAT-SGT-083: where the buffer part of its bindings ends (writes, sets: PrepareBuffers
        /// runs before PrepareTextures), its vertex ranges, and each stage's sharps without the
        /// buffers' addresses: a draw whose buffers moved has only that part done again.
        u32 buffer_writes_mark = 0, buffer_sets_mark = 0;
        std::vector<std::pair<VAddr, VAddr>> retained_vertex_ranges;
        std::array<u64, Shader::MaxStageTypes> retained_shapes{};
        bool kept_flat_same = false; ///< this draw's flattened user data are kept_flat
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
    /// FEAT-SGT-083 (M2, SHADGT_RETAINED_DRAWS=1): the recorder's retained draws, a native
    /// game's draw list. A draw with an identity tag (FEAT-SGT-079/080) keeps its bindings as a
    /// prepared draw the recorder made itself; the same tag's next draw commits it (the checks
    /// and the ordered part of OPT-010) instead of binding again. Recorder only, under mutex.
    struct RetainedDraws {
        tsl::robin_map<u64, PreparedDraw*> by_tag;
        u64 swept_frame = 0;
        /// 0 hits, 1 made, 2 not made (the prepare refused), 3 refused to keep (writes,
        /// uploads not from user data), 4 commit turned down, 5 vertices turned down, 6 other
        /// pipeline, 7 border colour, 8 dropped unused, 9 no tag, 10..17 the commit's reasons;
        /// SHADGT_RETAINED_VERIFY=1: 18 hits checked, 19 full bind failed, 20 buffers, 21
        /// images, 22 table rows or push offsets, 23 pictures differed, 27 vertices differed;
        /// 24 dropped for the imported views' epoch, 25 for the per-frame cut, 26 not made
        /// (backing off after commits turned down in a row).
        /// 28 kept tables bound as they were, 29 tables built and kept, 30 built for the list
        /// only, 31 kept tables that differed from tables built again (verify), 32 buffers
        /// moved and done again, 33 doing them again refused, 34 sharps other than buffer
        /// addresses changed.
        /// M3: 35 draws bound from a retained draw, 36 retained draws made, 37/38 texture
        /// slots answered by the record as it was / checked again or taken from the shared
        /// memo, 39/40 the same for buffer slots, 41 dropped unused, 42 verified, 43 verify
        /// differed, 44 texture slots looked up in full, 45 buffer slots bound the full way,
        /// 46 verify: a buffer bound elsewhere.
        std::array<u64, 47> counts{};
        /// Recorder time (ns) and draws: 0 retained hits, 1 draws binding in full; the commit
        /// or bind, and PushBindless.
        std::array<u64, 2> bind_ns{}, push_ns{}, timed{};
        std::array<u64, 11> refused_why{}; ///< FillPrepared's no, by its reason
        std::array<u64, 7> kept_miss{};    ///< kept tables not bound: why
        std::chrono::steady_clock::time_point since{};
        /// By key (tag and pipeline): commits turned down in a row, and the frame before
        /// which no retained draw is made for it again.
        tsl::robin_map<u64, std::pair<u32, u64>> backoff;
    };
    /// The lookups of PrepareJobDraw into p (false: some binding needs the recorder).
    bool FillPrepared(PreparedDraw& p, const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline,
                      std::span<const Shader::Info* const> stages, bool is_indexed,
                      u32 index_offset);
    /// SHADGT_RETAINED_VERIFY=1: the full bind beside a hit's committed bindings, compared.
    void VerifyRetained(const PreparedDraw& kept, const AmdGpu::Regs& regs,
                        const GraphicsPipeline& pipeline, bool is_indexed, u32 index_offset,
                        bool vertices_committed);
    RetainedDraws retained;
    /// FEAT-SGT-083: kept memory for retained draws' tables and flattened user data: 1 MB
    /// upload pages, each with a window slot every 32 KB for good, cut into blocks of 256 B to
    /// 32 KB. A block given back is free once the GPU ran the list open then.
    struct RetainedArena {
        static constexpr u64 PageBytes = 1024 * 1024;
        static constexpr u32 MaxPages = 64;
        static constexpr u32 Classes = 8; ///< 256 << class bytes
        struct Page {
            std::unique_ptr<Native::Rhi::Buffer> buffer;
            vk::Buffer handle{};
            u8* mapped = nullptr;
            std::array<u32, PageBytes / (32 * 1024)> windows{};
        };
        std::vector<Page> pages;
        u64 bump = PageBytes; ///< in the last page
        std::array<std::vector<u32>, Classes> free;
        std::deque<std::pair<u64, u32>> retiring; ///< (tick, block)
        u64 blocks = 0, refused = 0;              ///< in use; not given (full)
    };
    RetainedArena kept_arena;
    /// A block (page << 16 | offset / 256 << 4 | class) of at least `bytes` (~0u: none).
    u32 KeptAllocate(u32 bytes);
    void KeptRetire(u32 block);
    /// FEAT-SGT-083: the retained draw whose bindings the draw being recorded binds.
    PreparedDraw* binding_retained = nullptr;
    bool binding_retained_verify = false; ///< its kept tables are built again and compared
    bool binding_retained_m3 = false;     ///< M3: the draw being bound has a retained draw
    /// In PushBindless: the retained draw's kept tables put in the push block when they still
    /// hold (false: built again, then StoreKeptTables).
    bool PushKeptTables(PreparedDraw& kept, DrawBindings& b, const std::array<u64, 3>& inputs);
    bool StoreKeptTables(PreparedDraw& kept, DrawBindings& b,
                         std::span<const std::vector<u32>> tables, u32 used,
                         const std::array<u64, 3>& inputs, bool check);
    /// FEAT-SGT-083: the stage's sharps as StageHash has them, without the buffers' addresses.
    static u64 StageShapeHash(const Shader::Info& info);
    /// The retained draw's buffer part worked out again (its buffers moved; its pictures and
    /// samplers stand). False: it can't be kept as it is now.
    bool RebufferRetained(PreparedDraw& p, const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline);
    /// Before the tables are built: the retained draw's flattened user data moved to kept
    /// memory (false: left where the commit uploaded them).
    bool KeepFlats(PreparedDraw& kept, const Pipeline& pipeline, DrawBindings& b);
    static bool RetainedDrawsOn();
    /// Makes a retained draw for the draw being recorded (nullptr when it can't be kept).
    PreparedDraw* MakeRetained(u64 tag, const AmdGpu::Regs& regs, const GraphicsPipeline& pipeline,
                               std::shared_ptr<const void> keepalive, bool is_indexed,
                               u32 index_offset);
    void DropRetained(PreparedDraw* draw);
    void SweepRetained();
    u32 commit_rejected = 0; ///< FEAT-SGT-083: why CommitPrepared last said no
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
        bool exact = false;  ///< PERF-SGT-500: the depth grid's, to the byte; the others' are whole blocks (PERF-GT7-399)
        bool shared = false; ///< and work that is not the grid's has used it
        u64 written = 0;     ///< and the last picture in which the grid wrote there
    };
    std::vector<AsyncRange> async_ranges;
    /// PERF-GT7-854 (SHADGT_VR_EXACT_USES=0: by the blocks above; SUGO in the headset +3.1 % +-1.0, Suzuka in rain +0.5 % +-0.5): the bytes the graphics work of a frame uses there. GT7 keeps
    /// such lists twice, one half behind the other, and writes the one it does not draw: a block holds the end of one and
    /// the start of the other, so the lanes waited for draws of the other half. A use counts until the end of its frame's
    /// work: a draw may take a binding over from one before without noting it again.
    struct AsyncUse {
        VAddr begin, end;
        u64 frame;
        u64 used; ///< PERF-GT7-888: the graphics value being recorded when it was last noted
    };
    std::vector<AsyncUse> async_uses;
    std::array<std::pair<u64, u64>, 8> async_use_frames{}; ///< frame, the graphics value being recorded when it was first seen; newest first
    static bool ExactUses();
    /// PERF-GT7-888 (SHADGT_VR_USE_LISTS=0: by the frame alone): a use in a list that went out is over when that list is. By the frame alone every use
    /// of this frame counted as one of the open list: in rain half of the drops' and a third of the culling jobs went with the graphics.
    static bool UsesByList();
    void NoteUseFrame();
    /// The graphics value all work of that frame has or is below (the one being recorded: not over yet).
    u64 UseTick(u64 of_frame) const;
    void NoteUse(VAddr begin, VAddr end);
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
#ifdef RYGT_VR_DEV
    /// DIAG-GT7-890 (RYGT_TEST_USE_CHECK=1): what graphics work really bound, noted where it is bound; AsyncWriteOk asks it too. A lane let through
    /// although a list not waited for reads those bytes: `[usecheck] MISSED`.
    /// (No members here: RYGT_VR_DEV is set for some files only, and the class would differ between them.)
    void CheckUse(VAddr address, u64 size, u64 program);
#endif
    bool AsyncWriteOk(VAddr address, u64 size, u64& wait);
    bool AsyncBlocksOk(VAddr address, u64 size, u64& wait);
    bool AsyncExactOk(VAddr address, u64 size, u64& wait);
    void AddAsyncRange(VAddr begin, VAddr end, bool exact);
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
    void AsyncTurnsFrame();
    AmdGpu::FrameTurns async_turns{2, 16}; ///< PERF-GT7-321: 0 all on the graphics queue, 1 with the lanes
    Stream& BeginAsync();
    void SwapAsync(bool to_async);
    /// PERF-GT7-835 (SHADGT_REPEAT_JOBS=0: off, =check: recorded in full, and compared): the last job of GT7's culling, for
    /// the next one if that is the same with other words. Of a round's jobs (100 one after the other at SUGO, 800 a frame)
    /// only one small buffer differs, which says whose instances. Taken only by the recorder's very next job, with nothing
    /// recorded and nothing changed that a look-up asks: each would find the same.
    struct RepeatedJob {
        const ComputePipeline* pipeline = nullptr; ///< null: nothing to repeat
        const DrawBindings* bindings = nullptr;
        u64 job = 0;
        u32 queue = 0;
        using Stamps = std::array<u64, 16>;
        Stamps stamps{};
        std::vector<u32> flat; ///< its flattened user data
        u64 rows = 0; ///< a bit for each buffer the direct table holds and no descriptor does
        struct Check {
            bool waiting = false;
            Stamps stamps{};
            u64 wait = 0;
            Shader::PushData push{};
            std::vector<vk::DescriptorBufferInfo> buffers;
            std::vector<u32> table; ///< PERF-SGT-503
        } check;
    } repeated_job;
    u32 direct_rows = 0; ///< buffers BindBuffers left to the direct table (a descriptor says nothing of them)
    u64 direct_row_bits = 0; ///< which ones, since DispatchDirect cleared it (the last bit: the 64th or a later one)
    /// SHADGT_REPEAT_JOBS_DIRECT=0: a job that reads a buffer through the direct table is not repeated, as before. In three of
    /// five races at SUGO the list of objects both programs read lost its mirror on the way, and none was repeated after that.
    static bool RepeatsDirectRows();
    static int RepeatedJobs(); ///< 0 off, 1 on, 2 checked
    static bool RepeatsJobs(u64 program) {
        return program == 0x5972569e || program == 0x7dd8d7b6;
    }
    RepeatedJob::Stamps JobStamps(const Stream& s) const;
    /// Records the job from the one before; false: nothing was done, the full way it is.
    bool RepeatJob(const ComputePipeline& pipeline, u32 x, u32 y, u32 z);
    /// PERF-SGT-503: with bindless there is one place for the bindings of all work, and the job before is still in it, its table
    /// too. The buffers with other words are bound anew, by themselves, and put in theirs' place. False: the full way it is.
    bool RepeatTable(const Shader::Info& cs, DrawBindings& b, u64& wait);
    std::unique_ptr<DrawBindings> repeated_part;
    /// After a job of the compute list was recorded in full. `before`: from before its first look-up.
    void NoteJob(const ComputePipeline& pipeline, const DrawBindings& b, const RepeatedJob::Stamps& before, u32 rows_before);
    void CheckRepeatedJob(const DrawBindings& b, bool barrier);
    bool AsyncRangeOk(VAddr address, u64 size, u64& wait);
    bool AsyncShaderOk(const Shader::Info& cs, u64& wait);
    /// PERF-SGT-500: a copy of the game's, from or to memory or the global counters.
    struct AsyncCopy {
        VAddr dst, src;
        u64 size;
        bool dst_gds, src_gds;
    };
    bool AsyncCopyOk(const AsyncCopy& copy, u64& wait);
    /// Whether a lane may use the global counters now: behind the last graphics list that did.
    bool AsyncCountersOk(u64& wait);
    /// Around one dispatch, fill or copy: recorded into the compute list where that is possible.
    class AsyncScope {
    public:
        AsyncScope(NativeRenderer& native, const Shader::Info* cs, VAddr address = 0, u64 size = 0,
                   const AsyncCopy* copy = nullptr);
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
    /// PERF-SGT-500: the scheduler's tick of the last list that used it: [0] the graphics' lists, [1] the lanes'.
    std::array<u64, 2> gds_ticks{};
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
    /// FEAT-SGT-083 (M3): a retained draw: its own copy of the buffer and texture memos its
    /// binds used, in bind order, so a draw seen again reads one record instead of hashing each
    /// slot into the shared tables (the texture table is 1.4 MB). Each slot keeps every check
    /// the shared memo makes; a slot that doesn't match takes the shared memo's answer.
    struct RetainedSlots {
        std::vector<TextureMemo> textures;
        std::vector<BufferBindMemo> buffers;
        u64 frame = 0;
    };

    /// FEAT-SGT-087: where a stage's T#s and S#s lie in its flattened user data, so that they are
    /// read without walking its resource lists (60 bytes a picture). Two cache lines a stage.
    struct alignas(64) PicturePlan {
        static constexpr u16 Place = 0x3fff;    ///< of `at`: the first dword, or
        static constexpr u16 Literal = 0x3fff;  ///< reads nothing: its words are in `layout`
        static constexpr u16 Computed = 0x3ffe; ///< not in one piece: read as the bind reads it
        static constexpr u16 Depth = 0x8000;    ///< a T# read with a depth comparison
        static constexpr u16 AnyType = 0x4000;  ///< a T# whose type is replaced once read
        static constexpr u16 Unjudged = 0x8000; ///< an S# that may be made valid once read
        static constexpr u32 MaxParts = 44;
        const Shader::Info* stage = nullptr;
        u64 identity = 0; ///< Shader::Info's
        u64 layout = 0;   ///< hash of how each picture and sampler is read, in order
        /// The pictures, a bit each, that the game puts at a new address every frame (PictureWatch):
        /// not in the stage's records nor their keys, but looked up one by one.
        u64 moving = 0;
        u32 words = 0;    ///< flattened dwords it reads up to
        u8 images = 0, samplers = 0;
        bool usable = false;
        std::array<u16, MaxParts> at{};
    };
    static_assert(sizeof(PicturePlan) == 128);
    /// FEAT-SGT-087: which pictures of a stage move, by the stage's identity (plans make way for one
    /// another), and what tells. Read and written only as a stage is bound in full or planned.
    /// A place moves when the picture it had is out of use some frames later, twice in a row: a
    /// texture that comes into view stays in use, one that is streamed in is replaced once.
    struct PictureWatch {
        static constexpr u32 Frames = 10; ///< between looks (three times that: begun again)
        u64 moving = 0;
        u64 doubted = 0; ///< places that did not do what their mark says at the last look
        u64 bound = 0;   ///< the places that had a picture then, and those
        u64 frame = 0;
        u64 generation = 0; ///< the registry's then
        std::array<const Native::ImageEntry*, PicturePlan::MaxParts> entries{};
        std::array<u16, PicturePlan::MaxParts> ids{};
    };
    /// FEAT-SGT-087: a picture that moves, as found for the stage being bound.
    struct PictureMove {
        Native::ImageEntry* entry = nullptr; ///< (none: an empty T#)
        u64 view = 0;
        u32 slot = 0;
        u32 at = 0; ///< which of the stage's pictures
    };
    /// FEAT-SGT-087: what a stage's T#s and S#s resolved to: 64 bytes, and about 340 more for 12
    /// pictures and 6 samplers. Shared by all draws that read the same ones.
    struct alignas(64) PictureSet {
        PictureKey key{};
        u64 generation = 0; ///< none of its pictures was touched up to this one
        u64 unmap_generation = 0;
        u64 sampler_state = 0;
        std::byte* data = nullptr;
        u32 slot_sequence = 0; ///< the drop sequence its slots were last seen to hold at (low half)
        u32 frame = 0;         ///< last used (low half)
        u32 capacity = 0;
        u8 images = 0, samplers = 0, entries = 0;
        // data: the border colour table's address (NoBorder: no sampler reads it), a view or
        // sampler each, the pictures, a heap slot each, the pictures' numbers. One that moves has
        // no view and is none of the pictures; its slot says how many of those come before it.
        static constexpr u64 NoBorder = ~u64{0};
        u32 Count() const {
            return u32(images) + samplers;
        }
        static size_t Bytes(u32 count, u32 entries) {
            return 8 + count * 12 + entries * 10;
        }
        u64& Border() const {
            return *reinterpret_cast<u64*>(data);
        }
        u64* Handles() const {
            return reinterpret_cast<u64*>(data) + 1;
        }
        Native::ImageEntry** Entries() const {
            return reinterpret_cast<Native::ImageEntry**>(Handles() + Count());
        }
        u32* Slots() const {
            return reinterpret_cast<u32*>(Entries() + entries);
        }
        u16* Ids() const {
            return reinterpret_cast<u16*>(Slots() + Count());
        }
    };
    static_assert(sizeof(PictureSet) == 64);
    /// A recorder's records: 2.1 MB made once, of which draws touch the lines they use (one each for
    /// the record's head and a stage's plan or two), and the records' data. The older of two at a
    /// place makes way.
    struct PictureSets {
        static constexpr u32 PlanBits = 12, PlaceBits = 13, Ways = 2;
        alignas(64) std::array<u64, PicturePlan::MaxParts * 4> words{}; ///< PictureWords' answer
        std::array<PictureMove, PicturePlan::MaxParts> move_list{};     ///< FindMoves'
        u32 move_count = 0;
        u64 moves_generation = 0; ///< the registry's as they were found
        std::span<const PictureMove> Moves() const {
            return {move_list.data(), move_count};
        }
        /// PERF-SGT-490: the record a stage's pictures and samplers were bound from the last time they had this number
        /// (StageContents::pictures): its key in one word, by which it is found in one line and known again.
        struct Known {
            u64 pictures = 0, key = 0;
        };
        static u64 Word(const PictureKey& key) {
            return KeyInOneWord(key.lo, key.hi, PlaceBits);
        }
        static constexpr u32 KnownBits = 13;
        std::array<Known, 1u << KnownBits> known{};
        /// And the pictures that move, by theirs (StageContents::moves): as FindMoves found them, good while nothing it
        /// asks has changed.
        static constexpr u32 KnownMovesBits = 6, MaxKnownMoves = 4;
        struct KnownMove {
            u64 moves = 0, generation = 0, unmapped = 0;
            u32 slot_sequence = 0, count = 0;
            std::array<PictureMove, MaxKnownMoves> list{};
        };
        std::array<KnownMove, 1u << KnownMovesBits> known_moves{};
        u32 known_turn = 0; ///< one answer of 256 is looked up the old way as well
        tsl::robin_map<u64, std::unique_ptr<PictureWatch>> watches;
        std::array<PicturePlan, (1u << PlanBits) * Ways> plans{};
        std::array<PictureSet, (1u << PlaceBits) * Ways> sets{};
        std::array<std::unique_ptr<std::byte[]>, (1u << PlaceBits) * Ways> data{};
    };

    /// FEAT-SGT-091: where a stage's V#s lie in its flattened user data and what its shader does with
    /// each buffer, so that a bind reads neither its list of buffers (40 bytes each) nor decides again
    /// what follows from it. One cache line up to 10 buffers.
    struct alignas(64) BufferPlan {
        enum How : u16 {
            Nothing,    ///< binds nothing
            Sharp,      ///< a V# in one piece
            Pointer,    ///< an address, read open-ended
            Computed,   ///< a V# put together: read as the full bind reads it
            Flat,       ///< the flattened user data itself
            ClipPlanes,
            Written,    ///< bound in full, as is
            Special,    ///< any other
            KindMask = 7,
            Candidate = 8, NoDirect = 16, Eligible = 32, ///< BufferResource's answers
            Address = 64, ///< Shader::BindlessAddressRow's
        };
        static constexpr u32 MaxParts = 26;
        struct Part {
            u16 at = 0; ///< its first flattened dword
            u16 how = 0;
        };
        const Shader::Info* stage = nullptr;
        u64 identity = 0; ///< Shader::Info's
        u16 words = 0;    ///< flattened dwords it reads up to
        u8 count = 0;
        bool usable = false;
        bool direct = false; ///< Shader::Info's uses_direct
        std::array<Part, MaxParts> parts{};
    };
    static_assert(sizeof(BufferPlan) == 128);
    /// FEAT-SGT-092, 093: a piece of guest memory in which every buffer of one kind is bound the same
    /// way: the same Vulkan buffer, its offset moving with the address. Good while its stamp is.
    struct alignas(64) BufferArea {
        enum Kind : u8 { Small, Sized, OpenView, OpenOther, OpenDirect, NoKind = 0xff };
        enum Way : u8 { Copied, InMirror, InRegion, InView, PageTable, InCopy }; ///< InCopy: PERF-GT7-303 (FrameCopy)
        VAddr begin = 0;
        VAddr end = 0; ///< open-ended kinds: where the read ends, whatever its start
        u64 stamp = 0;
        u64 handle = 0;
        u64 start = 0;   ///< of `begin` in it
        u64 address = 0; ///< the device address of `begin`, 0: not asked yet
        union {
            VAddr last = 0; ///< open-ended kinds: the last start this holds for
            Mirror* mirror;
            Region* region;
        };
        u32 slot = 0;
        u8 kind = NoKind;
        u8 way = Copied;
        bool Holds(u32 wanted, VAddr base, u64 size, u64 now) const {
            return stamp == now && kind == wanted && base >= begin &&
                   (wanted >= OpenView ? base <= last : base + size <= end);
        }
    };
    static_assert(sizeof(BufferArea) == 64);
    /// A recorder's plans and areas: 2.2 MB made once, of which draws touch the plans of the stages they
    /// bind, the areas in use (a line each) and a line of the index for 2 MB of guest memory. (With 2048
    /// places of two plans GT7's paused cockpit view planned 700 of its 9,700 stages again every frame:
    /// more than two of its programs met in a place.)
    struct BufferAreas {
        static constexpr u32 PlanBits = 12, Ways = 4, Areas = 1024, Places = 4096, Offers = 1024;
        std::array<BufferPlan, (1u << PlanBits) * Ways> plans{};
        std::array<BufferArea, Areas> areas{}; ///< (the first stays empty)
        std::array<u16, Places> index{};       ///< by kind and 64 KB of guest memory
        std::array<u16, Areas> begins{};       ///< by kind and where the area begins
        std::array<u32, Offers> offered{};     ///< ranges offered as mirrors, and the frame
        std::array<u16, 32> open{};            ///< the open-ended areas
        u32 next = 1, next_open = 0;
        u32 next_way = 0;      ///< the plan to go where all of a place are taken
        u32 copies_checked = 0; ///< in the verify phase
        alignas(64) std::array<u32, Native::MemoAreaLast - Native::MemoAreaFirst + 1> counts{};
        void Count(Native::MemoCounter counter) {
            ++counts[counter - Native::MemoAreaFirst];
        }
        static u32 Place(u32 kind, VAddr base) {
            const u64 granule = base >> 16;
            return u32(granule ^ (granule >> 12) * 0x9E5 ^ kind * 0x2A5) & (Places - 1);
        }
        static u32 BeginPlace(u32 kind, u64 begin) {
            return u32(((begin ^ kind) * 0x9E3779B97F4A7C15ull) >> 54);
        }
        BufferArea& Take(u32 place); ///< a new area, listed there
    };

    /// PERF-SGT-496 (SHADGT_ASYNC_COMPUTE): a recorder's list for the card's second queue. A job that SideTakes gets its stop,
    /// its copies before and after and itself recorded there. What it needs beforehand (refreshed pages, uploads) goes to the
    /// main list, which is submitted first. All that either list uses is kept by the main stream and freed by its tick, which
    /// counts as reached only when both are done.
    struct SideList {
        bool open = false;      ///< (asked at every draw)
        bool inside = false;    ///< Ctx().stream records into it now
        bool preparing = false; ///< a job for it is being bound
        u64 value = 0;          ///< what the list signals
        /// The pictures to be written back, while it is recorded: they go back in the main list.
        std::vector<Native::ImageEntry*> held_writebacks;
        Stream state; ///< a list's own part of a stream (SwapList); the rest of it is not used
    };

    /// PERF-SGT-496: what all recorders know about the second queue (with the renderer's mutex held).
    struct SecondQueue {
        int mode = 0;     ///< SecondQueueMode; 0 where the card or a setting rules it out
        bool on = false;  ///< this frame's jobs go there
        SideWrites writes;
        std::array<u64, 64> last_of{}; ///< by the game's queue: the last list with a job of it
        u64 last = 0;                  ///< the last list
        std::vector<u64> programs;     ///< the jobs it takes (empty: any that uses no picture)
        bool grid_only = true;         ///< they are the depth grid's (no SHADGT_ASYNC_PROGRAMS)
        std::unique_ptr<Native::Rhi::Fence> timeline;
        static constexpr u64 TurnFrames = 16;
        AmdGpu::FrameTurns turns{2, TurnFrames};
        u32 arm = 0;        ///< this frame's: 0 all on the main queue, else with the second one
        u64 turn_frame = 0; ///< this frame's place in its turn
        /// By arm: how long its lists kept the game's signals waiting.
        struct Waited {
            double ms = 0.0;
            u64 lists = 0;
        };
        std::array<Waited, 2> waited{};
        u64 frame_lists = 0; ///< made in this frame
        /// Why the main queue waits for a list: a signal another queue waits for, a job of the same one of the game's queues
        /// in the main list, pages to refresh, a region to replace, bytes to gather, a picture to upload, a write into a page
        /// that the list compares after its job (it would take the write for the job's and send it back, over newer bytes).
        enum Why : u32 { Signal, SameQueue, Refresh, Replace, Gather, Picture, Write, WhyCount };
        struct Counts {
            u64 lists = 0, jobs = 0, sent = 0, done = 0, late = 0;
            std::array<u64, WhyCount> waits{};
        } counts;
    };

    /// FEAT-SGT-022 step 1: what a recorder thread keeps for itself. The two recorder threads of
    /// the dual recorder each get one; until then there is one, so Ctx() is a plain member read.
    /// Lists and their memos (the streams), the snapshot upload memo, the per-draw bindings
    /// scratch, the buffer, texture and targets memos and GuestBuffer's out-parameters.
    struct RecordContext {
        RecordContext();
        ~RecordContext();
        RecordContext(const RecordContext&) = delete; ///< stream_now points into it
        RecordContext& operator=(const RecordContext&) = delete;
        /// PERF-GT7-835: the list work is recorded into, `stream`, and the other one of the graphics' and the compute
        /// queue's, `async_stream`. SwapAsync exchanged the two member by member, some 7.8 KB each, twice for each job of
        /// the compute queue; now two pointers. Written as members, as in the rest of the renderer: a property is the call.
        std::array<Stream, 2> both_streams;
        Stream* stream_now = &both_streams[0];
        Stream* stream_aside = &both_streams[1];
        Stream& StreamNow() {
            return *stream_now;
        }
        const Stream& StreamNow() const {
            return *stream_now;
        }
        Stream& StreamAside() {
            return *stream_aside;
        }
        const Stream& StreamAside() const {
            return *stream_aside;
        }
        __declspec(property(get = StreamNow)) Stream stream;
        /// GT7-UW: the HUD draws over white, recorded in a list of their own that runs right
        /// after the main one (which draws them over black): neither list switches between the
        /// two pictures, so consecutive HUD draws stay in one pass without barriers between them.
        Stream hud_stream;
        /// DLSS-GT7-001: in a frame left as the game draws it, the HUD draws over black, in a list
        /// of their own too (the main list then draws them into the display as the game does).
        Stream hud_black_stream;
        /// FEAT-GT7-300: the list for the compute queue, swapped with `stream` while it is
        /// recorded (AsyncScope), and its snapshot memo.
        __declspec(property(get = StreamAside)) Stream async_stream;
        std::unique_ptr<SnapshotUploadMemo> async_snapshot_memo;
        std::unique_ptr<SnapshotUploadMemo> snapshot_upload_memo;
        /// FEAT-SGT-022: the per-draw bindings scratch, one slot per draw whose binds the
        /// binder may still be making (one slot is used while the binder is off).
        static constexpr u32 BindingSlots = 96; ///< PERF-GT7-386, 415: with 8 the recorder waited 2 % of its time for the binder
        std::array<DrawBindings, BindingSlots> binding_slots;
        std::array<u64, BindingSlots> binding_jobs{}; ///< each slot's last binder job
        u32 binding_next = 0;
        std::unique_ptr<BufferBindMemo[]> bind_memos;
        /// FEAT-SGT-083 (M3): this recorder's retained draws by tag and pipeline, the one the
        /// draw being bound uses (null: none) and where its binds are in it.
        tsl::robin_map<u64, std::unique_ptr<RetainedSlots>> retained_slots;
        u64 retained_slots_swept = 0;
        RetainedSlots* active_slots = nullptr;
        u32 texture_cursor = 0, buffer_cursor = 0;
        std::array<BufferMemo, 16384> buffer_memos{}; ///< OPT-006: 2048 thrashed
        /// PERF-SGT-120: the frame before's GuestBuffer results in call order, this frame's so
        /// far, the next one expected, and a range's hash -> its place in order_last (~0u: none).
        std::vector<BufferMemo> order_last, order_now;
        size_t order_cursor = 0;
        std::vector<u32> order_index;
        std::array<TextureMemo, 16384> texture_memos{}; ///< OPT-006
        Native::SlotHistory<16384> texture_order;       ///< PERF-GT7-421
        Native::SlotHistory<16384> buffer_memo_order;   ///< PERF-GT7-423: of those not in order_last
        std::unique_ptr<PictureSets> picture_sets; ///< FEAT-SGT-087 (made at the first use)
        std::unique_ptr<BufferAreas> buffer_areas; ///< FEAT-SGT-091 (made at the first use)
        TargetsMemo targets_memo;
        /// FEAT-SGT-095: the last draw, if it needed nothing out of the ordinary (plain).
        struct LastDraw {
            bool plain = false;
            bool is_indexed = false;
            const GraphicsPipeline* pipeline = nullptr;
            std::array<u64, 6> registers{}; ///< AmdGpu::RegVersions::at
            const Native::Rhi::CommandList* commands = nullptr;
            u64 list = 0, pass = 0;
        } last_draw;
        std::unique_ptr<VertexRecords> vertex_records; ///< FEAT-SGT-090 (made at the first use)
        bool pass_kept = false;   ///< FEAT-SGT-089: PassIsKept, of the draw being recorded
        u64 setup_frame = 0;      ///< FEAT-SGT-088
        u32 setup_draws = 0;      ///< the frame's draws (from another number each), one in eight timed
        bool setup_timed = false; ///< this one is
        Bound last_bound = Bound::InPlace;
        MemoKind memo_kind = MemoKind::None;
        Region* memo_region = nullptr;
        Mirror* memo_mirror = nullptr;
        Mirror* last_mirror = nullptr;
        SideList side; ///< PERF-SGT-496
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
    /// PERF-GT7-303 for bindless draws (SHADGT_GT7_FRAME_COPY; off): GT7's per-frame memory is read from its copy in video memory.
    struct FrameCopying {
        static constexpr u64 TurnFrames = 16;
        bool on = false;      ///< in this frame
        bool turns = false;   ///< every other TurnFrames only, to measure it
        bool counted = false; ///< the frame counts: not one of its turn's first
        u32 arm = 0;
        AmdGpu::FrameTurns taken{2, TurnFrames};
        struct Counts {
            u64 pages = 0;
        };
        std::array<Counts, 2> counts{};
    } copying;
    std::unique_ptr<Native::Rhi::Buffer> frame_copy_buffer;
    std::unique_ptr<FrameCopy> frame_copy; ///< null: not asked for
    void InitFrameCopy();
    void FrameCopyFrame();
    bool InFrameCopy(VAddr base, VAddr to) const; ///< whether [base, to) is read there now
    SecondQueue second; ///< PERF-SGT-496
    /// What the lanes wait for there: a signal of the game's that hangs on it (by queue), and where a lane overwrites what a list
    /// may still read. For the job asked about, and for the open list. Never a list that is open (see its source's head).
    std::array<u64, 32> async_side_after{};
    u64 async_job_side = 0, async_side_wait = 0;
    void InitSecondQueue();
    void SecondQueueFrame();
    static void SwapList(Stream& a, Stream& b);
    /// Whether the job (the game's, about to be bound) goes to the second queue.
    bool SideTakes(const ComputePipeline& pipeline) const;
    void SideEnter();
    void SideLeave();
    /// The job recorded in the open list: what it writes, and for which of the game's queues.
    void SideNote(const DrawBindings& b);
    /// One of the game's jobs, from before it is bound: on the second queue (`taken`), where its own commands go into that
    /// queue's list between Enter and Leave; else a job for the main queue, unless a lane took it (AsyncScope, made first). Left
    /// on every way out.
    struct SideJob {
        SideJob(NativeRenderer& renderer_, const ComputePipeline& pipeline)
            : renderer{renderer_}, taken{renderer_.SideTakes(pipeline)} {
            if (taken) {
                renderer.Ctx().side.preparing = true;
            } else if (!renderer.in_async) {
                renderer.MainJob(AmdGpu::t_guest_dispatch.queue);
            }
        }
        ~SideJob() {
            End();
        }
        SideJob(const SideJob&) = delete;
        SideJob& operator=(const SideJob&) = delete;

        void Enter() {
            if (taken) {
                renderer.SideEnter();
            }
        }
        void Leave(const DrawBindings& b) {
            if (taken) {
                renderer.SideNote(b);
                End();
            }
        }

        NativeRenderer& renderer;
        const bool taken;

    private:
        void End() {
            if (taken) {
                if (renderer.Ctx().side.inside) {
                    renderer.SideLeave();
                }
                renderer.Ctx().side.preparing = false;
            }
        }
    };
    /// The submission that the open list hangs on was recorded: the list goes out behind it.
    void SideSubmitted(u64 tick);
    /// A job for the main queue comes next, from this one of the game's queues (0: draws; ~0: not known). An open list goes
    /// out first, so that the card starts on it, and the job comes after the same queue's jobs there.
    void MainJob(u32 guest_queue) {
        if (Ctx().side.open || (guest_queue - 1 < second.last_of.size() - 1 && second.last_of[guest_queue] != 0)) {
            MainJobAfterSide(guest_queue);
        }
    }
    void MainJobAfterSide(u32 guest_queue);
    /// The list being recorded reads or replaces [begin, end): lists of the second queue that write there come first.
    void AfterSide(VAddr begin, VAddr end, SecondQueue::Why why) {
        if (!second.writes.Empty()) {
            AfterSideWrites(begin, end, why);
        }
    }
    void AfterSideWrites(VAddr begin, VAddr end, SecondQueue::Why why);
    /// The submission being recorded waits for the list, unless that is done.
    void MainWaits(u64 value, SecondQueue::Why why);
    /// These pages (sorted) are about to be refreshed in the main list.
    void RefreshAfterSide(std::span<const VAddr> pages);
    /// RefreshRegion and WritebacksBefore, after the lists that write the same pages. (Of their own: both are hot, and a
    /// function keeps its PGO profile only as long as its code stays the same.)
    void RefreshRegionAfterSide(Region& region, VAddr address, u64 size);
    void WritebacksAfterSide(DrawBindings& b);
    /// The main list writes [address, address + size).
    void WriteAfterSide(VAddr address, u64 size) {
        if (!second.writes.Empty() && !Ctx().side.preparing && size != 0) {
            AfterSideWrites(Common::AlignDown(address, 4096), Common::AlignUp(address + size, 4096), SecondQueue::Write);
        }
    }
    /// Whether a list not known to be done writes there.
    bool SideStillWrites(VAddr begin, VAddr end);
    /// Whether the second queue is through with the list, asked anew.
    bool SideDone(u64 value);
    void SendSide();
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
        static constinit Common::ReadOnce<bool> on_once;
        const bool on = on_once([] {
            const char* env = Common::DiagEnv("SHADGT_NATIVE_INPLACE_STATS");
            return env && env[0] == '1';
        });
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
    /// FIX-GT7-850: of the two below. They had chunk_mutex: the recorder, out of upload memory, waited for the card holding it,
    /// and the card for the command thread, that one for the binder, which wanted a pool.
    std::mutex pool_mutex;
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
    /// FIX-GT7-839: retired_samplers' own lock, the innermost one: nothing is waited for under it. The binder looks at the
    /// list (HoldsDroppedSampler) while the recorder waits for the binder with sampler_mutex held (RecycleSamplers): with
    /// that lock for both, the two waited for each other for good, minutes into a race.
    std::mutex retired_samplers_mutex;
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
    /// FEAT-SGT-089: moves whenever a picture is noted as written, a picture made of others is
    /// brought up to date (it must be told of their next writes again), or metadata is cleared.
    u64 image_epoch = 1;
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
