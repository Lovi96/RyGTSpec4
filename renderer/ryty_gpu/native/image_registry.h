// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// NAT-020: the native renderer's images. GPU memory has no types on the PS4: a texture or render
// target is a guest address plus a layout the game describes in a T#, CB or DB. Every render job
// thread looks images up here at once, so lookups are shared-locked per address shard; creating
// an image takes the shard's lock briefly. Images made from CPU data (textures loaded from
// files) are uploaded, untiled on the GPU, by RecordUploads, which the executor runs before the
// frame's jobs; render targets start empty and are GPU-only.

#pragma once
#include "ryty_gpu/native/layer_hash.h"
#include "ryty_gpu/native/pending_image_work.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/lean_mutex.h"
#include "common/types.h"
#include "ryty_gpu/native/descriptor_dead_handles.h"
#include "ryty_gpu/native/recent_fills.h"
#include "ryty_gpu/native/rhi/rhi.h"
#include "video_core/renderer_vulkan/sample_locations.h"
#include "video_core/texture_cache/image_info.h"

namespace Native {

/// FEAT-SGT-079 (free2): a field shared between recorders that only `mutex` protected, made an
/// atomic with relaxed loads and stores. On x64 these are the plain loads and stores the field
/// had (no lock prefix; a copy, and std::exchange through it, is a load then a store as before),
/// so the path is today's; with no lock held a read is no longer a data race. What it does not
/// give is an order between recorders: that stays the turn's (free jobs, stage 2).
template <typename T>
struct RelaxedField {
    std::atomic<T> value;
    constexpr RelaxedField(T v = T{}) noexcept : value(v) {}
    RelaxedField(const RelaxedField& other) noexcept : value(other.Load()) {}
    RelaxedField& operator=(const RelaxedField& other) noexcept {
        value.store(other.Load(), std::memory_order_relaxed);
        return *this;
    }
    RelaxedField& operator=(T v) noexcept {
        value.store(v, std::memory_order_relaxed);
        return *this;
    }
    T Load() const noexcept {
        return value.load(std::memory_order_relaxed);
    }
    operator T() const noexcept {
        return Load();
    }
    /// A load then a store, as the plain `++` (one writer, under `mutex`).
    T operator++() noexcept {
        const T next = Load() + 1;
        value.store(next, std::memory_order_relaxed);
        return next;
    }
};
struct RememberedFillReceipt {
    explicit RememberedFillReceipt(std::shared_ptr<std::atomic<u64>> count_) : count(std::move(count_)) {
        count->fetch_add(1, std::memory_order_relaxed);
    }
    ~RememberedFillReceipt() { Complete(); }
    void Complete() {
        if (live.exchange(false, std::memory_order_acq_rel))
            count->fetch_sub(1, std::memory_order_relaxed);
    }
    std::atomic<bool> live{true};
    std::shared_ptr<std::atomic<u64>> count;
};

/// How a view looks at an image (a T#'s format, dimensions, swizzle and subresources).
struct ImageViewKey {
    Rhi::ViewDim dim = Rhi::ViewDim::D2;
    Rhi::Format format = Rhi::Format::Undefined;
    std::array<Rhi::Swizzle, 4> swizzle{};
    u16 base_mip = 0;
    u16 mips = 1;
    u16 base_layer = 0;
    u16 layers = 1;
    u8 aspect = Rhi::AspectColor;
    bool storage = false;
    bool operator==(const ImageViewKey&) const = default;
};

/// NAT-100: what an image factory made: the image and the backend's usage and format features
/// for it (Vulkan: VkImageUsageFlags, VkFormatFeatureFlags2), which views are made with.
struct MadeImage {
    std::unique_ptr<Rhi::Image> image;
    u32 usage = 0;
    u64 features = 0;
};
using ImageFactory =
    std::function<MadeImage(const VideoCore::ImageInfo& info, bool render_target)>;

/// NAT-104: where a render target's picture goes in a texture made of it: the texture's mip and
/// layer and the size copied (a crop copies the texture's size from the target's corner).
struct SourcePlace {
    s32 mip = -1;
    s32 layer = -1;
    u32 width = 0;
    u32 height = 0;
    /// NAT-131: where in the target the picture comes from (a layer of a layered target).
    s32 src_mip = 0;
    s32 src_layer = 0;
    /// FIX-GT7-127: the target holds one texel per block of this block-compressed texture; width
    /// and height count blocks.
    bool blocks = false;
};

class ImageEntry;

/// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=7, S7): a texture's bytes as a recorder copied
/// them at its use (a snapshot in upload memory), with what the command thread needs to upload
/// them: it decides, in GPU order, whether they are uploaded and at which of the points that
/// hold the ticket (the first one it replays). Handles only: the picture and its buffers stay
/// valid until the GPU has run every list recorded before they were given up, and every point
/// was recorded while the picture was alive.
struct UploadTicket {
    u64 id = 0;          ///< the picture's number in the command thread's books (S5Id)
    u64 gen = 0;         ///< this texture's upload number (later ones replace earlier ones)
    u64 hash = 0;        ///< the snapshot's hash (0: not hashed)
    u64 s5_serial = 0;   ///< S5's upload serial
    u64 key = 0;         ///< the job of the use that took it (S5's books)
    u64 size = 0;
    std::unique_ptr<Rhi::Buffer> staging, scratch, params; ///< unowned wrappers
    const Rhi::Pipeline* untile = nullptr; ///< null: linear, copied as is
    u32 groups = 0;
    u64 image = 0; ///< native handle
    std::vector<Rhi::BufferImageCopy> copies;
    /// FEAT-SGT-079 (S8): order-free facts of the candidate, for the sequencer's decision: the
    /// picture's hash epoch at the copy, whether the old recorder rule found it due (its hash
    /// differed from the last snapshot's; false: a hash only, no staging), and the way back.
    u64 epoch = 0;
    bool old_due = true;
    std::shared_ptr<LayerHashShared> back; ///< the entry's layer_hash (its s8_restale)
    std::atomic<bool> met{false};       ///< the command thread settled it (a hint for recorders)
    std::atomic<bool> cancelled{false}; ///< a recorder uploaded the texture where no point could go
    std::atomic<u32> settles{0};
    bool settled = false, taker_ran = false; ///< command thread only
    /// FEAT-SGT-079 (free25c): the ticket owns its snapshot and its own untile scratch (`staging` and
    /// `scratch` wrap them): the sequencer lets them go at the settle, so they outlive every point
    /// replayed before it, whichever recorder's list holds the point (free25b's device fault: a ticket
    /// copy the sequencer recorded wrote to 0x0). And the picture's image, when its entry gives it up
    /// (into the recycle pool or freed) while the ticket is open: held here with its untile parameters
    /// (`given_up` set; the upload still goes in) until the ticket goes, so no point ever records against
    /// a freed or reused image.
    std::unique_ptr<Rhi::Buffer> owned_staging, owned_scratch, held_params;
    std::unique_ptr<Rhi::Image> held_image;
    std::atomic<bool> given_up{false};
    /// free25c: for the per-command checkpoint record of the copy (SHADGT_LOST_CHECKPOINTS=1).
    u32 width = 0, height = 0, depth = 0, mips = 0, layers = 0, format = 0;
    u64 made_job = 0, staging_size = 0;
};
/// FEAT-SGT-079 (free25c): `entry` gives its image up (the recycle pool or freed): an open ticket
/// takes it and its untile parameters (held until the ticket goes). true: the image is the ticket's now.
bool HoldImageForTicket(ImageEntry& entry);
inline std::atomic<u64> g_s7_held{0}; ///< free25c: images a ticket held (counted)

/// NAT-111: a render target a texture is made of, and where its picture goes.
struct SourceLink {
    ImageEntry* source;
    SourcePlace place;
};

/// FEAT-SGT-087: a small number for each picture of the registry, and by it the last generation
/// that made, dropped or reused a picture over its memory (~0: it was dropped itself). A record
/// that names pictures asks here first, before it reads any of them: a dropped one is freed.
struct PictureIds {
    static constexpr u32 Max = 16384;
    static inline std::array<std::atomic<u64>, Max> touched{};
    static u16 Take(); ///< 0: none left (such a picture is in no record)
    static void Return(u16 id);
};

class ImageEntry {
public:
    ~ImageEntry(); ///< FEAT-SGT-079 (free25c): an open S7 ticket takes the image (HoldImageForTicket)
    enum class Rewrite : u8 { None, Upload, Clear }; ///< see rewrite below

    /// FEAT-SGT-087: what every bind of the picture reads or writes, in one cache line (a draw
    /// binds a dozen pictures; these lay on five lines among the rest).
    // PERF-SGT-466
    alignas(64) mutable std::array<RelaxedField<u64>, 3> stream_epochs{}; ///< (ImageUses)
    std::atomic<u64> last_use{0};
    /// FIX-202: the renderer's write clock when a storage buffer much larger than this small
    /// texture last wrote over it, and the clock it was uploaded again for.
    std::atomic<u64> gpu_rewritten{0};
    RelaxedField<u64> rewrite_seen{0}; // FEAT-SGT-079 (free2): relaxed atomic
    std::unique_ptr<Rhi::Image> image;
    bool from_cpu = false; ///< texture data the CPU wrote; render targets are GPU-only
    std::atomic<bool> possible_depth_twin{true};
    std::atomic<bool> needs_upload{false};
    /// NAT-111: on a texture, a source was drawn since the renderer last copied them in.
    std::atomic<bool> sources_dirty{false};
    /// NAT-120: GPU work rewrote the guest memory of this render target from its first byte
    /// (GT Sport clears depth buffers and pictures with a fill shader). Applied at the
    /// target's next use: cleared with the fill pattern, or uploaded from memory. The stencil
    /// plane (its own memory) only takes clears. Recorder thread only.
    /// NAT-124: a fill of only the first bytes (a metadata clear in memory a picture shares)
    /// clears only the rows they hold; other writes of part of a picture are left alone (its
    /// picture is not in memory: uploading it wiped glows and the wet road's reflection).
    RelaxedField<Rewrite> rewrite{Rewrite::None}; // FEAT-SGT-079 (free2): relaxed atomic
    RelaxedField<bool> stencil_clear_pending{false}; // FEAT-SGT-079 (free2): relaxed atomic
    /// Large enough and of enough layers for LayersRewritten to look at it (set as it is made).
    bool large_layers = false;
    // (end of that line)

