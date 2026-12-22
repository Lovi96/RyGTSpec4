// REFACTOR-SGT-308: NativeRenderer's barriers between runs, write versions and source refreshes, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {


static bool PlanDirectLinearDownload(const Native::ImageEntry& entry,
    const std::vector<VideoCore::DirectMemory::LeasedPart>& imports,
    std::vector<Native::LinearDownloadCopy>& copies) {
    const auto& info = entry.info;
    // These formats have the same byte layout as the guest's 8_8_8_8 data.
    // Other format remaps need an independent byte-representation proof.
    const bool byte_exact = info.pixel_format == vk::Format::eR8G8B8A8Unorm ||
        info.pixel_format == vk::Format::eR8G8B8A8Snorm ||
        info.pixel_format == vk::Format::eR8G8B8A8Uint ||
        info.pixel_format == vk::Format::eR8G8B8A8Sint ||
        info.pixel_format == vk::Format::eR8G8B8A8Srgb;
    if (!entry.image) return false;
    const auto& desc = entry.image->Desc();
    if (info.props.is_tiled || info.props.is_bgr_packed_float || info.props.is_depth ||
        info.props.is_block || info.props.is_volume || info.num_samples != 1 ||
        !byte_exact ||
        desc.format != Native::Rhi::FormatFromVk(u32(info.pixel_format)) ||
        !Native::LinearImageShapeMatches(
            {info.size.width, info.size.height, info.size.depth, info.resources.levels,
             info.resources.layers, info.num_samples},
            {desc.width, desc.height, desc.depth, desc.mips, desc.layers, desc.samples},
            desc.dim == Native::Rhi::ImageDim::D2) ||
        vk::blockSize(info.pixel_format) != info.num_bits / 8 ||
        info.num_bits == 0 || info.num_bits % 8 || info.size.depth != 1 ||
        !info.resources.levels || info.resources.levels > VideoCore::MAX_MIPS ||
        !info.resources.layers) return false;
    std::vector<Native::LinearDownloadPart> parts;
    std::vector<Native::LinearDownloadMip> mips;
    parts.reserve(imports.size()); mips.reserve(info.resources.levels);
    for (const auto& p : imports) parts.push_back({p.range_offset, p.size, p.view_offset, p.view_size});
    for (u32 m = 0; m < info.resources.levels; ++m) {
        const auto& layout = info.mips_layout[m];
        mips.push_back({layout.offset, layout.pitch, layout.height,
            std::max(info.size.width >> m, 1u), std::max(info.size.height >> m, 1u),
            info.resources.layers});
    }
    return Native::PlanLinearImageDownload(mips, parts, info.guest_size, info.num_bits / 8, copies);
}

// PERF-GT7-043: dispatches in a row of a listed program run without a barrier between them when
// none of them writes buffers and none samples or stores a picture over memory another touched.
// GT7's probe filter 0x490b6362 runs ~8 such dispatches at a time, each of a few groups: without
// the barriers it takes 3.8 times less GPU time. A listed program must store into its images
// without loading from them, and must not store the same texels twice in a run: their order is no
// longer defined. SHADGT_NATIVE_OVERLAP_PROGRAMS=<hex>[,...] sets the list (empty: none).
// PERF-GT7-136 (SHADGT_NATIVE_INDEPENDENT_RUNS=0: listed programs only, as before): any other
// program's run goes on the same way when its shader writes no buffer and reads no memory raw
// (uses_dma), the dispatch stores pictures, and none of them meets a picture an earlier dispatch of
// the run stored or read, nor does a picture it reads meet one the run stored. GT Sport's two
// reflection-probe filters, cs 0x5e8f5cf7 (54 dispatches a frame) and cs 0xd0af5a54 (48), are runs
// like that: each dispatch reads one shared source and stores a picture of its own, and with a
// barrier between every two of them they took 40% of the GPU's time at Northern Isle; without
// them the GPU worked ~35% less a frame and the race held 60 fps (Nsight GPU trace and one race of
// 2026-11-16, RTX 4070 only). Listed programs keep the rule above: GT7's 0x490b6362 may store
// other parts of the same picture in a run, which the check of stored pictures would stop.
bool NativeRenderer::RunNeedsBarrier(const Stream& s, const DrawBindings& b, const Shader::Info& cs,
                                     bool recorded, std::optional<u64> texel) const {
    // PERF-SGT-245: no barrier between two dispatches of one guest queue when the game sent
    // nothing that orders work between them (AmdGpu::GuestDispatch) and the renderer recorded
    // nothing of its own since the first: the PS4 may run such dispatches at once, so the game does
    // not depend on their order. GT7 sends about half its dispatches like that; the barrier before
    // each was most of the GPU's wait-for-idle time (Tokyo replay, broadcast cameras: frame time
    // -5.2%, frames over 25 ms -45%, in-run A/B). On in GT7; GT Sport is not checked yet.
    // SHADGT_GUEST_SYNC_BARRIERS=1: on in every game; 0: off.
    static const bool guest_sync = [] {
        const char* env = std::getenv("SHADGT_GUEST_SYNC_BARRIERS");
        if (env && env[0] == '0') return false;
        if (env && env[0] == '1') return true;
        return Common::IsGt7();
    }();
    if (const auto& guest = AmdGpu::t_guest_dispatch;
        guest_sync && guest.unsynced && guest.queue != ~0u && guest.queue == s.run_queue &&
        s.run_commands == s.commands && s.run_serial == s.resource_recording_serial && !recorded &&
        !WbPending() && !s.buffers_written.foreign && s.attach_dirty.entries.empty()) {
        return false;
    }
    const u64 program = cs.pgm_hash;
    static const std::vector<u64> listed = [] {
        std::vector<u64> list;
        const char* env = std::getenv("SHADGT_NATIVE_OVERLAP_PROGRAMS");
        for (const char* at = env ? env : "490b6362"; *at;) {
            char* end = nullptr;
            const u64 value = std::strtoull(at, &end, 16);
            if (end == at) {
                break;
            }
            list.push_back(value);
            at = *end == ',' ? end + 1 : end;
        }
        return list;
    }();
#if !defined(NDEBUG)
    // DIAG-GTS-452: for listed programs, which condition keeps the barrier.
    if (std::ranges::find(listed, program) != listed.end()) {
        std::scoped_lock lock{g_barrier_stats_mutex};
        const auto note = [&](u32 bit, bool bad) {
            if (bad) ++g_run_barrier_reasons[bit];
        };
        note(0, s.run_program != program);
        note(1, s.run_commands != s.commands);
        note(2, s.buffers_written.foreign);
        note(3, recorded);
        note(4, WbPending());
        note(5, b.writes_buffers);
        note(6, !s.attach_dirty.entries.empty());
        ++g_run_barrier_reasons[7]; // listed dispatches seen
    }
#endif
    static const bool independent_runs = [] {
        const char* env = std::getenv("SHADGT_NATIVE_INDEPENDENT_RUNS");
        return !(env && env[0] == '0');
    }();
    const bool is_listed = std::ranges::find(listed, program) != listed.end();
    const bool independent = independent_runs && !is_listed && !texel && !cs.uses_dma &&
                             !b.stored.empty(); // PERF-GT7-136
    if ((!is_listed && !texel && !independent) ||
        s.run_program != program || s.run_commands != s.commands || s.buffers_written.foreign ||
        recorded || WbPending() || b.writes_buffers || !s.attach_dirty.entries.empty()) {
        return true;
    }
    const auto meets = [](const std::vector<const Native::ImageEntry*>& pictures,
                          const Native::ImageEntry* entry) {
        return std::ranges::any_of(pictures, [&](const Native::ImageEntry* picture) {
            return picture && entry->info.guest_address < picture->info.guest_address +
                                                              picture->info.guest_size &&
                   picture->info.guest_address < entry->info.guest_address + entry->info.guest_size;
        });
    };
    if (independent) {
        // PERF-GT7-136: an unlisted program's dispatches may not store over each other: their
        // order would no longer be defined.
        for (const auto* entry : b.stored) {
            if (entry && meets(s.written.entries, entry)) {
                return true; // writes what the run wrote
            }
        }
    }
    // PERF-GT7-057: a same-texel program (SameTexelKey) may read the picture it stores where the
    // run wrote it, if the run hasn't stored that mip and layer since its last barrier: each of
    // its dispatches reads only the texels it then stores. FIX-GT7-080: the key says no other of
    // its pictures meets the stored one, so the sampled picture let through below is the one the
    // code reads at the texel it stores. FIX-GT7-081: not after a dispatch of the run stored
    // without a key. FIX-GT7-087: nor onto a picture the run sampled elsewhere.
    const Native::ImageEntry* self = texel && b.stored.size() == 1 ? b.stored[0] : nullptr;
    const auto same_picture = [&](const Native::ImageEntry* entry) {
        return self && entry && entry->info.guest_address == self->info.guest_address &&
               entry->info.guest_size == self->info.guest_size;
    };
    const bool texel_new =
        self && s.run_texels.IsNew(self->info.guest_address, self->info.guest_size, *texel);
    // The pictures of a list that meet an entry, but for the picture this dispatch stores.
    const auto meets_other = [&](const std::vector<const Native::ImageEntry*>& pictures,
                                 const Native::ImageEntry* entry) {
        return std::ranges::any_of(pictures, [&](const Native::ImageEntry* picture) {
            return picture && !same_picture(picture) &&
                   entry->info.guest_address <
                       picture->info.guest_address + picture->info.guest_size &&
                   picture->info.guest_address < entry->info.guest_address + entry->info.guest_size;
        });
    };
    for (const auto* entry : b.sampled) {
        if (entry && meets(s.written.entries, entry) &&
            !(texel_new && same_picture(entry) && !meets_other(s.written.entries, entry))) {
            return true; // reads what the run wrote
        }
    }
    for (const auto* entry : b.stored) {
        if (entry && meets(s.read.entries, entry) &&
            !(texel_new && same_picture(entry) && !meets_other(s.read.entries, entry))) {
            return true; // writes what the run read
        }
    }
    return false;
}

// PERF-GT7-057 (SHADGT_NATIVE_SAME_TEXEL=0 turns it off): programs that read a picture they store
// only at the texel they store, at the mip and layer words of their user data name. GT7's probe
// filter 0xa8d4b6cd took 30-40% of the GPU's time in races: one run per probe cube, a dispatch per
// mip [65] and face [66] (layer face + 6 * probe [67]), 42 or 48 of them, each reading cs_img3
// with texelFetch at the texel it then stores into cs_img4[mip] (its decompiled code, all four
// variants), and sampling cs_img0 to 2 with textureLod at other coordinates, pictures the run
// doesn't write. Each waited for the one before at a global barrier, with 1 to 256 groups of 8x8
// threads on the whole GPU.
// FIX-GT7-080: the key is the level and layer the two views reach in the picture (Native::
// SameTexelKey), from the pictures and views bound to the fetched and stored descriptors, which the
// list names; any other descriptor that meets the stored picture keeps the barrier.

bool NativeRenderer::NeedsBarrierFor(const DrawBindings& b) const {
    const Stream& s = Ctx().stream;
    if (s.buffers_written || writebacks_due) {
        return true;
    }
    for (const auto* entry : b.sampled) {
        if (s.written.Contains(entry, s.hud)) {
            return true;
        }
    }
    for (const auto* entry : b.stored) {
        if (s.written.Contains(entry, s.hud)) {
            return true;
        }
    }
    return false;
}

