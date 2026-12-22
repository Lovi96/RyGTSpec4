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
#include <set>
#include <boost/container/small_vector.hpp> // FEAT-SGT-079 (S13)
#include <shared_mutex>
#include <source_location>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include "ryty_gpu/native/image_registry.h"
#include "ryty_gpu/native/kept_set_table.h"
#include "ryty_gpu/native/kept_set_users.h"
#include "ryty_gpu/native/recorder_binder.h"
#include "ryty_gpu/native/ordered_timing.h"
#include "ryty_gpu/native/descriptor_dead_handles.h" // FEAT-SGT-079 (free14)
#include <vector>

#include <boost/container/static_vector.hpp>

#include "common/diagnostics.h"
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
#include <fmt/format.h>

/// FEAT-SGT-079 (free2): a relaxed-atomic field formats as its value.
template <typename T>
struct fmt::formatter<Native::RelaxedField<T>> : fmt::formatter<T> {
    template <typename Context>
    auto format(const Native::RelaxedField<T>& field, Context& ctx) const {
        return fmt::formatter<T>::format(field.Load(), ctx);
    }
};

namespace Vulkan {
class BindlessHeap; // FEAT-SGT-085
}

namespace AmdGpu {
union Regs;
/// FEAT-SGT-079 (free17): DrawPipe::BookOwners, for the mark book's per-owner arrays here (checked
/// against it where draw_pipe.h is included).
inline constexpr unsigned MarkBookOwners = 4; // FEAT-SGT-079 (free52): DrawPipe::MaxOwners (owners past the count stay 0)
}

namespace Shader {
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

/// FEAT-SGT-079: SHADGT_RECORDER_B_DOWNSTREAM's level (0 off, 1-DownstreamTop). The one parse:
/// every reader takes the level from here, so a new level cannot be half accepted.
inline constexpr int DownstreamTop = 16;
inline int DownstreamEnvLevel() {
    const char* env = std::getenv("SHADGT_RECORDER_B_DOWNSTREAM");
    // FEAT-SGT-079 (S10-S16): "10" to "16" (and no further digit) are levels 10 to 16; the rest
    // as before (one digit: "17" to "19" stay level 1).
    if (env && env[0] == '1' && env[1] >= '0' && env[1] <= '6' && !(env[2] >= '0' && env[2] <= '9')) {
        return 10 + (env[1] - '0');
    }
    return env && env[0] >= '1' && env[0] <= '9' ? env[0] - '0' : 0;
}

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