    /// FEAT-SGT-087: its number in PictureIds, given back as it is freed.
    struct Id {
        u16 value = 0;
        Id() = default;
        Id(const Id&) = delete;
        Id& operator=(const Id&) = delete;
        ~Id() {
            if (value) PictureIds::Return(value);
        }
    } id;
    VideoCore::ImageInfo info;
    /// PERF-314: a write-back's re-tiling buffers (linear and tiled scratch, tiling parameters),
    /// kept for the next write-back of this picture instead of made each time (recorder only).
    std::unique_ptr<Rhi::Buffer> download_linear;
    std::unique_ptr<Rhi::Buffer> download_tiled;
    std::unique_ptr<Rhi::Buffer> download_params;
    /// PERF-SGT-178: what guest memory held over this picture at its first batched write-back,
    /// in video memory: the bytes the re-tiling leaves unwritten (padding) come from here.
    std::unique_ptr<Rhi::Buffer> download_padding;
    u32 backend_usage = 0;    ///< from the image factory
    u64 backend_features = 0; ///< from the image factory
    /// NAT-104: when the renderer last wrote the picture (its own clock; 0: never).
    std::atomic<u64> write_version{0};
    /// NAT-104: render targets a texture's picture is made of: crops of a bigger target at
    /// the same address (the frosted-glass blur), or its mips and layers drawn one by one
    /// (environment cube maps). The renderer copies their newer pictures in before a read.
    Common::LeanMutex sources_mutex; // PERF-SGT-302: taken at every draw
    std::vector<SourceLink> sources;
    /// NAT-111: on a render target, the textures made of it (guarded by its sources_mutex).
    std::vector<ImageEntry*> dependents;
    /// FIX-208: per subresource (mip * layers + layer) the clock of the newest picture a draw
    /// put there (a draw into some layers of a layered target writes only those); empty until
    /// such a draw, and kept for pictures of up to 16 mips and 64 layers only. Other writes
    /// (storage, clears) count for every subresource. Guarded by sources_mutex.
    std::vector<u64> sub_versions;
    /// FEAT-SGT-079 (free30): the highest job that took `sources_dirty` (0: none). A reader of an earlier job finds
    /// the flag clear for that later job's copy, not its own: it looks as of its job (NativeRenderer::RefreshSources).
    std::atomic<u64> sources_clear_job{0};
    /// FEAT-SGT-079 (free33): set once a source is linked (never cleared): a bind of this texture is stamped.
    std::atomic<bool> has_sources{false};
    /// FEAT-SGT-079 (free33): the highest job that bound this texture (0: none). A source written by an earlier
    /// job after that bind was recorded copies itself in at its own job (the reader found nothing to copy then).
    std::atomic<u64> sources_read_job{0};
    /// FEAT-SGT-079 (free30): the picture's writes by version (job << 16 | n), so a reader sees them as of its
    /// job: the latest 64, sorted by version; what older ones left is in the base (per mip * layers + layer once
    /// a write of part of it is dropped; base_all before that). Made at the first write with free30 on; under
    /// sources_mutex.
    struct WritesByJob {
        struct Point {
            u64 version;
            u16 mip, mips, layer, layers; ///< mips 0: every subresource
        };
        std::vector<Point> points;
        std::vector<u64> base_subs;
        u64 base_all = 0; ///< the highest dropped write of the whole picture
        u64 base_top = 0; ///< the highest dropped write of any part (a reader below it is late)
    };
    std::unique_ptr<WritesByJob> writes_by_job;
    /// FEAT-SGT-079 (free30): on a texture, the source versions its copies put in, by the job that recorded the
    /// copy (key: mip << 16 | layer): the latest 128 in arrival order, the older folded into the base. Under
    /// sources_mutex.
    struct HeldByJob {
        struct Point {
            u64 job;
            u32 key;
            u64 version;
        };
        std::vector<Point> points;
        std::vector<std::pair<u32, u64>> base;
        u64 base_job = 0; ///< the highest job folded (a reader below it is late)
    };
    std::unique_ptr<HeldByJob> held_by_job;
    /// NAT-108: uploads since the renderer last looked (its report of busy textures).
    std::atomic<u32> upload_count{0};
    /// NAT-109: hash of the guest bytes last uploaded (small textures; 0: none), so a texture
    /// made stale by a write to its page that left its bytes alone is not uploaded again.
    u64 content_hash = 0;
    /// PERF-GTS-452: shared with the background layer check (see LayerHashShared).
    std::shared_ptr<LayerHashShared> layer_hash = std::make_shared<LayerHashShared>();
    /// A GPU-only target cannot be checked against a CPU hash. Its initial upload can instead
    /// establish that CPU writes to the complete backing range are already being watched.
    bool guest_writes_tracked = false;
    std::atomic<bool> guest_modified{false};
    /// FIX-153 (diagnosis): uploads in all, and where the last one read its bytes (0: none,
    /// 1: a region, 2: an imported buffer, 3: a gathered copy, 4: a CPU copy).
    std::atomic<u32> total_uploads{0};
    u8 upload_kind = 0;
    /// NAT-109: the GPU wrote its memory (the CPU can't tell what changed yet): upload.
    std::atomic<bool> force_upload{false};
    // Sticky: a later CPU write does not replace untouched GPU-owned bytes.
    std::atomic<bool> gpu_backing_written{false};
    /// PERF-GTS-384: the frame of its last upload (see ImageRegistry::UploadDue).
    std::atomic<u64> upload_frame{UINT64_MAX};
    /// FIX-157: the frame it was made (how long a picture has been in use). A picture the GPU
    /// wrote is `kept` past its idle time while nothing else wrote its memory (its pages are
    /// watched from then on); `reused` once something does: nothing finds it any more and it
    /// goes. `foreign_clock`: the renderer's write clock when GPU work last wrote its memory
    /// other than into the picture.
    u64 made_frame = 0;
    /// FEAT-SGT-079 (free18): the job that made it (0: none known; ImageRegistry::g_job_now).
    u64 made_job = 0;
    /// DIAG-197 (diagnosis): why it was last marked stale (Stale, or 255: not yet).
    u8 last_stale = 255;
    /// FIX-198: the native renderer's frame the picture was last written in, and the last frame
    /// before that one it was written in (0: none).
    std::atomic<u64> written_frame{0};
    std::atomic<u64> written_frame_before{0};
    /// FIX-SGT-048: the frame a draw into it was last skipped for want of its pipeline, and
    /// whether a shader has read it in a frame whose draws into it were all skipped (from then
    /// on, the pipelines of skipped draws into it are built first).
    std::atomic<u64> skipped_frame{0};
    std::atomic<bool> read_after_skip{false};
    /// DIAG-GT7-008 (diagnosis): the last frame a shader sampled it (kept with SHARED_DIAG=1).
    std::atomic<u64> sampled_frame{0};
    std::atomic<bool> kept{false};
    std::atomic<bool> reused{false};
    /// FEAT-SGT-079 (free39): the job that retired it (0: none known, or for every job: an unmap).
    std::atomic<u64> reused_job{0};
    std::atomic<u64> foreign_clock{0};
    /// FEAT-SGT-079 (S5): its number in the command thread's books (0: none yet), and the
    /// uploads recorded for it so far.
    std::atomic<u64> s5_id{0};
    std::atomic<u64> s5_uploads{0};
    /// FEAT-SGT-079 (S7): its latest upload ticket (under sources_mutex), whether that may still
    /// be unsettled (a hint), and its upload numbers so far.
    std::shared_ptr<UploadTicket> s7_ticket;
    std::atomic<bool> s7_open{false};
    std::atomic<u64> s7_gen{0};
    /// FEAT-SGT-079 (S8): bumped wherever content_hash is forgotten and after an upload a recorder
    /// recorded itself (the sequencer's hash book is not trusted across one). The sequencer's way
    /// back is layer_hash->s8_restale.
    std::atomic<u64> s8_epoch{0};

    std::array<u32, 2> rewrite_pattern{}; ///< NAT-120: what `rewrite` clears it with
    u64 rewrite_bytes = 0; ///< how much of the picture's memory the fill wrote
    /// NAT-148: the renderer's write clock when the memory was rewritten: the picture's
    /// version once the rewrite is applied (later, at its next use), so targets drawn between
    /// the fill and that use still count as newer for the textures made of them.
    u64 rewrite_clock = 0;
    /// FIX-SGT-072 (review): partial fills of this 3D picture that failed in a row for lack of
    /// memory, and the frame of the last one (the next attempt waits for a later frame).
    /// Recorder thread only.
    u8 volume_fill_failures = 0;
    u64 volume_fill_failed_frame = ~u64{0};
    // Protected by ImageRegistry::recent_fills_mutex, including CPU fault callbacks.
    bool remembered_fill_pending = false;
    bool remembered_fill_invalid = false;
    std::shared_ptr<RememberedFillReceipt> remembered_fill_receipt;
    u8 stencil_clear_value = 0;
    /// NEO-GTS-511: on a multi-sample depth image, the sample positions of the last draw that
    /// wrote it (samples 0: the standard ones), which its layout changes must carry. Recorder
    /// thread only, set in draw order.
    mutable Vulkan::SampleLocations::Pattern written_locations{};
    /// FEAT-SGT-079 (free26): the same positions by the job that wrote them, by any recorder: the points where
    /// they change, sorted by job (64 at most; the earliest dropped into `base`), made at the first such write;
    /// read as of the reader's job. Under the renderer's locations lock (NativeRenderer::NoteWrittenLocations).
    struct LocationsByJob {
        Vulkan::SampleLocations::Pattern base{}; ///< before the first point (from base_job on)
        u64 base_job = 0;                         ///< 0: since ever; else readers below it miss
        u64 max_read = 0;                         ///< the highest job that read it (a later write below: late)
        std::vector<std::pair<u64, Vulkan::SampleLocations::Pattern>> points;
    };
    mutable std::unique_ptr<LocationsByJob> written_by_job;
    /// FEAT-SGT-079 (KEEPS, SHADGT_RECORDER_B_KEEPS=1): 0 in the registry, 1 taken out and kept,
    /// 2 its image and views released (the shell waits a while, so a late reader finds this).
    std::atomic<u8> keep_state{0};
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=16, views2): the job that last wrote its picture
    /// state (rewrite, stencil clear, depth twin, sources dirty, upload due; NoteState), 0: none.
    std::atomic<u64> state_job{0};
    /// FEAT-SGT-079 (stamps1, HITS=2): the highest last-use and sampled-frame stamps recorded for
    /// the sequencer (the check's shadow of the old in-place store; see StampUse).
    std::atomic<u64> last_use_sent{0};
    std::atomic<u64> sampled_sent{0};
#ifdef SHADGT_DIAGNOSTICS
    /// DIAG-SGT-071 (diagnostics builds only): the last frame a draw or dispatch sampled it,
    /// through the recorder's binds or a prepared draw's commit, whatever SHADGT_ONE_OFF_LEARN
    /// says (sampled_frame misses prepared draws and follows that switch). Read by the race
    /// report of skipped one-off pictures only. Recorder thread only; last, so the fields above
    /// keep the offsets they have in Release.
    mutable u64 race_read_frame = 0;
#endif