void NativeRenderer::Written(const Native::ImageEntry* entry, u64 at) {
    WrittenSubresources(entry, at, nullptr);
}

void NativeRenderer::WrittenRange(const Native::ImageEntry* entry, const DrawnRange& range) {
    WrittenSubresources(entry, 0, &range);
}

bool NativeRenderer::SubVersionsOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_NATIVE_SUB_VERSIONS"); // FIX-208 off: =0
        return !(env && env[0] == '0');
    }();
    return on;
}

u64 NativeRenderer::SubVersion(Native::ImageEntry& entry, u32 mip, u32 layer) {
    const u64 whole = entry.write_version.load(std::memory_order_relaxed);
    if (!SubVersionsOn()) {
        return whole;
    }
    std::scoped_lock lock{entry.sources_mutex};
    const u32 layers = std::max<u32>(entry.info.resources.layers, 1);
    const size_t at = size_t(mip) * layers + layer;
    if (entry.sub_versions.empty() || layer >= layers || at >= entry.sub_versions.size()) {
        return whole;
    }
    return entry.sub_versions[at];
}

u8 NativeRenderer::VersionsRequested() {
    const char* env = std::getenv("SHADGT_RECORDER_B_VERSIONS"); // FEAT-SGT-079
    return env && (env[0] == '1' || env[0] == '2') ? u8(env[0] - '0') : u8{0};
}

u64 NativeRenderer::JobWriteVersion(u32 site, u64 clock) {
    // FEAT-SGT-079: a version from the job the calling thread records, which it makes alone; the
    // clock's order (who got here first) is checked against it. Both callers (WrittenSubresources,
    // GpuWrote) are reached from works and FindDisplay that hold `mutex`.
    using Pipe = AmdGpu::DrawPipe;
    if (!versions_checked) {
        versions_checked = true;
        // Without the draw pipe no work has a job number (versions with no job saturate at 65535).
        // A second recorder without its own queue records one job on two threads (the hand-over
        // lends the job), each counting its own versions from 0.
        const char* why = !AmdGpu::Liverpool::DrawPipeWanted() ? "the draw pipe is off"
                          : r.liverpool && r.liverpool->HasSecondRecorder() &&
                                  !r.liverpool->SecondQueueOn()
                              ? "a second recorder runs without its own queue (SHADGT_RECORDER_B_QUEUE=1)"
                              : nullptr;
        if (why) {
            versions_mode = 0;
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: SHADGT_RECORDER_B_VERSIONS is off: {}", why);
            return clock;
        }
        LOG_WARNING(Render_Vulkan, "FEAT-SGT-079: write versions from job numbers ({}); 10 s versions "
                                   "line", versions_mode == 2 ? "in use" : "checked only");
    }
    auto& c = version_check;
    // A leave or end item carries the number of the job after it: it counts as work with no job.
    const u64 job = Pipe::JobItem() ? 0 : Pipe::JobNumber();
    u64 version;
    bool overflow = false;
    if (job != 0) {
        // The n-th version this thread handed out for this job; one job runs on one thread.
        static thread_local u64 t_job = 0;
        static thread_local u64 t_sub = 0;
        if (t_job != job) {
            t_job = job;
            t_sub = 0;
        }
        u64 sub = t_sub;
        if (sub > VersionSubMask) {
            sub = VersionSubMask;
            overflow = true;
        } else {
            ++t_sub;
        }
        u64 number = job;
        if (number > (~u64{0} >> VersionSubBits)) {
            number = ~u64{0} >> VersionSubBits;
            overflow = true;
        }
        version = (number << VersionSubBits) | sub;
    } else {
        // No job (present, map changes, the idle hook, urgent work, leave and end items, other
        // threads): just after the newest version, never into the next job's.
        const u64 newest = c.newest.load(std::memory_order_relaxed);
        version = newest + 1;
        if ((version & VersionSubMask) == 0) {
            version = newest;
            overflow = true;
        }
        u32 source = 3;
        if (t_version_source == VersionSource::Present) {
            source = 0;
        } else if (t_version_source == VersionSource::Mapping) {
            source = 1;
        } else if (Pipe::JobWhere() == 1 && !Pipe::JobItem()) {
            source = 2;
        }
        if (Native::LockTime::Timed()) c.no_job[source].fetch_add(1, std::memory_order_relaxed); // free32
    }
    // FEAT-SGT-079 (free32): the 10 s line's counts only with LOCKTIME=1 (a shared atomic a write otherwise).
    const bool counted = Native::LockTime::Timed();
    if (counted) c.handed.fetch_add(1, std::memory_order_relaxed);
    if (overflow) {
        c.overflow.fetch_add(1, std::memory_order_relaxed);
    }
    // The clock always goes up: a job version not above every earlier one disagrees with it.
    u64 newest = c.newest.load(std::memory_order_relaxed);
    while (newest < version &&
           !c.newest.compare_exchange_weak(newest, version, std::memory_order_relaxed)) {
    }
    if (version <= newest && counted) {
        (version < newest ? c.behind : c.equal).fetch_add(1, std::memory_order_relaxed);
        if (c.logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-079 versions: {} at {} job {} version {}:{} after "
                        "{}:{} (clock {}, where {}, item {}, on the second thread {})",
                        version < newest ? "out of job order" : "equal",
                        site == 0 ? "a picture write" : "a memory write", job,
                        version >> VersionSubBits, version & VersionSubMask,
                        newest >> VersionSubBits, newest & VersionSubMask, clock, Pipe::JobWhere(),
                        Pipe::JobItem(), AmdGpu::Liverpool::OnSecondRecorder());
        }
    }
    return versions_mode == 2 ? version : clock;
}

void NativeRenderer::ReportVersions() {
    // FEAT-SGT-079 (SHADGT_RECORDER_B_VERSIONS): every 10 s (free32: with LOCKTIME=1, which keeps its counts).
    if (!Native::LockTime::Timed()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - versions_reported < std::chrono::seconds{10}) {
        return;
    }
    versions_reported = now; // the first line covers everything since start
    auto& c = version_check;
    const auto take = [](std::atomic<u64>& v) { return v.exchange(0, std::memory_order_relaxed); };
    const u64 handed = take(c.handed), behind = take(c.behind), equal = take(c.equal);
    const u64 overflow = take(c.overflow);
    std::array<u64, 4> no_job{};
    for (u32 i = 0; i < 4; ++i) {
        no_job[i] = take(c.no_job[i]);
    }
    LOG_WARNING(Render_Vulkan,
                "FEAT-SGT-079 versions in 10 s: handed out {}, out of job order {}, equal {}, with no "
                "job number {} (present {}, mapping {}, idle {}, other {}), sub-index overflow {}",
                handed, behind, equal, no_job[0] + no_job[1] + no_job[2] + no_job[3], no_job[0],
                no_job[1], no_job[2], no_job[3], overflow);
}

namespace {
// FEAT-SGT-079 (free33): the textures a writing scope copies in at its end (PushSources), and whether one is open.
thread_local bool t_push_open = false;
thread_local std::vector<Native::ImageEntry*> t_push;
// Only small textures (the event menu's track maps, a car mirror): a large one (a crop of the scene) written by
// hundreds of earlier draws would copy itself in at each of them.
constexpr u64 kPushMaxBytes = 4ull << 20;
} // namespace