    /// FIX-SGT-266: queues the CPU write-backs recorded so far to run once `tick` is done.
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=1): the calling thread's context's; a fence
    /// (`fence`) also takes any another context holds, counted.
    void QueueCpuWritebacks(u64 tick, bool fence = false);
    /// FEAT-SGT-079 (S4): the number of a label held for the GPU in the calling recorder's job, which the
    /// command thread lets go with the first split that carried its work, if one does before the full
    /// submit with `tick` (Scheduler::DeferPriorityOperationAt). 0: it waits for that submit (no splits,
    /// or not in a recorder's job). SHADGT_RECORDER_B_LABEL_FEEDS=0: always 0.
    u64 HeldLabelRide(u64 tick);
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=1): the one decider, also for the draw pipe's half.
    static bool DownstreamSwitch() {
        return DownstreamWanted();
    }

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
        vk::ImageView output_view{};
        vk::ImageView ui_layer{};
        vk::Extent2D output_size{};
        bool dlss_scaled = false;
        float side_x0 = 0.0f, side_x1 = 1.0f; // WIDE-042: ambient sides outside these
        std::string upscaler;
        /// GT7-UW: the frame's HUD drawn over black and over white (both null without one).
        vk::ImageView hud_black{};
        vk::ImageView hud_white{};
        std::array<vk::ImageView, 4> hud_map_coefficients{};
        std::array<std::array<u32, 4>, 2> hud_map_rects{};
        /// GT7-UW: the frame's HUD is a race's (its moved pieces apply; not to menus).
        bool hud_race = false;
        bool center_menu = false;
        /// DLSS-GT7-001: the frame's depth, motion vectors and jitter, when the game's temporal
        /// anti-aliasing pass was seen in it (RYGT_DLSS_TEMPORAL=1).
        std::optional<RytyUpscale::TemporalInputs> temporal;
        // Keep the views alive between FindDisplay and submission of the presenter's reads.
        std::array<std::shared_ptr<TemporalScratchImage>, 8> temporal_images{};
    };
    void NoteTemporalRead(const Display& display, u64 tick);
    std::optional<Display> FindDisplay(const VideoCore::ImageInfo& info, vk::Format view_format,
                                       vk::Extent2D output_size);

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
    /// FEAT-SGT-079 (free4): on the first owner's thread when asked (DrawPipe::AskFirstOwner): opens
    /// the run a second owner's list waits for.
    void FreeFirstCall();
    void NoteFenceNumber(bool submits); ///< FEAT-SGT-079 (count only)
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

    /// What a draw renders into (the scheduler's RenderState, in the general layout).
    struct Targets {
        RenderState state{};
        std::array<const Native::ImageEntry*, 8> colors{};
        std::array<vk::Format, 8> color_formats{};
        std::array<DrawnRange, 8> color_ranges{}; ///< FIX-208
        const Native::ImageEntry* depth = nullptr;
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
            u64 handle = 0;
            u32 place = 0;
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
        /// DIAG-214 (diagnosis): a 144-byte-stride buffer this work reads (GT7's crowd records).
        VAddr diag_records = 0;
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
        /// FEAT-SGT-079: which stream (the top 16 bits; no two are alike) and its how manieth list
        /// of uses. A picture has one mark for a use, whichever recorder's stream put it there last:
        /// another stream's says nothing about this one, whose list is looked through then.
        u64 epoch = NewSpace();

        static u64 NewSpace() {
            static std::atomic<u64> spaces{0};
            return (spaces.fetch_add(1, std::memory_order_relaxed) + 1) << 48 | 1;
        }
        bool Contains(const Native::ImageEntry* entry, bool hud) const {
            if (!entry) {
                return false;
            }
            if (!hud) {
                const u64 mark = entry->stream_epochs[Slot];
                if (mark == epoch) return true;
                if (mark == 0 || (mark ^ epoch) >> 48 == 0) return false;
            }
            return std::ranges::find(entries, entry) != entries.end();
        }
        bool Add(const Native::ImageEntry* entry, bool hud) {
            if (!entry || (!hud && entry->stream_epochs[Slot] == epoch)) {
                return false;
            }
            const bool known = Contains(entry, hud);
            if (!known) entries.push_back(entry);
            if (!hud) entry->stream_epochs[Slot] = epoch; // (again, where another stream's was)
            return !known;
        }
        void Clear() {
            entries.clear();
            ++epoch;
        }
    };

    /// The command list being recorded and its state.
    struct Stream {
        std::unique_ptr<Native::Rhi::CommandList> wrapped_list;
        Native::Rhi::CommandList* list = nullptr;
        /// PERF-GT7-018: into the command thread's ring for a list it records (RingOn).
        CmdBuf cmd{};
        /// FEAT-SGT-079 (SHADGT_RECORDER_B_NUMBERS): the numbers of the first and the last job
        /// that recorded into this list (0: begun outside a job).
        u64 job_first = 0, job_last = 0;
        /// FEAT-SGT-079 (free17): the list's key in the mark book (0: none), the lowest job of each owner
        /// it holds, and a job stamped before the list was begun (entered once it is).
        u64 book_key = 0;
        std::array<u64, AmdGpu::MarkBookOwners> book_low{};
        u64 book_pending_job = 0;
        u32 book_pending_owner = 0;
        u64 chunk_first = 0, chunk_last = 0; ///< those jobs' chunk numbers
        /// FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): what this list was already counted for (bits
        /// of MapListCheck).
        u8 map_list = 0;
        /// FEAT-SGT-079 (S6): the device's image count at this list's last init point.
        u64 s6_made_seen = 0;
        /// FEAT-SGT-082: the heap's windows over this list's tables (BindlessHeap::TableWindow).
        std::vector<u32> table_windows;
        /// FEAT-SGT-079 (S7): the upload tickets this list has a point of.
        std::vector<std::shared_ptr<Native::UploadTicket>> s7_pointed;
        bool rendering = false;
        RenderState render{};
        DynamicState dynamic{};
        PipelineBindingState<vk::Pipeline> pipelines;
        bool so_known{};
        u64 so_epoch{};
        GraphicsPipeline::ShaderObjectState so_state{};
        std::array<vk::ShaderEXT, 4> so_shaders{};
        BindingCommandMemo<vk::PipelineLayout, vk::DescriptorSet, Shader::PushData,
                           Shader::Backend::MaxDescriptorSets> binding_commands;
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
        u64 resource_recording_serial = 0;
        /// PERF-SGT-447: where the command ring stood right after this list's last full barrier
        /// (~0: none yet in this list). Nothing recorded since: the next one has nothing to order.
        u64 full_barrier_mark = ~u64{0};
        const void* full_barrier_ring = nullptr; ///< the ring that mark is in
        /// PERF-SGT-448: the last feedback draw's pictures are still in the feedback-loop layout;
        /// fb_restore puts them back in GENERAL (recorded before the ring's next command, unless
        /// the next feedback draw on the same pictures takes them as they are).
        bool fb_held = false;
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
        DescriptorSetMemo<vk::DescriptorSet> descriptor_sets;
        DescriptorSetReserve<u64, vk::DescriptorSet> descriptor_reserve;
        std::vector<vk::DescriptorPool> pools; ///< for pipelines without push descriptors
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
        std::array<std::shared_ptr<TemporalScratchImage>, 4> map_coefficients;
        std::array<vk::Rect2D, 2> map_rects{};
        u32 map_count{};
        bool pq_display = false; // FIX-GT7-303: encoding of this HUD layer at record time.
        u64 map_frame = ~u64{0};
        u64 composite_frame = ~u64{0}; ///< the frame the scene was drawn in
        u64 hud_frame = ~u64{0};       ///< the frame HUD draws went to the layer in
        bool clear_pending = false;    ///< the next HUD draw clears both pictures first
        u64 race_frame = ~u64{0};      ///< the frame its HUD showed a race's maps
        u32 scale = 1;                 ///< DLSS-GT7-001: the pictures' size over the display's
        u32 id = 0;        ///< FEAT-SGT-079 (free15): the layer's number in its sequencer clear keys
        u32 scene_gen = 0; ///< free15: scenes drawn again over it (each starts a new clear)
        u64 scene_frame = ~u64{0}; ///< FEAT-SGT-079 (free18): the frame (by job) its scene role was taken in
        u64 scene_job = 0;         ///< free18: by that job
        u64 hud_role_frame = ~u64{0}; ///< free18: the last frame (by job) a HUD-role draw came in
    };
    /// FEAT-SGT-079 (free18, SHADGT_RECORDER_B_COMPOSE_HERE=1 off): the scene/HUD role of a draw into a
    /// display decided by its job (the frame and the first draw into its target in that frame, noted
    /// by the game-command thread as it queued the job), not by which recorder came first. On at a
    /// configured FREE of 2 or 3.
    static bool ComposeByJob();
    /// free18: [0] roles decided by job, [1] of them the arrival order would have given otherwise, [2]
    /// frames whose HUD-role draws saw no scene draw reach the layer (the scene draw skipped, or the
    /// first draw by job not a display draw here), [3] scene draws that arrived after HUD draws of
    /// their frame (the layer's frame setup late).
    std::array<std::atomic<u64>, 4> compose_counts{};
    u32 hud_layer_ids = 0; ///< free15 (under `mutex`, as hud_layers)
    /// FEAT-SGT-079 (free15): a HUD picture's clear key for the sequencer (bit 63: not a guest
    /// address): picture (layer * 2 + white), frame and scene-again generation.
    static u64 HudClearKey(u64 picture, u64 frame, u32 gen) {
        return u64{1} << 63 | (picture & 0x7fffff) << 40 | u64(gen & 0xff) << 32 | (frame & 0xffffffff);
    }
    /// GT7-UW: small pictures drawn with a depth buffer, and the frame (a race HUD's track
    /// and course maps are drawn so every frame; menus' HUDs take none).
    std::unordered_map<VAddr, u64> hud_depth_drawn; ///< by address
    /// FEAT-SGT-079 (free23): hud_depth_drawn's own lock (a leaf: nothing is taken under it), at
    /// its three users (the HUD-map draw, the race-HUD note, the resolve). Groundwork: all of them
    /// still hold `mutex` too (the display family's take), so a later slice can drop that take.
    std::mutex hud_depth_mutex;
    /// FEAT-SGT-079 (free26): ImageEntry::written_by_job's lock (by the entry's address), and its two users: a
    /// multi-sample depth's write noted with its job, and the positions read as of a job (the latest write by an
    /// earlier job; none kept: written_locations).
    std::array<std::mutex, 8> locations_mutex;
    void NoteWrittenLocations(const Native::ImageEntry& entry, const SampleLocations::Pattern& pattern, u64 job);
    SampleLocations::Pattern WrittenLocationsAsOf(const Native::ImageEntry& entry, u64 job);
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
        Native::RelaxedField<bool> hud_batch_open{false}; ///< HUD records wait in the HUD lists (free2: relaxed atomic)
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
    /// FEAT-SGT-079 (free25): whether View would find the view made already (no view made).
    bool HasView(const Native::ImageEntry& entry, const VideoCore::ImageViewInfo& info, ViewUse use);
    /// explicit_lod (FIX-GT7-182): the shader reads this S# at a level it chose, which must not
    /// get the DLSS texture bias (DLSS-GT7-002).
    vk::Sampler SamplerFor(const AmdGpu::Sampler& sharp, AmdGpu::BorderColorBuffer border,
                           bool is_depth, bool explicit_lod);
    /// The sampler for an S# as SamplerFor adjusted it (FIX-GT7-002's lookup and pool), with the
    /// DLSS texture bias SamplerFor chose for it.
    vk::Sampler MakeSampler(const AmdGpu::Sampler& sharp, AmdGpu::BorderColorBuffer border,
                            bool is_depth, float resolution_bias);

    /// free_begin (FEAT-SGT-079, free27): a draw without `mutex` begins it; it takes `mutex` (counted) before
    /// anything but its own context's own ring's list. Returns whether it is still without it.
    bool AcquireList(Stream& s, bool free_begin = false);
    /// FEAT-SGT-079 (free27): a list begun without `mutex`: takes it for `reason` (counted).
    static void FreeBeginTake(u32 reason);
    /// FEAT-SGT-079 (free27): the opening full barrier of a list begun without `mutex`.
    void OpeningBarrierFree(Stream& s);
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
    /// PERF-SGT-450: the list length at which an idle GPU is fed (0: never).
    static u32 FeedGpuMin();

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
        std::atomic<u64> bound{0}, stale{0};      ///< by the recorder (free2: atomics)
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

    /// FEAT-SGT-079: whether a dirty_pages list holds anything, kept in step with it under
    /// write_books_mutex and read with no lock on the per-bind path (a relaxed atomic that copies
    /// and moves, so Region and Mirror stay movable).
    struct DirtyFlag {
        std::atomic<bool> value{false};
        DirtyFlag() = default;
        DirtyFlag(bool on) noexcept : value{on} {}
        DirtyFlag(const DirtyFlag& other) noexcept : value{other.Any()} {}
        DirtyFlag& operator=(const DirtyFlag& other) noexcept {
            Set(other.Any());
            return *this;
        }
        bool Any() const {
            return value.load(std::memory_order_relaxed);
        }
        void Set(bool on) {
            value.store(on, std::memory_order_relaxed);
        }
    };
    /// NAT-114: a range shaders write that no single imported view holds lives in a buffer of
    /// its own on the GPU (a region), filled from guest memory when made; every later binding
    /// over it uses the region, and CPU writes to its pages are copied in before the next use.
    struct Region {
        VAddr begin = 0;
        VAddr end = 0;
        std::unique_ptr<Native::Rhi::Buffer> buffer;
        u64 made_job = 0; ///< FEAT-SGT-079 (free20): the job that made it (0: none known), for the vertex check
        u64 take_job = 0; ///< FEAT-SGT-079 (free35): the highest job that took CPU-written pages of it (atomic_ref)
        /// FEAT-SGT-079 (free35): the highest job above made_job whose region its make took in (0: none; free22's
        /// "not carried": what jobs from it on wrote there is not in this region).
        u64 late_job = 0;
        /// FEAT-SGT-079 (free35): the ranges its make filled from guest memory (only with a job, at FREE35).
        std::vector<std::pair<VAddr, VAddr>> made_gaps;
        /// FEAT-SGT-079 (free36, under write_books_mutex): the CPU-written pages its refreshes took since its make
        /// (made by a job, at FREE36), for a lower job's make that takes it in (MakeRegion).
        std::unique_ptr<std::unordered_set<VAddr>> taken_since_make;
        /// FEAT-SGT-079 (free37, under write_books_mutex): per CPU-written page its refreshes took, the highest job
        /// that took it (at FREE37_TAKE; carried through makes). With take_job, read by lower jobs' uses.
        std::unique_ptr<std::unordered_map<VAddr, u64>> take_jobs;
        /// FEAT-SGT-079 (free40, under write_books_mutex): per page a refresh copied by changed runs only, the highest
        /// job that did and the 16-byte pieces it copied (a set bit per piece; at FREE40_RUNS; carried through makes).
        std::unique_ptr<std::unordered_map<VAddr, std::pair<u64, std::array<u64, 4>>>> take_runs;
        std::vector<VAddr> dirty_pages; ///< written by the CPU since the last use
        DirtyFlag dirty_any; ///< FEAT-SGT-079: !dirty_pages.empty(), read with no lock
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
        /// PERF-GT7-262 (SHADGT_FLUSH_REGION_CURRENT): some of its pages may be in
        /// flush_current_pages (a use looks at them even with nothing dirty). Set and cleared
        /// under region_dirty_mutex; read with no lock.
        DirtyFlag flush_current_any;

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
            dirty_any.Set(true); // FEAT-SGT-079 (the caller holds write_books_mutex)
        }
    };
    bool read_clean_sources = false;
    bool dedup_download_pages{};
    std::map<VAddr, Region> regions; ///< by begin; guarded by mutex
    /// PERF-SGT-046: `regions` as flat sorted arrays for RegionOver (about 230 regions in a GT7
    /// race fit in L1; the tree's nodes are scattered). Rebuilt after every change of `regions`,
    /// with buffer_map_mutex held exclusively.
    std::vector<VAddr> region_begins;
    std::vector<VAddr> region_ends;
    std::vector<Region*> region_ptrs;
    void RebuildRegionIndex();
    /// recorder: incremented whenever region storage is replaced. FEAT-SGT-079 (free8): atomic (a
    /// draw without `mutex` reads it in BindStagesStable; written under `mutex` and the map lock).
    std::atomic<u64> regions_taken_in{};
    /// FEAT-SGT-079 (S14): regions_taken_in as this recorder's view counts it (in a job at
    /// SHADGT_RECORDER_B_DOWNSTREAM=14); regions_taken_in elsewhere. Equal in turn.
    u64 TakenInNow() const {
        if (region_writers) [[unlikely]] return const_cast<NativeRenderer*>(this)->S14TakenIn();
        return regions_taken_in;
    }
    std::mutex region_dirty_mutex;   ///< pending_region_writes (CPU write faults: any thread)
    std::vector<std::pair<VAddr, VAddr>> pending_region_writes;
    std::vector<std::pair<VAddr, VAddr>> pending_stack_retirements;
    std::atomic<bool> has_pending_region_writes{false};
    u64 region_writes_sorted = 0; ///< FEAT-SGT-094: times SortRegionWrites had any
    /// FIX-173: region pages as guest memory held them before the CPU's first write since they
    /// were last copied in (taken at the write fault; guarded by region_dirty_mutex).
    std::unordered_map<VAddr, std::unique_ptr<std::array<u8, 4096>>> page_snapshots;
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
    std::unordered_map<VAddr, std::vector<std::pair<VAddr, VAddr>>> downloaded_ranges;
    /// PERF-GT7-262 (SHADGT_FLUSH_REGION_CURRENT=1; 2 = on and off in turns every 10 s): whole
    /// region pages a write-back flush copied into the region GPU-side (the picture's region copy
    /// in the same list covers the page) and so did not mark. The page's mark (dirty page and
    /// whole-page download) is held here instead (under region_dirty_mutex): a use that takes
    /// nothing there drops it (the region holds what the take would copy in, from the same
    /// bytes, and the take would have consumed the download); a take of the page (the CPU wrote
    /// it since) files the download first, so that take copies what it copies today; a merge
    /// files the mark on the new region; an unmap or remap drops it with downloaded_ranges.
    std::set<VAddr> flush_current_pages;
    static int FlushCurrentMode();
    static bool FlushCurrentArm(); ///< whether a flush holds the marks now (mode 1, or its arm)
    static void FlushCurrentCount(u64 held, u64 marked); ///< a flush's pages held and marked
    /// A use of [begin, end) that takes nothing: the held pages there are dropped (counted).
    void FlushCurrentUse(Region& region, VAddr begin, VAddr end);
    /// A take of `pages` (sorted) in [begin, end): their held pages' downloads are filed, the
    /// other held pages there are dropped. Before the take reads downloaded_ranges.
    void FlushCurrentFile(Region& region, VAddr begin, VAddr end, std::span<const VAddr> pages);
    /// MakeRegion: the held pages over the new region become marks on it (`marks` for the map).
    void FlushCurrentMerge(Region& region, std::vector<std::array<VAddr, 3>>& marks);
    void FlushCurrentFrame(); ///< per frame: the checks, the arms' frame times, the 10 s line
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
    Region* RegionOverAnswer(VAddr address, u64 size); ///< FEAT-SGT-079 (free3): RegionOver's lookup
    /// PERF-SGT-284: GT7's occlusion-pass binding redirected to its video-memory copy (buffer,
    /// offset); a null stage writes the pending pass back to guest memory.
    std::optional<std::pair<vk::Buffer, u64>> GridScratch(const Shader::Info* stage, VAddr base,
                                                          u64 size);
    /// FIX-GT7-184: no committed page, no region and no picture of the GPU's in the texture's
    /// guest range.
    bool NothingToRead(const VideoCore::ImageInfo& info);
    Region* MakeRegion(VAddr address, u64 size, bool write);
    void RefreshRegion(Region& region, VAddr address, u64 size);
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
        DirtyFlag dirty_any; ///< FEAT-SGT-079: !dirty_pages.empty(), read with no lock
        u64 used_frame = 0;
        u64 used_sent = 0; ///< FEAT-SGT-079 (stamps1): the highest used frame recorded (atomic_ref)
        std::vector<u64> hashes; ///< FIX-176: guest memory per 64 KB granule when last verified
        /// FEAT-SGT-079 (KEEPS): as ImageEntry::keep_state (0 in the map, 1 kept, 2 released);
        /// read and written through std::atomic_ref.
        u8 keep_state = 0;
        u64 dropped_job = 0; ///< FEAT-SGT-079 (free19): the job that took it out (MirrorErase; 0 none)
        /// FEAT-SGT-079 (free34): the highest job whose list holds a fill of it (its make, a take of its dirty
        /// pages; 0 none or no job); read and written through std::atomic_ref.
        u64 filled_job = 0;
        u8 filled_kind = 0; ///< free34: what that fill was (1 the make, 2 a page take); atomic_ref, for the counts
        /// FEAT-SGT-079 (free40): the highest job whose list holds its make (0 none or no job); atomic_ref.
        u64 made_job = 0;
        /// free40 (under write_books_mutex): per page a take copied in, the highest job that took it.
        std::unique_ptr<std::unordered_map<VAddr, u64>> take_jobs;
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
    /// FEAT-SGT-079 (free19, SHADGT_RECORDER_B_VERTEX_CHECK=<n>, 1 in n draws, default 512 at a configured
    /// FREE of 2 or 3, 0 off): a draw's first vertex stream as the GPU reads it at the draw's place in its
    /// list (copied out there, after a full barrier) against guest memory as the recorder saw it when it
    /// recorded the draw. A difference: the bound buffer did not hold the job's bytes.
    struct VertexCheckEntry {
        std::unique_ptr<Native::Rhi::Buffer> buffer; ///< the bytes, then a done word
        std::vector<u8> snapshot;                    ///< guest memory at record time
        u64 bytes = 0;
        VAddr base = 0;
        u64 job = 0, frame = 0, program = 0;
        const char* path = nullptr;
        u32 bound = 0, stride = 0, stream = 0;
        int owner = -1;
        bool free_draw = false;
        std::chrono::steady_clock::time_point at{};
        /// FEAT-SGT-079 (free20): a region-bound read: the region (as the draw found it), whether the buffer
        /// and offset bound are that region's, and per page of the read whether guest memory is its reference
        /// (1: a page the CPU wrote since the region was made and no GPU work wrote since its copy; 2: of
        /// those, one GPU work wrote since its copy; 0: unknown, no CPU write recorded: GPU-written bytes or
        /// bytes a make or fill should have put there, which this check cannot tell apart).
        VAddr region_begin = 0, region_end = 0;
        u64 region_made_job = 0;
        bool region_found = false, region_bound_same = false;
        u32 region_dirty_now = 0; ///< pages of the read still dirty (not copied) at record time
        std::array<u8, 2> page_ref{};
    };
    std::mutex vertex_check_mutex;
    std::vector<VertexCheckEntry> vertex_checks;
    /// [0] checked, [1] differed, [2] of them guest memory changed since record, [3] never replayed
    /// (dropped after 30 s), [4] taken (copies recorded), [5] differed in a draw recorded without mutex.
    /// free20: [6] differed on bytes whose reference is guest memory (must be 0), [7] differed only on
    /// region pages that may hold GPU-written bytes (not a fault: guest memory is not their reference),
    /// [8] index reads checked, [9] index reads that differed on reference bytes (must be 0),
    /// [10] region reads whose bound buffer or offset is not the region's found again (must be 0).
    /// [7] is only the pages GPU work wrote after a CPU copy; [11] differed on pages of unknown reference.
    static inline std::array<std::atomic<u64>, 14> vertex_check_counts{}; // free22: [12] whole, [13] pattern
    static u32 VertexCheckEvery();
    struct VertexIndexState; // defined below
    void CheckVertexBytes(const GraphicsPipeline& pipeline, const VertexIndexState& v);
    void PollVertexChecks();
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
    /// FEAT-SGT-079: a leaf lock (nothing else is locked while it is held) that counts how
    /// often it was taken and how often it was found held. FEAT-SGT-079 (free30): counted only for the
    /// line that reads the counts (SHADGT_RECORDER_B_LOCKS=1) or LOCKTIME=1: otherwise two shared atomics a take.
    static bool LeafCounts() {
        static const bool on = [] {
            const char* locks = std::getenv("SHADGT_RECORDER_B_LOCKS");
            const char* timed = std::getenv("SHADGT_RECORDER_B_LOCKTIME");
            return (locks && locks[0] == '1') || (timed && timed[0] == '1');
        }();
        return on;
    }
    struct CountedMutex {
        std::mutex m;
        std::atomic<u64> taken{0}, contended{0};
        void lock() {
            if (!LeafCounts()) {
                m.lock();
                return;
            }
            if (!m.try_lock()) {
                contended.fetch_add(1, std::memory_order_relaxed);
                m.lock();
            }
            taken.fetch_add(1, std::memory_order_relaxed);
        }
        void unlock() {
            m.unlock();
        }
    };
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_STOP=1): the stop rule. A recorder is "in a work" from
    /// the work's start to its end. One that is about to change the region or mirror maps, or
    /// to evict pictures, asks for a stop first, before it takes any lock: it waits until the
    /// other recorder is not in a work, and that one parks at its next work's start until the
    /// change is done. So no memo's generation compare and the read after it can straddle a free.
    /// While the two record in turn the other is never in a work: nothing waits.
    /// FEAT-SGT-079 (free9): N-shaped: every flag is kept per recorder (StopIndex), and the asker
    /// waits until every other recorder is at rest; a work parks while any other recorder asks.
    static constexpr u32 kStopRecorders = 8;
    static u32 StopIndex();
    std::array<std::atomic<u32>, kStopRecorders> turn_in_work{};
    std::array<std::atomic<u32>, kStopRecorders> turn_stop_from{};
    /// FEAT-SGT-079: who holds the stop (0 none, else its recorder index + 1); one compare-and-
    /// swap from 0 decides. One that finds the other holding it gives "go" (turn_yielded), waits
    /// for the clear and asks again; the holder takes a recorder that gave "go" as at rest.
    std::atomic<u32> stop_holder{0};
    std::array<std::atomic<u32>, kStopRecorders> turn_yielded{};
    /// FEAT-SGT-079 (free8): a draw of this recorder without `mutex` waits for it (FreeEscalate);
    /// the holder (an asker holds `mutex`) takes it as at rest: it touches nothing until the asker
    /// lets `mutex` go. free7 waited the full 2 s for it there (the level-3 lock-up).
    std::array<std::atomic<u32>, kStopRecorders> turn_free_waiting{};
    std::atomic<u64> stop_free_waits{0}; ///< free8: stops that found the other waiting for `mutex`
    std::atomic<u64> phase_stop_gave_up{0}; ///< free8: stop_gave_up for the FREE_ALT phase line
    std::atomic<u64> free_rebinds{0}; ///< free8: draws bound again under `mutex` (a map change meanwhile)
    std::atomic<u64> free_rebind_targets{0}; ///< free11: of them, those whose targets changed
    std::atomic<u64> free_rebind_late{0};    ///< free12: targets changed after the draw's decisions
    std::atomic<u64> free_rebind_special{0}; ///< free12: of them, a display or HUD-map draw's
    /// free8: by recorder, stops granted while its draw waited for `mutex` (the map may have changed
    /// under that draw: it binds again once it holds `mutex`). free9: per recorder (StopIndex).
    std::array<std::atomic<u64>, kStopRecorders> turn_passed_over{};
    std::atomic<u64> stop_requests{0}, stop_waits{0}, stop_collisions{0}, stop_gave_up{0},
        stop_parks{0}, stop_yields{0};
    std::atomic<u64> stop_sort_skipped{0}; ///< write sorts past the early return that did not ask
    /// Outermost requests by site: make region, write sort, drop mirrors, drop regions,
    /// per-frame drops, pending mirrors, eviction, page copies.
    std::array<std::atomic<u64>, 8> stop_site_requests{};
    static inline thread_local u32 t_stop_depth = 0;
    static inline thread_local u32 t_work_depth = 0;
    /// FEAT-SGT-079: this thread's requests that gave "go" or waited (the other may have run).
    static inline thread_local u32 t_stop_disturbed = 0;
    static bool StopRuleOn();
    struct TurnWork {
        NativeRenderer& n;
        bool on;
        u32 me = 0;
        explicit TurnWork(NativeRenderer& renderer);
        ~TurnWork();
    };
    struct TurnStop {
        NativeRenderer& n;
        bool on;
        u32 me = 0;
        bool held = false;      ///< this request holds stop_holder
        bool disturbed = false; ///< it gave "go" or waited: the other recorder may have run
        u64 seen_generation = 0, seen_hard_generation = 0, seen_unmap_generation = 0;
        TurnStop(NativeRenderer& renderer, u32 site);
        ~TurnStop();
        bool Disturbed() const {
            return disturbed;
        }
        /// Disturbed, and a generation moved since the request began: what was looked up
        /// before it may be gone.
        bool Changed() const;
    };
    CountedMutex mirror_queue_mutex;   ///< mirror_candidates and pending_mirrors
    CountedMutex stencil_owners_mutex; ///< stencil_owners
    /// FEAT-SGT-079: the CPU-write books (the regions' and mirrors' dirty_pages, dirty_sorted and
    /// dirty_any, mirror_writes, dynamic_granules, dynamic_strikes). Not a leaf: taken before
    /// region_dirty_mutex and buffer_map_mutex where both are needed, never after them; no stop
    /// is asked while it is held.
    CountedMutex write_books_mutex;
    std::chrono::steady_clock::time_point locks_reported{};
    std::unordered_map<VAddr, MirrorCandidate> mirror_candidates; ///< by page of the range start
    std::vector<std::pair<VAddr, VAddr>> pending_mirrors;          ///< made at a list's start
    void QueueMirror(const std::pair<VAddr, VAddr>& range) {
        NoteMapChange(MapPendingRequeued); // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1)
        std::scoped_lock lock{mirror_queue_mutex};
        pending_mirrors.emplace_back(range);
        Native::LockTime::NoteOrdered(Native::LockTime::OrdMirrorQueue); // FEAT-SGT-079 (ordered1)
    }
    template <typename It>
    void QueueMirrors(It first, It last) {
        NoteMapChange(MapPendingRequeued, 0, 0, u64(std::distance(first, last))); // FEAT-SGT-079
        std::scoped_lock lock{mirror_queue_mutex};
        pending_mirrors.insert(pending_mirrors.end(), first, last);
    }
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
    /// FEAT-SGT-079 (S13): the regions over [begin, end) in order, as FirstRegion and a walk
    /// while begin < end give them; from this recorder's view at SHADGT_RECORDER_B_DOWNSTREAM=13
    /// in a job (a copy of its Regions), else the live map (lazily, as before). `lookup`: count it
    /// as FirstRegion does (SHADGT_RECORDER_B_MAP).
    using RegionList = boost::container::small_vector<Region*, 8>;
    struct RegionCursor {
        std::map<VAddr, Region>::iterator it, last;
        VAddr end = 0;
        RegionList view;
        size_t at = 0;
        bool from_view = false;
        bool More() const {
            return from_view ? at < view.size() : it != last && it->second.begin < end;
        }
        void Next() {
            if (from_view) ++at; else ++it;
        }
        Region& operator*() const {
            return from_view ? *view[at] : it->second;
        }
        Region* operator->() const {
            return &**this;
        }
    };
    RegionCursor RegionsFrom(VAddr begin, VAddr end, bool lookup = true);
    /// FEAT-SGT-079 (S13): the region that begins at `begin` (regions.find), from the view as above.
    Region* RegionAt(VAddr begin);
    const Region* RegionAt(VAddr begin) const {
        return const_cast<NativeRenderer*>(this)->RegionAt(begin);
    }
    /// FIX-SGT-042: logs a CP copy or fill written in place under a region (8 lines at most).
    void NoteInPlaceDma(VAddr address, u64 size, const char* what);
    /// The mirror holding all of the range, if any.
    Mirror* MirrorHolding(VAddr address, u64 size);
    Mirror* MirrorHoldingAnswer(VAddr address, u64 size); ///< FEAT-SGT-079 (free3): MirrorHolding's lookup
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=16, S16): as S15, and the mirror index is a
    /// job-stamped intent log the sequencer applies in job order to its own copy; MirrorHolding
    /// on a recorder in a job answers from its view (the sequencer's snapshot + the intents up to
    /// its job), checked against the live index (one in 64; every one with
    /// SHADGT_RECORDER_B_VIEW_CHECK=1). The generations read as of the job (RecorderCounter).
    bool S16() const {
        return mirror_view && S15();
    }
    /// The live mirror index was rebuilt (buffer_map_mutex held exclusively): its intent.
    void V1Rebuilt();
    /// Hands this thread's mirror intents to the sequencer (no map lock held).
    void V1Emit();
    struct V1EmitScope {
        NativeRenderer& n;
        ~V1EmitScope() {
            if (n.mirror_view) n.V1Emit();
        }
    };
    /// MirrorHolding from this thread's view (ound); false: answer from the live index.
    bool V1Holding(VAddr address, u64 size, Mirror*& found);
    void ReportV1();
    bool IsDynamic(VAddr begin, VAddr end, u64* blocked_granule = nullptr, u64* blocked_age = nullptr);
    std::optional<std::pair<vk::Buffer, u64>> MirrorBuffer(VAddr address, u64 size);
    bool RefreshMirror(Mirror& mirror);
    bool CopiedMirrors() const; // PERF-SGT-265
    void MakePendingMirrors();
    void DropMirrors(VAddr address, u64 size, u32 diagnostic_reason = ~u32{0});
    /// DropMirrors for a range the GPU writes in place. One it does this to again and again (made by that
    /// frame's reads, dropped by the next frame's write) is read in place from the third time on.
    void DropMirrorsWritten(VAddr address, u64 size);
    struct WrittenDrop {
        u64 frame = 0;
        u32 times = 0;
    };
    std::unordered_map<u64, WrittenDrop> written_drops; ///< by the range's first granule (write_books_mutex)
    void NoteMirrorDiagnostic(u32 reason,u64 requested_begin,u64 requested_end,
                              u64 expanded_begin,u64 expanded_end,u64 generation,
                              u64 granule = ~u64{0},u64 age = ~u64{0});
    /// NAT-146, FIX-GT7-086: regions and mirrors over the range go (with `mutex` held); how many.
    u32 DropRegionsOver(VAddr address, u64 size, u32 mirror_reason = ~u32{0});
    /// FIX-GT7-122: a range starting in GT7's per-frame memory and ending past its known end
    /// moves the end there (at most 64 MB past the listed end, through mapped memory).
    void NotePerFrameRange(VAddr address, u64 size);
    /// FIX-GT7-122: a region found inside GT7's per-frame memory: the regions there go before the
    /// next draw or dispatch binds anything (DropDuePerFrameRegions), not while one binds.
    void NotePerFrameRegion(const Region& region);
    /// FIX-GT7-122: drops the regions inside the per-frame memory when NotePerFrameRegion asked
    /// for it (with `mutex` held, before a draw's or dispatch's first binding).
    void DropDuePerFrameRegions();
    Native::RelaxedField<bool> per_frame_drop_due{false}; ///< FIX-GT7-122 (free2: relaxed atomic)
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
    /// PERF-SGT-062: a counter only the recorder writes (under `mutex`) that other threads may
    /// read: a relaxed atomic, bumped by a load and a store (no locked add on the hot path), read
    /// as a plain u64.
    struct RecorderCounter {
        std::atomic<u64> value{0};
        u8 which = 0; ///< FEAT-SGT-079 (S16): 0 buffer_generation, 1 buffer_hard_generation
        operator u64() const {
            // FEAT-SGT-079 (S16): on a recorder in a job, the value as of its job (V1GenRead).
            if (g_v1_generations.load(std::memory_order_relaxed)) [[unlikely]] return V1GenRead(value, which);
            return value.load(std::memory_order_relaxed);
        }
        /// The count itself, not as of the job (what a change is marked with: FEAT-SGT-084).
        u64 Live() const {
            return value.load(std::memory_order_acquire);
        }
        /// This thread's own bumps of buffer_generation. The count moved by more than these while an
        /// answer was looked up: another thread changed something, which the answer may not know of.
        static inline thread_local u64 t_own = 0;
        RecorderCounter& operator++() {
            t_own += which == 0;
            Native::LockTime::NoteOrdered(Native::LockTime::OrdGeneration); // FEAT-SGT-079 (ordered1)
            if (g_v1_generations.load(std::memory_order_relaxed)) [[unlikely]] { // FEAT-SGT-079 (S16): stamped with the job
                V1GenBump(value, which);
                return *this;
            }
            // FEAT-SGT-079: an atomic add; with two recorders a load and a store lose bumps.
            value.fetch_add(1, std::memory_order_relaxed);
            return *this;
        }
    };
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=16, S16): the generations' job-stamped book
    /// (vk_rasterizer_native_map.cpp); set once, the first time S16 is seen in force (V1GenStart).
    static inline std::atomic<bool> g_v1_generations{false};
    static u64 V1GenRead(const std::atomic<u64>& value, u8 which);
    static u64 V1GenReadBook(const std::atomic<u64>& value, u8 which); ///< V1GenRead, worked out from the book
    static u64 V1GenKept(const std::atomic<u64>& value, u8 which); ///< the count before a later job's first bump
    static void V1GenBump(std::atomic<u64>& value, u8 which, u64 n = 1);
    static void V1GenBumpNoJob(std::atomic<u64>& value, u8 which); ///< FEAT-SGT-079 (free14)
    void V1GenStart();
    /// FEAT-SGT-079 (S16, views2): a texture memo hit on a recorder in a job, classified by what
    /// would make the job hard in the free-jobs build (counted only; nothing changes).
    static void V2ClassifyHit(const Native::ImageEntry& entry);
    /// FEAT-SGT-079 (S16, views2): samplers_dropped as of the job (which 3), as the generations.
    u64 SamplersDropped() const {
        if (g_v1_generations.load(std::memory_order_relaxed)) [[unlikely]] return V1GenRead(samplers_dropped, 3);
        return samplers_dropped.load(std::memory_order_acquire);
    }
    RecorderCounter buffer_generation;
    RecorderCounter buffer_hard_generation{.which = 1}; ///< PERF-GT7-047: what the change log doesn't tell
    /// FEAT-SGT-084: by 64 KB of guest memory (hashed, 4096 slots, 32 KB), the buffer_generation
    /// a region or mirror change over it made. Stamped before buffer_generation moves on, so a
    /// bind that read the generation sees every stamp up to it; collisions only say "changed".
    std::array<std::atomic<u64>, 4096> buffer_stamps{};
    static constexpr u32 BufferStampShift = 16;
    static constexpr u64 BufferStampSlot(u64 granule) {
        return (granule * 0x9E3779B97F4A7C15ull) >> 52;
    }
    void StampBuffers(VAddr begin, VAddr end) {
        map_changes_begun.fetch_add(1, std::memory_order_acq_rel); // FEAT-SGT-079: see MapsReady
        const u64 next = buffer_generation.Live() + 1; // the live count, whatever job this is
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
    /// FEAT-SGT-084 with several recorders (FEAT-SGT-079). Stamps are in the live count's numbers, so
    /// what is asked of them (BuffersUntouched) is kept and compared by the live count too, never by
    /// the count as of the job (which leaves later jobs' changes out, and says how many in its top
    /// bits). An answer found while a later job's change was left out does not know of that change
    /// although its stamp is as old: it is kept with 0, "changed since" wherever anything ever was.
    u64 RangeEpoch() const {
        return buffer_generation.Live();
    }
    /// No later job's change is left out of what this job sees. Asked when an answer is kept: the
    /// changes up to the epoch read before it was looked up are then all in it.
    bool RangeSettled() const {
        const u64 seen = buffer_generation; // first: a change between the two says "no"
        return seen == buffer_generation.Live();
    }
    /// Whether every change up to the count read before this is in the maps (a change moves the count
    /// before it is made). Asked before a lookup whose answer is kept, by a draw without `mutex`;
    /// under it nobody else is changing them.
    bool MapsReady() const {
        const u64 begun = map_changes_begun.load(std::memory_order_acquire); // first
        return map_changes_done.load(std::memory_order_acquire) >= begun ||
               !Native::LockTime::FreeLock::Unlocked();
    }
    std::atomic<u64> map_changes_begun{0}; ///< StampBuffers
    std::atomic<u64> map_changes_done{0};  ///< an index made again: all begun before it are in it
    void MapsChanged() {
        if (map_change_depth != 0) return; // (OpenMapChange: another is still being made around this one)
        map_changes_done.store(map_changes_begun.load(std::memory_order_relaxed), std::memory_order_release);
    }
    u32 map_change_depth = 0; ///< under `mutex`, as every change of the maps
    /// Held over a change that makes others, or an index again, before it is in the maps itself: a
    /// region's make drops the mirrors over it first.
    struct OpenMapChange {
        NativeRenderer& n;
        explicit OpenMapChange(NativeRenderer& renderer) : n{renderer} {
            ++n.map_change_depth;
        }
        ~OpenMapChange() {
            --n.map_change_depth;
            n.MapsChanged();
        }
        OpenMapChange(const OpenMapChange&) = delete;
        OpenMapChange& operator=(const OpenMapChange&) = delete;
    };
    /// Whether what was remembered to be bound from the region (mirror) is bound from it for this
    /// job: nothing to copy in first, and no later job made or filled it, or took pages of it
    /// (FEAT-SGT-079 free34, 35, 37). Else the full lookup.
    static bool RegionFresh(const Region& region);
    static bool MirrorFresh(const Mirror& mirror);
    /// What moves every remembered range: the end of the per-frame memory, unmaps, the imported views
    /// (`views`; 0 for what binds none) and hard changes. A dropped region's or mirror's buffer goes
    /// later than its stamp, so its release (UnmarkedReleases) need not be in it.
    u64 RangeCut(u64 views) const; // (vk_rasterizer_native_internal.h)
    /// OPT-003: what the last lookup can be remembered as (set by GuestBufferLookup).
    enum class MemoKind : u8 { None, Region, Mirror, InPlace };
    /// OPT-004: the mirror the last GuestBuffer bound from (none when it bound anything else).
    /// FIX-170 (diagnosis): SHADGT_NATIVE_SNAPSHOT_BELOW, 0 when off.
    static u64 SnapshotBelow();
    /// A copy of the range as it is now (NAT-106 zeros where the CPU can't read).
    std::optional<std::pair<vk::Buffer, u64>> SnapshotRange(VAddr address, u64 size);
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
    /// FEAT-SGT-079 (HITS, SHADGT_RECORDER_B_HITS=1, test; off by default): a lookup hit writes
    /// nothing shared. Inside a hit run (a stage's buffer or texture binds, a draw's vertex
    /// lookups) the stamps a hit made in place (a picture's last use and sampled frame, a
    /// mirror's used frame, the compute texture counts) go to this thread's records instead, and
    /// are applied before any work that is not a hit (a miss, a lookup with work, anything that
    /// can begin a list, make, drop or evict) and when the run ends: whatever reads them (eviction,
    /// mirror retirement, the one-off checks) sees what it sees today. See HitApply.
    static bool HitsOn();
    /// Whether this thread is in a hit run (records instead of stamps).
    static bool HitRunOpen();
    void HitStampTexture(Native::ImageEntry& entry, bool sampled);
    void HitStampMirror(Mirror& mirror);
    void HitCountCompute(u32 bindings);
    /// Applies this thread's records (no-op when there are none).
    void HitApply();
    /// A shared write a hit still makes in place (kind: HitShared*), counted in a run.
    static void HitShared(u32 kind);
    /// A reader of the stamps: none of this thread's records may be waiting (counted).
    static void HitReaderCheck();
    struct HitRun {
        NativeRenderer& n;
        bool open = false;
        explicit HitRun(NativeRenderer& renderer);
        ~HitRun();
        HitRun(const HitRun&) = delete;
        HitRun& operator=(const HitRun&) = delete;
    };
    void ReportHits();
    /// FEAT-SGT-079 (stamps1, SHADGT_RECORDER_B_HITS=2, needs SHADGT_RECORDER_B_KEEPS=1; test, off by
    /// default): HITS=1, and the stamps (a picture's last use and sampled frame, a mirror's used
    /// frame) a recorder makes in a job, its hits' records and the in-place sites alike, go down its
    /// own ring as records the sequencer stores when it replays the list (StampsApply); nothing in
    /// a recorder's job stores them. See Native::StampUse. Readers decide with the larger of stored
    /// and recorded (the check's shadow), counting where the stored stamp alone differs.
    static bool StampsWanted();
    /// The record hook (Native::g_stamp_record): true when recorded.
    static bool StampRecord(Native::ImageEntry& entry, u64 at, u8 what);
    /// A mirror's used frame, stored as before or (stamps1, a recorder in a job) recorded.
    void MirrorStamp(Mirror& mirror) {
        if (Native::g_stamp_record.load(std::memory_order_relaxed)) [[unlikely]] {
            if (StampRecordMirror(mirror, frame)) return;
        }
        // Read first: the line is shared, and nearly always has this frame already.
        if (std::atomic_ref<u64>{mirror.used_frame}.load(std::memory_order_relaxed) == frame) return;
        // FEAT-SGT-079 (free7): a relaxed atomic store of the frame (both recorders store the same
        // frame; its readers take the larger stamp): no `mutex` needed for it in a free draw.
        if (Native::LockTime::FreeLock::Unlocked()) [[unlikely]] {
            std::atomic_ref<u64>{mirror.used_frame}.store(frame, std::memory_order_relaxed);
            return;
        }
        Native::LockTime::NoteFreeRead(Native::LockTime::FreeMirrorStamp); // FEAT-SGT-079 (free2): stored in place
        mirror.used_frame = frame;
    }
    static bool StampRecordMirror(Mirror& mirror, u64 at);
    /// A mirror's used frame as a reader decides with it (see Native::StampBefore).
    static bool MirrorUsedBefore(const Mirror& mirror, u64 before, Native::StampReader reader) {
        if (!Native::g_stamp_record.load(std::memory_order_relaxed)) [[likely]] return mirror.used_frame < before;
        return Native::StampDecide(std::atomic_ref<u64>(const_cast<u64&>(mirror.used_frame)).load(std::memory_order_relaxed),
                                   std::atomic_ref<u64>(const_cast<u64&>(mirror.used_sent)).load(std::memory_order_relaxed),
                                   before, reader);
    }
    static constexpr u64 StampIdleMirror(u64 at, u64 idle) {
        return Native::StampIdle(at, idle);
    }
    /// The sequencer: a list's stamp records stored (max with what is there), counted.
    static void StampsApply(std::span<const std::pair<Native::ImageEntry*, u64>> textures,
                            std::span<const std::pair<void*, u64>> mirrors);
    /// Sends this thread's records down its own ring (false: no own ring open here).
    bool StampsSend(std::vector<std::pair<Native::ImageEntry*, u64>>& textures,
                    std::vector<std::pair<void*, u64>>& mirrors);
    /// FEAT-SGT-079 (KEEPS, SHADGT_RECORDER_B_KEEPS=1, test; off by default): a mirror or picture
    /// taken out of its map is retired as before (index, books, generation, watch ranges) but its
    /// object, buffer or image and views are kept, so a recorder that still names one never
    /// meets it freed. Each drop is stamped with the highest job any recorder has taken (read
    /// after the unlink) and sends a marker down its own ring; the sequencer frees the keep once
    /// it met that marker and every job up to the stamp is recorded. The freed shell waits 2 s
    /// (keep_state 2) so a late reader is counted, not crashed. Off: erased and destroyed as before.
    /// See vk_rasterizer_native_eviction.cpp.
    static bool KeepsOn();
    struct KeepBook;
    std::shared_ptr<KeepBook> keep_book;
    /// Erases a mirror (under buffer_map_mutex, as before), or with KEEPS takes its node out and
    /// keeps it. Returns the next mirror.
    std::map<VAddr, Mirror>::iterator MirrorErase(std::map<VAddr, Mirror>::iterator it);
    static bool KeepMirrorShells(); ///< FEAT-SGT-079 (free19): mirror shells kept for the run
    /// EvictImages: the pictures its Evict calls took out and the views on_evict took from them;
    /// `pooled` of them gave their image to the recycle pool (not kept), `bypassed` went as
    /// before (memory pressure).
    void KeepImages(std::vector<std::unique_ptr<Native::ImageEntry>>&& entries,
                    std::vector<vk::UniqueImageView>&& views, u32 pooled, u32 bypassed);
    /// This thread's keeps since its last flush go to the book, with one marker on its own ring.
    /// Called with no map lock held (KeepFlush at the droppers' starts runs it at their ends).
    void KeepsFlush();
    /// EvictImages, each frame: views the sequencer freed go to retired_views, and a sweep.
    void KeepsFrame();
    void KeepsStart(); ///< the constructor: the book (KeepsFrame and the sequencer read it unlocked)
    /// The sequencer, at each submit it notes (ResolveRetireMarks, S3 and up): frees what is due.
    void KeepsSequencerSweep();
    void KeepsClose(); ///< ~NativeRenderer: everything kept goes, as before
    void ReportKeeps();
    /// A hit reading a picture or mirror: counted when it was kept (1) or released (2).
    static void KeepTouch(const Native::ImageEntry& entry);
    static void KeepTouchMirror(const Mirror& mirror);
    static void KeepReleasedBind(); ///< FEAT-SGT-079 (free9): a bind met a released mirror
    struct KeepFlush {
        NativeRenderer& n;
        ~KeepFlush() {
            if (KeepsOn()) n.KeepsFlush();
        }
    };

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
    /// WIDE-019 (diagnosis): a menu UI draw, outside races. WIDE-022: the proxy a menu draw goes
    /// into (null: the UI layer). FEAT-SGT-079 (free13): kept per context (Ctx().hud_spread,
    /// menu_ui, hud_rect, hud_image).
    vk::Extent2D hud_size{};
    void SeedWideUi(const Native::ImageEntry& target, bool full);

    void ResolveUiDisplay(VAddr address, bool keep);
    void SyncUiReads(std::span<const Shader::Info* const> stages);
    void SyncUiRange(VAddr address, u64 size, bool keep);
    /// DIAG-GT7-001: GPU timestamps of the main stream's lists.
    static bool GpuTimeOn();
    void GpuTimeBegin(Stream& s);
    void GpuTimeMark(Stream& s);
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
    /// PERF-SGT-062: BindStages as it always was: every state change done where binding asks.
    void BindStagesNow(std::span<const Shader::Info* const> stages, const AmdGpu::Regs& regs,
                       bool compute, DrawBindings& b);
    /// PERF-SGT-062 (SHADGT_BIND_COMMIT): bind with the content-only work queued, then commit it
    /// in order; on a failed check the queue is dropped and the work binds again at once.
    void BindStagesCommitted(std::span<const Shader::Info* const> stages, const AmdGpu::Regs& regs,
                             bool compute, DrawBindings& b);
    /// PERF-SGT-062: whether bind-then-commit runs for the next work (the switch, or its arm in
    /// the alternating mode).
    bool BindCommitOn();
    /// PERF-SGT-062: while binding queues, puts the op in the commit list (true: queued, the
    /// caller does nothing now).
    enum class CommitKind : u8 { RefreshRegion, RefreshMirror, ApplyRewrite, SyncDepthTwin,
                                 RefreshSources };
    bool QueueCommit(CommitKind kind, void* target, VAddr address = 0, u64 size = 0);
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
    /// FEAT-SGT-079 (free30): the picture's sources flag is clear for a later job's copy, not for this
    /// job: its sources are looked at as of it (after QuietPicture read the flag).
    bool SourcesTakenLater(const Native::ImageEntry& entry) const;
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
    /// The stage's pictures that move, each from its memo, into sets.moves (keep: what was found of
    /// a memo is noted in it): false when one can't be had so.
    bool FindMoves(PictureSets& sets, const PicturePlan& plan, const Shader::Info& stage,
                   const DrawBindings& b, bool keep);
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
    /// A list's table windows, free once the GPU ran it at `tick`.
    void GiveBackTableWindows(std::vector<u32> windows, u64 tick);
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
#if !defined(NDEBUG)
        bool timed = false; ///< PERF-SGT-335: the recorder times this draw (one in 16)
#endif
        Shader::PushData push{};
    };
    BindInputs TakeBindInputs(Stream& s, const DrawBindings& b);
    /// PushBindings' work, into `cmdbuf`, from `inputs` instead of the recorder's state.
    void PushBindingsWith(const Pipeline& pipeline, vk::PipelineBindPoint bind_point,
                          DrawBindings& b, Stream& s, const CmdBuf& cmdbuf,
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
        /// FEAT-SGT-079 (free14): how the vertex streams and the index buffer were found (static
        /// labels, for the handle check's DEAD line; null: not noted).
        const char* vertex_path = nullptr;
        const char* index_path = nullptr;
        /// FEAT-SGT-079 (free19): the stream the vertex check reads (its guest base, how it was bound:
        /// Bound, or 3 the near mirror; 0xff: none).
        VAddr check_base = 0;
        u32 check_bound = 0;
        u32 check_index = 0xff;
        VAddr check_index_base = 0; ///< FEAT-SGT-079 (free20): the index read (GuestBuffer's), for the check
        u64 check_index_bytes = 0;
        u32 check_index_bound = 0;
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
        static constexpr u32 NumberBits = 13;
        static_assert(Count == 1u << NumberBits);
        static constexpr u32 IndexWays = 4, IndexSets = Count * 2 / IndexWays;
        static constexpr u32 None = ~0u;
        static constexpr size_t MaxOrder = 32768; ///< draws of a frame whose order is kept
        std::unique_ptr<VertexRecord[]> pool = std::make_unique<VertexRecord[]>(Count);
        /// The records of the last frame's draws and of this one's so far: tag << 32 | number.
        std::vector<u64> order_last, order_now;
        size_t cursor = 0; ///< the next in order_last
        /// By VertexKey's hash: a set of four side by side (16 bytes), each the hash's top bits over the
        /// record's number. With one place a key, two keys on it threw each other out; the order of
        /// the last frame hid that until chunks of draws began to change recorders.
        std::vector<u32> index = std::vector<u32>(IndexSets * IndexWays, None);
        std::vector<u32> used = std::vector<u32>(Count, 0);          ///< frame of the last use
        std::vector<u32> place = std::vector<u32>(Count, None);      ///< first one in order_last
        u32 made = 0, hand = 0;
        std::vector<std::unique_ptr<VertexLayout>> layouts; ///< number - 1
        tsl::robin_map<u64, u32> layout_numbers;            ///< by hash
        /// The draw being recorded: its V#s, their addresses (on a match), its key.
        std::array<AmdGpu::Buffer, 32> raw{};
        std::array<VAddr, 32> bases{};
        VertexKey key{};
        u64 mixed = 0;        ///< the key's hash: tag << 32 | slot of index
        u32 count = 0;        ///< V#s
        u32 stale = None;     ///< its record, which no longer holds
        bool key_known = false;
        static u64 Hash(const VertexKey& key) {
            u64 mixed = key.lo ^ (key.index * 0x9E3779B97F4A7C15ull);
            mixed ^= (u64(key.index_count) << 32 | key.pipeline) * 0x165667B19E3779F9ull;
            mixed ^= mixed >> 29;
            mixed *= 0xBF58476D1CE4E5B9ull;
            mixed ^= mixed >> 32;
            return mixed;
        }
        static u32 IndexEntry(u64 hash, u32 number) {
            return u32(hash >> (32 + NumberBits)) << NumberBits | number;
        }
        u32* IndexSet(u64 hash) {
            return &index[size_t(hash & (IndexSets - 1)) * IndexWays];
        }
        /// The record of `key` (its hash in `mixed`), or None.
        u32 FindIndexed() {
            const u32* const ways = IndexSet(mixed);
            const u32 wanted = IndexEntry(mixed, 0);
            for (u32 i = 0; i < IndexWays; ++i) {
                const u32 number = ways[i] & (Count - 1);
                if (ways[i] != None && (ways[i] & ~(Count - 1)) == wanted && pool[number].key == key) return number;
            }
            return None;
        }
        /// Files record `number`, which now holds `key`: over an empty place, one whose record was made
        /// for another key since, or the one used longest ago.
        void FileIndexed(u32 number, u32 now) {
            u32* const ways = IndexSet(mixed);
            const u32 entry = IndexEntry(mixed, number);
            u32 pick = 0, pick_age = 0;
            for (u32 i = 0; i < IndexWays; ++i) {
                if (ways[i] == entry) return;
                u32 age = None;
                if (ways[i] != None) {
                    const u32 other = ways[i] & (Count - 1);
                    const u64 hash = Hash(pool[other].key);
                    if (IndexSet(hash) == ways && IndexEntry(hash, other) == ways[i]) {
                        age = std::min(now - used[other], None - 1);
                    }
                }
                if (i == 0 || age > pick_age) pick = i, pick_age = age;
            }
            ways[pick] = entry;
        }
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
    bool RunNeedsBarrier(const Stream& s, const DrawBindings& b, const Shader::Info& cs,
                         bool recorded,
                         std::optional<u64> texel = std::nullopt) const; // PERF-GT7-057: texel
    void NoteWrites(const Targets* targets, const DrawBindings& b);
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
    /// stamp_sampled = false (FEAT-SGT-079, HITS): the sampled frame is recorded by the caller.
    void SeqBind(const Native::ImageEntry& entry, const AmdGpu::Image& tsharp, bool storage,
                 u64 program, bool stamp_sampled = true);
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
    std::string probe_bound;
    std::vector<DrawProbe> draw_probes;
    /// DIAG-169's match for this draw. FEAT-SGT-079 (free21): per recorder thread (set and taken by its draw).
    static inline thread_local const Native::ImageEntry* probe_sampled = nullptr;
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
    /// some of them wait for the next global barrier. FEAT-SGT-079 (free19): a relaxed atomic (every draw's
    /// NeedsBarrierFor reads it, also in a draw recording without `mutex`; its writers hold `mutex`).
    Native::RelaxedField<bool> writebacks_due{false};
    std::vector<const Native::ImageEntry*> dump_entries; // NAT-116
    /// NAT-123: GPU-written images the dumped frame sampled, by texture key.
    std::vector<std::pair<std::string, const Native::ImageEntry*>> dump_textures;
    /// NAT-120: depth images by the address of their stencil plane (fills clear it there).
    std::unordered_map<VAddr, boost::container::small_vector<Native::ImageEntry*, 2>>
        stencil_owners;
    /// NAT-120: GPU work wrote guest memory (targets there get a pending rewrite).
    void GpuWrote(VAddr address, u64 size, const std::array<u32, 2>* pattern, bool exact);
    /// NAT-120: a target's pending rewrite, before it is used: a clear, or an upload.
    void ApplyRewrite(Native::ImageEntry& entry);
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
    /// FEAT-SGT-079 (free33): a bind of a texture made of targets stamps its job (sources_read_job).
    static void NoteSourcesRead(Native::ImageEntry& texture);
    /// FEAT-SGT-079 (free33): a writing scope (a draw's NoteWrites, a resolve) collects the textures whose
    /// later-job reader is already recorded, and copies them in at its end (PushSources), in its own job.
    void PushSources();
    static void OpenPushSources();
    std::atomic<u64> sources_pushed{0};     ///< FEAT-SGT-079 (free33): textures copied in by an earlier job's write
    std::atomic<u64> sources_held_as_of{0}; ///< free33: copies that held a later job's version only as of their job
    /// FEAT-SGT-079 (free34): [0] mirror refusals (a bind attempt read in place for a later job's fill; a retried
    /// bind counts again), [1] of them whose last fill was a page take (the CPU rewrote the memory and the later job
    /// copied it: in place reads the rewritten bytes, which may be newer than the job's), [2] of them with CPU writes
    /// to the mirror pending as well (guest memory moved on again), [3] fills recorded with no job (no mark).
    std::array<std::atomic<u64>, 4> mirror_later{};
    /// free34: whether the mirror's last fill is a later job's than this thread's (FREE34 in force, in a job).
    static bool MirrorFilledLater(const Mirror& mirror);
    /// free34: the mirror is filled in this thread's job's list (kind 1 its make, 2 a take of its pages).
    void NoteMirrorFilled(Mirror& mirror, u8 kind);
    /// free34: MirrorFilledLater, counted as a bind read in place.
    bool MirrorRefusedLater(const Mirror& mirror);
    /// FEAT-SGT-079 (free35): region binds of a later job's make: [0] bound from the region that make took in, [1] read
    /// in place (that make copied guest memory there), not cured (bound as before): [2] the range meets several of
    /// its sources or a source and guest memory, [3] its source has CPU-written pages due in the range, S12 keeps none
    /// over it, or later makes chain past 8 (a source a later job made is looked through to what its make took in); [4] binds of a region a later job took CPU-written pages of (that copy
    /// replays after the bind; not cured, an upper bound: the take may lie outside the bound range), [5] binds by a
    /// job at or above a region's late_job (free22's hole: a lower job's make over a higher job's region; not cured),
    /// [6] reads of a later job's region this job wrote (kept on it, as before).
    std::array<std::atomic<u64>, 7> region_later{};
    /// free35: whether the region was made by a later job than this thread's (FREE35 in force, in a job).
    static bool RegionMadeLater(const Region& region);
    /// free35: this thread's job takes CPU-written pages of the region.
    static void NoteRegionTaken(Region& region);
    /// free35: the binding for a range of a region a later job made, as of this thread's job (none: bind the region).
    std::optional<std::pair<vk::Buffer, u64>> RegionAsOfJob(const Region& region, VAddr address, u64 size);
    /// FEAT-SGT-079 (free37): a buffer of this job's own for [address, address + size), filled as of its job (none:
    /// the make takes the later region in, as before).
    std::optional<std::pair<vk::Buffer, u64>> Free37Own(VAddr address, u64 size);
    /// free37: guest memory [from, to) copied into `dst` (which holds guest memory from `dst_begin`), as a make's gaps.
    void CopyGuestInto(Stream& s, vk::Buffer dst, VAddr dst_begin, VAddr from, VAddr to);
    /// free37: at job J, the pages of the use's range a later job's refresh took copied in again in J's list.
    void Free37Retake(Region& region, VAddr address, u64 size);
    /// free37 (LOCKTIME=1): [0] reads whose make was refused over a later region, [1] bound to their own buffer,
    /// [2] own buffer not possible (taken in as before), [3] own buffers' pages copied from guest memory over a
    /// source, [4] uses that copied pages in again, [5] pages copied in again, [6] of them GPU work had written,
    /// [7] pages a take copied by changed runs, imported parts or not at all (not copied again by lower jobs).
    std::array<std::atomic<u64>, 8> free37_counts{};
    /// FEAT-SGT-079 (free39, LOCKTIME=1): fast clears set with no ring (arrival order), by what was missing:
    /// [0] no recorder context, [1] no list open, [2] a list open into a ring not an owner's; [3] of them, noted by a
    /// dispatch (MetaClearDispatch; the rest by a CP fill).
    std::array<std::atomic<u64>, 4> free39_counts{};
    /// FEAT-SGT-079 (free39, LOCKTIME=1): free37's pages taken not whole, by copy kind: [0] imported parts (2),
    /// [1] downloads only (3), [2] a snapshot with downloads over it (4), [3] changed runs only (5).
    std::array<std::atomic<u64>, 4> free39_not_whole{};
    /// FEAT-SGT-079 (free40, LOCKTIME=1): [0] region uses that copied runs in again, [1] their pages, [2] their bytes;
    /// [3] mirror binds made as of the job (not in place), [4] their pages copied in, [5] still read in place (a later
    /// job made the mirror, commit queueing, or no job).
    std::array<std::atomic<u64>, 6> free40_counts{};
    /// free40: a lower job's bind of a mirror a later job took pages of; true: bound as of the job (RefreshMirror).
    bool Free40MirrorAsOf(Mirror& mirror);
    /// FEAT-SGT-079 (free36, LOCKTIME=1): later jobs' regions taken in by a make, [0] for a read, [1] for a write;
    /// makes with kept sources for them: [2] with CPU pages copied from guest memory over the sources, [3] pages,
    /// [4] runs, [6] of the pages, ones GPU work had written (the whole-page copy may overwrite it); [5] none to copy.
    std::array<std::atomic<u64>, 7> free36_counts{};
    /// FEAT-SGT-079 (free36, LOCKTIME=1): prepared draws turned down for a later job's region (free35), memo hits
    /// sent to the full lookup for one.
    std::atomic<u64> prepared_later_rejects{0}, memo_later_reroutes{0};
    /// FEAT-SGT-079 (free30): a source copy picked (the newest picture drawn for a subresource of the texture).
    struct SourcePick {
        Native::ImageEntry* source;
        Native::SourcePlace place;
        u64 version;
        u32 run_layers = 0; ///< FIX-208: layers of a per-layer run (0: as many as fit)
    };
    using SourcePicks = boost::container::small_vector<SourcePick, 16>;
    /// The picks' copies recorded (`hold`: the version each subresource holds now, by mip << 16 | layer).
    void RecordSourceCopies(Native::ImageEntry& texture, const SourcePicks& picks, u64 own, bool traced,
                            const std::function<void(u32, u64)>& hold);
    /// FEAT-SGT-079 (free30): the job a texture's sources are looked at as of (0: as before: free30 off, versions
    /// not from job numbers, FIX-208 off or FIX-207 on, or no job here).
    u64 SourcesAsOfJob() const;
    /// FEAT-SGT-079 (free30): RefreshSources as of `job` (`refused_quiet`: the flag was clear for a later job).
    void RefreshSourcesAsOf(Native::ImageEntry& texture, u64 job, bool refused_quiet);
    /// FEAT-SGT-079 (free30): a write's point kept for readers by job (sources_mutex held).
    static void NoteWriteByJob(Native::ImageEntry& written, u64 version, const DrawnRange* range, bool partial);
    /// FIX-212: a depth target and a colour target of its layout at its address (D16/R16,
    /// D32/R32) are one picture: the other's newer one is copied in before either is used
    /// (SHADGT_NATIVE_DEPTH_TWINS=0 off).
    void SyncDepthTwin(Native::ImageEntry& entry);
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
        u8 binder_index = 0; ///< FEAT-SGT-079: which context's binder took that job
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
    /// look regions up under it (shared). FEAT-SGT-079 (free7): a leaf that counts its holds and
    /// takes `mutex` first when taken exclusively by a draw without it (LockTime::LeafSharedMutex).
    Native::LockTime::LeafSharedMutex buffer_map_mutex;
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
    /// FEAT-SGT-079 (free50): late_bound_done's and binder_held's sizes together, set by their writers
    /// (all under `mutex`) for a draw without it (OPEN_EARLY) to look at; it takes `mutex` when some wait.
    std::atomic<u32> prepared_backlog{0};
    void NotePreparedBacklog() {
        prepared_backlog.store(u32(late_bound_done.size() + binder_held.size()), std::memory_order_release);
    }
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
    std::unique_ptr<Native::ImageRegistry> registry;
    std::unique_ptr<Native::Rhi::Buffer> gds;
    std::unique_ptr<Native::Rhi::Buffer> lds;
    /// FIX-SGT-314: the guest's occlusion queries, one Vulkan query and one 32-bit predicate
    /// word per slot of the book; `predicate` is the slot the next draws are predicated on.
    struct OcclusionPredication {
        static constexpr u32 Slots = 1024;
        OcclusionQueryBook book{Slots};
        vk::QueryPool pool{};
        std::unique_ptr<Native::Rhi::Buffer> words;
        std::vector<OcclusionQueryBook::Flush> flushes;
        u32 predicate = OcclusionQueryBook::NoSlot;
        bool inverted = false; ///< draws if nothing passed (GNM's action 0)
        // FEAT-SGT-079 (free58, SHADGT_OCCLUSION_SEQ=1, off by default): the Vulkan side of the slots is decided
        // where the commands are replayed (the sequencer, in the order the lists run on the GPU), not where they
        // are recorded: a slot's query is begun only if it is reset, its count is copied (with WAIT) only if the
        // flush's own use ended it in a list run before, else its word is filled with 1 (visible).
        struct SeqSlot {
            u32 begun = 0; ///< the use whose begin was replayed; 0: reset, free to begin
            u32 ended = 0; ///< the use whose end was replayed
            VkCommandBuffer ended_in = VK_NULL_HANDLE; ///< the command buffer the end went into
        };
        struct SeqFlush {
            u32 slot;
            u32 use;     ///< the use the book flushes (uses[slot] when taken)
            u32 query; ///< the book's fill is the query's count
        };
        std::array<u32, Slots> uses{}; ///< record side (the book's lock): the last use a counted draw gave the slot
        std::array<SeqSlot, Slots> seq{}; ///< replay side only
        std::vector<SeqFlush> seq_flushes; ///< record side's scratch
        std::mutex seq_mutex; ///< replay side's; a stream without a ring replays inline on its recorder
        // FEAT-SGT-079 (free59, SHADGT_OCCLUSION_SEQ=2): the book, `predicate` and `inverted` are the replay
        // side's too (under seq_mutex); `scope` is the draw being replayed between its begin and end entries.
        struct SeqScope {
            u32 query = OcclusionQueryBook::NoSlot;
            u32 use = 0;
            bool predicated = false;
        };
        SeqScope scope{};
        std::vector<OcclusionQueryBook::Flush> replay_flushes; ///< replay side's scratch
        std::vector<SeqFlush> replay_items;                   ///< replay side's scratch
        std::atomic<u64> events_recorded{0}; ///< record side: ZPASS events recorded (a hint for the pass-end take)
    };
    /// FEAT-SGT-079 (free58/59): the replay side's flush of `items` (seq_mutex held).
    static void OcclusionReplayFlush(OcclusionPredication& o, vk::CommandBuffer c, bool into_list, u32 n,
                                     const OcclusionPredication::SeqFlush* items);
    /// FEAT-SGT-079 (free59): the replay side takes the book's pending slots and flushes them (seq_mutex held).
    static void OcclusionReplayTake(OcclusionPredication& o, vk::CommandBuffer c, bool into_list);
    /// FEAT-SGT-079 (free59): records the replay side's take (SHADGT_OCCLUSION_SEQ=2), outside a pass.
    void RecordOcclusionTake();
    std::unique_ptr<OcclusionPredication> occlusion; ///< null: off or not supported
    void FlushOcclusion();
    /// FEAT-SGT-079 (free58): FlushOcclusion's commands decided by the sequencer (SHADGT_OCCLUSION_SEQ=1).
    void FlushOcclusionSeq(const CmdBuf& cmd, vk::Buffer words);
    /// FIX-SGT-314: around one issue of a draw: its Vulkan occlusion query when a guest query
    /// counts it, and conditional rendering when it is predicated.
    class OcclusionScope;
    std::unique_ptr<Native::Rhi::Image> composition_scratch;
    bool composition_scratch_initialized = false;

    std::recursive_mutex mutex; ///< v0: the recorder thread records; flips may come from others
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
        enum Way : u8 { Copied, InMirror, InRegion, InView, PageTable };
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

    /// FEAT-SGT-022 step 1: what a recorder thread keeps for itself. The two recorder threads of
    /// the dual recorder each get one; until then there is one, so Ctx() is a plain member read.
    /// Lists and their memos (the streams), the snapshot upload memo, the per-draw bindings
    /// scratch, the buffer, texture and targets memos and GuestBuffer's out-parameters.
    struct RecordContext {
        RecordContext();
        ~RecordContext();
        u8 index = 0; ///< FEAT-SGT-079 (free52): the owner it is (0 main, 1 the second, 2 on the others)
        Stream stream;
        /// GT7-UW: the HUD draws over white, recorded in a list of their own that runs right
        /// after the main one (which draws them over black): neither list switches between the
        /// two pictures, so consecutive HUD draws stay in one pass without barriers between them.
        Stream hud_stream;
        /// DLSS-GT7-001: in a frame left as the game draws it, the HUD draws over black, in a list
        /// of their own too (the main list then draws them into the display as the game does).
        Stream hud_black_stream;
        std::unique_ptr<SnapshotUploadMemo> snapshot_upload_memo;
        /// FEAT-SGT-022: the per-draw bindings scratch, one slot per draw whose binds the
        /// binder may still be making (one slot is used while the binder is off).
        static constexpr u32 BindingSlots = 8;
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
        /// FEAT-SGT-083: the retained draw whose bindings the draw being recorded binds.
        PreparedDraw* binding_retained = nullptr;
        bool binding_retained_verify = false; ///< its kept tables are built again and compared
        bool binding_retained_m3 = false;     ///< M3: the draw being bound has a retained draw
        bool pass_kept = false;   ///< FEAT-SGT-089: PassIsKept, of the draw being recorded
        /// FEAT-SGT-089: moves whenever a picture is noted as written, a picture made of others is
        /// brought up to date (it must be told of their next writes again), or metadata is cleared.
        /// FEAT-SGT-079: by this recorder's own work. A pass is kept inside one list, whose jobs
        /// follow each other without another recorder's between them.
        Native::RelaxedField<u64> image_epoch{1};
        u64 setup_frame = 0;      ///< FEAT-SGT-088
        u32 setup_draws = 0;      ///< the frame's draws (from another number each), one in eight timed
        bool setup_timed = false; ///< this one is
        /// The pipelines this context's open list draws with, kept until the list has run on
        /// the GPU. Per context (FEAT-SGT-079): a list is retired with its own owners.
        PipelineOwnerRetirement retired_pipeline_owners;
        /// FEAT-SGT-079: what a draw sets for itself before it reads it, so each context
        /// has its own. A menu 3D draw's widened cameras (WIDE-030) and narrowed viewport
        /// (WIDE-031); whether the draw goes into a display buffer (DLSS-GT7-001); and for
        /// diagnosis the last stage's program (DIAG-187) and the draw's buffers (DIAG-170).
        bool widen_flat = false;
        bool widen_3d = false;
        bool display_draw_now = false;
        /// FEAT-SGT-079 (free13): WIDE-005/019/022's per-draw results, set by the draw's target
        /// resolve and read later in the same draw: one recorder's resolve no longer overwrites
        /// the other's between its resolve and its use (they were renderer members).
        bool hud_spread = false;
        bool menu_ui = false;
        vk::Rect2D hud_rect{};
        vk::Image hud_image{};
        u64 history_program = 0;
        std::vector<std::pair<VAddr, u64>> probe_buffers;
        std::string probe_bound_hashes;
        std::vector<ProbeVertex> probe_vertices; ///< DIAG-170: the draw's vertex buffers
        /// The draw's feedback-loop aspects, read by its dynamic state (UpdateColorBlendingState).
        vk::ImageAspectFlags feedback_loop{};
        /// FEAT-SGT-022: the prepared draw the current draw binds from.
        PreparedDraw* binding_prepared = nullptr;
        /// FIX-210: source copies made, counted as stats.source_copies is; a draw compares it
        /// before and after its targets' sources to know whether to put a barrier in.
        u64 source_copies = 0;
        /// FEAT-SGT-079 (SHADGT_RECORDER_B_GATE2=2): the pictures this context's own jobs queued
        /// to go back to guest memory, flushed into its own lists only.
        std::vector<Native::ImageEntry*> writebacks;
        /// FEAT-SGT-079 (free27): `writebacks` may hold some (set at every push, cleared where a flush
        /// leaves it empty; its writers hold `mutex`), read by a list begun without `mutex`.
        Native::RelaxedField<bool> wb_own_hint{false};
        /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=1): this context's CPU write-backs, taken
        /// at its own lists' ends (under cpu_writeback_mutex).
        std::vector<CpuWritebackBatch> cpu_writebacks;
        Bound last_bound = Bound::InPlace;
        MemoKind memo_kind = MemoKind::None;
        Region* memo_region = nullptr;
        Mirror* memo_mirror = nullptr;
        Mirror* last_mirror = nullptr;
        /// FEAT-SGT-079 (free35): regions this recorder's job bound for writing (job free35_job): its own reads of them
        /// stay on the live region (they read what it wrote).
        std::vector<const void*> free35_written;
        u64 free35_job = 0;
        bool free37_refused = false; ///< FEAT-SGT-079 (free37): the last make was refused (a read over a later region)
        bool free37_force = false;   ///< free37: the make takes the later region in all the same (own buffer failed)
        u64 free37_job = 0;          ///< free37: pages this job copied in again (by region start), not again
        std::vector<std::pair<VAddr, VAddr>> free37_retaken;
        u64 free40_job = 0; ///< FEAT-SGT-079 (free40): the job free40_mirror_retaken is for
        std::vector<std::pair<VAddr, VAddr>> free40_mirror_retaken; ///< free40: (mirror begin, page) copied in this job
        /// PERF-SGT-062 (SHADGT_BIND_COMMIT): the commit list of the work being bound. Binding
        /// queues the work that changes only contents (region and mirror page copies, picture
        /// rewrites, depth-twin and source copies: the handles bound stay the same) and the
        /// commit does it in the order it was asked for, before the work's commands. Work that
        /// makes or drops something (regions, mirrors, pictures) is still done where binding asks;
        /// a change of the generations below after the first queued op fails the commit check.
        struct CommitOp {
            CommitKind kind;
            void* target;
            VAddr address;
            u64 size;
            u8 churn_use = 0; ///< FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1): the bind kind queued
        };
        struct BindCommit {
            bool queueing = false;
            bool armed = false; ///< generations taken at the first queued op
            u64 buffer_generation = 0, hard_generation = 0, registry_generation = 0,
                unmap_generation = 0;
            std::vector<CommitOp> ops;
            /// Something queued in this bind may still change what a later test reads.
            bool Pending() const {
                return queueing && !ops.empty();
            }
        } commit;
    };
    /// A plain member: the context every draw is recorded into unless a second one is dealt
    /// work (FEAT-SGT-079).
    RecordContext main_record_context;
    /// FEAT-SGT-079: the context the recorder records into (changed only under `mutex`, by the
    /// thread that records). Ctx() reads through it: one more load than the plain member was.
    /// FEAT-SGT-079: which owner's context holds the turn. One word for every thread.
    std::atomic<RecordContext*> current_context{&main_record_context};
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_CTX=1, with _TAG=3 and _OWN_LISTS=1): the context THIS
    /// thread records into, set by the two recorder threads at each work's deal. Unset on every
    /// other thread, which reads the turn as before. Counted wherever it differs from the turn.
    static inline thread_local RecordContext* t_ctx = nullptr;
    static bool PerThreadCtxOn();
    std::array<std::atomic<u64>, 4> ctx_differs{}; ///< at the deal, a list's start, a list's end, a job stamp
    std::atomic<u64> ctx_sets{0};
    std::chrono::steady_clock::time_point ctx_reported{};
    void CtxCheck(u32 site) {
        RecordContext* mine = t_ctx;
        if (!mine || !Native::LockTime::Timed()) { // FEAT-SGT-079 (free32): a check for the 10 s line only
            return;
        }
        if (downstream_env && Downstream()) { // FEAT-SGT-079: against the job's owner, not the turn
            CtxCheckOwner(site, mine);
            return;
        }
        if (mine != current_context.load(std::memory_order_relaxed)) {
            ctx_differs[site].fetch_add(1, std::memory_order_relaxed);
        }
    }
    void CtxCheckOwner(u32 site, RecordContext* mine);
    /// FEAT-SGT-079 (SHADGT_RECORDER_B): a second context (streams, lists, bindings scratch,
    /// memos), made at its first use. On the recorder thread for now: runs of passes are dealt
    /// to it and each hand-over splices the open list, so lists run in recording order.
    std::unique_ptr<RecordContext> b_record_context;
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_RING): the second context's own command ring for its
    /// lists, and how far of it has been put into the command order (at its splices).
    std::unique_ptr<CommandRing> b_ring;
    u64 b_ring_handed = 0;
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_RING=2): the first context's own ring as well, so neither
    /// context records its lists on the main ring: the main ring only carries the order in
    /// which the rings' chunks run, and the work that is serial anyway.
    std::unique_ptr<CommandRing> a_ring;
    u64 a_ring_handed = 0;
    /// FEAT-SGT-079 (free52, SHADGT_RECORDER_COUNT=3): owners from 2 on have a context and a ring of their own,
    /// as the second has (b_record_context, b_ring); [0] and [1] stay unused. Made with the second context.
    static constexpr u32 ContextsMax = 4; ///< DrawPipe::MaxOwners
    std::array<std::unique_ptr<RecordContext>, ContextsMax> more_contexts;
    std::array<std::unique_ptr<CommandRing>, ContextsMax> more_rings;
    std::array<u64, ContextsMax> more_rings_handed{};
    /// free52: whether `ring` is a context's own ring (a_ring, b_ring, or an owner's from 2 on).
    bool IsOwnRing(const CommandRing* ring) const {
        if (!ring) return false;
        if (ring == a_ring.get() || ring == b_ring.get()) return true;
        for (u32 k = 2; k < ContextsMax; ++k) {
            if (more_rings[k] && ring == more_rings[k].get()) return true;
        }
        return false;
    }
    /// free52: the context index an own ring belongs to (b_ring 1, an owner's from 2 on its index, else 0).
    u32 RingOwner(const CommandRing* ring) const {
        if (ring && ring == b_ring.get()) return 1;
        for (u32 k = 2; ring && k < ContextsMax; ++k) {
            if (more_rings[k] && ring == more_rings[k].get()) return k;
        }
        return 0;
    }
    /// free52: a context's own ring by index (0 a_ring, 1 b_ring, 2 on more_rings).
    std::unique_ptr<CommandRing>& OwnRingSlot(u32 index) {
        return index == 0 ? a_ring : index == 1 ? b_ring : more_rings[std::min(index, ContextsMax - 1)];
    }
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_RING=3): the order is made downstream. A context that
    /// finishes a list publishes it here under the next chunk number and writes nothing on the
    /// main ring; the command thread runs the chunks in number order as they are published. A
    /// run of chunks ends before anything else is recorded on the main ring.
    static constexpr u64 OrderSize = 1024;
    std::unique_ptr<Scheduler::OrderedChunk[]> order_table;
    std::mutex order_mutex;
    u64 order_next = 0;               ///< the next chunk number (under order_mutex)
    bool order_run_open = false;      ///< the command thread is following the numbers
    bool order_shutdown = false;      ///< the renderer is going: lists are ordered on the main ring again
    std::atomic<u64> order_consumed{0};
    std::atomic<u64> order_waits{0};  ///< chunks the command thread had to wait for
    u64 order_runs = 0, order_published = 0, order_full = 0;
    void PublishOrdered(CommandRing* own, u64 start, u64 end, const vk::CommandBuffer* list,
                        const Stream* s);
    /// Under order_mutex: the order table and the follow queues, made at the first use.
    void PrepareOrderLocked();
    /// Under order_mutex (SHADGT_RECORDER_B_NUMBERS=2): opens a run on the main ring.
    void OpenMergedRunLocked();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE=1): the first owner opens the run at its hand-over.
    void OpenRunForSecond();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE=1): the calling thread is the second owner's, which
    /// neither writes the main ring nor submits.
    bool SecondOwnerHere() const;
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_QUEUE=1): the first owner makes the second context at its
    /// first hand-over (else the second thread's first deal made it and published the first
    /// owner's list from the second thread).
    void MakeSecondContext();
    RecordContext* DealtContext(); ///< FEAT-SGT-079 (free52): the context a work dealt past the first owner goes to
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_LOCKS=1, count only): main-ring commands recorded and
    /// submits made on the second recorder thread; runs it still opened; submits and GPU feeds it
    /// left to the first owner.
    static inline std::atomic<u64> second_main_emits{0}, second_main_submits{0};
    u64 second_run_opens = 0; ///< under order_mutex
    std::atomic<u64> second_flushes_left{0}, second_feeds_left{0};
    bool second_watches_set = false;
    static void CountSecondEmit();
    static void CountSecondSubmit();
    /// trigger: 1 an entry on the main ring, 2 a thread about to wait for the command thread,
    /// 3 the recorder idle, 0 anything else.
    void CloseOrderedRun(u32 trigger = 0);
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_NUMBERS=1, count only): the job numbers of the command
    /// thread (every job it queues has one) against the order the lists are published in. A
    /// list carries the numbers of the first and last job that recorded into it. Nothing
    /// follows the numbers yet.
    struct OrderNumbers {
        u64 last = 0;      ///< the highest job number of a list published
        u64 jobs_from = 0; ///< the highest number stamped when the last line was written
        u64 in_order = 0, same_job = 0, out_of_order = 0, skipped = 0, hud = 0;
        std::array<u64, 6> unnumbered{};   ///< lists begun outside a job, by DrawPipe::JobWhere
        std::array<u64, 6> closes{};       ///< runs closed: [0] inside a job, else by JobWhere
        u64 closes_behind = 0;             ///< ... inside a job older than one that began a list
        std::array<u64, 6> fences{};       ///< fences handled: [0] inside a job, else by JobWhere
        u64 fence_submits = 0, fences_behind = 0, fences_recorded = 0;
        std::array<u64, 10> gap_work{};    ///< jobs between two lists, by kind of work
        u64 gap_more = 0;                  ///< ... not looked at (past 64 in one gap)
        /// The command thread's chunks against the lists: the chunk of the list published
        /// last and how many lists it has had so far.
        u64 chunk = 0, chunk_lists = 0, chunk_from = 0;
        u64 chunks_one = 0, chunks_many = 0, chunks_empty = 0, lists_crossing = 0, chunk_behind = 0;
    } order_numbers; ///< under order_mutex
    std::atomic<u64> order_highest_job{0}; ///< the highest job number stamped on a list
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_NUMBERS=1, compared only): what a command thread that
    /// merged the two contexts' lists by job number would do, against the order they are
    /// published in. A list's key is its first job (never below the key before it in its
    /// context). The head of one context may run when the other context has a head with a
    /// higher key, or when the other owner has recorded all its jobs queued before that first
    /// job and has no list open from before it. Nothing follows this yet.
    struct MergeShadow {
        struct Entry {
            u64 key, need, seq;
        };
        std::array<std::deque<Entry>, 2> queue;
        std::array<u64, 2> prev_key{}, last_first{}, last_last{};
        u64 seq = 0;
        u64 picks = 0, differs = 0, ties = 0, not_ready = 0, stuck = 0, overlaps = 0, cross_thread = 0;
        std::array<u64, 3> cross_place{}; ///< ... by place: elsewhere, early leave, late hand-over
        std::array<u64, 6> no_job{};      ///< lists published with no job, by DrawPipe::JobWhere
    } order_merge; ///< under order_mutex
    u64 MergeMark(u32 context, const Stream* publishing) const;
    void MergeRun(u32 published_context, u64 published_seq);
    /// Draw jobs recorded in the context of the other owner: [1] the first owner's in the
    /// second context, [0] the second owner's in the first.
    std::array<std::atomic<u64>, 2> order_draws_elsewhere{};
    static bool OrderNumbersOn() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_RECORDER_B_NUMBERS");
            return env && (env[0] == '1' || env[0] == '2');
        }();
        return on;
    }
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_NUMBERS=2): the command thread follows the merge by job
    /// number (Scheduler::MergeFollow) instead of the order the lists were published in.
    static bool MergeFollowOn() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_RECORDER_B_NUMBERS");
            return env && env[0] == '2';
        }();
        return on;
    }
    Scheduler::MergeFollow merge_follow;
    u64 merge_run = 0, merge_seq = 0; ///< under order_mutex
    std::array<u64, ContextsMax> merge_prev_key{}; ///< free52: per owner
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_LATE_PUBLISH=<n>, test, with SHADGT_RECORDER_B_FOLLOW=1):
    /// every n-th list the second thread ends at its hand-over is held back, its mark with it,
    /// so the first owner's next list reaches the command thread first. It is published by the
    /// second thread when due (2 ms) or at its next work, before any other list of its context,
    /// before a second list of the first owner, and before a run is closed (so it runs in the
    /// same run and submit as it would have). All under order_mutex.
    struct LateList {
        bool held = false;
        bool passed = false; ///< the first owner published a list after it
        CommandRing* ring = nullptr;
        u64 start = 0, end = 0;
        const vk::CommandBuffer* list = nullptr;
        u64 first = 0, last = 0, guess = 0;
        u64 book_key = 0; ///< FEAT-SGT-079 (free17): the held list's mark-book entry
        std::array<u64, AmdGpu::MarkBookOwners> book_low{};
        u64 seen = 0;                ///< hand-over lists that could have been held
        u64 published = 0, early = 0; ///< held lists published late, and by a closing path
    } late_list;
    static u32 LatePublishEvery();
    /// Under order_mutex: pushes a list onto its context's queue for the command thread.
    void PushMerged(u32 context, CommandRing* own, u64 start, u64 end, const vk::CommandBuffer* list,
                    u64 first, u64 last, u64 guess, bool hud = false);
    /// Under order_mutex: publishes the held list, if any (closing: counted as early).
    void PublishLateLocked(bool closing);
    /// FEAT-SGT-079 (free13): whether an owner has a list open besides `except` (its main list or
    /// a HUD list): its mark must not move past jobs whose commands wait in one.
    /// SHADGT_RECORDER_B_MARK_HUD=0: the main list only, and only where `main_counts` (as free12).
    bool OwnerHasOtherListOpen(u32 context, const Stream* except, bool main_counts = true);
    /// FEAT-SGT-079 (free15, SHADGT_RECORDER_B_MARK_FLOOR; on at a configured FREE of 2 or 3, =0
    /// off: free14's rule). The owner's mark from the lists it really has open: none, its jobs done;
    /// some, its jobs before the lowest job any of them holds (never lower than the mark already
    /// published). Called where a list of the owner is published and again where one is let go, so
    /// a mark is never left standing for a list that is closed.
    void RefreshOwnerMark(u32 context, const Stream* except, bool main_counts = true);
    static bool MarkFloorOn();
    /// FEAT-SGT-079 (free17): the mark book's entries for stream s (BookHold), the list begun, and
    /// its release at publish with the check of the mark it held (a mark past a job the list still
    /// held lied: counted, must be 0).
    void BookStamp(Stream& s, u32 owner, u64 job);
    void BookListBegun(Stream& s);
    static bool BookKept();
    /// FEAT-SGT-079 (free18): a storage buffer or image bound null (bindings): [0] buffers a stage writes,
    /// [1] buffers it only reads, [2] storage images (written), [3] written buffers and [4] images of
    /// them bound in a draw's stretch without `mutex`; null storage images by why (bind_null's reason).
    /// The first 8 written ones of each kind logged (a write to nothing).
    void NoteNullStorage(bool image, u32 why, u64 program, u32 stage, u32 binding, u64 address, u64 size);
    std::array<std::atomic<u64>, 5> null_storage_split{};
    std::array<std::atomic<u64>, 9> null_image_why{}; ///< [8]: a picture found with no storage view
    static inline std::atomic<u64> target_behind{0}; ///< free18: ImageRegistry::g_target_behind (must be 0)
    /// free18 (SHADGT_RECORDER_B_QUIET_CHECK): quiet texture memo hits checked against a fresh lookup
    /// under `mutex` (1 in 64 at FREE 2/3): [0] checked, [1] the lookup found another picture, [2] of
    /// them a drawn target where the memo held a texture of memory, [3] an upload due the hit left out.
    std::array<std::atomic<u64>, 4> quiet_checks{};
    static bool QuietCheckOn();
    void QuietCheck(Native::ImageEntry& entry, const VideoCore::ImageInfo& info, u64 program);
    static inline thread_local u64 t_book_held_key = 0; ///< the list this thread's publish held back
    void BookPublish(u64 key, const std::array<u64, AmdGpu::MarkBookOwners>& low);
    static inline std::atomic<u64> book_keys{0};
    std::array<std::atomic<u64>, AmdGpu::MarkBookOwners> book_lies{};
    std::atomic<u64> book_lists{0}, book_late{0};
    std::atomic<u64> mark_floor_raised{0}, mark_unfrozen{0}; ///< free15: counted on the phase line
    /// FEAT-SGT-079 (free16, SHADGT_RECORDER_B_PUBLISH_ASK; on at a configured FREE of 2 or 3, =0
    /// off): DrawPipe::publish_hook. On the owner's thread between jobs, asked by the sequencer: its
    /// open list published (main and HUD lists, or an open HUD batch closed).
    static void PublishAskedHook(u32 owner);
    void PublishAskedList(u32 owner);
    static inline std::atomic<NativeRenderer*> publish_renderer{nullptr};
    /// Answers: published, HUD batch closed, nothing open, not on the owner's context; and open flags
    /// cleared with no list left open.
    std::array<std::atomic<u64>, 5> publish_answers{};
    /// FEAT-SGT-079 (free16, SHADGT_RECORDER_B_HUD_CLEAR_HERE=1): the HUD layer's clear decided on the
    /// recorder, as free14; default: by the sequencer (free15).
    static bool HudClearHere();
    static bool HudClearsBySequencer() {
        return ClearsDownstream() && !HudClearHere();
    }
    /// The second thread: publishes the list it holds back (when due, or at its next work).
    void PublishLateList();
    void StampJob(Stream& s);
    u64 own_ring_chunks[2] = {}; ///< chunks handed to the main ring, by context
    u64 own_ring_largest[2] = {}; ///< the largest chunk in bytes, by context
    u64 own_ring_bypassed = 0;    ///< lists that were still recorded on the main ring
    std::chrono::steady_clock::time_point own_ring_reported{};
    struct RecorderBDealState {
        u64 frame = ~u64{0};
        u64 pass = 0;
        u64 key = 0;
        u64 index = 0; ///< the work's place in its pass
        u32 unfed = 0; ///< commands spliced at hand-overs since the GPU was last fed
    } b_deal;
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_GATE=1, with the chunk deal): the books of the commit gate
    /// two recorders need, kept on one thread. A chunk notes the buffer ranges it binds; every
    /// range made, dropped or taken in is logged with its chunk. When a chunk ends, it is checked
    /// as if it had been recorded while the chunk before it (the other context's) still ran: did
    /// the generations move in that chunk, and if so, does a range it changed overlap one this
    /// chunk bound. Nothing is done about a hit yet; it is counted (the 10 s line).
    struct ChunkGate {
        struct Range {
            VAddr begin, end;
        };
        struct Change {
            VAddr begin, end;
            u64 chunk;
        };
        static constexpr size_t Cap = 8192; ///< a chunk with more is closed early and counted
        bool on = false;
        std::thread::id owner{};  ///< the thread that records: only it keeps the books
        u64 chunk = 0;            ///< the open chunk's number
        std::array<u64, 4> generation{}; ///< buffer, hard, unmap, pictures at its start
        std::array<bool, 4> prev_moved{}; ///< which of them moved during the chunk before
        bool changed = false;     ///< the open chunk changed a range itself
        u32 bound_clean = 0;      ///< ranges it bound before that: all a re-record would redo
        std::vector<Range> bound;
        std::vector<Change> changes; ///< of the chunk before and of the open one
        std::vector<std::pair<VAddr, VAddr>> pictures; ///< ranges it looked pictures up over
        u32 pictures_clean = 0;   ///< as bound_clean
        u64 before_pictures = 0;  ///< the picture generation when the chunk before began
        // per kind of chunk that ended: 0 the main context's, 1 the second context's
        std::array<u64, 2> chunks{}, works{}, binds{}, moved{}, moved_unlogged{}, compared{},
            hits{}, hits_clean{}, lookups{}, picture_compared{}, picture_hits{},
            picture_hits_clean{}, picture_lost{}, again{}, again_clean{}, picture_made_only{},
            picture_evicted{}, picture_reused{};
        std::array<u64, 4> moved_by{};
        u64 logged = 0, overflows = 0;
        std::atomic<u64> foreign{0}; ///< binds and changes from other threads: not in the books
        std::chrono::steady_clock::time_point reported{};
    } chunk_gate;
    static bool ChunkGateWanted();
    u64 retire_rotated_frame = ~0ULL; ///< FEAT-SGT-079: the frame RotateRetires last ran for
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_TAG): the command thread's chunk tags against the deal's
    /// own rule: works compared, without a tag, where the owner differs, where the place in
    /// the pass differs, where one says dispatch and the other draw.
    struct ChunkTagCheck {
        u64 compared = 0, untagged = 0, owner = 0, place = 0, kind = 0, repeats = 0;
        /// Where the thread and the context disagree: the second thread's draws that stayed in
        /// the first context, and lists the recorder opened in the second context.
        u64 second_thread_in_main = 0, recorder_in_second = 0;
        u32 last_tag = 0;
        std::chrono::steady_clock::time_point reported{};
    } chunk_tag_check;
    bool retires_held = false;
    std::array<u64, 4> ChunkGateGenerations() const {
        return {u64(buffer_generation) + UnmarkedReleases(), u64(buffer_hard_generation), // free47
                unmap_generation.load(std::memory_order_acquire), registry->Generation()};
    }
    bool ChunkGateMine() {
        if (std::this_thread::get_id() == chunk_gate.owner) return true;
        chunk_gate.foreign.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    void ChunkGateBind(VAddr address, u64 size) {
        auto& g = chunk_gate;
        if (!g.on || !ChunkGateMine() || g.bound.size() >= ChunkGate::Cap) return;
        g.bound.push_back({address, address + size});
        if (!g.changed) g.bound_clean = u32(g.bound.size());
    }
    void ChunkGateChange(VAddr begin, VAddr end) {
        auto& g = chunk_gate;
        if (!g.on || !ChunkGateMine() || g.changes.size() >= ChunkGate::Cap) return;
        g.changes.push_back({begin, end, g.chunk});
        if (!g.changed) g.pictures_clean = u32(g.pictures.size());
        g.changed = true;
        ++g.logged;
    }
    /// At a hand-over: checks the chunk that ends, then opens the next (`next_on`: the deal runs).
    void ChunkGateClose(bool next_on);
    /// FEAT-SGT-079: whether the deal runs for this frame (the switch, or its arm in the
    /// alternating mode).
    bool RecorderBOn();
    /// FEAT-SGT-079: at a draw's or dispatch's start, before anything is recorded for it: the
    /// context its run of passes is dealt to (a hand-over splices the open list first).
    void RecorderBDeal(bool dispatch, const AmdGpu::Regs& regs);
    friend class Rasterizer;
    bool SecondRecorderMayTake(); ///< FEAT-SGT-079
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_OWN_LISTS=1): the calling thread leaves the context that is
    /// current (its own) for the other owner's: ends and publishes its list, then switches.
    void LeaveToOwner(bool second);
    bool SecondContextCurrent() const {
        if (downstream_env && Downstream()) return &Ctx() != &main_record_context; // FEAT-SGT-079
        return current_context != &main_record_context;
    }
    /// The hand-over: the list of the context being left ends and is published, then `want`
    /// is current. False when HUD lists hold it back. place: 1 early (by the owner's own
    /// thread), 2 late (inside the next owner's work).
    bool LeaveContext(RecordContext& want, u32 place);
    u32 order_place = 0;            ///< where a list is being published from (count only)
    u64 own_leaves[2] = {};         ///< early leaves: [0] to the first owner, [1] to the second
    u64 own_refused = 0;
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=1, test, with queue mode): the turn word goes.
    /// Each recorder thread records into its own owner's context (never the turn's), ends and
    /// publishes only its own lists, and keeps only its own books; the command thread runs the
    /// lists in job-number order. Still in turn (WaitTurn stays).
    static bool DownstreamWanted();
    bool Downstream() const;
    /// 1: slice 1; 2: with the request carrier (S2) and the list-tick shadow (FEAT-SGT-079).
    static int DownstreamLevel();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=4, S4): as S3, and the command thread makes
    /// the GPU feed (not on Intel: its lists are the scheduler's own command buffer).
    bool S4() const;
    bool CommandThreadFeeds(); ///< S4 is in force and this is the main ring's owner's thread
    void FeedPointAfterSplice(bool long_list);
    /// FEAT-SGT-079 (S2, under order_mutex): a request into `context`'s own queue, after the lists
    /// that context published so far and before its next; `key` the job it goes with.
    void PushRequestLocked(u32 context, u32 kind, const std::array<u64, 3>& words, u64 key);
    /// The calling thread's own context: before its open list (keyed by the list's first job) or,
    /// with none open, at the job it is in.
    void PushRequest(u32 kind, const std::array<u64, 3>& words);
    void ReportRequests(); ///< first owner's thread
    /// 0 the first recorder thread, 1 the second, -1 any other thread.
    static int ThreadOwner();
    RecordContext* OwnContext(u32 owner) {
        return owner == 0   ? &main_record_context
               : owner == 1 ? b_record_context.get()
               : owner < ContextsMax ? more_contexts[owner].get() // FEAT-SGT-079 (free52)
                                     : nullptr;
    }
    /// FEAT-SGT-079 (free52): the calling recorder thread's owner index (0 on the first and on any other thread).
    static u32 RecorderSlotHere();
    const RecordContext* OwnContext(u32 owner) const {
        return const_cast<NativeRenderer*>(this)->OwnContext(owner);
    }
    /// The calling thread's own list ends and is published (false: HUD lists hold it back).
    bool EndOwnList(u32 place);
    void ReportHandOver();  ///< the 10 s lines of the hand-over
    void ReportDownstream(); ///< first owner's thread
    void NoteTurnWord(bool write);
    void DrainOwnBinder() const;
    static constexpr u32 DownstreamOwners = 4; ///< owners the books have room for
    struct DownstreamBooks {
        std::atomic<u64> turn_reads{0}, turn_writes{0}, foreign_publish{0}, unowned_publish{0};
        std::atomic<u64> ends{0}, refused{0}, ends_short{0}, feeds{0}, feeds_short{0};
        std::atomic<u64> rotations{0}, rotations_short{0}, closes{0}, late_not_made{0};
        std::atomic<u64> bound{0}, bound_none{0}, writebacks_other{0}, unowned_open{0}, hud_closed{0};
        /// Commands each owner spliced (written by that owner only), and the counts at the
        /// first owner's last feed (written by it only).
        std::array<std::atomic<u64>, DownstreamOwners> spliced{}, fed_through{};
        std::array<std::atomic<u64>, 8> req_written{}; ///< S2: by kind
        std::atomic<u64> req_dropped{0}, req_full{0};
        std::array<std::atomic<u64>, 2> unowned_where{}; ///< lists published off the recorders: the game-command thread, others
        std::chrono::steady_clock::time_point reported{}; ///< first owner's thread
    } downstream_books;
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=3, S3): list-keyed frees and list-end work.
    bool S3() const {
        return DownstreamLevel() >= 3 && Downstream();
    }
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=5, S5): uploads, image inits and write-backs are
    /// noted by markers in the recording owner's own ring right where their commands are; the
    /// command thread meets the markers in GPU order and keeps the books (S5Books,
    /// writebacks.cpp). The commands are still recorded where they were (see the build account).
    bool S5() const {
        return DownstreamLevel() >= 5 && S3();
    }
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=6, S6): as S5, and a recorder no longer
    /// records image inits: where it would, it leaves a command the command thread runs as it
    /// replays the list, which records every init queued by then into that list (RecordInits).
    /// S5's books are the shadow: where the recorder would have put each init is counted.
    bool S6() const {
        return DownstreamLevel() >= 6 && S5();
    }
    enum S6Path : u32 { S6Images, S6DepthStandIn, S6ResolveScratch, S6Paths };
    /// Whether an init is to be recorded at this point of `s`'s list: one is queued (S6: and an
    /// image was made since the list's last init point, as the queue empties only when the
    /// command thread replays a point).
    bool InitsPending(const Stream& s);
    /// The inits queued, at this point of `s`'s list: recorded here (levels 0-5, and at S6 a list
    /// no command thread replays), or left to the command thread (S6). `s5_inited` as for
    /// RecordPendingImageInit.
    void RecordInits(Stream& s, u32 path, std::vector<u64>* s5_inited);
    void ReportS6();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=7, S7): as S6, and the uploads of textures the
    /// CPU wrote are decided and recorded by the command thread: a recorder copies the bytes (an
    /// upload ticket) and leaves a point where it would record the upload, and one before every
    /// later use while the ticket is open; the command thread settles the ticket at the first
    /// point it replays (writebacks.cpp).
    bool S7() const {
        return DownstreamLevel() >= 7 && S6();
    }
    void InstallS7();
    /// The open tickets of `bound` (and of the textures this thread asked uploads for since) this
    /// list has no point of yet.
    void S7Collect(Stream& s, std::span<const Native::ImageEntry* const> bound,
                   std::vector<std::shared_ptr<Native::UploadTicket>>& out);
    void S7Point(Stream& s, std::shared_ptr<Native::UploadTicket> ticket, bool taker);
    /// Points for `bound`'s open tickets before work recorded outside PrepareImages (dispatch).
    void S7Uses(Stream& s, std::span<const Native::ImageEntry* const> bound);
    void ReportS7();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=8, S8): as S7, and whether such an upload is due
    /// is decided by the sequencer (the command thread) in job order from its own book: the
    /// recorder hands a candidate (bytes, or a hash only when they hash as the last snapshot's),
    /// and the sequencer records it, discards it, or hands the picture back stale.
    bool S8() const {
        return DownstreamLevel() >= 8 && S7();
    }
    /// The sequencer's way back for `bound`, before the use asks for uploads; counts the uses
    /// skipped (no write since a candidate's bytes were read).
    void S8Uses(std::span<const Native::ImageEntry* const> bound);
    void ReportS8();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=9, S9): as S8, and region and mirror page copies
    /// are placed and recorded by the sequencer from its own page books (vk_rasterizer_native_map.cpp).
    bool S9() const {
        return DownstreamLevel() >= 9 && S8();
    }
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=10, S10): as S9, and every change of the region
    /// map becomes a job-stamped intent in a shared log, which the sequencer applies in job order
    /// to its own map; each recorder read compares the view snapshot + the intents below its job
    /// gives with the live map, which stays the one used (vk_rasterizer_native_map.cpp).
    bool S10() const {
        return DownstreamLevel() >= 10 && S9();
    }
    /// The live region index was rebuilt (a change of `regions`): its intent (buffer_map_mutex
    /// held exclusively).
    void S10Rebuilt();
    /// Hands this thread's intents to the sequencer (with no index lock held).
    void S10Emit();
    /// Around a function that rebuilds the index under buffer_map_mutex: emits at its end.
    struct S10EmitScope {
        NativeRenderer& n;
        ~S10EmitScope() {
            if (n.S10()) n.S10Emit();
        }
    };
    void S10Read(VAddr begin, VAddr end);
    void ReportS10();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=11, S11): as S10, and RegionOver on a recorder
    /// thread in a job answers from that thread's view (the sequencer's snapshot + the logged
    /// intents up to its job, with each extent's Region), not from the live index.
    bool S11() const {
        return DownstreamLevel() >= 11 && S10();
    }
    /// RegionOver from this thread's view (`found`); false: answer from the live index.
    bool S11Over(VAddr address, u64 size, Region*& found);
    void S11Build(u64 job);
    /// The live map changed while S10 was not in force (no intent): every view stays off.
    void S11Unpublished();
    void ReportS11();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=12, S12): as S11, and a region taken out of the
    /// map (merge, grow, drop) stays whole (buffer and books) until the sequencer has applied the
    /// intent that took it out and every job below that intent's is recorded; then the sequencer
    /// frees it. A view of a lower job that left that intent out keeps its region.
    bool S12() const {
        return DownstreamLevel() >= 12 && S11();
    }
    using RegionNode = std::map<VAddr, Region>::node_type;
    /// The regions this thread took out (whole), tied to its last intent that took regions out;
    /// freed now (as before) when there is none.
    void S12Retire(std::vector<RegionNode>&& nodes, u32 site);
    /// FEAT-SGT-079 (free22): the regions kept (S12) under an intent of `job` that overlap [begin, end): what that
    /// job's make took in, still whole with their buffers.
    void S12KeptOf(u64 job, VAddr begin, VAddr end, std::vector<const Region*>& out);
    bool S12KeptAbove(u64 job, VAddr begin, VAddr end); ///< FEAT-SGT-079 (free35)
    /// free22: makes that took in a region a higher job made (its fill is in that job's list, which replays
    /// later): filled as of the make's job instead; [0] such regions, [1] their kept sources copied, [2] kept
    /// sources a higher job made too (left to guest memory).
    static inline std::array<std::atomic<u64>, 3> late_takeins{};
    void S12Hold(const void* ptr); ///< FEAT-SGT-079 (free12): kept from the moment it is taken out
    void S12Unhold(const std::vector<RegionNode>& nodes); ///< free12: marked, never retired
    void ReportS12();
    void S12SequencerSweep(); ///< FEAT-SGT-079 (free7): the sequencer, at each submit
    /// FEAT-SGT-079 (free7): a free draw may run past its pipeline to its bindings' end
    /// (SHADGT_RECORDER_B_FREE_DEPTH, default 1) only with S12 (regions kept until the jobs taken
    /// at their unlink are recorded); otherwise it takes `mutex` there, as free6.
    bool FreeDeep() const {
        return Native::LockTime::FreeDepth() >= 1 && S12();
    }
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=13, S13): as S12, and the other region readers
    /// on a recorder in a job (walks over a range, finds by start) read
    /// the same view RegionOver does, so one job sees one map (vk_rasterizer_native_map.cpp).
    bool S13() const {
        return DownstreamLevel() >= 13 && S12();
    }
    enum S13Kind : u8 { S13KindWalk, S13KindAt, S13Kinds };
    /// The view's regions over [begin, end) (true), or false: read the live map.
    bool S13Over(VAddr begin, VAddr end, u8 kind, RegionList& out);
    void ReportS13();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=14, S14): as S13, and on a recorder in a job the
    /// region-map writers (a make's plan, a drop's, the per-frame drop scan) plan from the view
    /// too and are compared with the live plan (the live map is still the one changed); the
    /// take-in count write-back plans are checked against is the view's; CPU write faults are
    /// filed into the kept regions over them as well (vk_rasterizer_native_map.cpp).
    bool S14() const {
        return DownstreamLevel() >= 14 && S13();
    }
    u64 S14TakenIn();
    struct S14Extent {
        VAddr begin = 0, end = 0;
        void* ptr = nullptr; ///< FEAT-SGT-079 (S15): its Region in the view
    };
    using S14Extents = std::vector<std::pair<VAddr, S14Extent>>;
    enum S14Writer : u8 { S14Make, S14Drop, S14PerFrame, S14Writers };
    /// The view's regions for a writer's plan (a recorder in a job, its view on and whole;
    /// one in 4 (every per-frame scan), or all with SHADGT_RECORDER_B_VIEW_CHECK=1): false when
    /// not planned from it.
    bool S14ViewExtents(S14Extents& out, u8 writer);
    /// A plan from the view against the live one (`ns`: planning from the view took).
    void S14Planned(u8 writer, bool same, VAddr begin, VAddr end, u64 ns);
    static u64 S14Since(std::chrono::steady_clock::time_point from) {
        return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
    }
    /// CPU writes over [begin, end) for the kept regions (write_books_mutex held): pages filed.
    u64 S14FileKept(VAddr begin, VAddr end);
    void S14NoRegion(u64 writes);
    void ReportS14();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=15, S15): as S14, and a make on a recorder in a
    /// job carries out the plan made from its view: the regions it names are checked to be the
    /// live ones (and no other live region in its range) and taken in; otherwise the live plan,
    /// counted (vk_rasterizer_native_map.cpp). Each writer kind counted by thread.
    bool S15() const {
        return DownstreamLevel() >= 15 && S14();
    }
    enum S15Kind : u8 { S15Make, S15Drop, S15ScanDrop, S15Scan, S15Kinds };
    enum S15Count : u8 {
        S15Called, S15InJob, S15RecorderNoJob, S15Mapping, S15Other, // where it ran
        S15ViewOff, S15Filtered, S15Executed, S15CheckFailed, S15Refused, S15NoBuffer,
        S15Compared, S15Differs, // a make's plan from the view, done or checked
        S15Limit, S15Nothing, // the per-frame scan
        S15Counts
    };
    /// Counts a writer's call by thread; for a make on a recorder in a job, the view's extents
    /// with their Regions (true), else false (counted why).
    bool S15Start(u8 kind, S14Extents* out, bool write = false); ///< free12: write splits the filtered makes
    void S15Note(u8 kind, u8 count, u64 n = 1);
    void S15Ns(u64 ns);
    /// Whether this make's plan is also compared with the live one (one in 4, or every one with
    /// SHADGT_RECORDER_B_VIEW_CHECK=1).
    bool S15Sample();
    /// A write-back plan a recorder in a job cannot use (a region it names changed): counted, and
    /// the work is skipped instead of stopping the game. Outside a job: as before.
    bool S15PlanRefused(const WritebackPlan& plan);
    void ReportS15();
    enum S5Kind : u32 {
        S5UploadDone = 1, S5UploadUse, S5InitDone, S5InitUse, S5WbDeferred, S5WbPulled, S5WbCopied, S5Kinds
    };
    struct S5Note {
        u32 kind = 0, owner = 0;
        u64 id = 0, a = 0, b = 0, key = 0, frame = 0;
        std::vector<u64> list;
    };
    struct S5Books;
    std::atomic<S5Books*> s5_books{nullptr}; ///< made once, never freed (markers may run late)
    void InstallS5();
    /// The ring a marker after what `s` recorded so far goes into (nullptr: none, counted).
    CommandRing* S5Ring(Stream& s);
    void S5Mark(Stream& s, S5Note&& note);
    static void S5NoteUploaded(Native::ImageEntry& entry); ///< the registry's hook (recorder)
    void S5Uploaded(Stream& s); ///< after RecordUploads: a marker per upload it made
    void S5Inited(Stream& s, std::vector<u64>& inited); ///< after RecordPendingImageInit
    /// Before the work's draw: a marker per bound picture whose upload or init the command
    /// thread has not met yet.
    void S5Uses(Stream& s, std::span<const Native::ImageEntry* const> bound);
    static bool S5UseMarksOn();
    static u64 S5Id(const Native::ImageEntry* entry);
    static u64 S5Job();
    void ReportS5();
    static constexpr u32 MarkOwners = Scheduler::MergeFollow::Owners;
    static constexpr u32 MarkStreams = 3; ///< stream, hud_stream, hud_black_stream
    static constexpr u64 PublishRing = 256;
    /// Per owner and stream: lists begun and published (atomics: a retire may come from any
    /// thread), and for the last PublishRing published, where each went: `pos` its place in its
    /// owner's merge queue (from 1; for a list not merged, the owner's queue head then) and
    /// `tick` the submit its publisher allotted (for a list not merged, the one that carries it).
    struct StreamPublishes {
        std::atomic<u64> begun{0}, published{0};
        std::array<std::atomic<u64>, PublishRing> pos{}, tick{};
    };
    /// A retire mark names every list that may still use an object given up: per owner, the
    /// lists it had published, and each list it had open (stream and its number there). The
    /// command thread resolves marks at its submits, oldest first: once each named list ran and
    /// its submit is known (MergeFollow::Stamps), the object is freed once that submit is done
    /// (rhi: and never before its own tick + 2).
    struct RetireMarks {
        struct Entry {
            u64 id = 0;
            std::array<u64, MarkOwners> head{};
            std::array<std::array<u64, MarkStreams>, MarkOwners> open{};
        };
        std::mutex mutex; ///< entries, next (a leaf lock: taken inside the device's retire lock)
        std::deque<Entry> entries;
        u64 next = 1;
        std::array<std::array<StreamPublishes, MarkStreams>, MarkOwners> streams;
        std::atomic<u64> made{0}, objects{0}, unowned{0}, resolved{0}, early{0};
        std::atomic<u64> waits_open{0}, waits_stamp{0}, rotations_skipped{0}, unmerged{0};
        std::atomic<u64> untracked{0};    ///< lists of a stream no mark can name (must be 0)
        std::atomic<bool> closed{false}; ///< teardown: the command thread resolves no more
    } retire_marks;
    bool StreamSlot(const Stream& s, u32& owner, u32& slot) const;
    void NoteListBegun(const Stream& s);
    void NoteListPublished(const Stream& s, u64 pos, u64 tick);
    u64 TakeRetireMark(); ///< any thread, inside the device's retire lock
    void ResolveRetireMarks(); ///< the command thread, at its submits
    void InstallRetireMarks();
    /// The merge-queue place (from 1, 0: not merged) and owner of the list the calling thread
    /// published last (ExecuteList).
    static inline thread_local u64 t_published_pos = 0;
    static inline thread_local u32 t_published_owner = 0;
    /// List-end work kept until the submit that carried the list is known, per owner, oldest
    /// first; done (under `mutex`) by that owner's next list end, the present path or teardown.
    enum ParkSite : u32 {
        ParkListDone, ParkSeal, ParkPipelines, ParkPlans, ParkChunks, ParkSnapshots, ParkHudList,
        ParkSealNoList, ParkSites
    };
    struct ParkedEnd {
        u64 pos = 0, allotted = 0;
        u32 site = 0;
        Common::UniqueFunction<void, u64> apply;
    };
    std::array<std::deque<ParkedEnd>, MarkOwners> parked_ends;
    struct ParkBooks {
        std::array<std::atomic<u64>, ParkSites> parked{}, resolved{}, differ{};
        std::atomic<u64> forced{0}, kept{0};
        /// GPU work keyed to a list where it was deferred: CPU write-backs, fill receipts,
        /// imported-view leases, held releases.
        std::array<std::atomic<u64>, 4> keyed{};
    } park_books;
    void ParkListEnd(u32 owner, u64 pos, u64 allotted, u32 site, Common::UniqueFunction<void, u64>&& apply);
    /// owner -1: every owner. force: what is still not stamped goes with its allotted tick (the
    /// GPU is idle).
    void ResolveParkedEnds(int owner, bool force);
    static constexpr u64 PendingSeal = ~u64{0};
    /// Seals the unsealed temporal pictures with the submit that carries list `pos` of `owner`.
    void SealTemporalPicturesKeyed(u32 owner, u64 pos, u64 allotted, u32 site);
    /// At a seal with no list of its own ending: keyed to the calling owner's last published list.
    void SealTemporalPicturesAfterOwnList(u64 allotted);
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_MARKS=1, counted only): a free mark is the submission
    /// after which an object may be freed or written again. Each mark made on the record path
    /// is compared with the submission that really carries the list that was open when it was
    /// made.
    static bool MarksOn() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_RECORDER_B_MARKS");
            return env && (env[0] == '1' || env[0] == '2');
        }();
        return on;
    }
    struct MarkCheck {
        /// 0 ahead arena, 1 dropped sets, 2 set pools, 3 sets not stored, 4 late-bound sets,
        /// 5 samplers, 6 image views, 7 writebacks queued at a fence
        static constexpr u32 Sites = 8;
        /// lowest mark, per context's open list (free52: room for every context; the check reads 0 and 1)
        std::array<std::array<std::atomic<u64>, Sites>, ContextsMax> low{};
        std::array<std::atomic<u64>, Sites> made{}, no_list{}, other_open{}, early{}, exact{}, slack{};
        std::array<std::atomic<u64>, ContextsMax> open_tick{};
        std::array<std::atomic<u64>, 3> crossed{}; ///< submits while a list was open: 0, 1, more
        // under `mutex` (Splice)
        u64 last_signal = 0, chunk = 0, chunk_submits = 0;
        u32 chunk_owner = 0;
        std::array<std::array<u64, 3>, 2> per_chunk{}; ///< [owner][1, 2, more submits]
        std::array<u64, 6> submits_no_job{};
    };
    MarkCheck marks;
    void NoteMark(u32 site, u64 mark) {
        if (!MarksOn()) {
            return;
        }
        MarkCheck& k = marks;
        k.made[site].fetch_add(1, std::memory_order_relaxed);
        const u32 context = ContextIndex();
        if (Ctx().stream.list) {
            std::atomic<u64>& low = k.low[context][site];
            u64 seen = low.load(std::memory_order_relaxed);
            while ((seen == 0 || mark < seen) &&
                   !low.compare_exchange_weak(seen, mark, std::memory_order_relaxed)) {
            }
        } else {
            k.no_list[site].fetch_add(1, std::memory_order_relaxed);
        }
        const Stream* other = context ? &main_record_context.stream
                              : b_record_context ? &b_record_context->stream : nullptr;
        if (other && other->list) {
            k.other_open[site].fetch_add(1, std::memory_order_relaxed);
        }
    }
    void NoteMarksAtPublish(const Stream& s);
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_MARKS=2, with SHADGT_RECORDER_B_NUMBERS=2): a free mark
    /// also names, per context, the last list that may use the object: the lists the context
    /// has open when the mark is made. The object is free once the GPU has run the mark's tick
    /// (as before) and the submits that really carried those lists, which the command thread
    /// notes. Never earlier than the tick alone.
    static bool ListMarksOn() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_RECORDER_B_MARKS");
            return env && env[0] == '2' && MergeFollowOn();
        }();
        return on;
    }
    static constexpr u64 ListMarkBit = u64{1} << 63;
    /// FEAT-SGT-079 (free25d, SHADGT_RECORDER_B_LIFE; on with free25 at FREE=3, =0 restores free25c): what is
    /// given up while lists are recorded (views, kept sets, pooled images: every ListMark) waits for an S3
    /// retire mark (TakeRetireMark: every owner's published lists not run yet and its open ones, each stream)
    /// to be resolved by the sequencer, and for that submit (and the tick it was given at) to be done.
    static bool LifeOn();
    static constexpr u64 LifeMarkBit = u64{1} << 62;
    struct LifeMarks {
        static constexpr u64 Size = u64{1} << 16;
        struct Entry {
            u64 id = 0, floor = 0, tick = 0;
            bool resolved = false;
        };
        std::unique_ptr<Entry[]> table;
        std::mutex mutex; ///< a leaf
        std::atomic<bool> on{false};
        std::atomic<u64> made{0}, resolved{0}, waits_mark{0}, waits_tick{0}, wraps{0}, freed{0};
    };
    LifeMarks life_marks;
    void LifeResolve(u64 id, u64 tick);
    /// free25d: each frame, the pooled images whose flight cleared take their mark (one S3 batch).
    void CoolRecyclePool(u64 tick);
    struct ListMarks {
        static constexpr u64 Size = u64{1} << 16;
        struct Entry {
            u64 id = 0, tick = 0;
            std::array<u64, MarkOwners> need{}; ///< free52: per owner (past the count 0)
        };
        std::unique_ptr<Entry[]> table;
        std::mutex mutex;
        u64 next = 1;
        std::atomic<u64> made{0}, plain{0}, reused{0}, waits_stamp{0}, waits_signal{0}, wraps{0}, freed{0};
    };
    ListMarks list_marks;
    /// Call it once the object cannot be bound by a list begun later.
    u64 ListMark(u64 tick);
    bool MarkFree(u64 mark, u64 done);
    void NoteMarksSubmit();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_SUBMITS=1, counted only): where a run of lists ends. The
    /// closing context's side is what it has published (exact). The other context's side is
    /// derived from the job numbers - its lists that begin before the closer's position, ready
    /// when its mark covers the jobs queued before that position - and compared with what is
    /// really used: the lists it had published when the run was closed.
    static bool SubmitPositionsOn() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_RECORDER_B_SUBMITS");
            return env && env[0] == '1' && MergeFollowOn();
        }();
        return on;
    }
    struct SubmitCheck {
        std::array<std::atomic<u64>, 4> trigger{}; ///< inside a submit, other main-ring entry, before a wait, idle or other
        std::array<std::atomic<u64>, 5> kind{};    ///< first owner's job, second's, recorder with no job, another thread, command thread
        std::array<std::atomic<u64>, 4> result{};  ///< same, a list from after the position, the owner not there yet, no number
        // under `mutex` (Splice)
        std::array<std::pair<size_t, u64>, 4> threads{};
        u64 threads_more = 0;
    };
    SubmitCheck submit_check;
    void NoteClosePosition(u32 trigger, u64 head0, u64 head1);
    /// FEAT-SGT-079: runs an ended list in the command order; one recorded through the second
    /// context's ring has that ring replayed up to here first.
    void ExecuteList(const CmdBuf& list, const Stream* s = nullptr);
    /// FEAT-SGT-022: the bindings scratch for the next draw or dispatch (a slot no binder job
    /// still reads).
    DrawBindings& NextBindings();
    /// FEAT-SGT-022: one PushBindings for the binder thread.
    struct BindJob {
        const Pipeline* pipeline = nullptr;
        vk::PipelineBindPoint bind_point{};
        DrawBindings* bindings = nullptr;
        Stream* stream = nullptr;
        CmdBuf cmd{};
        BindInputs inputs{};
    };
    static void RunBindJob(void* owner, BindJob& job, CommandRing& ring);
    /// FEAT-SGT-022 (SHADGT_RECORDER_BINDER=1): the binder threads; null when off.
    /// FEAT-SGT-079: one per record context (0: the main one, 1: the second). A binder has one
    /// producer, and its placeholders replay in its jobs' order from its context's lists.
    /// free52: one per context, to the most owners.
    std::array<std::unique_ptr<Native::RecorderBinder<BindJob>>, ContextsMax> binders;
    u8 ContextIndex() const {
        const RecordContext& c = Ctx();
        return &c == &main_record_context ? 0 : c.index; // free52: the second's index is 1, as before
    }
    Native::RecorderBinder<BindJob>* CtxBinder() const {
        return binders[ContextIndex()].get();
    }
    bool AnyBinder() const {
        return binders[0] || binders[1] || binders[2] || binders[3]; // free52: every context's (2 on null below 3)
    }
    /// FEAT-SGT-022: waits until the binder made every bind handed to it (before the recorder
    /// changes what its jobs read: splices, stream swaps, evictions, dropped samplers).
    /// FEAT-SGT-079: every context's binder.
    void DrainBinder() const {
        if (!AnyBinder()) return;
        namespace OT = Native::OrderedTiming;
        const std::uint64_t from = OT::Enabled() ? OT::Ticks() : 0;
        for (const auto& binder : binders) {
            if (binder) binder->Drain();
        }
        if (OT::Enabled()) {
            OT::NoteBinder(OT::BinderDrains);
            OT::NoteBinder(OT::BinderWaitTicks, OT::Ticks() - from);
        }
    }
    /// FEAT-SGT-022: 1 binder thread, 2 the same with a drain after every job (serial, to tell
    /// a wrong hand-off from a race), 0 off.
    int binder_mode = 0;
    /// FEAT-SGT-079: SHADGT_RECORDER_B_DOWNSTREAM=1 set at all (keeps the off path inline).
    /// The same parse as DownstreamLevel() (DownstreamEnvLevel): a level missed here would read
    /// the turn word.
    static inline const bool downstream_env = DownstreamEnvLevel() != 0;
    RecordContext& Ctx() {
        RecordContext* mine = t_ctx;
        return mine ? *mine
                    : downstream_env ? CtxUnbound() : *current_context.load(std::memory_order_relaxed);
    }
    /// A thread with no context of its own: the turn's; with SHADGT_RECORDER_B_DOWNSTREAM=1 a
    /// recorder thread binds its owner's, any other thread gets the first context (FEAT-SGT-079).
    RecordContext& CtxUnbound() const;
    static bool BufferOrderOn(); ///< PERF-SGT-120
    static u64 BufferOrderHash(const std::array<u64, 3>& key);
    void BufferOrderFrame(); ///< PERF-SGT-120: at the frame's end
    void BufferOrderFrame(RecordContext& c); ///< FEAT-SGT-079: one context's
    const RecordContext& Ctx() const {
        const RecordContext* mine = t_ctx;
        return mine ? *mine
                    : downstream_env ? CtxUnbound() : *current_context.load(std::memory_order_relaxed);
    }
    bool center_wide_menu = false;
    Native::RelaxedField<u64> frame{0}; // FEAT-SGT-079 (free2): relaxed atomic; ++ once a frame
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
    std::deque<Chunk> retiring_chunks;
    std::vector<vk::DescriptorPool> free_pools;
    std::deque<std::pair<u64, vk::DescriptorPool>> retiring_pools;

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
    std::unordered_map<const Native::ImageEntry*, std::vector<ViewRecord>> views;
    /// PERF-SGT-021: the images of small textures in the game's per-frame memory, kept with
    /// their views when their texture goes and given to the next texture of the same shape.
    struct RecycledImage {
        std::unique_ptr<Native::Rhi::Image> image;
        std::vector<ViewRecord> records;
        u32 usage = 0;
        u64 features = 0;
        /// FEAT-SGT-079 (free9, KEEPS): DrawPipe::FlightMark() when its texture went (0: not
        /// marked); reused only once no job begun before that still runs.
        u64 flight = 0;
        /// FEAT-SGT-079 (free25d, LifeOn): its ListMark, taken once the flight above cleared (0: not yet);
        /// reused only once every list that may still use it has run and its submit is done.
        u64 life = 0;
    };
    u64 recycle_held = 0; ///< free9: pool takes refused for a job in flight (recycle_mutex)
    std::atomic<u64> recycle_cooling{0}; ///< free25d: pool takes refused for a list not yet run or its submit not done
    /// FEAT-SGT-079 (free25e): pooled images whose own description was not the shape asked for (dropped; must be
    /// 0), and the books of images made for a texture another thread had made meanwhile (forgotten before the
    /// image went: a later image given its handle would otherwise be pooled under this one's shape).
    std::atomic<u64> recycle_wrong_shape{0}, recycle_forgotten{0}, recycle_returned{0}, recycle_stale_keys{0};
    /// free25e: the wrong-shaped ones, and views left without their image (recycle_mutex; kept for the run, must stay
    /// empty: both are counted as must-be-0 or by size).
    std::vector<RecycledImage> recycle_quarantine;
    void UnusedMadeImage(std::unique_ptr<Native::Rhi::Image>& image, u32 usage, u64 features);
    std::size_t RecycleQuarantined() {
        std::scoped_lock lock{recycle_mutex};
        Native::LockTime::LeafHold leaf_hold_q{Native::LockTime::LeafRecycle}; // FEAT-SGT-079 (free26)
        return recycle_quarantine.size();
    }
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
    std::atomic<u64> write_clock{0}; // FEAT-SGT-079 (free2): see NextWriteVersion
    std::unordered_map<const Native::ImageEntry*, std::unordered_map<u32, u64>> held_versions;

    /// FEAT-SGT-079 (SHADGT_RECORDER_B_VERSIONS): write versions from the game-command thread's
    /// job numbers, which any recorder can make alone: job << VersionSubBits | the n-th version
    /// that job's thread handed out. Work with no job goes just after the newest version. Mode 0
    /// off, 1 the clock is used and the job order checked beside it, 2 the job versions are used
    /// (the clock still runs for the check).
    static constexpr u32 VersionSubBits = 16;
    static constexpr u64 VersionSubMask = (u64{1} << VersionSubBits) - 1;
    static u8 VersionsRequested();
    u8 versions_mode = VersionsRequested();
    bool versions_checked = false;
    enum class VersionSource : u8 { None, Present, Mapping };
    static inline thread_local VersionSource t_version_source = VersionSource::None;
    struct VersionSourceScope {
        VersionSourceScope(const NativeRenderer& n, VersionSource source) {
            if (n.versions_mode != 0) {
                t_version_source = source;
                set = true;
            }
        }
        ~VersionSourceScope() {
            if (set) {
                t_version_source = VersionSource::None;
            }
        }
        bool set = false;
    };
    struct VersionCheck {
        std::atomic<u64> newest{0}; ///< the newest job version handed out
        std::atomic<u64> handed{0}, behind{0}, equal{0}, overflow{0};
        std::array<std::atomic<u64>, 4> no_job{}; ///< present, mapping, idle hook, other
        std::atomic<u32> logged{0};
    } version_check;
    std::chrono::steady_clock::time_point versions_reported{};
    /// A new write version (`site`: 0 a picture written, 1 a GPU write to memory).
    u64 NextWriteVersion(u32 site) {
        // FEAT-SGT-079 (free2, SHADGT_RECORDER_B_CONVERT=1): one atomic add, so two recorders with no
        // lock never get the same version; otherwise a relaxed load and store, today's increment.
        // FEAT-SGT-079 (free21): so with FREE_DEPTH=2, where NoteWrites runs without `mutex`: the clock was the
        // one thing there `mutex` kept from being lost; who gets it first was arrival order under `mutex` too.
        u64 clock;
        if (Native::LockTime::FreeConvert() || Native::LockTime::FreeDepth() >= 2) [[unlikely]] {
            clock = write_clock.fetch_add(1, std::memory_order_relaxed) + 1;
        } else {
            clock = write_clock.load(std::memory_order_relaxed) + 1;
            write_clock.store(clock, std::memory_order_relaxed);
            Native::LockTime::NoteFreeRead(Native::LockTime::FreePictureWritten);
        }
        if (versions_mode == 0) [[likely]] {
            return clock;
        }
        return JobWriteVersion(site, clock);
    }
    u64 JobWriteVersion(u32 site, u64 clock);
    void ReportVersions();

    /// FEAT-SGT-079 (SHADGT_RECORDER_B_GATE2, test, with SHADGT_RECORDER_B_QUEUE=1): content work
    /// (work whose place in the GPU stream matters against other recorders' lists) checked
    /// against the job numbers. Shared state is taken in place only by a recorder in front (every
    /// other owner has published its jobs before this one); a list does not span another owner's
    /// jobs; what a context's jobs queued goes into its own lists. 1 counts; 2 also keeps the
    /// write-backs per context, leaves those of a later job queued, and ends a list at the start
    /// of a work that would make it span another owner's jobs. 0xff: not decided yet.
    enum class GateSite : u8 {
        Writebacks, WritebacksBefore, Mirrors, Images, RegionPages, MirrorPages, MakeRegion,
        ClearedMeta, Rewrite, Sources, Submit, HudBatch, Span, Count
    };
    static constexpr size_t GateSites = size_t(GateSite::Count);
    std::atomic<u8> gate_mode{0xff};
    struct GateCheck {
        std::array<std::atomic<u64>, GateSites> reached{}, behind{};
        std::atomic<u64> in_place{0}, would{0}, differs{0}, closed{0}, no_job{0};
    } gate_check;
    /// The job and context (index + 1, 0 none) that queued a write-back, and whether it waits for
    /// the frame's end (shared on purpose: any later writer sends it); kept while the gate is on.
    struct WritebackTag {
        u64 job = 0;
        u8 owner = 0;
        bool deferred = false;
    };
    std::unordered_map<const Native::ImageEntry*, WritebackTag> writeback_tags;
    u8 Gate() {
        const u8 mode = gate_mode.load(std::memory_order_relaxed);
        return mode != 0xff ? mode : ResolveGate();
    }
    u8 ResolveGate();
    /// Every other owner has recorded and published all its jobs queued before `job`.
    bool InFront(u64 job) const;
    /// An open list whose first job is `first` would hold jobs on both sides of another owner's.
    bool SpansOtherOwner(u64 first, u64 job) const;
    void GateNote(GateSite site) {
        if (gate_mode.load(std::memory_order_relaxed) != 0) GateNoteSlow(site);
        if (ahead_books) AheadNote(u32(site)); // FEAT-SGT-079
    }
    void GateNoteSlow(GateSite site);
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_AHEAD; counted with SHADGT_RECORDER_B_LOCKS=1 and the second
    /// queue, in turn): for the jobs that could start before other owners' jobs (DrawPipe::JobAheadOf),
    /// the jobs and runs that reach each gate site, and the waits known at a draw's start.
    enum AheadSite : u32 {
        AheadUploads = GateSites, ///< uploads of stale textures (the Images site with no init)
        AheadImageInit,           ///< image initialisations pending (known at the start)
        AheadTargetMade,          ///< a target bound in the frame it was made (at most the makes)
        AheadDisplay,             ///< a draw into a display buffer (known at the start)
        AheadMirrorsPending,      ///< mirrors waiting to be made (known at the start)
        AheadQueryOpen,           ///< an occlusion query open (known at the start)
        AheadHudOpen,             ///< a HUD batch open (known at the start)
        AheadSites
    };
    const bool ahead_books = AheadBooksWanted();
    static bool AheadBooksWanted();
    struct AheadCheck {
        std::array<std::atomic<u64>, AheadSites> jobs{}, runs{};
        std::atomic<u64> seen_jobs{0}, seen_runs{0};    ///< such jobs and runs that a recorder ran
        std::atomic<u64> clean_jobs{0}, clean_runs{0};  ///< of them, with none of the unpredictable sites
    } ahead_check;
    void AheadNote(u32 site);
    void AheadWorkStart(bool display);
    void ReportAhead();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1, counting only; two 10 s lines with
    /// SHADGT_RECORDER_B_LOCKS=1): the region map's books as the region map design's first slice
    /// counts them: changes by kind and thread, page works, the reads that running ahead would
    /// have met before another owner's lower job wrote the entry (and those writes), the page
    /// tickets the sequencer would place from its own shadow of the page books, lists that hold
    /// more than one owner's run, and the map reads of source copies and picture rewrites. What
    /// it keeps is read by its counts only; with the switch off every hook is one test of
    /// `map_count`.
    static bool MapCountWanted();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=9, S9): the books are the sequencer's own there.
    const bool map_count = MapCountWanted() || DownstreamLevel() >= 9;
    /// FEAT-SGT-079 (free3, SHADGT_RECORDER_B_VALIDATE=1; test, off by default, check only): each region
    /// and mirror answer a recorder's job takes goes down its own ring as a small record; the
    /// sequencer, meeting it in replay order, compares it with what its own applied books answer
    /// (must be 0 with the turns on). See ValNote.
    static bool ValidateWanted() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_RECORDER_B_VALIDATE");
            return env && env[0] == '1';
        }();
        return on;
    }
    const bool validate = ValidateWanted();
    /// kind 0 a region (RegionOver), 1 a mirror (MirrorHolding); answer as handed out.
    void ValNote(u8 kind, VAddr address, u64 size, const void* answer);
    /// The thread's answer records into its ring, at a job's end and before its own map events.
    static void ValFlush();
    /// FEAT-SGT-079 (free4, SHADGT_RECORDER_B_FREE=2 or 3): the prerequisites, checked once at the first
    /// frame with lock time on (logged); the second owner asks the first to open a run instead of
    /// writing the main ring itself; the ring-space and main-ring hooks; the frame's work (FREE_ALT).
    void FreeCheckAllowed();
    bool FreeRoutesRuns() const;
    void FreeAskRun();
    static void FreeSpaceWait();
    /// FEAT-SGT-079 (free5): this thread's std::terminate handler for the last-gasp line (once).
    static void FreeThreadGasp();
    static void FreeMainEmit();
    void FreeFrame();
    static inline NativeRenderer* free_renderer = nullptr;
    std::atomic<bool> free_run_wanted{false};
    std::atomic<u64> free_run_asks{0}, free_run_opened{0}, free_run_last_resort{0};
    void ReportValidate();
    /// FEAT-SGT-079 (S11): RegionOver may answer from a recorder's view (checked first there).
    const bool region_view = DownstreamLevel() >= 11;
    /// FEAT-SGT-079 (S13): the other region readers may read the view (checked first there).
    const bool region_readers = DownstreamLevel() >= 13;
    /// FEAT-SGT-079 (S14): the writers' plans, the take-in count and write faults (see S14).
    const bool region_writers = DownstreamLevel() >= 14;
    /// FEAT-SGT-079 (S15): a make carries out the plan from the view (see S15).
    const bool region_execute = DownstreamLevel() >= 15;
    /// FEAT-SGT-079 (S16): the mirror index's intents and view, the generations as of the job.
    const bool mirror_view = DownstreamLevel() >= 16;
    bool s15_scan_drops = false; ///< FEAT-SGT-079 (S15): the per-frame scan's drops (with `mutex` held)
    struct MapBooks;
    struct MapEvent;
    static MapBooks& Map();
    /// Structure changes (the S log's kinds) and the pending-mirror queue's.
    enum MapChange : u8 {
        MapRegionMade,       ///< a region over no other
        MapRegionGrown,      ///< a region that took in one region
        MapRegionMerged,     ///< a region that took in two or more
        MapRegionTakenIn,    ///< a region taken into a new one (counted, not logged)
        MapRegionDropped,    ///< unmap, per-frame drops
        MapMirrorMade,
        MapMirrorDropped,    ///< DropMirrors (written in place, unmapped, a region made over it)
        MapMirrorDroppedCpu, ///< found CPU-written in the write sort
        MapMirrorEvicted,    ///< cold, over the budget
        MapMirrorReplaced,   ///< taken in by a new mirror
        MapPendingQueued,    ///< a range queued for a mirror by a bind
        MapPendingRequeued,  ///< a range queued again by the list start that took it
        MapPendingTaken,     ///< ranges a list start took (before joining)
        MapChanges
    };
    /// The page books: P (dirty pages of regions and of mirrors) and G (cpu_pages, gpu_pages,
    /// downloaded_ranges); then the two structure books, for the read counts.
    enum MapBook : u8 {
        MapRegionDirty, MapMirrorDirty, MapCpuPages, MapGpuPages, MapDownloads, MapPageBooks,
        MapRegions = MapPageBooks, MapMirrors, MapBooksAll
    };
    /// What a read is for (the design's split): a value, the shape of what is recorded (a
    /// region make apart, the case a copy cannot repair), books only.
    enum MapUse : u8 { MapValue, MapShape, MapMake, MapBooksOnly };
    enum MapPic : u8 { MapPicNone, MapPicRewrite, MapPicSources };
    enum MapRoute : u8 { MapDirect, MapViaUpload, MapViaFlush };
    static u8 MapSetUse(u8 use);
    static u8 MapSetPic(u8 pic);
    static u8 MapSetRoute(u8 route);
    /// Sets a per-thread mark for a scope (nothing when off).
    struct MapScope {
        MapScope(bool on, u8 (*setter)(u8), u8 value) : set{on ? setter : nullptr} {
            if (set) prev = set(value);
        }
        ~MapScope() {
            if (set) set(prev);
        }
        MapScope(const MapScope&) = delete;
        MapScope& operator=(const MapScope&) = delete;
        u8 (*set)(u8);
        u8 prev = 0;
    };
    /// A page take (RefreshRegion, RefreshMirror): what the recorder took and decided, for the
    /// sequencer's shadow (the ticket's order-free facts ride along, the G books do not).
    struct MapTakeNote {
        enum Fact : u8 { Remapped = 1, CpuWhole = 2, OpenedAhead = 4, Before = 8, Changed = 16 };
        enum Flag : u8 { ForceWhole = 1, CompareAll = 2, Writeback = 4, ReuseDownload = 8 };
        u64 take_seq = 0, consume_seq = 0, decide_seq = 0;
        VAddr begin = 0, end = 0, limit = 0; ///< the range taken, the region's end
        u64 frame = 0;
        bool mirror = false;
        u8 flags = 0;
        std::vector<VAddr> pages;
        std::vector<u8> facts, kinds, live_kinds; ///< per page; kinds: as recorded
        // FEAT-SGT-079 (S9): a page ticket. What the sequencer records the copies from where it
        // places them (the recorder read the bytes and planned the imports; it records none).
        struct Copy {
            vk::Buffer src{};
            u64 src_offset = 0;
            VAddr at = 0; ///< the guest address the bytes land on
            u64 size = 0;
        };
        struct PageData {
            vk::Buffer upload{}; ///< the page's bytes as read (none: download only, or imported)
            u64 upload_offset = 0;
            std::vector<Copy> whole; ///< the page imported whole (a remapped page)
            std::vector<std::pair<VAddr, VAddr>> downloads; ///< as the recorder took them
            std::vector<std::vector<Copy>> download_copies;
            std::vector<std::pair<u16, u16>> runs; ///< changed runs (offset, bytes), if known
            bool runs_known = false;
        };
        bool real = false; ///< placed and recorded by the sequencer
        vk::Buffer dst{};
        VAddr base = 0; ///< the region's or mirror's first byte
        u64 bytes_read = 0, recorder_ns = 0;
        std::vector<PageData> data;
        std::unique_ptr<u8[]> bytes; ///< the pages' bytes as read, 4096 a page (region)
        std::vector<std::unique_ptr<std::array<u8, 4096>>> before; ///< FIX-173 snapshots
        std::vector<Copy> mirror_copies;
    };
    /// The copy kind regions.cpp's refresh records for a page (1 whole CPU copy of a remapped
    /// page, 2 imported whole, 3 downloads only, 4 whole snapshot, 5 changed runs; +8 its
    /// downloads copied, +16 the snapshot copy left out for a whole-page download).
    static u8 MapCopyKind(u8 facts, u8 flags, bool was_recent, bool gpu_wrote,
                          const std::vector<std::pair<VAddr, VAddr>>& downloads, u64 page,
                          u64 page_bytes);
    struct MapWorkClock {
        NativeRenderer* n = nullptr;
        bool mirror = false, rendering = false;
        u64 pages = 0, bytes = 0;
        std::chrono::steady_clock::time_point start{};
        ~MapWorkClock() {
            if (n) n->MapPageWorkDone(*this);
        }
    };
    void MapPageWorkDone(const MapWorkClock& clock);
    void MapStartWork(MapWorkClock& clock, bool mirror, u64 pages);
    void NoteMapChange(MapChange change, VAddr begin = 0, VAddr end = 0, u64 count = 1) {
        if (map_count) [[unlikely]] MapChangeSlow(change, begin, end, count);
    }
    void MapChangeSlow(MapChange change, VAddr begin, VAddr end, u64 count);
    /// Page marks set or cleared: counted, stamped with the writing job, and the shadow's event.
    void MapPagesSet(MapBook book, std::vector<VAddr>&& pages);
    void MapPagesCleared(MapBook book, std::vector<VAddr>&& pages);
    void MapRangeCleared(MapBook book, VAddr begin, VAddr end);
    void MapDownloadsSet(std::vector<std::array<VAddr, 3>>&& marks);
    void MapStampPage(MapBook book, VAddr page, bool changed);
    void MapCountMarks(MapBook book, bool set, u64 pages);
    u64 MapSeq();
    void MapTakeDone(std::unique_ptr<MapTakeNote> note);
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=9, S9): page tickets. Whether this thread's list
    /// is replayed by the sequencer (an owner's ring, a list open); a ticket's slot where the
    /// recorder recorded the copies; a user that found no page to copy (checked there); copies
    /// left on the recorder (reason 0: no owner's ring).
    bool S9Here();
    void S9Slot(Stream& s, std::unique_ptr<MapTakeNote> note, std::chrono::steady_clock::time_point start);
    void S9Use(bool mirror, VAddr begin, VAddr end);
    void S9Left(bool mirror, u32 reason);
    void ReportS9();
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_CHURN=1, counting only): what the region and mirror page
    /// copies and the texture uploads copy, by entry, with who dirtied the pages, what bound them
    /// and whether the bytes differ from the last copy (vk_rasterizer_native_map.cpp). Off: no hook
    /// does anything and nothing is allocated.
    enum ChurnUse : u8 {
        ChurnOther, ChurnVertex, ChurnIndex, ChurnShaderRead, ChurnShaderWrite, ChurnTextureSource,
        ChurnWorkWrite, ChurnCommit, ChurnUses
    };
    /// Region page facts handed by RefreshRegion, per page.
    enum ChurnFact : u8 {
        ChurnDownloads = 1, ChurnRemapped = 2, ChurnAhead = 4, ChurnSnapshot = 8, ChurnWholeDownload = 16
    };
    static bool ChurnOn() {
        static const bool on = [] { // one parse; inline, so a hook's test costs a load when off
            const char* env = std::getenv("SHADGT_RECORDER_B_CHURN");
            return env && env[0] == '1';
        }();
        return on;
    }
    static u8 ChurnSetUse(u8 use);
    static u8 ChurnUseNow(); ///< what binds the range now (a queued commit keeps it)
    struct ChurnScope {
        bool on;
        u8 old{};
        explicit ChurnScope(u8 use) : on(ChurnOn()) {
            if (on) [[unlikely]] old = ChurnSetUse(use);
        }
        ~ChurnScope() {
            if (on) [[unlikely]] ChurnSetUse(old);
        }
        ChurnScope(const ChurnScope&) = delete;
        ChurnScope& operator=(const ChurnScope&) = delete;
    };
    void ChurnMarks(bool mirror, bool flush, std::span<const VAddr> pages);
    void ChurnPicture(VAddr address, u64 size, u64 region_pages, u64 mirror_pages, u64 remarks);
    void ChurnRegionTake(VAddr begin, VAddr end, std::span<const VAddr> pages,
                         std::span<const u8> facts, const u8* cpu_copy);
    void ChurnMirrorTake(VAddr begin, VAddr end, std::span<const VAddr> pages);
    void ChurnTextureDue(const Native::ImageEntry& entry, bool polled, bool compare);
    void ChurnFrame();
    void MapEmit(std::shared_ptr<MapEvent> event);
    /// Reads, checked for jobs that could start ahead.
    void MapReadStructure(VAddr begin, VAddr end) {
        if (map_count) [[unlikely]] MapReadStructureSlow(begin, end);
    }
    void MapReadStructureSlow(VAddr begin, VAddr end);
    void MapReadPages(MapBook book, VAddr begin, VAddr end, u8 use);
    /// A lookup of the region or mirror map (source copies and rewrites are counted).
    void MapLookup() {
        if (map_count) [[unlikely]] MapLookupSlow();
    }
    void MapLookupSlow();
    void MapListCheck(Stream& s, bool opened, u64 number);
    void ReportMap();
    void GateNoteOwn(GateSite site, bool differs, u64 acted);
    void GateSpan(const Stream& s, u64 number);
    void GateWorkStart();
    void GateWritebacks(std::vector<Native::ImageEntry*>& held);
    void ReportGate();
    void TagWriteback(const Native::ImageEntry* entry, bool deferred) {
        if (const u8 mode = gate_mode.load(std::memory_order_relaxed); mode != 0 && mode != 0xff) {
            TagWritebackSlow(entry, deferred);
        }
    }
    void TagWritebackSlow(const Native::ImageEntry* entry, bool deferred);
    /// The recording thread's owner (one thread per owner): whose job books its job is in.
    static u32 OwnerHere();
    /// The write-back queue a recorder thread queues into: its context's own with the gate in use,
    /// else the shared one (also for every thread that is not a recorder's). Reads and flushes go
    /// by Ctx(), the context whose list is open, on any thread.
    std::vector<Native::ImageEntry*>& WbQueue() {
        RecordContext* mine = t_ctx;
        return mine && gate_mode.load(std::memory_order_relaxed) == 2 ? mine->writebacks : writebacks;
    }
    /// FEAT-SGT-079 (free27): the shared queue may hold some (as wb_own_hint, for `writebacks`).
    Native::RelaxedField<bool> wb_shared_hint{false};
    /// free27: after a push into `queue` (WbQueue's or the shared one).
    void WbHint(const std::vector<Native::ImageEntry*>& queue) {
        if (&queue == &writebacks) {
            wb_shared_hint = true;
            merge_follow.wb_shared.store(true, std::memory_order_release);
        } else if (t_ctx && &queue == &t_ctx->writebacks) {
            t_ctx->wb_own_hint = true;
        }
    }
    bool WbPending() const {
        return !writebacks.empty() || !Ctx().writebacks.empty();
    }
    bool WbQueued(const Native::ImageEntry* entry) const {
        const auto& own = Ctx().writebacks;
        return std::ranges::find(writebacks, entry) != writebacks.end() ||
               std::ranges::find(own, entry) != own.end();
    }
    /// A list end left this context's own write-backs queued (mode 2; counted as a difference).
    void GateListEnd();
    /// A picture going away leaves every queue (eviction and cancelled downloads).
    void EraseQueuedWriteback(const Native::ImageEntry* entry);
    bool TakeClearedMeta(VAddr address) {
        bool cleared;
        {
            std::scoped_lock lk{cleared_meta_mutex}; // FEAT-SGT-079 (free6): a draw without `mutex` takes one
            const auto it = cleared_meta.find(address);
            cleared = it != cleared_meta.end();
            // FEAT-SGT-079 (free11): by job while draws may run out of turn. A clear a higher job
            // set is not this lower job's (in job order it comes after it): it stays for the
            // higher one. A lower job arriving after a higher one took the clear it should have
            // had is counted (the pass is recorded: must be 0; the decision belongs downstream).
            const u64 job = ClearedMetaJob();
            if (cleared && job != 0 && it->second > job) {
                cleared = false;
                cleared_meta_counts[0].fetch_add(1, std::memory_order_relaxed);
            } else if (cleared) {
                if (job != 0) cleared_meta_taken[address] = {it->second, job};
                cleared_meta.erase(it);
            } else if (job != 0) {
                const auto taken = cleared_meta_taken.find(address);
                if (taken != cleared_meta_taken.end() && taken->second.first < job &&
                    taken->second.second > job) {
                    cleared_meta_counts[1].fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        if (cleared) GateNote(GateSite::ClearedMeta); // FEAT-SGT-079
        return cleared;
    }
    void NoteClearedMeta(VAddr address, bool from_dispatch = false) {
        if (ClearsDownstream()) { // FEAT-SGT-079 (free13): a record for the sequencer's book
            NoteClearedMetaDownstream(address, from_dispatch);
            return;
        }
        std::scoped_lock lk{cleared_meta_mutex}; // FEAT-SGT-079 (free6)
        cleared_meta[address] = ClearedMetaJob(); // free11: the job that set it (0: none)
        cleared_meta_taken.erase(address);
    }
    /// FEAT-SGT-079 (free13): fast clears decided by the sequencer, in job order (FREE=2 or 3;
    /// SHADGT_RECORDER_B_FREE_CLEARS_HERE=1, a test: on the recorder, as free12). A clear of a
    /// CMASK/HTILE goes to the owner's ring as a marker; a pass begin into a target with such
    /// metadata names its address (RenderAttachment::clear_meta) and takes the pending clear when
    /// it is replayed, choosing clear or load there; nothing is taken on the recorder. In job
    /// order no clear can be taken by the wrong job: the free11 counts stay 0 by construction.
    static bool ClearsDownstream();
    void NoteClearedMetaDownstream(VAddr address, bool from_dispatch); // free39: the caller, for its count
    /// The sequencer: a clear set (its marker met) / a pass begin's take. A pass begun again in
    /// the same draw (the same serial) gets the same answer, as a recorder-side take did.
    void SeqClearSet(VAddr address, u64 job);
    bool SeqClearTake(VAddr address, u64 serial, u64 job);
    /// The book's check of its own order: a set or take replayed for a lower job than one
    /// replayed before it (must be 0 at FREE=2/3; 0-job work is not judged).
    void SeqClearJob(u64 job);
    /// A pass begin or fast clear recorded with no ring (its take ran on the recorder, in
    /// arrival order: must be 0).
    void SeqClearNoRing() { seq_clears.counts[8].fetch_add(1, std::memory_order_relaxed); }
    /// A new decision serial (one a target resolve; the pass begins of that draw carry it).
    static u64 NextClearSerial();
    struct SeqClears {
        std::mutex mutex; ///< a leaf
        std::unordered_set<VAddr> pending;
        std::unordered_map<VAddr, u64> taken_by; ///< address -> the serial that took it
        /// sets by marker, sets with no ring (applied at once, arrival order: must be 0),
        /// takes asked, taken, answered again for the same draw, depth draws given a writable
        /// layout for a clear the sequencer may choose, draws kept off the parallel path for one,
        /// replayed below the last job (must be 0), recorded with no ring (must be 0)
        std::array<std::atomic<u64>, 9> counts{};
        u64 last_job = 0; ///< under mutex
        /// FEAT-SGT-079 (free15): HUD pictures (HudClearKey): picture -> the frame and generation
        /// last cleared and the serial of the draw that cleared it; and the takes that cleared, loaded,
        /// and met an older frame than the one cleared (loaded).
        std::unordered_map<u64, std::pair<u64, u64>> hud_taken;
        std::array<std::atomic<u64>, 3> hud_counts{};
    };
    SeqClears seq_clears;
    static inline thread_local u64 t_clear_serial = 0;

    /// FEAT-SGT-079 (free13): state a draw decides or writes on the recorder, judged for order:
    /// a write by a lower job after a higher job wrote the same state is counted ("decided by a
    /// higher job before a lower job that should have decided it"). With the turn kept (or one
    /// recorder) each reads 0; FREE=0/1 jobs are 0 and nothing is noted. Counters, no waits.
    enum OrderSite : u32 {
        OrderRewrite,      ///< a picture's rewrite (ApplyRewrite / set to Clear), by picture
        OrderClearPending, ///< a stencil or HUD layer's clear-pending, by picture or layer
        OrderHudBatch,     ///< the HUD batch opened, extended or closed
        OrderTargets,      ///< targets resolved off the memo, by picture
        OrderWriteback,    ///< a region write-back queued
        OrderComposition,  ///< a composition decision (the HUD layer's frame / scene again)
        OrderSiteCount,
    };
    void NoteOrder(OrderSite site, u64 key);

    /// FEAT-SGT-079 (free13, SHADGT_RECORDER_B_FREE_HANDLES; on by default at FREE=2 or 3, =0
    /// off, =1 on at any level): every handle put into a descriptor write, an attachment, a
    /// copy/fill/clear/resolve destination or a vertex/index bind must be non-null, and a buffer
    /// or image view must not be one destroyed and not made again (DeadHandles' set). Checked
    /// where it is recorded and again where a write or pass begin is replayed; the first 8 of
    /// each kind are logged with the job, owner, level, lock-free stretch and bind path.
    static void HandlesCheckStart(NativeRenderer* renderer);
    /// FEAT-SGT-079 (free14): the hooks taken away (the renderer is going).
    static void HandlesCheckStop(NativeRenderer* renderer);
    static void HandleCheck(u32 site, u64 handle, u32 index);
    /// The bind path the recorder is in, for the handle check's log (a label; null: none).
    static inline thread_local const char* t_handle_path = nullptr;
    /// FEAT-SGT-079 (free14): how the handles bound under the path were found (vertex/index: the
    /// labels VertexIndexState carries; null: none).
    static inline thread_local const char* t_handle_detail = nullptr;
    /// FEAT-SGT-079 (free14): how this thread's last GuestBuffer answered (a static label).
    static inline thread_local const char* t_guest_path = nullptr;
    struct HandlePath {
        const char* saved;
        const char* saved_detail;
        explicit HandlePath(const char* path, const char* detail = nullptr)
            : saved{t_handle_path}, saved_detail{t_handle_detail} {
            t_handle_path = path;
            t_handle_detail = detail;
        }
        ~HandlePath() {
            t_handle_path = saved;
            t_handle_detail = saved_detail;
        }
    };
    /// null where Vulkan allows it, null elsewhere, dead at record, dead at replay
    static inline std::array<std::atomic<u64>, 4> handle_fail_counts{};
    static inline std::array<std::atomic<u32>, 4> handle_logged{}; ///< the same books' log budgets
    /// FEAT-SGT-079 (free15): book 0 (null where allowed) by kind: uniform buffer, storage buffer,
    /// sampled image (and combined, input attachment), storage image, uniform texel, storage texel,
    /// attachment, vertex buffer; and how many of book 0 were checked at replay (each recorded
    /// write is checked at record and again at replay when it is replayed from a ring).
    static inline std::array<std::atomic<u64>, 8> null_by_kind{};
    static inline std::atomic<u64> null_at_replay{0};
    static inline std::atomic<u32> null_storage_logged{0}; ///< the first 8 storage ones at record
    /// FEAT-SGT-079 (free14): the safety net: answers refused because the handle is in the dead
    /// set, the full path taken instead (each must be 0): a GuestBuffer memo (order or hashed), a
    /// prepared draw's vertices (OPT-011), the bind memo (PERF-SGT-457), a draw still dead after
    /// its vertices were resolved again (skipped); and the generation reads that met a hidden
    /// later bump outside the job's own view (made distinct, counted only), and the buffer
    /// releases bumped as a change with no job.
    enum DeadRefuse : u32 { RefuseMemo, RefusePrepared, RefuseBindMemo, RefuseSkipped, RefuseKinds };
    static inline std::array<std::atomic<u64>, RefuseKinds> dead_refused{};
    static inline std::atomic<u64> release_bumped{0};
    /// FEAT-SGT-079 (free47, SHADGT_RECORDER_B_MEMO_MARKED=1, with free14's release bumps; off: every release
    /// bumps as before): only a buffer some GuestBuffer memo answered with moves the buffer generations when
    /// released. GuestBuffer marks its answer's handle (65536 hashed slots holding the handle) before it reads
    /// the generations and the release count for the memo; the release takes the mark and bumps as before.
    /// A release met no mark (none was set, or the release count's check stops the memo being kept) adds to
    /// unmarked_releases instead, which every other memo over buffers (the bind and route memos, the binding
    /// commands, the commit and chunk gates, TurnStop) adds to the buffer generation it reads. A slot two
    /// handles met is crowded for the run: every release over it bumps.
    static constexpr u64 MarkCrowded = ~u64{0};
    static inline std::array<std::atomic<u64>, 65536> memo_marks{};
    static inline std::atomic<u64> unmarked_releases{0};
    /// free47 (LOCKTIME line, timed only): releases with a mark, without one, over a crowded slot; slots crowded.
    static inline std::array<std::atomic<u64>, 4> memo_mark_counts{};
public:
    static void MemoMarkReport(double per, std::string_view level_tag); ///< free47: ReportLockTime's line
    static bool MemoMarkedOn() {
        static const bool on = [] {
            const char* env = std::getenv("SHADGT_RECORDER_B_MEMO_MARKED");
            return env && env[0] == '1';
        }();
        return on;
    }
    static std::atomic<u64>& MemoMarkSlot(u64 handle) {
        return memo_marks[size_t((handle * 0x9E3779B97F4A7C15ull) >> 48)];
    }
private:
    /// free47: GuestBuffer, before the generations and the release count it keeps a memo with.
    static void MarkMemoAnswer(u64 handle) {
        if (!MemoMarkedOn() || handle == 0) return;
        auto& slot = MemoMarkSlot(handle);
        u64 seen = slot.load(std::memory_order_seq_cst);
        while (seen != handle && seen != MarkCrowded) {
            const u64 want = seen == 0 ? handle : MarkCrowded;
            if (slot.compare_exchange_weak(seen, want, std::memory_order_seq_cst)) {
                if (want == MarkCrowded && Native::LockTime::Timed()) memo_mark_counts[3].fetch_add(1, std::memory_order_relaxed);
                break;
            }
        }
        // The mark before the release count read next (a release counts before it looks for the mark).
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    /// free47: the release hook, after the release count: whether the buffer generations move.
    static bool TakeMemoMark(u64 handle) {
        auto& slot = MemoMarkSlot(handle);
        u64 seen = slot.load(std::memory_order_seq_cst);
        const bool timed = Native::LockTime::Timed();
        if (seen == MarkCrowded) {
            if (timed) memo_mark_counts[2].fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        if (seen == handle) {
            slot.compare_exchange_strong(seen, 0, std::memory_order_seq_cst); // a crowding meanwhile stays
            if (timed) memo_mark_counts[0].fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        if (timed) memo_mark_counts[1].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    /// free47: added to buffer_generation by every reader but GuestBuffer's memo (0 with the switch off).
    static u64 UnmarkedReleases() {
        return unmarked_releases.load(std::memory_order_acquire);
    }
    static inline std::atomic<u64> v1_shown_apart{0}; ///< free14: rebuilds that left a later job's bumps out
    /// free14: whether a vertex stream or the index buffer is in the dead set (false untracked).
    static bool VerticesDead(const VertexIndexState& v) {
        if (!Native::DeadHandles::track.load(std::memory_order_relaxed)) return false;
        for (const vk::Buffer buffer : v.buffers) {
            if (buffer && Native::DeadHandles::IsDead(u64(VkBuffer(buffer)), Native::DeadHandles::DeadBuffer)) return true;
        }
        return v.index_buffer &&
               Native::DeadHandles::IsDead(u64(VkBuffer(v.index_buffer)), Native::DeadHandles::DeadBuffer);
    }
    /// free14: a set found by its key and bound with no write recorded: the handles it is keyed on
    /// (its writes now) go through the handle check under `path` (bindings.cpp).
    template <class Writes>
    static void CheckKeptSet(const Writes& writes, const char* path);
    /// free14: VerticesDead for a prepared draw's vertices (counted: the prepared draw is dropped).
    static bool PreparedVerticesDead(const VertexIndexState& v) {
        if (!VerticesDead(v)) return false;
        dead_refused[RefusePrepared].fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    struct OrderBook {
        std::array<std::mutex, 16> mutex; ///< leaves
        std::array<std::unordered_map<u64, u64>, 16> last; ///< (site, key) -> the highest job
        std::array<std::atomic<u64>, OrderSiteCount> late{};
    };
    OrderBook order_book;
    /// FEAT-SGT-079 (free11): this thread's job for the cleared-meta book while draws may run out
    /// of turn (FREE=2 or 3), else 0 (arrival order, as before).
    static u64 ClearedMetaJob();
    /// free11: [0] clears left for the higher job that set them, [1] clears a higher job took
    /// before the lower job that should have had them (must be 0); the free4 phase line takes them.
    std::array<std::atomic<u64>, 2> cleared_meta_counts{};
    /// free11: who took each clear: (the setting job, the taking job), until it is set again.
    std::unordered_map<VAddr, std::pair<u64, u64>> cleared_meta_taken;

    /// NAT-105: the pages native textures watch (each watched once in the page manager, which
    /// counts at most 255 watchers a page; many textures share pages).
    PageWatchTracker page_watches;
    // Serializes fill-journal publication with page-unwatch and CPU fault invalidation.
    std::mutex fill_watch_mutex;
    std::vector<std::pair<VAddr, VAddr>> fill_watched_ranges;

    /// CMASK / HTILE addresses the game cleared: the next pass into their target clears it.
    std::unordered_map<VAddr, u64> cleared_meta; ///< FEAT-SGT-079 (free11): -> the job that set it
    /// FEAT-SGT-079 (free6): cleared_meta's own lock (a leaf: nothing is taken under it).
    std::mutex cleared_meta_mutex;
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
    std::unordered_set<VAddr> known_meta;
    /// FEAT-SGT-079 (free13): known_meta's own lock (a leaf): target resolves run on both
    /// recorders, outside `mutex` at FREE=2 or 3.
    std::mutex known_meta_mutex;
    bool KnownMeta(VAddr address) {
        std::scoped_lock lock{known_meta_mutex};
        Native::LockTime::LeafHold leaf_hold_4185{Native::LockTime::LeafKnownMeta}; // FEAT-SGT-079 (free26)
        return known_meta.contains(address);
    }
    void AddKnownMeta(VAddr address) {
        std::scoped_lock lock{known_meta_mutex};
        Native::LockTime::LeafHold leaf_hold_4189{Native::LockTime::LeafKnownMeta}; // FEAT-SGT-079 (free26)
        known_meta.insert(address);
    }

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