    /// A view, made on first use.
    const Rhi::ImageView* View(Rhi::Device& device, const ImageViewKey& key);
    /// FEAT-SGT-079 (KEEPS): a kept picture's video memory goes (views, image, write-back
    /// buffers; each freed by the device once the GPU is done), its shell stays (keep_state 2).
    void ReleaseForKeep() {
        if (image) { // FEAT-SGT-079 (free25d): the image check's side entry (destroyed later by the device)
            DeadHandles::Retiring(image->NativeHandle(), DeadHandles::DeadImage, "a picture released (KEEPS)",
                                  info.guest_address, info.guest_address + info.guest_size);
        }
        {
            std::scoped_lock lock{views_mutex};
            views.clear();
        }
        image.reset();
        download_linear.reset();
        download_tiled.reset();
        download_params.reset();
        download_padding.reset();
        keep_state.store(2, std::memory_order_release);
    }

private:
    std::mutex views_mutex;
    std::vector<std::pair<ImageViewKey, std::unique_ptr<Rhi::ImageView>>> views;
};

/// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=16, views2): a picture-state write, stamped with
/// the writer's job (the version a texture hit compares) and counted by field and by whether the
/// writer ran in a recorder's job. g_state_job (null: off) gives the calling thread's job, 0 none.
enum StateField : u8 { StateRewrite, StateStencil, StateTwin, StateSources, StateUpload, StateFields };
inline std::atomic<u64 (*)()> g_state_job{nullptr};
/// stamps1: g_state_job's top two bits say where a write outside a job ran (StateWhere).
enum StateWhere : u8 { StateInJob, StateRecorderNoJob, StateJobItem, StateNoRecorder, StateWheres };
inline std::array<std::array<std::atomic<u64>, StateWheres>, StateFields> g_state_writes{}; ///< [field][where]
inline void NoteState(ImageEntry& entry, StateField field) {
    if (const auto job_of = g_state_job.load(std::memory_order_relaxed)) [[unlikely]] {
        const u64 at = job_of();
        const u64 job = at & ~(u64{3} << 62);
        g_state_writes[field][job != 0 ? StateInJob : at >> 62].fetch_add(1, std::memory_order_relaxed);
        if (job != 0) entry.state_job.store(job, std::memory_order_release);
    }
}
inline void NoteState(ImageEntry* entry, StateField field) {
    if (entry) NoteState(*entry, field);
}

/// FEAT-SGT-079 (stamps1, SHADGT_RECORDER_B_HITS=2 with KEEPS, test; off by default): a picture's
/// last-use or sampled-frame stamp made by a recorder in a job is a record on that recorder's own
/// ring; the sequencer stores it when it replays the list (NativeRenderer::StampsApply). The
/// record hook (null: off, stores in place as before) returns false where it cannot record (not a
/// recorder in a job, or no own ring open): stored in place then, counted. `*_sent` is the check's
/// shadow, the highest stamp recorded (what the old in-place store left); a stamp reader decides
/// with the larger of the two, so no decision is made on a staler stamp than before, and counts
/// where the stored stamp alone (the free-jobs value) would have decided otherwise.
enum StampReader : u8 {
    StampFindExisting,   ///< ImageRegistry::FindExisting: the newest candidate
    StampEvict,          ///< ImageRegistry::Evict: idle shards
    StampSuperseded,     ///< ImageRegistry::EvictSuperseded
    StampListed,         ///< ImageRegistry::EvictListed
    StampOldest,         ///< EvictImages: the oldest of an address's pictures
    StampYoung,          ///< EvictImages: a superseded picture's use since it was made
    StampKeptScan,       ///< EvictImages: the kept-texture scan
    StampKeepFrames,     ///< EvictImages: in use within KeepFrames
    StampRecycle,        ///< EvictImages: the recycled list
    StampOneOff,         ///< CheckOneOffs: sampled_frame
    StampDisplay,        ///< FindDisplay: a display candidate's use
    StampSmall,          ///< CheckSmallTextures
    StampMirrorIdle,     ///< EvictImages: idle mirrors
    StampMirrorSweep,    ///< MakePendingMirrors: idle mirrors
    StampReaders
};
/// [reader]: [0] looked, [1] a record not yet stored by the sequencer (sent > stored), [2] the
/// decision differs from one made with the stored stamp alone.
inline std::array<std::array<std::atomic<u64>, 3>, StampReaders> g_stamp_reads{};
/// Where EvictImages ran (stamps1 on): no recorder, job item, recorder with no job, recorder in a job.
inline std::array<std::atomic<u64>, 4> g_stamp_evict_where{};
/// The record hook: (entry, frame, what: 1 last use, 2 sampled frame, 3 both); true: recorded.
inline std::atomic<bool (*)(ImageEntry&, u64, u8)> g_stamp_record{nullptr};
inline void StampUse(ImageEntry& entry, u64 frame, u8 what = 1) {
    if (const auto record = g_stamp_record.load(std::memory_order_relaxed)) [[unlikely]] {
        // Stored or sent for this frame already (nine binds of ten): nothing to add.
        if (what == 1 && std::max(entry.last_use.load(std::memory_order_relaxed),
                                  entry.last_use_sent.load(std::memory_order_relaxed)) >= frame) {
            return;
        }
        if (record(entry, frame, what)) return;
    }
    if (what & 1) entry.last_use.store(frame, std::memory_order_relaxed);
    if (what & 2) entry.sampled_frame.store(frame, std::memory_order_relaxed);
}
/// A stamp as a reader decides with it (on: the larger of stored and sent, counted).
inline u64 StampSeen(const std::atomic<u64>& stored, const std::atomic<u64>& sent, StampReader reader) {
    const u64 real = stored.load(std::memory_order_relaxed);
    if (!g_stamp_record.load(std::memory_order_relaxed)) [[likely]] return real;
    const u64 shadow = sent.load(std::memory_order_relaxed);
    g_stamp_reads[reader][0].fetch_add(1, std::memory_order_relaxed);
    if (shadow <= real) return real;
    g_stamp_reads[reader][1].fetch_add(1, std::memory_order_relaxed);
    return shadow;
}
/// The check's decision: older than before with the larger of stored and sent (counted).
inline bool StampDecide(u64 real, u64 shadow, u64 before, StampReader reader) {
    g_stamp_reads[reader][0].fetch_add(1, std::memory_order_relaxed);
    if (shadow <= real) return real < before;
    g_stamp_reads[reader][1].fetch_add(1, std::memory_order_relaxed);
    if ((real < before) != (shadow < before)) g_stamp_reads[reader][2].fetch_add(1, std::memory_order_relaxed);
    return shadow < before;
}
/// Whether the stamp is older than `before` (on: decided with the larger, a differing decision
/// with the stored stamp alone counted).
inline bool StampBefore(const std::atomic<u64>& stored, const std::atomic<u64>& sent, u64 before,
                        StampReader reader) {
    const u64 real = stored.load(std::memory_order_relaxed);
    if (!g_stamp_record.load(std::memory_order_relaxed)) [[likely]] return real < before;
    return StampDecide(real, sent.load(std::memory_order_relaxed), before, reader);
}
inline u64 UseSeen(const ImageEntry& e, StampReader reader) {
    return StampSeen(e.last_use, e.last_use_sent, reader);
}
inline bool UseBefore(const ImageEntry& e, u64 before, StampReader reader) {
    return StampBefore(e.last_use, e.last_use_sent, before, reader);
}
/// `frame - idle` for "stamp + idle < frame" (0 while frame <= idle: never older).
constexpr u64 StampIdle(u64 frame, u64 idle) {
    return frame > idle ? frame - idle : 0;
}

/// FIX-153 (diagnosis): SHADGT_NATIVE_WATCH_TEXTURE=<hex address>[,<hex address>...]: whether
/// [begin, end) holds one of them; what happens there (writes, unmaps, invalidations, uploads)
/// is logged.
bool WatchedTexture(VAddr begin, VAddr end);
/// FIX-156 (diagnosis): the watched addresses.
const std::vector<VAddr>& WatchedTextures();
/// FIX-156 (diagnosis): a fill of the watched address asks for a frame dump of the next frame.
extern std::atomic<bool> g_dump_request;
/// FIX-153 (diagnosis): the first 400 watched events of a kind, then one in 500.
bool WatchSample();
/// FIX-153 (diagnosis): on while a frame dump collects its frames: every watched event logs.
extern std::atomic<bool> g_watch_window;
/// FIX-153 (diagnosis): the first 16 bytes there, as text ("unreadable" when they are not).
std::string WatchedBytes(VAddr address);

/// PERF-GT7-045: downloads recorded together: first their copies out of the images and of what
/// their buffers hold, then one barrier, their tiling in scratch memory, one barrier and their
/// copies to the buffers. Their ranges in the buffers must not overlap.
struct DownloadBatch {
    struct Tiling {
        const Rhi::Pipeline* pipeline;
        const Rhi::Buffer* params; ///< the picture's own (PERF-GTS-370)
        const Rhi::Buffer* out;
        u64 out_offset;
        u64 size;
        u64 linear_offset;
        u64 tiled_offset;
        u32 groups;
    };
    std::unique_ptr<Rhi::Buffer> scratch;
    u64 used = 0;
    u64 alignment = 256;
    std::vector<Tiling> tilings;
    bool copied = false; ///< a copy went straight to its buffer
};