void NativeRenderer::NoteSourcesRead(Native::ImageEntry& texture) {
    if (!Native::LockTime::Free33On() || !texture.has_sources.load(std::memory_order_relaxed)) return;
    const u64 job = ClearedMetaJob();
    if (job == 0) return;
    // The stamp before the reader looks at the flag and the versions, the writer's flag and versions before it
    // looks at the stamp (both seq_cst): one of the two sees the other, so a write is copied by one of them.
    u64 seen = texture.sources_read_job.load(std::memory_order_relaxed);
    while (seen < job && !texture.sources_read_job.compare_exchange_weak(seen, job, std::memory_order_seq_cst)) {
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

void NativeRenderer::OpenPushSources() {
    t_push_open = Native::LockTime::Free33On();
}

void NativeRenderer::PushSources() {
    t_push_open = false;
    if (t_push.empty()) return;
    // A copy into a texture is `mutex`'s work (RecordSourceCopies), as at a bind that is not quiet. The draw's own
    // commands a binder worker may still hold go into the stream first (FEAT-SGT-022), so the copy follows them.
    Native::LockTime::FreeTake(Native::LockTime::FreeRareWork);
    DrainBinder();
    static thread_local std::vector<Native::ImageEntry*> now;
    now.swap(t_push);
    t_push.clear();
    for (Native::ImageEntry* texture : now) {
        if (!texture->image || texture->reused.load(std::memory_order_relaxed)) continue; // FIX-157: stale
        sources_pushed.fetch_add(1, std::memory_order_relaxed);
        Native::StampUse(*texture, frame); // its copy names the image, as a lookup's use does (stamps1)
        CheckAndRefreshSources(*texture); // now, not queued behind a bind's commit
    }
    now.clear();
}

void NativeRenderer::WrittenSubresources(const Native::ImageEntry* entry, u64 at,
                                         const DrawnRange* range) {
    if (!entry) {
        return;
    }
    ++Ctx().image_epoch; // FEAT-SGT-089
    auto* written = const_cast<Native::ImageEntry*>(entry);
#if !defined(NDEBUG)
    const bool watched = Native::WatchedTexture(entry->info.guest_address,
                                                entry->info.guest_address + 1);
    const bool first_write = watched && written->write_version.load(std::memory_order_relaxed) == 0;
#endif
    const u64 previous = written->write_version.load(std::memory_order_relaxed);
    const u64 version = at != 0 ? at : NextWriteVersion(0); // FEAT-SGT-079
    // FEAT-SGT-079 (free21): with FREE_DEPTH=2 a draw comes here without `mutex`. Its versions only go up (the
    // highest kept, below), so two recorders' writes of one picture end as they would under `mutex`; what
    // the rewrite below changes is `mutex`'s, so a draw takes it first (FreeTakeAt).
    const bool unlocked_writes = Native::LockTime::FreeDepth() >= 2 && at == 0;
    // FIX-SGT-072: if a volume fill ran out of memory and a draw has since written the
    // image, retrying the older prefix would overwrite the new draw.
    const auto prefix_left = [&] {
        return written->rewrite == Native::ImageEntry::Rewrite::Clear && written->info.props.is_volume &&
               written->rewrite_bytes < written->info.guest_size && written->rewrite_clock < version;
    };
    if (prefix_left() && (Native::LockTime::FreeTakeAt(Native::LockTime::PointRewrite), prefix_left())) {
        written->rewrite = Native::ImageEntry::Rewrite::None;
        Native::NoteState(written, Native::StateRewrite); // FEAT-SGT-079 (views2)
        Native::LockTime::NoteOrdered(Native::LockTime::OrdPicture); // FEAT-SGT-079 (ordered1)
        // FIX-SGT-072 (review): a remembered fill put back for that retry ends with it. Nothing
        // was recorded for it, so no GPU work is left to wait for.
        if (auto claim = registry->ClaimRememberedFill(*written); claim.receipt) {
            claim.receipt->Complete();
        }
    }
    if ((versions_mode == 2 || unlocked_writes) && at == 0) {
        // FEAT-SGT-079 (free7): versions from job numbers arrive out of job order once draws run
        // without `mutex` (a recorder ahead stamps a later job first): the picture keeps the
        // highest, the write latest in job order, never an earlier job's that arrived after it.
        // A version handed in (at, e.g. a depth twin's copied over) is stored as before.
        u64 seen = written->write_version.load(std::memory_order_relaxed);
        while (seen < version &&
               !written->write_version.compare_exchange_weak(seen, version, std::memory_order_relaxed)) {
        }
    } else {
        written->write_version.store(version, std::memory_order_relaxed);
    }
    // FIX-198: the frames it was drawn in.
    if (const u64 last = written->written_frame.load(std::memory_order_relaxed); last != frame) {
        written->written_frame_before.store(last, std::memory_order_relaxed);
        written->written_frame.store(frame, std::memory_order_relaxed);
    }
#if !defined(NDEBUG)
    if (watched) {
        // FIX-159 (diagnosis, SHADGT_FRAME_DUMP_ON_STORE=<seconds>): from that long after start,
        // the first write of a watched picture starts a frame dump there (the frames a
        // time-triggered dump never lands on).
        static const double on_store = [] {
            const char* env = Common::DiagEnv("SHADGT_FRAME_DUMP_ON_STORE");
            return env && *env ? std::atof(env) : -1.0;
        }();
        static const auto started = std::chrono::steady_clock::now();
        static bool dumped = false;
        if (on_store >= 0 && !dumped &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count() >=
                on_store) {
            dumped = true;
            Native::g_dump_request = true;
        }
        if (first_write || Native::WatchSample()) {
            LOG_WARNING(Render_Vulkan, "FIX-157 watch: {} {:#x} {}x{} layers {} written, version {} "
                        "(frame {})", entry->from_cpu ? "texture" : "target",
                        entry->info.guest_address, entry->info.size.width,
                        entry->info.size.height, entry->info.resources.layers,
                        written->write_version.load(), frame);
        }
    }
#endif
    // NAT-111: the textures made of it copy its picture in before their next read.
    boost::container::small_vector<Native::ImageEntry*, 4> dependents;
    {
        std::scoped_lock lock{written->sources_mutex};
        // FIX-208: which subresources hold this picture now. GT7 draws each reflection probe's
        // mips into 18-layer targets six layers (one probe's faces) at a time, and its compute
        // passes write other probes' layers of the cube array those targets are mips of: copied
        // in whole, a target's never-drawn layers (zeros) went over the compute output, and the
        // cockpit and the crowd lit by those probes were black two frames in three.
        const u32 mips = std::max<u32>(written->info.resources.levels, 1);
        const u32 layers = std::max<u32>(written->info.resources.layers, 1);
        auto& subs = written->sub_versions;
        const bool eligible = SubVersionsOn() && mips <= 16 && layers <= 64 &&
                              written->info.type != AmdGpu::ImageType::Color3D;
        const bool partial = range && range->mips != 0 &&
                             (range->mip != 0 || range->mips < mips || range->layer != 0 ||
                              range->layers < layers);
        if (eligible && partial) {
            if (subs.empty()) {
                subs.assign(size_t(mips) * layers, previous);
            }
            for (u32 m = range->mip; m < std::min<u32>(u32(range->mip) + range->mips, mips); ++m) {
                const u32 last = std::min<u32>(u32(range->layer) + std::max<u32>(range->layers, 1),
                                               layers);
                for (u32 l = range->layer; l < last; ++l) {
                    auto& sub = subs[size_t(m) * layers + l];
                    sub = unlocked_writes ? std::max(sub, version) : version; // free21: the highest kept
                }
            }
        } else if (!subs.empty()) {
            if (unlocked_writes) {
                for (auto& sub : subs) sub = std::max(sub, version); // free21
            } else {
                std::fill(subs.begin(), subs.end(), version);
            }
        }
        // FEAT-SGT-079 (free30): kept by version before the dependents are flagged below (a reader takes the flag,
        // then reads the points under this lock).
        if (Native::LockTime::Free30On() && versions_mode == 2) NoteWriteByJob(*written, version, range, eligible && partial);
        if (WholeSourcesOn()) { // PERF-SGT-212: `dependents` is read only then
            for (auto* texture : written->dependents) {
                texture->sources_dirty.store(true, std::memory_order_relaxed);
                Native::NoteState(texture, Native::StateSources); // FEAT-SGT-079 (views2)
                dependents.push_back(texture);
            }
        } else {
            for (auto* texture : written->dependents) {
                texture->sources_dirty.store(true, std::memory_order_relaxed);
                Native::NoteState(texture, Native::StateSources); // FEAT-SGT-079 (views2)
            }
        }
        // FEAT-SGT-079 (free33): a dependent a later job already bound (its reader found nothing to copy, or an
        // older picture) is copied in by this job, at the end of its writing scope (PushSources).
        if (t_push_open && versions_mode == 2 && !written->dependents.empty() && Native::LockTime::Free33On()) {
            std::atomic_thread_fence(std::memory_order_seq_cst); // the flag and versions above, then the stamps
            const u64 job = version >> VersionSubBits;
            for (auto* texture : written->dependents) {
                if (texture->sources_read_job.load(std::memory_order_relaxed) > job &&
                    texture->info.guest_size <= kPushMaxBytes &&
                    std::ranges::find(t_push, texture) == t_push.end()) {
                    t_push.push_back(texture);
                }
            }
        }
    }
    // FIX-207: and the textures made of those (see RefreshSources).
    if (WholeSourcesOn()) {
        for (auto* whole : dependents) {
            std::scoped_lock lock{whole->sources_mutex};
            for (auto* texture : whole->dependents) {
                texture->sources_dirty.store(true, std::memory_order_relaxed);
                Native::NoteState(texture, Native::StateSources); // FEAT-SGT-079 (views2)
            }
        }
    }
}

bool NativeRenderer::WholeSourcesOn() {
    // Off unless SHADGT_NATIVE_WHOLE_SOURCES=1: it did not change the black-cockpit rate it was
    // written for (64% of frames with and without), and a whole's version counted as its parts'
    // could pick its older mip 0 over a fresher plain target of the same memory.
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_NATIVE_WHOLE_SOURCES");
        return env && env[0] == '1';
    }();
    return on;
}

u64 NativeRenderer::WholeVersion(Native::ImageEntry& source) {
    // FIX-207: a target made of targets (its mips drawn as targets of their own) holds a picture
    // as new as the newest of them.
    u64 version = source.write_version.load(std::memory_order_relaxed);
    if (!WholeSourcesOn()) {
        return version;
    }
    std::scoped_lock lock{source.sources_mutex};
    for (const auto& link : source.sources) {
        if (link.source->image && !link.source->reused.load(std::memory_order_relaxed)) {
            version = std::max(version, link.source->write_version.load(std::memory_order_relaxed));
        }
    }
    return version;
}

void NativeRenderer::RefreshSources(Native::ImageEntry& texture) {
    // PERF-SGT-062: while binding queues, this is queued when the flag is set, and also when
    // anything is queued ahead of it: a rewrite or a depth-twin copy of one of its sources may
    // set the flag. The commit tests and clears it in order. With nothing queued ahead the flag
    // is as current as it is without the switch, and the tests below stand.
    // FEAT-SGT-079 (free30): in a job, the flag clear for a later job's copy is not clear for this one.
    const u64 asof = SourcesAsOfJob();
    const auto later_clear = [&] {
        return asof != 0 && texture.sources_clear_job.load(std::memory_order_acquire) > asof;
    };
    if (auto& c = Ctx().commit;
        c.queueing && (!c.ops.empty() || texture.sources_dirty.load(std::memory_order_acquire) || later_clear())) {
        QueueCommit(CommitKind::RefreshSources, &texture);
        return;
    }
    const bool dirty = texture.sources_dirty.load(std::memory_order_acquire);
    const bool refused_quiet = !dirty && later_clear();
    if (read_clean_sources && !dirty && !refused_quiet && !Native::OrderedTiming::Enabled() &&
        !(Common::DiagnosticsBuilt && Rasterizer::Traced(texture.info.guest_address, texture.info.guest_size))) {
        return;
    }
    if (asof != 0) {
        RefreshSourcesAsOf(texture, asof, refused_quiet); // FEAT-SGT-079 (free30)
        return;
    }
    CheckAndRefreshSources(texture);
}

u64 NativeRenderer::SourcesAsOfJob() const {
    // FEAT-SGT-079 (free30): versions are job numbers (job << 16 | n) only in mode 2; FIX-207's wholes (off by
    // default) read versions through nested refreshes, which stay as they were.
    if (!Native::LockTime::Free30On() || versions_mode != 2 || !SubVersionsOn() || WholeSourcesOn()) return 0;
    using Pipe = AmdGpu::DrawPipe;
    if (Pipe::JobItem()) return 0;
    const u64 job = Pipe::JobNumber();
    return job < (~u64{0} >> (VersionSubBits + 1)) ? job : 0;
}

namespace {
using WritesByJob = Native::ImageEntry::WritesByJob;
using HeldByJob = Native::ImageEntry::HeldByJob;
constexpr size_t kWritePoints = 64; // FEAT-SGT-079 (free30)
constexpr size_t kHeldPoints = 128;
u32 MipsOf(const Native::ImageEntry& e) {
    return std::max<u32>(e.info.resources.levels, 1);
}
u32 LayersOf(const Native::ImageEntry& e) {
    return std::max<u32>(e.info.resources.layers, 1);
}
/// The newest write of (mip, layer) before `bound` (sources_mutex held); `late`: the reader is below the dropped.
u64 AsOfSub(const Native::ImageEntry& e, u64 bound, u32 mip, u32 layer, bool& late) {
    const WritesByJob* const w = e.writes_by_job.get();
    if (!w) return 0;
    if (bound <= w->base_top) late = true;
    const u32 mips = MipsOf(e), layers = LayersOf(e);
    const bool inside = mip < mips && layer < layers;
    u64 v = !inside ? w->base_top : w->base_subs.empty() ? w->base_all : w->base_subs[size_t(mip) * layers + layer];
    for (const auto& p : w->points) {
        if (p.version >= bound) break; // sorted by version
        if (!inside || p.mips == 0 ||
            (mip >= p.mip && mip < u32(p.mip) + p.mips && layer >= p.layer && layer < u32(p.layer) + p.layers)) {
            v = std::max(v, p.version);
        }
    }
    return v;
}
/// The newest write of any part before `bound` (as write_version is the newest of all).
u64 AsOfWhole(const Native::ImageEntry& e, u64 bound, bool& late) {
    const WritesByJob* const w = e.writes_by_job.get();
    if (!w) return 0;
    if (bound <= w->base_top) late = true;
    u64 v = w->base_top;
    for (const auto& p : w->points) {
        if (p.version >= bound) break;
        v = std::max(v, p.version);
    }
    return v;
}
/// Whether a write at or after `bound` is kept (a later job's: the flag stays set for it).
bool LaterWrite(const Native::ImageEntry& e, u64 bound) {
    const WritesByJob* const w = e.writes_by_job.get();
    return w && !w->points.empty() && w->points.back().version >= bound;
}
/// What the texture's copies hold at `key` as of `job` (its own copies included).
u64 HeldAsOf(const Native::ImageEntry& t, u64 job, u32 key, bool& late) {
    const HeldByJob* const h = t.held_by_job.get();
    if (!h) return 0;
    if (job < h->base_job) late = true;
    u64 v = 0;
    for (const auto& [k, b] : h->base) {
        if (k == key) v = std::max(v, b);
    }
    for (const auto& p : h->points) {
        if (p.key == key && p.job <= job) v = std::max(v, p.version);
    }
    return v;
}
void NoteHeld(Native::ImageEntry& t, u64 job, u32 key, u64 version) {
    auto& h = t.held_by_job;
    if (!h) h = std::make_unique<HeldByJob>();
    h->points.push_back({job, key, version});
    if (h->points.size() <= kHeldPoints) return;
    const HeldByJob::Point old = h->points.front();
    h->points.erase(h->points.begin());
    h->base_job = std::max(h->base_job, old.job);
    const auto it = std::ranges::find_if(h->base, [&](const auto& b) { return b.first == old.key; });
    if (it == h->base.end()) {
        h->base.emplace_back(old.key, old.version);
    } else {
        it->second = std::max(it->second, old.version);
    }
}
} // namespace

void NativeRenderer::NoteWriteByJob(Native::ImageEntry& written, u64 version, const DrawnRange* range, bool partial) {
    auto& w = written.writes_by_job;
    if (!w) w = std::make_unique<WritesByJob>();
    WritesByJob::Point p{version, 0, 0, 0, 0};
    if (partial && range) {
        p = {version, range->mip, range->mips, range->layer, std::max<u16>(range->layers, 1)};
    }
    // A reader cuts only between jobs: a job's earlier write of the same part is raised, not kept beside it (a
    // target drawn hundreds of times a frame keeps one point a job, not 64 of one job).
    const u64 job = version >> VersionSubBits;
    for (auto it = w->points.begin(); it != w->points.end(); ++it) {
        if ((it->version >> VersionSubBits) == job && it->mip == p.mip && it->mips == p.mips && it->layer == p.layer &&
            it->layers == p.layers) {
            p.version = std::max(p.version, it->version);
            w->points.erase(it);
            break;
        }
    }
    const auto at = std::upper_bound(w->points.begin(), w->points.end(), p.version,
                                     [](u64 v, const WritesByJob::Point& q) { return v < q.version; });
    w->points.insert(at, p);
    if (w->points.size() <= kWritePoints) return;
    const WritesByJob::Point old = w->points.front(); // the lowest version goes into the base
    w->points.erase(w->points.begin());
    w->base_top = std::max(w->base_top, old.version);
    if (old.mips == 0) {
        w->base_all = std::max(w->base_all, old.version);
        for (auto& sub : w->base_subs) sub = std::max(sub, old.version);
        return;
    }
    const u32 mips = MipsOf(written), layers = LayersOf(written);
    if (w->base_subs.empty()) w->base_subs.assign(size_t(mips) * layers, w->base_all);
    for (u32 m = old.mip; m < std::min<u32>(u32(old.mip) + old.mips, mips); ++m) {
        for (u32 l = old.layer; l < std::min<u32>(u32(old.layer) + old.layers, layers); ++l) {
            auto& sub = w->base_subs[size_t(m) * layers + l];
            sub = std::max(sub, old.version);
        }
    }
}

void NativeRenderer::CheckAndRefreshSources(Native::ImageEntry& texture) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::RefreshSources}; // DIAG-SGT-023
    // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): its map reads are counted, by route.
    MapScope map_pic{map_count, MapSetPic, MapPicSources};
    MapScope map_route{map_count, MapSetRoute, MapDirect};
    // NAT-111: only when one of its targets was drawn since the last time.
    const bool traced = Rasterizer::Traced(texture.info.guest_address, texture.info.guest_size);
    if (!texture.sources_dirty.exchange(false, std::memory_order_relaxed)) {
        if (traced) {
            LOG_WARNING(Render_Vulkan, "DIAG-165: texture {:#x} {}x{} not dirty (frame {})",
                        texture.info.guest_address, texture.info.size.width,
                        texture.info.size.height, DebugState.GetFrameNum());
        }
        return;
    }
    ++Ctx().image_epoch; // FEAT-SGT-089: the next draw into one of its sources marks it again
    GateNote(GateSite::Sources); // FEAT-SGT-079: the flag is this taker's
    Native::NoteState(texture, Native::StateSources); // FEAT-SGT-079 (views2): the flag taken
    // FIX-207: textures made of a target that is itself made of targets. GT7 draws each
    // reflection probe into a 128x128 cube target and its mips 1-7 as targets of their own
    // (FIX-197 copies those into the cube target), and the lighting samples the probe through a
    // texture of another layout over the same memory, made of the cube target only: just the
    // target's mip 0 was copied in, the texture's other mips stayed empty, and the cockpit and
    // the crowd lit by them were black in most frames. Such a whole is brought up to date first,
    // and all its mips are copied. SHADGT_NATIVE_WHOLE_SOURCES=0 turns it off.
    static thread_local u32 refresh_depth = 0;
    if (WholeSourcesOn() && refresh_depth == 0) {
        boost::container::small_vector<Native::ImageEntry*, 8> links;
        {
            std::scoped_lock lock{texture.sources_mutex};
            for (const auto& link : texture.sources) {
                if (link.source != &texture) {
                    links.push_back(link.source);
                }
            }
        }
        ++refresh_depth;
        for (auto* source : links) {
            bool whole;
            {
                std::scoped_lock lock{source->sources_mutex};
                whole = !source->sources.empty();
            }
            if (whole) {
                RefreshSources(*source);
            }
        }
        --refresh_depth;
    }
    static thread_local std::vector<Native::SourceLink> sources;
    {
        std::scoped_lock lock{texture.sources_mutex};
        if (texture.sources.empty()) {
            return;
        }
        sources.assign(texture.sources.begin(), texture.sources.end());
    }
    // Per subresource of the texture, the newest picture drawn for it (several layouts take
    // turns in the same memory), when newer than what the texture holds.
    SourcePicks picks; // FEAT-SGT-079 (free30): the struct is the renderer's (RecordSourceCopies)
    auto& held = held_versions[&texture];
    // FIX-200: a texture's memory rewritten by a GPU buffer write counts as its own picture then.
    const u64 foreign =
        texture.from_cpu ? texture.foreign_clock.load(std::memory_order_relaxed) : u64{0};
    const u64 own = std::max(texture.write_version.load(std::memory_order_relaxed), foreign);
    const auto pick_whole = [&](Native::ImageEntry* source, const Native::SourcePlace& place) {
        const u64 version = WholeVersion(*source); // FIX-207
        const u32 key = (u32(place.mip) << 16) | u32(place.layer);
        if (version <= std::max(held[key], own)) {
            return;
        }
        const auto same = std::ranges::find_if(picks, [&](const SourcePick& pick) {
            return pick.run_layers == 0 && pick.place.mip == place.mip &&
                   pick.place.layer == place.layer;
        });
        if (same == picks.end()) {
            picks.push_back({source, place, version});
        } else if (version > same->version) {
            *same = {source, place, version};
        }
    };
    if (!SubVersionsOn()) {
        for (const auto& [source, place] : sources) {
            if (WholeVersion(*source) == 0 || !source->image ||
                source->reused.load(std::memory_order_relaxed)) {
                continue; // FIX-157: a reused one is stale
            }
            pick_whole(source, place);
        }
    } else {
        // FIX-208: per layer of the texture, the newest picture any source drew there, against
        // what the texture holds in that layer; then runs of layers one source drew at once.
        struct LayerPick {
            u32 key;
            Native::ImageEntry* source;
            Native::SourcePlace place;
            u32 offset;
            u64 version;
        };
        boost::container::small_vector<LayerPick, 64> best;
        // PERF-GT7-135: kept by the thread, as `sources` above (the nested refreshes of FIX-207 are
        // over by now): each source's copy had a list allocated and freed at every refresh.
        static thread_local std::vector<u64> source_subs;
        for (const auto& [source, place] : sources) {
            if (WholeVersion(*source) == 0 || !source->image ||
                source->reused.load(std::memory_order_relaxed)) {
                continue; // FIX-157: a reused one is stale
            }
            const u32 src_layers = std::max<u32>(source->image->Desc().layers, 1u);
            const u32 dst_layers = std::max<u32>(texture.image->Desc().layers, 1u);
            const u32 count = std::max<u32>(
                1u, std::min<u32>(src_layers - std::min<u32>(u32(place.src_layer), src_layers),
                                  dst_layers - std::min<u32>(u32(place.layer), dst_layers)));
            if (count > 64 || src_layers > 64 || dst_layers > 64) {
                pick_whole(source, place); // big arrays: one version for all, as before
                continue;
            }
            {
                std::scoped_lock lock{source->sources_mutex};
                source_subs = source->sub_versions;
            }
            const u64 source_version = source->write_version.load(std::memory_order_relaxed);
            for (u32 offset = 0; offset < count; ++offset) {
                const u32 src_layer = u32(place.src_layer) + offset;
                const size_t at = size_t(place.src_mip) * src_layers + src_layer;
                const u64 version = at < source_subs.size() ? source_subs[at] : source_version;
                if (version == 0) {
                    continue; // never drawn there
                }
                const u32 layer = u32(place.layer) + offset;
                const u32 key = (u32(place.mip) << 16) | layer;
                const u64 holds =
                    std::max({held[key], SubVersion(texture, u32(place.mip), layer), foreign});
                if (version <= holds) {
                    continue;
                }
                const auto same = std::ranges::find_if(
                    best, [&](const LayerPick& pick) { return pick.key == key; });
                if (same == best.end()) {
                    best.push_back({key, source, place, offset, version});
                } else if (version > same->version) {
                    *same = {key, source, place, offset, version};
                }
            }
        }
        std::ranges::sort(best, [](const LayerPick& a, const LayerPick& b) {
            return std::tie(a.source, a.place.mip, a.place.src_mip, a.place.layer, a.offset) <
                   std::tie(b.source, b.place.mip, b.place.src_mip, b.place.layer, b.offset);
        });
        for (size_t i = 0; i < best.size();) {
            size_t j = i + 1;
            while (j < best.size() && best[j].source == best[i].source &&
                   best[j].place.mip == best[i].place.mip &&
                   best[j].place.src_mip == best[i].place.src_mip &&
                   best[j].place.layer == best[i].place.layer &&
                   best[j].place.src_layer == best[i].place.src_layer &&
                   best[j].offset == best[j - 1].offset + 1 &&
                   best[j].version == best[i].version) {
                ++j;
            }
            Native::SourcePlace place = best[i].place;
            place.layer += s32(best[i].offset);
            place.src_layer += s32(best[i].offset);
            picks.push_back({best[i].source, place, best[i].version, u32(j - i)});
            i = j;
        }
    }
    if (traced) {
        // DIAG-165: each source's version against what the texture holds.
        std::string text;
        for (const auto& [source, place] : sources) {
            text += fmt::format(" {}x{}p{}:{}@{}{}", source->info.size.width,
                                source->info.size.height, source->info.pitch,
                                vk::to_string(source->info.pixel_format),
                                source->write_version.load(std::memory_order_relaxed),
                                source->reused.load(std::memory_order_relaxed) ? "(reused)" : "");
        }
        LOG_WARNING(Render_Vulkan, "DIAG-165: texture {:#x} {}x{}p{}:{} own {} held {} picks {}:{} "
                    "(frame {})", texture.info.guest_address, texture.info.size.width,
                    texture.info.size.height, texture.info.pitch,
                    vk::to_string(texture.info.pixel_format), own, held[0], picks.size(), text,
                    DebugState.GetFrameNum());
    }
    if (picks.empty()) {
        return;
    }
    // FEAT-SGT-079 (free33): the copy is recorded at this job: on the GPU it holds every write of an earlier job and
    // none of a later one. A later job's version is held only as of this job, and the flag stays set for that job's
    // reader (a reader of an earlier job used to take a later write's flag and version without its picture).
    u64 cap = ~u64{0};
    if (versions_mode == 2 && Native::LockTime::Free33On()) {
        if (const u64 job = ClearedMetaJob(); job != 0 && job < (~u64{0} >> (VersionSubBits + 1))) {
            cap = ((job + 1) << VersionSubBits) - 1;
        }
    }
    bool later = false;
    RecordSourceCopies(texture, picks, own, traced, [&](u32 key, u64 version) {
        if (version > cap) later = true;
        held[key] = std::max(held[key], std::min(version, cap));
    });
    if (later) {
        sources_held_as_of.fetch_add(1, std::memory_order_relaxed);
        texture.sources_dirty.store(true, std::memory_order_release);
    }
}

void NativeRenderer::RecordSourceCopies(Native::ImageEntry& texture, const SourcePicks& picks, u64 own, bool traced,
                                        const std::function<void(u32, u64)>& hold) {
    // FEAT-SGT-079 (free30): CheckAndRefreshSources' copies as they were, apart (RefreshSourcesAsOf records them too).
    Stream& s = Begin();
    for (const auto& pick : picks) {
        ApplyRewrite(*pick.source); // NAT-122
    }
    const Native::ImageEntry* const self = &texture;
    // The texture's own upload goes first (PERF-109: it too).
    PrepareImages(std::span<const Native::ImageEntry* const>{&self, 1});
    GlobalBarrier();  // the sources' pictures are written
    const vk::Image dst{Handle<VkImage_T>(texture.image->NativeHandle())};
    for (const auto& pick : picks) {
        const auto& place = pick.place;
        // FIX-GT7-127: into a block-compressed texture from a target of one texel per block, the
        // extent counts the source's texels (Vulkan's rule between compressed and uncompressed
        // formats): the level's blocks.
        const u32 block_dim = place.blocks ? 4u : 1u;
        const u32 width = std::min(
            {place.width,
             (std::max(texture.info.size.width >> place.mip, 1u) + block_dim - 1) / block_dim,
             std::max(pick.source->info.size.width >> place.src_mip, 1u)});
        const u32 height = std::min(
            {place.height,
             (std::max(texture.info.size.height >> place.mip, 1u) + block_dim - 1) / block_dim,
             std::max(pick.source->info.size.height >> place.src_mip, 1u)});
        // NAT-125: a layered target (a cube's faces drawn in one pass, the layer from the
        // vertex shader) gives all its layers; NAT-131: from the layer the texture starts at.
        const u32 layers =
            pick.run_layers != 0
                ? pick.run_layers // FIX-208: the layers this source drew last
                : std::max<u32>(
                      1u, std::min<u32>(std::max<u32>(pick.source->image->Desc().layers, 1u) -
                                            u32(place.src_layer),
                                        std::max<u32>(texture.image->Desc().layers, 1u) -
                                            u32(place.layer)));
        const vk::ImageCopy region{
            .srcSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                            .mipLevel = u32(place.src_mip),
                            .baseArrayLayer = u32(place.src_layer),
                            .layerCount = layers},
            .srcOffset = {0, 0, 0},
            .dstSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                            .mipLevel = u32(place.mip),
                            .baseArrayLayer = u32(place.layer),
                            .layerCount = layers},
            .dstOffset = {0, 0, 0},
            .extent = {width, height, 1},
        };
        CmdBuf{s.cmd}.copyImage(vk::Image{Handle<VkImage_T>(pick.source->image->NativeHandle())},
                                vk::ImageLayout::eGeneral, dst, vk::ImageLayout::eGeneral, region);
        // FIX-207: a whole made of targets gives its other mips too (brought up to date above).
        bool whole = false;
        if (WholeSourcesOn()) {
            std::scoped_lock lock{pick.source->sources_mutex};
            whole = !pick.source->sources.empty();
        }
        const u32 src_mips = std::max<u32>(pick.source->image->Desc().mips, 1u);
        const u32 dst_mips = std::max<u32>(texture.image->Desc().mips, 1u);
        // Not for FIX-GT7-127's blocks: each level has its own target.
        for (u32 m = 1; whole && !place.blocks && u32(place.src_mip) + m < src_mips &&
                        u32(place.mip) + m < dst_mips;
             ++m) {
            vk::ImageCopy mip = region;
            mip.srcSubresource.mipLevel = u32(place.src_mip) + m;
            mip.dstSubresource.mipLevel = u32(place.mip) + m;
            mip.extent.width = std::max(std::min(texture.info.size.width >> (place.mip + m),
                                                 pick.source->info.size.width >> (place.src_mip + m)),
                                        1u);
            mip.extent.height = std::max(std::min(texture.info.size.height >> (place.mip + m),
                                                  pick.source->info.size.height >> (place.src_mip + m)),
                                         1u);
            CmdBuf{s.cmd}.copyImage(
                vk::Image{Handle<VkImage_T>(pick.source->image->NativeHandle())},
                vk::ImageLayout::eGeneral, dst, vk::ImageLayout::eGeneral, mip);
        }
        if (Rasterizer::Traced(texture.info.guest_address, texture.info.guest_size)) {
            LOG_WARNING(Render_Vulkan,
                        "NAT-130: texture {:#x} {}x{} mips {} layers {} <- target {:#x} {}x{} "
                        "layers {} at mip {} layer {} ({} layers, version {})",
                        texture.info.guest_address, texture.info.size.width,
                        texture.info.size.height, texture.info.resources.levels,
                        texture.info.resources.layers, pick.source->info.guest_address,
                        pick.source->info.size.width, pick.source->info.size.height,
                        pick.source->info.resources.layers, place.mip, place.layer, layers,
                        pick.version);
        }
        if (SeqTraced(&texture) || SeqTraced(pick.source)) {
            LOG_WARNING(Render_Vulkan, "DIAG-208: frame {} copy {:#x} mip {} layer {} -> {:#x} "
                        "mip {} layer {} x{} ({}x{}) v{} (own {}, run {})", frame,
                        pick.source->info.guest_address, place.src_mip, place.src_layer,
                        texture.info.guest_address, place.mip, place.layer, layers, width,
                        height, pick.version, own, pick.run_layers); // DIAG-208 (diagnosis)
        }
        if (pick.run_layers != 0) {
            for (u32 i = 0; i < pick.run_layers; ++i) {
                hold((u32(place.mip) << 16) | (u32(place.layer) + i), pick.version); // FIX-208
            }
        } else {
            hold((u32(place.mip) << 16) | u32(place.layer), pick.version);
        }
        // DIAG-181 (diagnosis): copies into tiny textures.
        static const bool small_links = Common::DiagEnv("SHADGT_DIAG_SMALL_LINKS") != nullptr;
        static u32 small_logged = 0;
        if (small_links && texture.info.size.width <= 8 && texture.info.size.height <= 8 &&
            small_logged++ < 300) {
            LOG_WARNING(Render_Vulkan, "DIAG-181: frame {} texture {:#x} {}x{} {} <- target {:#x} "
                        "{}x{} {} (version {}, own {}) at mip {} layer {}", frame,
                        texture.info.guest_address, texture.info.size.width,
                        texture.info.size.height, vk::to_string(texture.info.pixel_format),
                        pick.source->info.guest_address, pick.source->info.size.width,
                        pick.source->info.size.height,
                        vk::to_string(pick.source->info.pixel_format), pick.version, own,
                        place.mip, place.layer);
        }
    }
    s.written.Add(&texture, s.hud); // read after the next barrier
    if (traced) {
        std::string what;
        for (const auto& pick : picks) {
            what += fmt::format(" {:#x} {}x{} {} v{}", pick.source->info.guest_address,
                                pick.source->info.size.width, pick.source->info.size.height,
                                vk::to_string(pick.source->info.pixel_format), pick.version);
        }
        ProbeRefresh(texture, what); // DIAG-179 (diagnosis)
    }
    NATIVE_DIAGNOSTIC(stats.source_copies += picks.size());
    NATIVE_DIAGNOSTIC(Ctx().source_copies += picks.size()); // FEAT-SGT-079: as the statistic
    ++s.commands;
}