class ImageRegistry {
public:
    explicit ImageRegistry(Rhi::Device& device);
    ~ImageRegistry();
    // Recorder-only. Reuse is ordered by barriers on the same graphics queue.
    Rhi::Buffer* AcquireUploadGatherScratch(Rhi::CommandList& list, u64 size);


    /// NAT-100: images are made by `factory` instead of from the RHI description (native mode
    /// makes them as the texture cache does: its formats and usage).
    void SetImageFactory(ImageFactory factory) {
        image_factory = std::move(factory);
    }
    /// FEAT-SGT-079 (free25e): given an image the factory made that goes unused (another thread made the
    /// texture meanwhile), with its usage and features, before it would be destroyed; it may take the image.
    /// Not under the registry's locks.
    using ImageUnused = std::function<void(std::unique_ptr<Rhi::Image>&, u32, u64)>;
    void SetImageUnused(ImageUnused unused) {
        image_unused = std::move(unused);
    }
    /// NAT-100: how much of a guest range is mapped (uploads copy only that much).
    void SetBackingValidator(std::function<bool(VAddr, u64)> validate) {
        backing_validator = std::move(validate);
    }
    void SetMemoryClamp(std::function<u64(VAddr, u64)> clamp) {
        memory_clamp = std::move(clamp);
    }
    /// NAT-107: where an upload reads the picture's bytes on the GPU: guest memory itself
    /// (an imported buffer, or a copy gathered from several on the GPU), in GPU order. `buffer`
    /// null: the CPU copies them (memory the GPU can't see).
    struct UploadSource {
        const Rhi::Buffer* buffer = nullptr;
        u64 offset = 0;
        u8 kind = 0; ///< FIX-153 (diagnosis): see ImageEntry::upload_kind
        bool guest_writes_tracked = false;
        std::vector<std::unique_ptr<Rhi::Buffer>> keep; ///< alive until the GPU used them
    };
    void SetUploadSource(std::function<UploadSource(const ImageEntry&, Rhi::CommandList&)> source) {
        upload_source = std::move(source);
    }
    struct UploadStats {
        std::atomic<u64> gpu, cpu, unchanged;
        std::atomic<u64> scratch_created, scratch_reused, scratch_transient;
        std::atomic<u64> sanitized; ///< FIX-204
    };
    /// DIAG-197 (diagnosis): the textures uploaded most since the last report, by bytes.
    void ReportUploadTally();
    UploadStats& GetUploadStats() {
        return upload_stats;
    }
    /// NAT-105: called for each texture right before its guest memory is read for an upload
    /// (native mode starts watching CPU writes to it there).
    void SetUploadHook(std::function<void(ImageEntry&)> hook) {
        upload_hook = std::move(hook);
    }
    /// FEAT-SGT-079 (S7): `where` says whether a texture's upload may go to the command thread
    /// (0) or why not (a reason, 1-7); `point` leaves a ticket's point in the list being recorded;
    /// `recorded` follows an upload a recorder recorded itself.
    struct S7Hooks {
        std::function<u32(const ImageEntry&)> where;
        std::function<void(ImageEntry&, std::shared_ptr<UploadTicket>)> point;
        std::function<void(ImageEntry&)> recorded;
        std::function<void(ImageEntry&)> use; ///< QueueUploadForUse's texture is used next
        bool decide = false; ///< FEAT-SGT-079 (S8): the sequencer decides whether it is due
    };
    void SetS7Hooks(S7Hooks hooks) {
        s7_hooks = std::move(hooks);
    }
    /// FEAT-SGT-079 (S7, command thread): records a ticket's upload into `native_cmdbuf`.
    /// FEAT-SGT-079 (free25e): false (nothing recorded, counted in s7_refused) when a region is outside the
    /// image the ticket took (its description, captured with the regions at the take).
    bool RecordTicket(u64 native_cmdbuf, const UploadTicket& ticket);
    std::atomic<u64> s7_refused{0}; ///< free25e: S7 copies refused, regions outside the image (must be 0)
    /// FEAT-SGT-079 (S7): uploads left on the recorder by reason, tickets made, their bytes, and
    /// the recorder's time on them (ns).
    /// Unchanged: its bytes hash as its last upload's (as today, nothing recorded); tickets_all
    /// is never reset (against the command thread's settled count).
    std::array<std::atomic<u64>, 10> s7_left{};
    std::atomic<u64> s7_tickets{0}, s7_ticket_bytes{0}, s7_snapshot_ns{0}, s7_unchanged{0};
    std::atomic<u64> s7_tickets_all{0};
    /// FEAT-SGT-079 (S8): candidates with a hash only (bytes as the last snapshot's), uses that
    /// joined an open ticket of the same bytes, tickets of 4 MiB or more (the once-a-frame rule
    /// stays on the recorder for them), the recorder's time on hash-only candidates (ns), and
    /// pictures marked stale again from the sequencer's way back.
    std::atomic<u64> s8_hash_only{0}, s8_joined{0}, s8_large{0}, s8_added_ns{0}, s8_restaled{0};
    /// FEAT-SGT-079 (S8, recorder): applies the sequencer's way back at a use, before the use asks
    /// for uploads.
    /// Upload tickets taken and not met by the sequencer yet, and pictures it handed back to be marked
    /// stale at their next use. Nearly always none: then no draw looks at its pictures for them.
    static inline std::atomic<s64> s7_open_tickets{0};
    static inline std::atomic<s64> s8_waiting{0};
    void S8Check(ImageEntry& entry) {
        if (entry.layer_hash->s8_restale.load(std::memory_order_relaxed)) [[unlikely]] S8Restale(entry);
    }
    void S8Restale(ImageEntry& entry);
    /// FEAT-SGT-079 (S5): called by RecordUploads after each upload it recorded.
    void SetUploadedHook(std::function<void(ImageEntry&)> hook) {
        uploaded_hook = std::move(hook);
    }
    /// NAT-105: every image overlapping [begin, end).
    void ForEachOverlapping(VAddr begin, VAddr end, const std::function<void(ImageEntry&)>& fn);
    /// Full-range indexed images, once each. Callback must not reenter the registry.
    /// Retirement must be serialized with this traversal.
    void ForEachImage(const std::function<void(ImageEntry&)>& fn);
    /// PERF-GTS-450: the images of one shard (index below ShardCount()), for walks spread over
    /// several frames. Same rules as ForEachImage.
    void ForEachImageInShard(u32 index, const std::function<void(ImageEntry&)>& fn);
    static constexpr u32 ShardCount() { return NumShards; }

    /// The image for this layout: one already at the address with the same layout (whatever
    /// its colour format, if the texel size matches), or a new one. A texture found nowhere is
    /// queued for upload from guest memory; a render target is not. Thread-safe.
    /// OPT-010: `create` false: none when there is none yet (game job threads look ahead).
    ImageEntry* Find(const VideoCore::ImageInfo& info, bool render_target, u64 frame,
                     bool create = true, bool exact_format = false);

    /// OPT-010: whether no picture was made or dropped over any of the ranges since generation
    /// `since` (false when the log of changes no longer reaches back that far).
    bool Untouched(u64 since, std::span<const std::pair<VAddr, VAddr>> ranges);
    /// PERF-GTS-404: as Untouched, for work that holds pictures by pointer: an eviction
    /// counts only when it took a picture whose own range (address and size) is one of
    /// `held`, the ranges of the pictures held. A picture made or reused over `ranges`
    /// counts as before. `held` must have every held picture's own range.
    bool UntouchedHolding(u64 since, std::span<const std::pair<VAddr, VAddr>> ranges,
                          std::span<const std::pair<VAddr, VAddr>> held);

    /// FEAT-SGT-079 (the two recorders' commit gate): from now on, the ranges this thread looks
    /// pictures up over (Find, FindExisting, Untouched) are also added to `into`; null stops it.
    /// One thread at a time: a later call from another thread ends the earlier one's notes.
    static void NoteLookupsInto(std::vector<std::pair<VAddr, VAddr>>* into);
    /// FEAT-SGT-079: which kinds of change touched any of `ranges` in the generations after
    /// `from` up to `to`: bit 1 a picture made, bit 2 pictures evicted, bit 3 a picture reused
    /// (what a lookup returns moved to another picture), bit 8 the log no longer reaches back.
    /// `clean_kinds`: the same bits for the first `clean` ranges only.
    u32 ChangedBetween(u64 from, u64 to, std::span<const std::pair<VAddr, VAddr>> ranges, u32 clean,
                       u32& clean_kinds);
    /// OPT-002: changes whenever a picture is made or dropped (what Find returns may change).
    u64 Generation() const {
        // FEAT-SGT-079 (S16, views2): as of a recorder's job, through the renderer's book.
        if (const auto read = g_gen_read.load(std::memory_order_relaxed)) [[unlikely]] return read(generation, 2);
        return generation.load(std::memory_order_acquire);
    }
    /// FEAT-SGT-079: the generation up to which an answer found by this job may be kept: short of the
    /// first change made by a later job. An answer does not know of such a change, although its number
    /// (UntouchedRange, Untouched, PictureIds::touched) may be older than the answer: kept from before
    /// it, the answer is asked about it again, and stands where the change did not touch it.
    u64 KeptUpTo() const {
        if (const auto kept = g_gen_kept.load(std::memory_order_relaxed)) [[unlikely]] return kept(generation, 2);
        return generation.load(std::memory_order_acquire);
    }
    /// The count as a lookup begins, and how often this thread has moved it.
    struct LookupStart {
        u64 live, own;
    };
    LookupStart BeginLookup() const {
        return {generation.load(std::memory_order_acquire), t_own_changes};
    }
    /// The generation to keep the lookup's answer with: KeptUpTo, and no more than was there as it began
    /// when another thread changed anything while it ran (it may wait for the renderer's lock with a
    /// picture in hand that is replaced meanwhile).
    u64 KeptGeneration(const LookupStart& from) const {
        const u64 live = generation.load(std::memory_order_acquire);
        return std::min(live - from.live == t_own_changes - from.own ? live : from.live, KeptUpTo());
    }
    static inline thread_local u64 t_own_changes = 0; ///< NoteChanges on this thread
    /// FEAT-SGT-079 (SHADGT_RECORDER_B_DOWNSTREAM=16, views2): the renderer's generation book
    /// (null: off). Set once, before any reader can see it in use.
    static inline std::atomic<u64 (*)(const std::atomic<u64>&, u8)> g_gen_read{nullptr};
    static inline std::atomic<void (*)(std::atomic<u64>&, u8, u64)> g_gen_bump{nullptr};
    static inline std::atomic<u64 (*)(const std::atomic<u64>&, u8)> g_gen_kept{nullptr};
    /// FEAT-SGT-079 (free18; null: off): the job the calling thread records, stamped on a picture made;
    /// and a render target made at an address where a texture of guest memory was made by a later job
    /// (the target's job should have come first: that texture holds memory, not what the GPU drew).
    static inline std::atomic<u64 (*)()> g_job_now{nullptr};
    static inline std::atomic<void (*)(const ImageEntry& texture, const VideoCore::ImageInfo& target, u64 job)>
        g_target_behind{nullptr};