void NativeRenderer::RefreshSourcesAsOf(Native::ImageEntry& texture, u64 job, bool refused_quiet) {
    // FEAT-SGT-079 (free30): CheckAndRefreshSources as of the reading job, for either recorder, with or without
    // `mutex`. The copies are recorded at this job's place in the GPU stream, where a source holds what the jobs
    // before it drew: the versions read here are those (each write kept by its version, job << 16 | n), and what
    // the texture holds is what copies of jobs up to this one put in. A later job's draw or copy, recorded first
    // by the other recorder, no longer counts (the events-menu course map tiles and the race's mirrors: no map, or
    // another tile's). Only the copies take `mutex` (the site, as before); finding none does not.
    namespace LT = Native::LockTime;
    Native::LockTime::Count(LT::g_free_phase.src_asof);
    MapScope map_pic{map_count, MapSetPic, MapPicSources}; // FEAT-SGT-079 (SHADGT_RECORDER_B_MAP=1): as the old path
    MapScope map_route{map_count, MapSetRoute, MapDirect};
    const u64 bound = (job + 1) << VersionSubBits; // this job's own writes so far are below it
    // The flag: the job first (a reader of an earlier job then finds it clear for a later one), then taken. A
    // write after the points are read below sets it again (its point is kept before its flag, under its lock).
    u64 seen = texture.sources_clear_job.load(std::memory_order_acquire);
    while (seen < job &&
           !texture.sources_clear_job.compare_exchange_weak(seen, job, std::memory_order_acq_rel)) {
    }
    if (texture.sources_dirty.exchange(false, std::memory_order_acq_rel)) {
        Native::NoteState(&texture, Native::StateSources); // FEAT-SGT-079 (views2): the flag taken
        ++Ctx().image_epoch; // FEAT-SGT-089: as CheckAndRefreshSources
    }
    static thread_local std::vector<Native::SourceLink> links;
    {
        std::scoped_lock lock{texture.sources_mutex};
        if (texture.sources.empty()) {
            return;
        }
        links.assign(texture.sources.begin(), texture.sources.end());
    }
    bool late = false, later = false;
    // FIX-200's foreign clock is live: a later job's is left out (its own as-of book is not kept).
    const u64 foreign_live = texture.from_cpu ? texture.foreign_clock.load(std::memory_order_relaxed) : u64{0};
    const u64 foreign = foreign_live < bound ? foreign_live : 0;
    const auto own_whole = [&] {
        std::scoped_lock lock{texture.sources_mutex};
        return std::max(AsOfWhole(texture, bound, late), foreign);
    };
    const auto holds_at = [&](u32 mip, u32 layer) { // what the texture holds there: copies and its own picture
        std::scoped_lock lock{texture.sources_mutex};
        return std::max({HeldAsOf(texture, job, (mip << 16) | layer, late), AsOfSub(texture, bound, mip, layer, late),
                         foreign});
    };
    SourcePicks picks;
    const auto pick_whole = [&](Native::ImageEntry* source, const Native::SourcePlace& place, u64 version) {
        u64 holds;
        {
            std::scoped_lock lock{texture.sources_mutex};
            holds = HeldAsOf(texture, job, (u32(place.mip) << 16) | u32(place.layer), late);
        }
        if (version <= std::max(holds, own_whole())) {
            return;
        }
        const auto same = std::ranges::find_if(picks, [&](const SourcePick& pick) {
            return pick.run_layers == 0 && pick.place.mip == place.mip && pick.place.layer == place.layer;
        });
        if (same == picks.end()) {
            picks.push_back({source, place, version});
        } else if (version > same->version) {
            *same = {source, place, version};
        }
    };
    // FIX-208 per layer, as CheckAndRefreshSources: the newest picture any source drew there before this job.
    struct LayerPick {
        u32 key;
        Native::ImageEntry* source;
        Native::SourcePlace place;
        u32 offset;
        u64 version;
    };
    boost::container::small_vector<LayerPick, 64> best;
    std::array<u64, 64> versions{};
    // Without `mutex` here: no picture's image is read (another recorder may release one under `mutex`; KEEPS keeps
    // the shells), only its books and its info. The picks are checked again under `mutex` below.
    for (const auto& [source, place] : links) {
        if (source->keep_state.load(std::memory_order_acquire) != 0 || source->reused.load(std::memory_order_relaxed)) {
            continue; // FIX-157: a reused one is stale (a kept one is out of the registry)
        }
        const u32 src_layers = LayersOf(*source);
        const u32 dst_layers = LayersOf(texture);
        const u32 count = std::max<u32>(
            1u, std::min<u32>(src_layers - std::min<u32>(u32(place.src_layer), src_layers),
                              dst_layers - std::min<u32>(u32(place.layer), dst_layers)));
        const bool whole_only = count > 64 || src_layers > 64 || dst_layers > 64;
        u64 whole;
        {
            std::scoped_lock lock{source->sources_mutex}; // the source's versions, read apart from the texture's
            whole = AsOfWhole(*source, bound, late);
            later = later || LaterWrite(*source, bound);
            for (u32 offset = 0; !whole_only && whole != 0 && offset < count; ++offset) {
                versions[offset] = AsOfSub(*source, bound, u32(place.src_mip), u32(place.src_layer) + offset, late);
            }
        }
        if (whole == 0) {
            continue; // never drawn before this job
        }
        if (whole_only) {
            pick_whole(source, place, whole); // big arrays: one version for all, as before
            continue;
        }
        for (u32 offset = 0; offset < count; ++offset) {
            const u64 version = versions[offset];
            if (version == 0) {
                continue; // never drawn there
            }
            const u32 layer = u32(place.layer) + offset;
            const u32 key = (u32(place.mip) << 16) | layer;
            if (version <= holds_at(u32(place.mip), layer)) {
                continue;
            }
            const auto same = std::ranges::find_if(best, [&](const LayerPick& pick) { return pick.key == key; });
            if (same == best.end()) {
                best.push_back({key, source, place, offset, version});
            } else if (version > same->version) {
                *same = {key, source, place, offset, version};
            }
        }
    }
    std::ranges::sort(best, [](const LayerPick& a, const LayerPick& b) {
        return std::tie(a.source, a.place.mip, a.place.src_mip, a.place.layer, a.offset) <
               std::tie(b.source, b.place.mip, b.place.src_mip, b.place.layer, b.offset);
    });
    for (size_t i = 0; i < best.size();) {
        size_t j = i + 1;
        while (j < best.size() && best[j].source == best[i].source && best[j].place.mip == best[i].place.mip &&
               best[j].place.src_mip == best[i].place.src_mip && best[j].place.layer == best[i].place.layer &&
               best[j].place.src_layer == best[i].place.src_layer && best[j].offset == best[j - 1].offset + 1 &&
               best[j].version == best[i].version) {
            ++j;
        }
        Native::SourcePlace place = best[i].place;
        place.layer += s32(best[i].offset);
        place.src_layer += s32(best[i].offset);
        picks.push_back({best[i].source, place, best[i].version, u32(j - i)});
        i = j;
    }
    if (later) { // a later job drew a source: its own reader copies it, so the flag stays set for it
        texture.sources_dirty.store(true, std::memory_order_release);
        Native::LockTime::Count(LT::g_free_phase.src_later);
    }
    if (late) Native::LockTime::Count(LT::g_free_phase.src_late);
    if (picks.empty()) {
        Native::LockTime::Count(LT::g_free_phase.src_asof_none);
        return;
    }
    Native::LockTime::Count(LT::g_free_phase.src_asof_copies);
    if (refused_quiet) Native::LockTime::Count(LT::g_free_phase.src_differs); // skipped before free30
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::RefreshSources}; // DIAG-SGT-023; `mutex` here
    LT::FreeTake(LT::FreeRareWork); // should the site not take it (it does today): the copies are `mutex`'s
    // Under `mutex` now: a picture released meanwhile is left out (the copies read the images).
    if (!texture.image) return;
    picks.erase(std::remove_if(picks.begin(), picks.end(),
                               [](const SourcePick& pick) {
                                   return !pick.source->image || pick.source->reused.load(std::memory_order_relaxed);
                               }),
                picks.end());
    if (picks.empty()) return;
    GateNote(GateSite::Sources); // FEAT-SGT-079
    const u64 own = own_whole();
    boost::container::small_vector<std::pair<u32, u64>, 16> held;
    RecordSourceCopies(texture, picks, own, Rasterizer::Traced(texture.info.guest_address, texture.info.guest_size),
                       [&](u32 key, u64 version) { held.emplace_back(key, version); });
    std::scoped_lock lock{texture.sources_mutex};
    for (const auto& [key, version] : held) NoteHeld(texture, job, key, version);
}