    /// FEAT-SGT-084: whether no picture over [begin, end) was made, dropped or reused after
    /// generation since, from the last generation that touched each 1 MB of guest memory: no
    /// lock, no history to run out of. The caller loads Generation() first: every change up
    /// to it was stamped before it was published. Hashed stamps only ever say
    /// "touched" too often. Unknown (-1) for ranges over 32 MB: ask Untouched.
    int UntouchedRange(u64 since, VAddr begin, VAddr end) const {
        const u64 first = begin >> StampShift, last = (std::max(end, begin + 1) - 1) >> StampShift;
        if (last - first >= 32) return -1;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        for (u64 g = first; g <= last; ++g) {
            if (stamps[StampSlot(g)].load(std::memory_order_acquire) > since) return 0;
        }
        return 1;
    }

    /// FEAT-SGT-087: Generation(), once every change up to it is noted on the pictures it lies
    /// over (PictureIds::touched). Where UntouchedRange's hashed stamps say "touched" about once in
    /// 100 for one picture over a fifth of a frame, a record names a dozen and is asked frames
    /// later. Not with a lock of the registry held.
    u64 NotedGeneration() {
        const u64 now = generation.load(std::memory_order_acquire);
        const u64 noted = noted_generation.load(std::memory_order_acquire);
        return noted >= now ? noted : NoteTouched();
    }

    /// NAT-100: whether uploads are queued (RecordUploads has work).
    bool HasPendingUploads() {
        return upload_work.Any(upload_mutex, pending_uploads);
    }
    /// NAT-100: whether any image starts at the address.
    bool HasImageAt(VAddr address);
    /// NAT-100: an image already at the address that `accept` takes (no new image is made).
    ImageEntry* FindExisting(VAddr address, const std::function<bool(const ImageEntry&)>& accept,
                             bool prefer_written = false);

    /// What made textures over a range stale.
    enum class Stale : u8 { CpuWrite, Unmap, GpuWrite, Count };
    /// CPU writes to guest memory (file loads, the game writing texture data): textures over the
    /// range are uploaded again before their next use.
    void Invalidate(VAddr address, u64 size, Stale why = Stale::CpuWrite);
    /// FIX-GT7-077: memory was mapped at [address, address + size): its textures are uploaded
    /// again at their next use, even when the CPU's bytes hash as before (the picture may hold
    /// what was mapped there earlier, or zeros from while nothing was). Render targets are left
    /// alone. Returns how many textures.
    u32 InvalidateNewMapping(VAddr address, u64 size);

    /// NAT-119/120: GPU work (a shader's storage buffer, a CP fill or copy) wrote [address,
    /// address + size), with `pattern` (two dwords, repeated) when it is a fill. As the old
    /// cache's InvalidateMemoryFromGPU: a render target that starts where the write starts gets
    /// a pending rewrite (ImageEntry::rewrite), textures the write overlaps are uploaded again
    /// (not those made of targets: their pictures come from the targets). A write inside a
    /// render target leaves it (its pictures are on the GPU only).
    /// NAT-129: `exact` when the size is what was written (a fill, a CP copy); a storage buffer's
    /// size is only what the shader may write (GT Sport binds its whole scratch pool), so such a
    /// write uploads a target again only when the buffer is about the target's size.
    /// FEAT-SGT-079 (free32): with `at_job`, a render target a fill set to be cleared (and one a fill covers
    /// whole though a later job already wrote it) is handed back there, for the filling job to record now.
    void GpuWrote(VAddr address, u64 size, const std::array<u32, 2>* pattern, bool exact,
                  u64 clock, u64 frame = 0, bool guest_authoritative = false,
                  std::vector<ImageEntry*>* at_job = nullptr);
    /// FIX-GT7-036: what wrote over these bytes ends the fills remembered there.
    void ForgetFills(VAddr address, u64 size);
    /// FIX-GT7-130: whether a fill remembered since (nothing wrote there after it) covers
    /// [address, address + size) whole.
    bool FilledWhole(VAddr address, u64 size);
    // Image writes preserve that image's GPU-authoritative contents. They end
    // historical fill lookup without scheduling an upload from guest memory.
    void ForgetFillHistory(VAddr address, u64 size, const ImageEntry* authoritative = nullptr);
    std::vector<std::pair<VAddr, VAddr>> RecentFillRanges();
    void ExpireRecentFills(u64 frame);
    struct FillClaim { bool valid = true; std::shared_ptr<RememberedFillReceipt> receipt; };
    FillClaim ClaimRememberedFill(ImageEntry& entry);
    /// FIX-SGT-072 (review): puts back a claim whose fill was not recorded and is tried again,
    /// so its receipt stays live until an attempt records the fill or drops it.
    void ReturnRememberedFill(ImageEntry& entry, FillClaim& claim);
    /// NAT-120: uploads the image from guest memory before its next use.
    // Admission happens on actual image use, not on each intermediate streaming write.
    // Duplicate requests are harmless: RecordUploads atomically consumes needs_upload.
    /// PERF-GTS-384 (SHADGT_UPLOAD_ONCE_A_FRAME=1): whether a stale texture is uploaded at this
    /// use. GT Sport streams a track's 4096x4096 textures (21 MB with their mips) in while draws
    /// already sample them: each write made the texture stale and the next draw uploaded all of
    /// it again, up to four times a frame (85 MB), in frames of 45 to 57 ms. A large texture
    /// the CPU wrote is now uploaded at most once a frame; one written again after that stays
    /// stale and is uploaded at its first use in the next frame. GPU writes and unmaps (forced
    /// uploads) are not held back.
    bool UploadDue(const ImageEntry& entry) const {
        if (!entry.needs_upload.load(std::memory_order_acquire)) {
            return false;
        }
        static const bool once_a_frame = [] {
            const char* env = std::getenv("SHADGT_UPLOAD_ONCE_A_FRAME");
            return !env || !*env || env[0] == '1'; // PERF-GTS-407: on unless set to something else
        }();
        if (!once_a_frame || !entry.from_cpu || entry.info.guest_size < (4ull << 20) ||
            entry.force_upload.load(std::memory_order_relaxed)) {
            return true;
        }
        return entry.upload_frame.load(std::memory_order_relaxed) !=
               upload_frame_now.load(std::memory_order_relaxed);
    }
    /// The frame being recorded (the renderer tells before it asks for uploads).
    void SetUploadFrame(u64 frame) {
        upload_frame_now.store(frame, std::memory_order_relaxed);
    }
    std::atomic<u64> upload_frame_now{0};
    /// FEAT-SGT-079 (free8): memory writes older than a picture's last write, left out (GpuWrote).
    std::atomic<u64> older_writes_skipped{0};
    /// FEAT-SGT-079 (free32): fills an earlier job made, found older than the target's last write, handed back
    /// to be recorded at their own job instead of left out (counted).
    std::atomic<u64> older_fills_at_job{0};
    /// FEAT-SGT-079 (free37): of them, partial fills from a target's start.
    std::atomic<u64> older_partial_fills_at_job{0};
    /// FEAT-SGT-079 (free39): lookups by a lower job that found a picture a later job had retired (kept for them).
    std::atomic<u64> retired_later_found{0};
    /// FEAT-SGT-079 (free35): older_writes_skipped by kind: [0] fills, [1] copies, [2] storage writes, over a texture of
    /// memory; [3]-[5] the same over a drawn target.
    std::array<std::atomic<u64>, 6> older_skipped_kind{};
    /// FEAT-SGT-079 (free36): [0] partial (part of the picture's memory), [1] whole, [2] over a reused picture.
    std::array<std::atomic<u64>, 3> older_skipped_shape{};
    /// Called with SHADGT_RECORDER_B_LOCKTIME=1 only (counting).
    void NoteOlderSkipped(const ImageEntry& entry, bool fill, bool copy, u64 address, u64 size) {
        older_skipped_kind[(fill ? 0 : copy ? 1 : 2) + (entry.from_cpu ? 0 : 3)].fetch_add(1, std::memory_order_relaxed);
        const bool whole = address <= entry.info.guest_address &&
                           address + size >= entry.info.guest_address + entry.info.guest_size;
        older_skipped_shape[whole ? 1 : 0].fetch_add(1, std::memory_order_relaxed); // FEAT-SGT-079 (free36)
        if (entry.reused.load(std::memory_order_relaxed)) older_skipped_shape[2].fetch_add(1, std::memory_order_relaxed);
    }
    void QueueUploadForUse(ImageEntry& entry) {
        if (s7_hooks.use) [[unlikely]] s7_hooks.use(entry); // FEAT-SGT-079 (S7): a use
        if (entry.from_cpu && UploadDue(entry)) {
            QueueUpload(&entry);
        }
    }
    void RequestUpload(ImageEntry& entry) {
        MarkStale(entry, Stale::GpuWrite);
        QueueUploadForUse(entry); // explicit rewrite requests must still run immediately
    }
    /// FIX-202: a small texture a larger storage write went over since its last upload is
    /// uploaded again (true when it was asked for).
    bool RewrittenSmall(ImageEntry& entry);
    /// FIX-GT7-027 (diagnosis, frame dumps): how many layers' memory differs from their upload
    /// now (-1: their upload's hashes aren't known).
    int LayersDifferingFromUpload(const ImageEntry& entry) const;
    static bool SmallRewritesOn();
    static constexpr u64 SmallRewriteSize = 64 * 1024;