void NativeRenderer::SyncDepthTwin(Native::ImageEntry& entry) {
    // FIX-212: on the PS4 a depth buffer and a colour picture of its layout at its address are
    // the same memory. GT7 double-buffers its 5120x5120 static shadow map (D16 at 0x2900000000
    // and 0x2920000000): each frame a compute pass reprojects the last map into the other
    // through an R16 storage image, then draws a few tiles into it as a depth buffer and samples
    // it the next frame. The stores went into an R16 image of their own; the depth buffer, made
    // from memory (which never holds what the GPU wrote), stayed zero, so one map in two put the
    // whole scene in shadow: the flickering dark band at Alsace. Vulkan copies no colour image
    // into a depth one, so the picture goes through a buffer.
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_NATIVE_DEPTH_TWINS");
        return !(env && env[0] == '0');
    }();
    const auto& info = entry.info;
    if (!on || entry.from_cpu || !entry.image || info.num_samples != 1 ||
        info.props.has_stencil ||
        (!info.props.is_depth && !LiverpoolToVK::IsFormatDepthCompatible(info.pixel_format)) ||
        !entry.possible_depth_twin.load(std::memory_order_acquire)) {
        return;
    }
    Native::LockTime::FreeTake(Native::LockTime::FreeRareWork); // FEAT-SGT-079 (free7): a twin's sync is not audited free
    // PERF-SGT-062: queued before the version check: a rewrite queued before it may change
    // either picture's version. The commit runs the whole check in order.
    if (QueueCommit(CommitKind::SyncDepthTwin, &entry)) {
        return;
    }
    Native::ImageEntry* twin =
        registry->FindExisting(info.guest_address, [&](const Native::ImageEntry& other) {
            const auto& o = other.info;
            return &other != &entry && !other.from_cpu && other.image &&
                   o.props.is_depth != info.props.is_depth && !o.props.has_stencil &&
                   o.num_samples == 1 && o.num_bits == info.num_bits &&
                   o.size.width == info.size.width && o.size.height == info.size.height &&
                   o.resources.levels == info.resources.levels &&
                   o.resources.layers == info.resources.layers && o.type == info.type &&
                   (o.props.is_depth || LiverpoolToVK::IsFormatDepthCompatible(o.pixel_format));
        });
    if (!twin) {
        return;
    }
    const u64 version = twin->write_version.load(std::memory_order_relaxed);
    if (version == 0 || version <= entry.write_version.load(std::memory_order_relaxed)) {
        return;
    }
    const u32 texel = std::max<u32>(info.num_bits / 8, 1);
    const u32 mips = std::max<u32>(info.resources.levels, 1);
    const u32 layers = std::max<u32>(info.resources.layers, 1);
    const auto aspect = [](const Native::ImageEntry& e) {
        return e.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                     : vk::ImageAspectFlagBits::eColor;
    };
    boost::container::small_vector<vk::BufferImageCopy, 16> from, into;
    u64 offset = 0;
    for (u32 m = 0; m < mips; ++m) {
        const u32 width = std::max(info.size.width >> m, 1u);
        const u32 height = std::max(info.size.height >> m, 1u);
        vk::BufferImageCopy copy{
            .bufferOffset = offset,
            .imageSubresource{.mipLevel = m, .baseArrayLayer = 0, .layerCount = layers},
            .imageExtent = {width, height, 1},
        };
        copy.imageSubresource.aspectMask = aspect(*twin);
        from.push_back(copy);
        copy.imageSubresource.aspectMask = aspect(entry);
        into.push_back(copy);
        offset += u64(width) * height * layers * texel;
    }
    auto staging = device->CreateBuffer({.size = offset,
                                         .usage = Native::Rhi::BufferUsageTransferSrc |
                                                  Native::Rhi::BufferUsageTransferDst,
                                         .memory = Native::Rhi::MemoryKind::DeviceLocal,
                                         .name = "native depth twin copy"});
    if (!staging) {
        return;
    }
    Stream& s = Begin();
    ApplyRewrite(*twin);
    ApplyRewrite(entry);
    // Their own uploads first (a new target starts with what memory holds, NAT-127).
    const std::array<const Native::ImageEntry*, 2> both{&entry, twin};
    PrepareImages(std::span<const Native::ImageEntry* const>{both});
    GlobalBarrier(); // the twin's picture is written
    const vk::Buffer buffer{Handle<VkBuffer_T>(staging->NativeHandle())};
    s.cmd.copyImageToBuffer(vk::Image{Handle<VkImage_T>(twin->image->NativeHandle())},
                            vk::ImageLayout::eGeneral, buffer, from);
    GlobalBarrier();
    s.cmd.copyBufferToImage(buffer, vk::Image{Handle<VkImage_T>(entry.image->NativeHandle())},
                            vk::ImageLayout::eGeneral, into);
    s.keep.push_back(std::move(staging)); // freed once the GPU ran this list
    s.written.Add(&entry, s.hud);          // read after the next barrier
    ++s.commands;
    WrittenSubresources(&entry, version, nullptr);
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 40) {
        LOG_INFO(Render_Vulkan, "FIX-212: {} {:#x} {}x{} {} <- {} {} (version {}, frame {})",
                 info.props.is_depth ? "depth" : "colour", info.guest_address, info.size.width,
                 info.size.height, vk::to_string(info.pixel_format),
                 twin->info.props.is_depth ? "depth" : "colour",
                 vk::to_string(twin->info.pixel_format), version, frame);
    }
}