    /// NAT-109: CPU writes to [address, address + size) (a page fault: the page stops being
    /// watched); `exact` is the bytes the instruction wrote there (0: unknown). Small textures
    /// on the page are checked by hash before their next use; large ones only when written.
    void CpuWrite(VAddr address, u64 size, u64 exact);
    /// NAT-109: the addresses holding the most images (address, count), for reports.
    std::vector<std::pair<VAddr, u32>> Crowded(u32 count);

    /// NAT-108: frees the images last used before frame `before`; `on_evict` sees each one
    /// first (the renderer drops what it keeps about it). The images' memory goes once the GPU
    /// has finished the work recorded so far. Returns how many went.
    /// FIX-157: `keep` may keep one past its idle time (asked with no lock held).
    u32 Evict(u64 before, const std::function<void(ImageEntry&)>& on_evict,
              const std::function<bool(ImageEntry&)>& keep = {}, u32 max_retired = ~u32{0});
    /// PERF-SGT-021: frees these images, each if last used before frame `before` (recorder
    /// only, as Evict). The caller names live entries.
    u32 EvictListed(std::span<const ImageEntry* const> listed, u64 before,
                    const std::function<void(ImageEntry&)>& on_evict);
    /// FIX-SGT-158: frees render targets a new target of another layout replaced at their
    /// address, each once it has gone unused for a few frames (recorder only, before Evict).
    u32 EvictSuperseded(u64 frame, const std::function<void(ImageEntry&)>& on_evict);
    /// FEAT-SGT-079 (KEEPS, SHADGT_RECORDER_B_KEEPS=1): while set (by the evicting thread, around
    /// its Evict calls), the pictures those calls take out go here, retired as before (unindexed,
    /// unlinked, on_evict) but not destroyed: the caller keeps them. Null: destroyed as before.
    void SetKeepOut(std::vector<std::unique_ptr<ImageEntry>>* out) {
        keep_out = out;
    }
    /// FIX-157: whether guest memory under a picture the GPU wrote still holds what it held
    /// when the picture was last uploaded from it (its content hash).
    bool MemoryUnchanged(const ImageEntry& entry);
    /// FIX-221: a large layered texture whose layers' memory changed with no CPU write seen is
    /// uploaded again (true when it was asked for).
    bool LayersRewritten(ImageEntry& entry, u64 frame);
    u64 Count();

    /// Records the uploads queued since the last call (copy from guest memory, untile, copy
    /// into the images). Returns how many images were uploaded.
    /// PERF-109: `bound` are the pictures the work about to be recorded uses: textures waiting
    /// for an upload are uploaded only then (other uploads at once, as before).
    u32 RecordUploads(Rhi::CommandList& list, std::span<ImageEntry* const> bound = {},
                      bool trace_slow_calls = false);
    u32 RecordUploads(Rhi::CommandList& list, bool trace_slow_calls) {
        return RecordUploads(list, std::span<ImageEntry* const>{}, trace_slow_calls);
    }
    /// PERF-109: whether textures are uploaded when work uses them (else when marked stale).
    static bool LazyUploads();

    /// Records copying an image back into a buffer in its guest layout (tiled again), for
    /// guest memory the CPU reads after the GPU wrote it.
    bool RecordDownload(Rhi::CommandList& list, ImageEntry& entry, const Rhi::Buffer& out,
                        u64 out_offset = 0, DownloadBatch* batch = nullptr);
    /// FIX-SGT-140: makes the buffers RecordDownload would make for the picture (its tiling
    /// parameters, and unbatched its scratch), before anything is recorded. false: device
    /// memory ran out, and the write-back can be left out with nothing half recorded.
    bool PrepareDownload(ImageEntry& entry, bool batched);
    // FIX-SGT-072 (review): what RecordPartialVolumeFill needs, checked and made before anything
    // is recorded. Ineligible does not change for the image; OutOfMemory may pass later.
    enum class PartialFill : u8 { Ready, Ineligible, OutOfMemory };
    PartialFill PreparePartialVolumeFill(ImageEntry& entry, u64 written);
    // FIX-SGT-072: preserve the live GPU suffix when a guest prefix cannot be copied as texels.
    bool RecordPartialVolumeFill(Rhi::CommandList& list, ImageEntry& entry,
                                 const Rhi::Buffer& pattern, u64 written);
    /// PERF-GT7-045: scratch memory for downloads of up to `bytes` recorded into `batch`.
    bool BeginDownloads(DownloadBatch& batch, u64 bytes, u64 alignment);
    /// PERF-GT7-045: tiles the downloads recorded into `batch` and copies them to their buffers.
    /// PERF-SGT-449: closing_barrier false leaves out the barrier after the copies into guest
    /// memory, for a caller that records a wider one (all writes, to transfer and host) next.
    void FinishDownloads(Rhi::CommandList& list, DownloadBatch& batch, bool closing_barrier = true);

    struct Stats {
        std::atomic<u64> lookups, hits, created_textures, created_targets, uploads, upload_bytes;
        std::atomic<u64> evicted;
        std::atomic<u64> reused_larger; ///< NAT-113
        std::array<std::atomic<u64>, 3> stale; ///< textures marked, by Stale
        std::atomic<u64> targets_rewritten; ///< NAT-119
        std::atomic<u64> target_parts;      ///< FIX-197: targets linked as parts of targets
    };
    const Stats& GetStats() const {
        return stats;
    }

private:
    struct Shard {
        std::shared_mutex mutex;
        std::unordered_multimap<VAddr, std::unique_ptr<ImageEntry>> images; // by guest address
    };
    static constexpr u32 NumShards = 64;
    Shard& ShardOf(VAddr address) {
        return shards[(address >> 12) * 0x9E3779B97F4A7C15ULL >> 58];
    }

    const Rhi::Pipeline* TilingPipeline(const VideoCore::ImageInfo& info, bool tiler);
    void LinkTexture(ImageEntry& texture);
    void LinkTarget(ImageEntry& target);
    void MarkStale(ImageEntry& entry, Stale why);
    /// FIX-157: something else wrote a kept picture's memory.
    /// FEAT-SGT-079 (free39): `for_all` (an unmap) retires it for every job; otherwise for the current job and later.
    void MarkReused(ImageEntry& entry, bool for_all = false);
    /// FEAT-SGT-079 (free39): retired for the current job (Free39ReusedOn: not when a later job retired it).
    bool Retired(const ImageEntry& entry);
    /// FIX-157: GPU work wrote part of a picture's memory other than into the picture.
    void ForeignWrite(ImageEntry& entry, u64 size, bool exact, u64 clock);

    // NAT-109: images by the 64 KB granules of guest memory they cover (overlap queries look at
    // the granules of the range instead of every image).
    static constexpr u32 GranuleBits = 16;
public:
    static constexpr u64 MaxIndexedSize = u64{1} << 30;

private:
    std::shared_mutex granule_mutex;
    std::unordered_map<u64, std::vector<ImageEntry*>> granules;
    /// PERF-SGT-475: a bit for each granule listed above, under the same mutex. Most ranges GPU work
    /// writes hold no picture: that is seen here (a line covers 32 MB of guest memory) and not by a
    /// failed look into the table for each granule.
    static constexpr u64 MarkedGranules = u64{1} << (40 - GranuleBits);
    std::vector<u64> granule_marks = std::vector<u64>(MarkedGranules / 64);
    void IndexEntry(ImageEntry& entry);
    u32 RetireTaken(std::vector<std::unique_ptr<ImageEntry>>& taken,
                    const std::function<void(ImageEntry&)>& on_evict);
    void UnindexEntry(ImageEntry& entry);
    std::unique_ptr<Rhi::Buffer> TilingParamsBuffer(const VideoCore::ImageInfo& info);
    bool PrepareTilingScratch(ImageEntry& entry, bool convert);

    std::vector<std::unique_ptr<ImageEntry>>* keep_out = nullptr; ///< FEAT-SGT-079 (KEEPS)
    Rhi::Device& device;
    ImageFactory image_factory;
    ImageUnused image_unused; ///< FEAT-SGT-079 (free25e)
    std::function<bool(VAddr, u64)> backing_validator;
    std::function<u64(VAddr, u64)> memory_clamp;
    std::function<void(ImageEntry&)> upload_hook;
    std::function<void(ImageEntry&)> uploaded_hook; ///< FEAT-SGT-079 (S5)
    S7Hooks s7_hooks; ///< FEAT-SGT-079 (S7)
    u32 S7Reason(ImageEntry& entry);
    bool TakeTicket(ImageEntry& entry, std::vector<std::unique_ptr<Rhi::Buffer>>& staging);
    std::function<UploadSource(const ImageEntry&, Rhi::CommandList&)> upload_source;
    UploadStats upload_stats{};
    struct UploadTally {
        VAddr address = 0;
        u32 width = 0, height = 0, levels = 0;
        vk::Format format{};
        u64 uploads = 0, bytes = 0, forced = 0;
        std::array<u64, 4> why{}; ///< CPU write, unmap, GPU write, new
    };
    std::unordered_map<const ImageEntry*, UploadTally> upload_tally; ///< DIAG-197
    std::array<Shard, NumShards> shards;
    // Eviction runs on the recorder only. Rotate bounded scans so a busy address
    // shard cannot starve cold entries in the other shards.
    u32 eviction_shard_cursor = 0;
    std::mutex upload_mutex;
    std::mutex recent_fills_mutex;
    RecentFills recent_fills;
    struct Superseded {                          ///< FIX-SGT-158
        VAddr address;
        const ImageEntry* entry;                 ///< compared only, never read unless found
        u64 noted;                               ///< frame it was replaced
    };
    std::mutex superseded_mutex;                 ///< FIX-SGT-158
    std::vector<Superseded> superseded;          ///< FIX-SGT-158
    std::atomic<u64> superseded_frame{0};        ///< FIX-SGT-158: last EvictSuperseded frame
    std::shared_ptr<std::atomic<u64>> remembered_fill_count = std::make_shared<std::atomic<u64>>(0);
    void QueueUpload(ImageEntry* entry) {
        std::scoped_lock lock{upload_mutex};
        pending_uploads.push_back(entry);
        upload_work.Publish(true);
    }
    PendingImageWork upload_work;
    std::vector<ImageEntry*> pending_uploads;
    /// FIX-SGT-140: uploads left out when device memory ran out, due again from the next frame
    /// on (upload_mutex, like pending_uploads).
    std::vector<ImageEntry*> retry_uploads;
    u64 retry_uploads_frame = 0;
    std::atomic<u64> generation{0}; ///< OPT-002
    /// OPT-010: the ranges of the pictures made or dropped, by the generation they made.
    struct Change {
        u64 generation = 0;
        VAddr begin = 0;
        VAddr end = 0;
        u8 kind = 0; ///< DIAG-GTS-401: 1 a picture made, 2 pictures evicted, 3 a picture reused
    };
    Common::LeanMutex changes_mutex; // PERF-SGT-302: taken at every draw
    std::array<Change, 1024> changes{};
    u64 change_count = 0;
    /// FEAT-SGT-084: by 1 MB of guest memory (hashed), the last generation that changed it.
    static constexpr u32 StampShift = 20;
    static constexpr u64 StampSlot(u64 granule) {
        return (granule * 0x9E3779B97F4A7C15ull) >> 52; // 4096 slots, 32 KB
    }
    std::array<std::atomic<u64>, 4096> stamps{};
    /// FEAT-SGT-087: every change up to this one is in PictureIds::touched.
    std::atomic<u64> noted_generation{0};
    std::mutex note_mutex;
    u64 NoteTouched();
    /// Logs the ranges, then moves the generation on.
    void NoteChanges(std::span<const std::pair<VAddr, VAddr>> ranges, u8 kind = 0);

public:
    /// DIAG-GTS-401: why Untouched said no: a change of that kind over the ranges, or the log
    /// no longer reaching back to `since` (index 0).
    std::array<std::atomic<u64>, 4> untouched_no{};
    /// DIAG-GTS-402: where the change that last made Untouched say no began.
    std::atomic<u64> untouched_no_begin{0};

private:
    // Recorder-only scratch shared by sequential untile dispatch/copy pairs.
    std::unique_ptr<Rhi::Buffer> upload_scratch;
    std::unique_ptr<Rhi::Buffer> upload_gather_scratch;
    std::unique_ptr<Rhi::PipelineLayout> untile_layout;
    std::mutex untile_mutex;
    std::unordered_map<u64, std::unique_ptr<Rhi::Pipeline>> untile_pipelines;
    Stats stats{};
    std::mutex overlap_log_mutex;
    std::unordered_set<u64> overlap_logged;
};

/// The buffer-to-image copies of every mip of an image in its guest (untiled) layout.
std::vector<Rhi::BufferImageCopy> MipCopies(const VideoCore::ImageInfo& info);

/// Whether two layouts at the same address can share one image (the cached one's colour format
/// may differ from the request's when the texel size is the same).
bool SameLayout(const VideoCore::ImageInfo& a, const VideoCore::ImageInfo& b);

SourcePlace PlaceOf(const VideoCore::ImageInfo& target, const VideoCore::ImageInfo& texture);

/// FIX-197: where `part` (a target of one mip) is a mip or layers of `whole` (a target of several
/// mips or layers); mip -1: it isn't.
SourcePlace PartOf(const VideoCore::ImageInfo& part, const VideoCore::ImageInfo& whole);

/// FIX-197: SHADGT_NATIVE_TARGET_PARTS=0 turns target-of-targets links off (diagnosis).
bool TargetPartsOn();

/// FEAT-SGT-084: the bind memos' answers stay good while nothing over their own range changed,
/// not while nothing anywhere did (SHADGT_RANGE_MEMOS=0: as before; SHADGT_RANGE_AB=1 with
/// SHADGT_SEEN_AB: on and off by phase). Counts for the report (SHADGT_MEMO_COUNTS=1, or with
/// SHADGT_SEEN_AB): what the memos answered and what moved their generations.
enum MemoCounter : u32 {
    MemoTexHit,        ///< a texture memo current as it was
    MemoTexStampYes,   ///< checked again: the range stamps vouch for it
    MemoTexStampNo,    ///< the range stamps say its range changed
    MemoTexLogYes,     ///< checked again by the change log (range too wide, or stamps off)
    MemoTexLogNo,      ///< the change log says changed, or too old to tell
    MemoTexFull,       ///< looked up in full (and remembered)
    MemoBufSame,       ///< a buffer memo at the same generation
    MemoBufStampYes,   ///< an older one the range stamps vouch for
    MemoBufNone,       ///< no memo for this buffer
    MemoBufCut,        ///< unmap, view import, hard change or per-frame end moved
    MemoBufTouched,    ///< the stamps say a region or mirror over it changed
    MemoBufWide,       ///< over 16 granules: not checked by range
    MemoBufListed,     ///< listed in place or per-frame memory: never by range (FIX-GTS-520)
    MemoBufFrameTry,   ///< the mirror rule: tried only in the frame it was made
    MemoBufSmall,      ///< a small buffer, copied at each bind (never remembered)
    MemoBufNotMemo,    ///< written, no stage, or no size: never remembered
    MemoMovePicMade, MemoMovePicEvicted, MemoMovePicReused,
    MemoMoveRegion, MemoMovePromote, MemoMoveMirrorDrop, MemoMoveMirrorEvict, MemoMoveRegionDrop,
    MemoMoveHard,
    MemoMoveImport,    ///< a view imported (DirectMemory::ImportView)
    MemoBufNoneInView, ///< no memo, and the full path ended in view (one could have served it)
    MemoVerified,      ///< verify phase: vouched answers checked by the full path or the log
    MemoVerifyDiffered,
    MemoBindTicks,     ///< TSC ticks in the recorder's bind (BindStagesStable) and its draws
    MemoBindDraws,
    MemoPushTicks,     ///< FEAT-SGT-085: in PushBindings, of the same draws
    MemoDrawTicks,     ///< in all of RecordDraw, and its calls
    MemoDraws,
    MemoSlotLookup,    ///< a heap slot the thread's cache did not hold
    MemoSlotAgain,     ///< a texture memo's slots looked up: the memo is new
    MemoSlotMoved,     ///< the same as a handle was dropped since
    MemoSlotKept,      ///< FEAT-SGT-086: a handle was dropped since, but not one of the memo's
    MemoSlotTicks,     ///< in the look-ups of MemoSlotLookup
    MemoTablesAgain,   ///< tables whose slots were looked up again at the push: a handle was dropped
    MemoTablesSwapped, ///< the same as a picture was swapped after the bind
    MemoDrops, MemoDropHandles, MemoDropSlots, ///< times handles were dropped, how many, with a slot
    /// DIAG-SGT-085 (the tables' verify phase): parts of draws seen in the last MemoChBack frames,
    /// by how many frames back the same part was last the same (the last of each kind: in none).
    MemoChDraws, MemoChNew,
    MemoChFirst,
    MemoChLast = MemoChFirst + 9 * 9 - 1, ///< MemoChKinds * (MemoChBack + 1)
    /// FEAT-SGT-087: stages of draws with pictures or samplers, and TSC ticks in their binds.
    MemoPicStages, MemoPicTicks,
    MemoSetHit, MemoSetHitTicks, ///< those bound from a record
    MemoSetNew,        ///< no record of these T#s and S#s
    MemoSetTouched,    ///< a picture was made, dropped or reused over one of the record's
    MemoSetSlots,      ///< one of its handles no longer has its slot
    MemoSetSamplers,   ///< the samplers may differ (recycled, another bias or border table)
    MemoSetNotPlain,   ///< a stage no record is kept for
    /// Bound in full, but no record made: a picture that may appear by itself, one no memo was kept
    /// of, one looked up by more than its own memory, a picture or sampler without a slot.
    MemoSetUnfitNull, MemoSetUnfitNoMemo, MemoSetUnfitRange, MemoSetUnfitSlot,
    MemoSetPlans,      ///< stages whose resource list was read again to plan them
    MemoSetPlansMoved, ///< those with a plan of the same identity at another address
    /// The verify phase, a few frames of 16: sets without a record, against the most alike set their
    /// stage had in the three frames before.
    MemoMissSets, MemoMissStage, ///< looked at; the stage had none then
    MemoMissParts,     ///< T#s and S#s that differ
    MemoMissAddress, MemoMissWord0, MemoMissWord1, MemoMissWord2, MemoMissWord3, ///< T#s, by word
    MemoMissSampler,
    MemoSetMade,
    MemoSetAsked,      ///< pictures asked about one by one: the registry changed since
    MemoSetSettled,    ///< pictures with something pending, brought up to date on a match
    MemoSetUsed, MemoSetBytes, ///< records used, each once a frame, and their bytes
    /// Pictures that move (PicturePlan::moving) looked up beside a record; those not found in their
    /// memo, so that the stage was bound in full: it held another T#, a picture was made or dropped
    /// there since, no slot; and places found to move, or to no longer.
    MemoSetMoves, MemoSetMoveOther, MemoSetMoveChanged, MemoSetMoveSlot, MemoSetMoveTurned,
    MemoSetVerified, MemoSetDiffered, MemoSetNotQuiet,
    /// FEAT-SGT-088: draws whose set-up was timed (one in eight), and TSC ticks of its parts: the
    /// dynamic state, the targets (resolved, synced, their writes noted), vertices and indices.
    MemoSetupTimed, MemoSetupStateTicks, MemoSetupTargetTicks, MemoSetupVertexTicks,
    MemoStateKept, MemoStateMade, ///< parts of the dynamic state (five a draw)
    MemoStateVerified, MemoStateDiffered,
    /// FEAT-SGT-089: draws that took the targets of the draw before as they were, and why others
    /// did not: other registers or none known, another frame or list, a picture written or
    /// refreshed since, other pictures (or another pipeline's outputs), a depth clear, work pending.
    MemoPassKept, MemoPassRegs, MemoPassList, MemoPassWritten, MemoPassMemo, MemoPassClear,
    MemoPassPending,
    /// Draws whose writes were noted already, noted in full, and in full although the targets were
    /// kept: the pass began again, a picture was written since, or the draw changed its targets.
    MemoNoteKept, MemoNoteMade, MemoNotePass, MemoNoteWritten, MemoNoteOther,
    MemoNoteWriteback, ///< passes not kept: a target goes back to guest memory
    MemoPassVerified, MemoPassDiffered,
    /// FEAT-SGT-090: draws whose vertex and index buffers came from a record (and those whose
    /// record was the next of the last frame's order), had none, or had one that no longer held:
    /// buffers cut, a region or mirror changed, one with pending work, a source read in place.
    MemoVertexHit, MemoVertexNext, MemoVertexNone, MemoVertexCut, MemoVertexTouched,
    MemoVertexPending, MemoVertexListed,
    /// Draws no record is looked for, and full lookups no record is made of: a source read in
    /// place, one without an owner found, more than two, room for none.
    MemoVertexNotPlain, MemoVertexInPlace, MemoVertexNoOwner, MemoVertexWide, MemoVertexFull,
    MemoVertexMade, MemoVertexAttributes, MemoVertexSources, ///< of the records made
    MemoVertexVerified, MemoVertexDiffered,
    /// FEAT-SGT-091: draws' stages with buffers, and TSC ticks in their binds.
    MemoBufStages, MemoBufTicks,
    /// PERF-SGT-472 to 475: dispatches; refreshes of regions and their pages; TSC ticks in them and in
    /// the look for idle pictures; "written lately?" asked both ways, and with two answers.
    MemoLeanDispatches, MemoLeanDispatchTicks, MemoLeanRefreshes, MemoLeanRefreshPages,
    MemoLeanRefreshTicks, MemoLeanEvictTicks, MemoLeanAsked, MemoLeanDiffered,
    /// FEAT-SGT-094: pixel stages with the last draw's input, those kept, and why the others were not;
    /// kept ones bound in full and compared, and those that differed.
    MemoKeepAsked, MemoKept, MemoKeepJob, MemoKeepList, MemoKeepStamp, MemoKeepPicture, MemoKeepOther,
    MemoKeepChecked, MemoKeepDiffered,
    /// FEAT-SGT-095: draws after a plain one, those repeated, and why the others were not (given up:
    /// after they were bound); recorded in full and compared, and those that differed.
    MemoRepeatAsked, MemoRepeated, MemoRepeatState, MemoRepeatPass, MemoRepeatGaveUp,
    MemoRepeatChecked, MemoRepeatDiffered,
    /// Counted by the recorder in one line of its own (BufferAreas::counts) and added once a frame:
    /// stages bound from a plan, and with a plan that can't be used; buffers answered: none, user
    /// data, copied, in a mirror, in a region, in a view, open-ended in a view or by the page table.
    MemoAreaFirst,
    MemoAreaStages = MemoAreaFirst, MemoAreaUnplanned,
    MemoAreaNull, MemoAreaFlat, MemoAreaCopy, MemoAreaMirror, MemoAreaRegion, MemoAreaView,
    MemoAreaOpenView, MemoAreaRow,
    /// Buffers bound in full: written ones, special or large; small ones the GPU wrote lately or not
    /// readable; the first of the frame, offered as a mirror; pages to copy in first; no area.
    MemoAreaOldWritten, MemoAreaOldSpecial, MemoAreaOldLarge, MemoAreaOldWrote, MemoAreaOldOffer,
    MemoAreaOldPending, MemoAreaOldNone, MemoAreaOldPart,
    /// Areas made, found from another 64 KB of theirs, learnt from a full bind, not to be learnt;
    /// stages planned.
    MemoAreaMade, MemoAreaFound, MemoAreaLearnt, MemoAreaUnfit, MemoAreaPlans,
    /// The verify phase: answers compared; other; other but a region, mirror or view changed
    /// meanwhile; the same memory by another view; copies whose bytes were written in between.
    MemoAreaVerified, MemoAreaDiffered, MemoAreaMoved, MemoAreaOtherView, MemoAreaBytes,
    MemoAreaLast = MemoAreaBytes,
    MemoCounters
};
inline constexpr u32 MemoChBack = 8;
enum MemoChKind : u32 {
    ChDraw,     ///< a draw: all of its parts but ChRow
    ChDrawBound, ///< a draw: its pictures and samplers
    ChSharp,    ///< a V# (address, size)
    ChRow,      ///< where that buffer is bound (a copy's place is new every time)
    ChFlat,     ///< a stage's flattened user data
    ChFlatRest, ///< the same without its V#s
    ChFlatRead, ///< and without the user registers (what was read from memory)
    ChPicture, ChSampler,
    MemoChKinds
};
static_assert(MemoChLast == MemoChFirst + MemoChKinds * (MemoChBack + 1) - 1);
inline std::atomic<bool> g_range_memos{true};
inline std::atomic<bool> g_range_verify{false}; ///< SHADGT_RANGE_AB's fifth phase
inline std::array<std::atomic<u64>, MemoCounters> g_memo_counts{};