bool NativeRenderer::PartSyncOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_NATIVE_PART_SYNC"); // FIX-210 off: =0
        return !(env && env[0] == '0');
    }();
    return on;
}

void NativeRenderer::SyncPartFromWholes(Native::ImageEntry& part, const DrawnRange& range) {
    // FIX-210: on the PS4 a target that is mips or layers of a larger one (FIX-197) is the same
    // memory, and what other work wrote into the larger one is in the part when the part is
    // drawn into. GT7 draws its reflection probes' mips 1-8 into 18-layer targets through a
    // 12-layer view, the six layers it draws picked by the vertex data; the other six belong to
    // a probe its compute filter writes in the cube array. Copied back as the view drawn
    // (FIX-208), those never-drawn layers blanked that probe's mips 1-8, and the cockpit and the
    // crowd it lights were black two frames in three. The subresources of the view that the
    // larger target holds newer pictures for are copied into the part first.
    const auto eligible = [](const Native::ImageEntry& e) {
        return e.image && std::max<u32>(e.info.resources.levels, 1) <= 16 &&
               std::max<u32>(e.info.resources.layers, 1) <= 64 &&
               e.info.type != AmdGpu::ImageType::Color3D;
    };
    if (!PartSyncOn() || !SubVersionsOn() || part.from_cpu || range.mips == 0 ||
        !eligible(part)) {
        return;
    }
    struct Whole {
        Native::ImageEntry* entry;
        Native::SourcePlace place;
    };
    boost::container::small_vector<Whole, 2> wholes;
    {
        boost::container::small_vector<Native::ImageEntry*, 4> dependents;
        {
            std::scoped_lock lock{part.sources_mutex};
            dependents.assign(part.dependents.begin(), part.dependents.end());
        }
        for (auto* dependent : dependents) {
            if (dependent->from_cpu || dependent->reused.load(std::memory_order_relaxed) ||
                !eligible(*dependent)) {
                continue;
            }
            std::scoped_lock lock{dependent->sources_mutex};
            for (const auto& link : dependent->sources) {
                if (link.source == &part) {
                    wholes.push_back({dependent, link.place});
                    break;
                }
            }
        }
    }
    for (const auto& [whole, place] : wholes) {
        if (range.mip < u32(place.src_mip)) {
            continue;
        }
        const u32 whole_mip = u32(place.mip) + (range.mip - u32(place.src_mip));
        if (whole_mip >= std::min<u32>(std::max<u32>(whole->info.resources.levels, 1),
                                       std::max<u32>(whole->image->Desc().mips, 1u))) {
            continue;
        }
        // FEAT-SGT-079 (free21): held_versions and the copies below are `mutex`'s: a draw without it takes it.
        Native::LockTime::FreeTakeAt(Native::LockTime::PointPartSync);
        RefreshSources(*whole); // its other parts' newer pictures first
        auto& held = held_versions[whole];
        const u32 part_layers = std::min<u32>(std::max<u32>(part.info.resources.layers, 1),
                                              std::max<u32>(part.image->Desc().layers, 1u));
        const u32 whole_layers = std::min<u32>(std::max<u32>(whole->info.resources.layers, 1),
                                               std::max<u32>(whole->image->Desc().layers, 1u));
        struct Run {
            u32 part_layer;
            u32 whole_layer;
            u32 count;
        };
        boost::container::small_vector<Run, 4> runs;
        boost::container::small_vector<std::pair<u32, u64>, 32> taken; // part layer, version
        const u32 last = std::min<u32>(u32(range.layer) + std::max<u32>(range.layers, 1),
                                       part_layers);
        for (u32 layer = range.layer; layer < last; ++layer) {
            if (layer < u32(place.src_layer)) {
                continue;
            }
            const u32 whole_layer = u32(place.layer) + (layer - u32(place.src_layer));
            if (whole_layer >= whole_layers) {
                break;
            }
            // What the whole holds there: its own drawing, or the newest part copied in.
            const auto copied = held.find((whole_mip << 16) | whole_layer);
            const u64 version = std::max(SubVersion(*whole, whole_mip, whole_layer),
                                         copied != held.end() ? copied->second : u64{0});
            if (version <= SubVersion(part, range.mip, layer)) {
                continue;
            }
            if (!runs.empty() && runs.back().part_layer + runs.back().count == layer &&
                runs.back().whole_layer + runs.back().count == whole_layer) {
                ++runs.back().count;
            } else {
                runs.push_back({layer, whole_layer, 1});
            }
            taken.emplace_back(layer, version);
        }
        if (runs.empty()) {
            continue;
        }
        Stream& s = Begin();
        GlobalBarrier(); // the whole's pictures are written
        const u32 width = std::min(std::max(part.info.size.width >> range.mip, 1u),
                                   std::max(whole->info.size.width >> whole_mip, 1u));
        const u32 height = std::min(std::max(part.info.size.height >> range.mip, 1u),
                                    std::max(whole->info.size.height >> whole_mip, 1u));
        for (const auto& run : runs) {
            const vk::ImageCopy region{
                .srcSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                .mipLevel = whole_mip,
                                .baseArrayLayer = run.whole_layer,
                                .layerCount = run.count},
                .srcOffset = {0, 0, 0},
                .dstSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                .mipLevel = range.mip,
                                .baseArrayLayer = run.part_layer,
                                .layerCount = run.count},
                .dstOffset = {0, 0, 0},
                .extent = {width, height, 1},
            };
            CmdBuf{s.cmd}.copyImage(vk::Image{Handle<VkImage_T>(whole->image->NativeHandle())},
                                    vk::ImageLayout::eGeneral,
                                    vk::Image{Handle<VkImage_T>(part.image->NativeHandle())},
                                    vk::ImageLayout::eGeneral, region);
        }
        GlobalBarrier(); // before the draw writes the part
        {
            // The part holds those pictures now, as new as the whole's: copied back only once
            // drawn again.
            std::scoped_lock lock{part.sources_mutex};
            const u32 mips = std::max<u32>(part.info.resources.levels, 1);
            const u32 layers = std::max<u32>(part.info.resources.layers, 1);
            auto& subs = part.sub_versions;
            if (subs.empty()) {
                subs.assign(size_t(mips) * layers,
                            part.write_version.load(std::memory_order_relaxed));
            }
            for (const auto& [layer, version] : taken) {
                const size_t at = size_t(range.mip) * layers + layer;
                if (at < subs.size()) {
                    subs[at] = version;
                }
            }
        }
        stats.source_copies += runs.size();
        Ctx().source_copies += runs.size(); // FEAT-SGT-079
        ++s.commands;
        static std::atomic<u32> logged{};
        if (logged++ < 8 || SeqTraced(&part)) {
            LOG_INFO(Render_Vulkan, "FIX-210: target {:#x} {}x{} mip {} layers {}+{} takes {} "
                     "layers of target {:#x} mip {} first (frame {})", part.info.guest_address,
                     part.info.size.width, part.info.size.height, range.mip, range.layer,
                     range.layers, taken.size(), whole->info.guest_address, whole_mip, frame);
        }
    }
}

VAddr NativeRenderer::DiagWritesAt() {
    static const VAddr at = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_WRITES_AT");
        return env && *env ? VAddr(std::strtoull(env, nullptr, 16)) : VAddr{0};
    }();
    return at;
}

bool NativeRenderer::DiagFrame() const {
    // DIAG-178 (SHADGT_DIAG_WRITES_AT=<hex address>, SHADGT_DIAG_WRITES_FRAME=<frame>, 2500 if not
    // given): one frame's work touching the address, in order, up to 300 lines.
    static const u64 at_frame = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_WRITES_FRAME");
        return env && *env ? u64(std::strtoull(env, nullptr, 0)) : u64{2500};
    }();
    return DiagWritesAt() != 0 && frame >= at_frame && diag_lines < 300;
}

void NativeRenderer::DiagWrites(const Targets* targets, const DrawBindings& b) {
    if (!DiagFrame()) {
        return;
    }
    const VAddr at = DiagWritesAt();
    // SHADGT_DIAG_PROGRAM=<hex hash>: that program's work too, wherever it draws.
    static const std::string program = [] {
        const char* env = Common::DiagEnv("SHADGT_DIAG_PROGRAM");
        return env && *env ? std::string{env} : std::string{};
    }();
    const bool by_program = !program.empty() && diag_what.find(program) != std::string::npos;
    const auto covers = [&](const Native::ImageEntry* e) {
        return e && (by_program || (e->info.guest_address <= at &&
                                    at < e->info.guest_address +
                                             std::max<u64>(e->info.guest_size, 1)));
    };
    const auto describe = [](const Native::ImageEntry* e) {
        return fmt::format("{:#x} {}x{}p{} {} mips {} layers {}{}", e->info.guest_address,
                           e->info.size.width, e->info.size.height, e->info.pitch,
                           vk::to_string(e->info.pixel_format), e->info.resources.levels,
                           e->info.resources.layers, e->from_cpu ? " (texture)" : "");
    };
    std::string text;
    if (targets) {
        for (const auto* color : targets->colors) {
            if (covers(color)) {
                text += " draws into " + describe(color) +
                        fmt::format(" (version {})", color->write_version.load());
            }
        }
        if (covers(targets->depth)) {
            text += " depth " + describe(targets->depth);
        }
    }
    for (const auto* stored : b.stored) {
        if (covers(stored)) {
            text += " stores " + describe(stored);
        }
    }
    for (const auto& [address, size] : b.gpu_writes) {
        if (address <= at && at < address + size) {
            text += fmt::format(" writes buffer {:#x}+{:#x}", address, size);
        }
    }
    const bool writes = !text.empty();
    for (const auto* sampled : b.sampled) {
        if (covers(sampled)) {
            text += " samples " + describe(sampled);
        }
    }
    // Reads alone: the first 20 lines only.
    static u32 read_lines = 0;
    if (!writes && !text.empty() && ++read_lines > 20) {
        return;
    }
    if (!text.empty()) {
        ++diag_lines;
        if (targets) {
            // How it draws: primitive, count, blend of MRT0, viewport, scissor.
            const auto& regs = r.liverpool->DrawRegs();
            const auto& blend = regs.blend_control[0];
            const auto& vp = regs.viewports[0];
            text += fmt::format(" | prim {} count {} blend {} src {} func {} dst {} mask {:#x} "
                                "vp {}x{} at {},{} scissor {},{}-{},{}",
                                u32(regs.primitive_type), regs.num_indices, u32(blend.enable),
                                u32(blend.color_src_factor), u32(blend.color_func),
                                u32(blend.color_dst_factor), regs.color_target_mask.raw,
                                vp.xscale * 2, -vp.yscale * 2, vp.xoffset - vp.xscale,
                                vp.yoffset + vp.yscale, regs.screen_scissor.top_left_x,
                                regs.screen_scissor.top_left_y, regs.screen_scissor.bottom_right_x,
                                regs.screen_scissor.bottom_right_y);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-178: frame {} {} {}:{}", frame,
                    targets ? "draw" : "dispatch", diag_what, text);
    }
}