inline bool MemoCountsOn() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_MEMO_COUNTS");
        return (v && v[0] == '1') || std::getenv("SHADGT_SEEN_AB") != nullptr;
    }();
    return on;
}

inline bool RangeMemosOn() {
    static const bool env = [] {
        const char* v = std::getenv("SHADGT_RANGE_MEMOS");
        return !(v && v[0] == '0');
    }();
    return env && g_range_memos.load(std::memory_order_relaxed);
}

/// FEAT-SGT-085 (bindless): the bind writes the stage tables itself (SHADGT_DIRECT_TABLES=0: by
/// way of descriptor writes, as before; SHADGT_TABLES_AB=1 with SHADGT_SEEN_AB: by phase).
inline std::atomic<bool> g_direct_tables{true};
inline std::atomic<bool> g_direct_tables_verify{false}; ///< the fifth phase: both ways, compared
inline bool DirectTablesOn() {
    static const bool env = [] {
        const char* v = std::getenv("SHADGT_DIRECT_TABLES");
        return !(v && v[0] == '0');
    }();
    return env && g_direct_tables.load(std::memory_order_relaxed);
}

/// FEAT-SGT-086 (bindless): a heap slot looked up before stays good until its own handle dies, not
/// until any does (SHADGT_KEEP_SLOTS=0: as before; SHADGT_SLOTS_AB=1 with SHADGT_SEEN_AB: by phase).
inline std::atomic<bool> g_keep_slots{true};
inline bool KeepSlotsOn() {
    static const bool env = [] {
        const char* v = std::getenv("SHADGT_KEEP_SLOTS");
        return !(v && v[0] == '0');
    }();
    return env && g_keep_slots.load(std::memory_order_relaxed);
}

/// FEAT-SGT-087 (bindless): a stage's pictures and samplers are bound from the record of an earlier
/// bind of the same T#s and S#s (SHADGT_PICTURE_SETS=0: one by one, as before; SHADGT_SETS_AB=1 with
/// SHADGT_SEEN_AB: by phase).
inline std::atomic<bool> g_picture_sets{true};
inline std::atomic<bool> g_picture_sets_verify{false}; ///< the fifth phase: both ways, compared
inline bool PictureSetsOn() {
    static const bool env = [] {
        const char* v = std::getenv("SHADGT_PICTURE_SETS");
        return !(v && v[0] == '0');
    }();
    return env && g_picture_sets.load(std::memory_order_relaxed);
}

/// FEAT-SGT-088 to 090: the fifth phase of SHADGT_SETUP_AB: a draw's set-up done both ways.
inline std::atomic<bool> g_setup_verify{false};

/// FEAT-SGT-094 (SHADGT_KEEP_PIXEL=1: on): a draw's pixel stage stays bound while the game leaves it
/// as it was. FEAT-SGT-095 (SHADGT_REPEAT_DRAWS=1: on): a draw that changes neither state nor pipeline
/// does only what is its own. Off by default: measured in GT7 on 2026-12-22 the two saved 0.46 ms of a
/// 19.7 ms frame (paused), about 1% in the heavy parts of a moving replay.
inline bool KeepPixelOn() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_KEEP_PIXEL");
        return v && v[0] == '1';
    }();
    return on;
}
inline bool RepeatDrawsOn() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_REPEAT_DRAWS");
        return v && v[0] == '1';
    }();
    return on;
}
/// SHADGT_KEEP_CHECK=<n>: every n-th of either is done in full instead and compared (0: none).
inline u32 KeepCheckEvery() {
    static const u32 every = [] {
        const char* v = std::getenv("SHADGT_KEEP_CHECK");
        return v ? u32(std::strtoul(v, nullptr, 10)) : 0u;
    }();
    return every;
}
/// SHADGT_KEEP_AB=1: both off and on in turns of 16 frames, compared (NativeRenderer::BufferAreasFrame);
/// not with SHADGT_SEEN_AB, whose phases compare other things.
inline bool KeepTurnsOn() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_KEEP_AB");
        return v && v[0] == '1' && !std::getenv("SHADGT_SEEN_AB");
    }();
    return on;
}
inline std::atomic<bool> g_keep_draws{true};
/// FEAT-SGT-090: a draw's vertex and index buffers come from the record of an earlier draw with the
/// same V#s and indices (SHADGT_VERTEX_RECORDS=0: looked up at every draw, as before;
/// SHADGT_SETUP_AB: by phase).
inline std::atomic<bool> g_vertex_records{true};
inline bool VertexRecordsOn() {
    static const bool env = [] {
        const char* v = std::getenv("SHADGT_VERTEX_RECORDS");
        return !(v && v[0] == '0');
    }();
    return env && g_vertex_records.load(std::memory_order_relaxed);
}

/// For rare events (any thread): straight to the shared counts.
inline void MemoCountNow(MemoCounter counter, u64 n = 1) {
    if (MemoCountsOn()) g_memo_counts[counter].fetch_add(n, std::memory_order_relaxed);
}

/// FEAT-SGT-091 (the paired phase): TSC ticks in this thread's draws, and how many. PERF-SGT-472:
/// in its dispatches, its refreshes of regions (some within those) and the look for idle pictures.
struct DrawTicks {
    u64 ticks = 0, draws = 0, dispatches = 0, refreshes = 0, evictions = 0;
};
inline thread_local DrawTicks t_draw_ticks;

/// Counted on the thread, added to g_memo_counts every 4096 counts (no shared line a bind).
inline void MemoCount(MemoCounter counter, u64 n = 1) {
    if (!MemoCountsOn()) return;
    struct Local {
        std::array<u64, MemoCounters> counts{};
        u32 since = 0;
    };
    static thread_local Local local;
    local.counts[counter] += n;
    if (++local.since >= 4096) {
        local.since = 0;
        for (u32 i = 0; i < MemoCounters; ++i) {
            if (local.counts[i]) {
                g_memo_counts[i].fetch_add(local.counts[i], std::memory_order_relaxed);
                local.counts[i] = 0;
            }
        }
    }
}

} // namespace Native