void NativeRenderer::VerifyNotedWrites(const Targets& targets) {
    // FEAT-SGT-089, the verify phase: noted again, these writes would change nothing but clocks.
    const Stream& s = Ctx().stream;
    bool noted = true;
    const auto look = [&](const Native::ImageEntry* entry) {
        if (!entry) return;
        auto* target = const_cast<Native::ImageEntry*>(entry);
        noted = noted && s.written.Contains(entry, s.hud) && s.attach_dirty.Contains(entry, s.hud) &&
                target->write_version.load(std::memory_order_relaxed) != 0 &&
                target->written_frame.load(std::memory_order_relaxed) == frame &&
                target->rewrite == Native::ImageEntry::Rewrite::None;
        std::scoped_lock lock{target->sources_mutex};
        for (const auto* texture : target->dependents) {
            noted = noted && texture->sources_dirty.load(std::memory_order_relaxed);
        }
    };
    for (const auto* entry : targets.colors) look(entry);
    look(targets.depth);
    Native::MemoCount(Native::MemoPassVerified);
    if (!noted) {
        Native::MemoCount(Native::MemoPassDiffered);
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 20) {
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-089: a draw's writes into {:#x} were not all noted",
                        targets.colors[0] ? targets.colors[0]->info.guest_address
                        : targets.depth   ? targets.depth->info.guest_address
                                          : 0);
        }
    }
}

void NativeRenderer::NoteWrites(const Targets* targets, const DrawBindings& b) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::NoteWrites}; // DIAG-SGT-023
    // FEAT-SGT-079 (free33): this draw's writes copy into the textures a later job already bound, at its end.
    struct PushScope {
        NativeRenderer* r;
        explicit PushScope(NativeRenderer* renderer) : r{renderer} { OpenPushSources(); }
        ~PushScope() { r->PushSources(); }
    } push_scope{this};
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-470
    DiagWrites(targets, b);               // DIAG-178 (diagnosis)
    NoteProgramTextureWrites(targets, b); // DIAG-185 (diagnosis)
    if (WriteHistoryOn()) {
        // DIAG-187 (diagnosis)
        if (targets) {
            for (const auto* color : targets->colors) {
                if (color) {
                    NoteHistory(color->info.guest_address, color->info.guest_size, 0,
                                Ctx().history_program);
                }
            }
            if (targets->depth) {
                NoteHistory(targets->depth->info.guest_address, targets->depth->info.guest_size,
                            1, Ctx().history_program);
            }
        }
        for (const auto* stored : b.stored) {
            if (stored) {
                NoteHistory(stored->info.guest_address, stored->info.guest_size, 2,
                            Ctx().history_program);
            }
        }
        for (const auto& [address, size] : b.gpu_writes) {
            NoteHistory(address, size, 3, Ctx().history_program);
        }
    }
#endif
    Stream& s = Ctx().stream;
    const auto note = [&](const Native::ImageEntry* entry, const DrawnRange* range = nullptr) {
        if (range && range->mips != 0) {
            WrittenRange(entry, *range); // FIX-208: only the mips and layers drawn
        } else {
            Written(entry);
        }
        if (entry && r.FrameDumpCollecting() &&
            std::ranges::find(dump_entries, entry) == dump_entries.end()) {
            dump_entries.push_back(entry); // NAT-116
        }
        // PERF-SGT-466
        if (s.written.Add(entry, s.hud)) {
            Native::LockTime::NoteFreeRead(Native::LockTime::FreeFillHistory); // FEAT-SGT-079 (free1)
            registry->ForgetFillHistory(entry->info.guest_address, entry->info.guest_size, entry);
        }
    };
    // NAT-112: small pictures go back to guest memory. FIX-GTS-001: untiled ones up to 256 KB,
    // as in the old renderer (TextureCache::ShouldReadBack): GT Sport draws a new save's car
    // thumbnail into a 448x126 linear target (225 KB) that its CPU PNG-encodes; with 64 KB the
    // encoder saw empty memory and the thumbnail was saved black for good.
    // FIX-GTS-006: untiled targets in the CPU-mapped range (0xf0'0000'0000 and up) up to 16 MB:
    // GT Sport draws a Scapes photo into 1920x540 linear targets (8 MB) and its preview into a
    // 320x167 one there, then its CPU JPEG-encodes them; not written back, photos saved black.
    // FIX-SGT-309: GT7's Used Cars card photo is a 360x203 colour target (292,320 B at RGBA8) that
    // the game renders once, reads back and JPEG-encodes into used.jpg; neither 64 KB (tiled) nor
    // 256 KB (linear) let a picture that size go back, so the game read empty memory, saw no
    // thumbnail and every card kept its grey 128,128,128 plate. Pictures up to this size are
    // written back; larger ones keep the old limits.
    constexpr u64 kCarThumbnailWriteback = 512_KB;
    const auto writeback_size = [](const Native::ImageEntry& entry) -> u64 {
        if (entry.info.props.is_tiled) {
            return entry.info.guest_size <= kCarThumbnailWriteback ? kCarThumbnailWriteback : 64_KB;
        }
        return entry.info.guest_address >= 0xf000000000ULL ? 16_MB : kCarThumbnailWriteback;
    };
    static const bool extra_cpu_writebacks = [] {
        const char* env = std::getenv("SHADGT_NATIVE_WRITEBACK_CPU");
        return !(env && env[0] == '0');
    }();
    for (const auto* entry : b.sampled) {
        s.read.Add(entry, s.hud); // NAT-140
    }
    if (targets && WritesAlreadyNoted(*targets)) { // FEAT-SGT-089
        Native::MemoCount(Native::MemoNoteKept);
        if (Native::g_setup_verify.load(std::memory_order_relaxed)) {
            VerifyNotedWrites(*targets);
        }
    } else if (targets) {
        SetupClock clock{Ctx().setup_timed, Native::MemoSetupTargetTicks};
        Native::MemoCount(Native::MemoNoteMade);
        bool each_draw = false; // a target goes back to guest memory: looked at at every draw
        const auto attached = [&](const Native::ImageEntry* entry) {
            s.attach_dirty.Add(entry, s.hud); // NAT-140
        };
        for (const auto* entry : targets->colors) {
            attached(entry);
        }
        attached(targets->depth);
        for (size_t cb = 0; cb < targets->colors.size(); ++cb) {
            const auto* entry = targets->colors[cb];
            note(entry, &targets->color_ranges[cb]);
            if (entry && entry->info.num_samples == 1) {
                const u64 size = entry->info.guest_size;
                const auto initial = Native::ClassifyHighCpuWriteback(entry->info.guest_address,
                    size, NativeInplaceFrom(), 0, 0, extra_cpu_writebacks, writeback_size(*entry));
                // FEAT-SGT-079 (free2): the test is a function of the picture's own info and the
                // settings; Admit and OverLimit go on to shared state (Existing goes to QueueWriteback,
                // marked there past its own test).
                if (initial == Native::HighCpuWriteback::Admit || initial == Native::HighCpuWriteback::OverLimit) {
                    Native::LockTime::NoteFreeRead(Native::LockTime::FreeCpuWriteback);
                }
                each_draw |= initial == Native::HighCpuWriteback::Admit ||
                             initial == Native::HighCpuWriteback::OverLimit;
                if (initial == Native::HighCpuWriteback::Existing) {
                    each_draw |= QueueWriteback(entry); // Preserve all pre-existing GTS cases.
                } else if (initial == Native::HighCpuWriteback::Admit && !WbQueued(entry)) {
                    auto* direct = r.buffer_cache.GetDirectMemory();
                    if (!direct || !direct->EnsureImported(entry->info.guest_address, size) ||
                        !direct->PlanLeasedParts(entry->info.guest_address, size, 4, 4)) continue;
                    const u64 budget = r.instance.GetTotalMemoryBudget();
                    u64 usage = budget ? r.instance.GetDeviceMemoryUsage() : 0;
                    // Pending downloads have not allocated their scatter/batch
                    // scratch yet; reserve their worst-case GPU footprint too.
                    // FEAT-SGT-079: with the gate in use, this context's queue as well.
                    bool full = false;
                    const auto reserve = [&](const std::vector<Native::ImageEntry*>& queue) {
                        for (const auto* pending : queue) {
                            const u64 bytes = pending->info.guest_size;
                            if (full || bytes > (budget - std::min(usage, budget)) / 3) {
                                usage = budget;
                                full = true;
                                return;
                            }
                            usage += bytes * 3;
                        }
                    };
                    if (budget) {
                        reserve(writebacks);
                        reserve(Ctx().writebacks);
                    }
                    if (Native::ClassifyHighCpuWriteback(entry->info.guest_address, size,
                            NativeInplaceFrom(), budget, usage, true) == Native::HighCpuWriteback::Admit) {
                        QueueWriteback(entry);
                    }
                } else if (initial == Native::HighCpuWriteback::OverLimit &&
                           size <= ~u64{0} - entry->info.guest_address && !WbQueued(entry)) {
                    // Large plain linear images can be written directly into
                    // leased views in bounded row rectangles, without a full-image scratch.
                    try {
                        auto* direct = r.buffer_cache.GetDirectMemory();
                        if (direct && direct->EnsureImported(entry->info.guest_address, size)) {
                            auto parts = direct->PlanLeasedParts(entry->info.guest_address, size, 4, 4);
                            std::vector<Native::LinearDownloadCopy> copies;
                            if (parts && !entry->reused.load(std::memory_order_acquire) &&
                                PlanDirectLinearDownload(*entry, *parts, copies)) {
                                auto pending = std::make_shared<PendingLinearDownload>();
                                pending->imports = std::move(*parts);
                                pending->copies = std::move(copies);
                                pending_linear_downloads.insert_or_assign(entry, std::move(pending));
                                QueueWriteback(entry);
                            }
                        }
                    } catch (...) {
                        // Keep the prior behavior when a plan cannot be prepared.
                    }
                }
            }
        }
        note(targets->depth);
        KeepPass(*targets, !each_draw); // FEAT-SGT-089
    }
    for (const auto* entry : b.stored) {
        note(entry);
        // FIX-GTS-006: the photo is a color target; stored images keep the 256 KB limit.
        if (entry->info.guest_size <= std::min<u64>(writeback_size(*entry), 256_KB) &&
            entry->info.num_samples == 1 &&
            !entry->info.props.is_depth) {
            QueueWriteback(entry);
        }
    }
    s.buffers_written |= b.writes_buffers;
    if (b.region_writeback) RecordRegionWriteback(b.region_writeback);
    // NAT-119: images the shader overwrote in memory are uploaded again (after this work, in
    // GPU order: the next PrepareImages records the uploads behind a barrier).
    PartClock part{targets ? nullptr : &stats.dispatch_note_ns[1]}; // DIAG-GT7-004
    for (const auto& [address, size] : b.gpu_writes) {
        if (b.fill_pattern && address == b.fill_address) {
            GpuWrote(address, std::min(size, b.fill_size), &*b.fill_pattern, true); // NAT-120
        } else {
            GpuWrote(address, size, nullptr, false); // NAT-129: what the shader may write
        }
    }
}

} // namespace Vulkan
