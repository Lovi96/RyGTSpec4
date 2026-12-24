// REFACTOR-SGT-308: NativeRenderer's splices and display lookup, moved from vk_rasterizer_native.cpp.
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan {

bool RytyGt7RaceHookInstalled();
u32 RytyGt7MenuWidth(u32 registered_width, u32 registered_height);
u32 RytyGt7MenuHeight(u32 registered_width, u32 registered_height); // FEAT-SGT-243
static bool Gt7TitlePageAfter(u64 finished) {
    if (!Gt7WideMenusNow()) {
        return false;
    }
    if (g_gt7_title_frame == ~0ull) {
        return finished < 5400;
    }
    return g_gt7_title_frame + 2 >= finished;
}

void NativeRenderer::Splice(std::source_location where) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::Splice}; // DIAG-SGT-023
    std::scoped_lock lock{mutex};
    AmdGpu::RecorderParts::Scope recorder_part{AmdGpu::RecorderParts::Part::Splices};
    if (in_async) { // FEAT-GT7-300: the graphics list is the one that ends
        SwapAsync(false);
        Splice(where);
        SwapAsync(true);
        return;
    }
    Stream& s = Ctx().stream;
    if (!s.list) {
        if (!temporal.retired.empty() && !Ctx().hud_stream.list && !Ctx().hud_black_stream.list) {
            SealTemporalPictures(std::max(r.scheduler.CurrentTick(), ActiveSubmitSignal()));
            CollectTemporalPictures(r.scheduler.GetWorkSemaphore()->KnownGpuTick());
        }
        return;
    }
    if (s.fb_open) EndRendering(); // PERF-GT7-426
    ReleaseFeedbackHold(s); // PERF-SGT-448: pictures leave the list in GENERAL
    // DIAG-SGT-023: only a splice that ends a list drains (the submit callback after
    // ChunkFlushCheck's own splice finds none open).
    Native::OrderedTiming::NoteSplice(where.line());
    s.upload_incarnation=s.upload_incarnation && s.upload_incarnation!=UINT64_MAX ? s.upload_incarnation+1 : 0;
    const u64 boundary_signal=ActiveSubmitSignal()?ActiveSubmitSignal():r.scheduler.CurrentTick();
    EndRendering();
    GridScratch(nullptr, 0, 0); // PERF-SGT-284: the occlusion block back before the list ends
    if (!writebacks.empty()) {
        GlobalBarrier(); // NAT-112: written back in this submission
    }
    if (frame_copy) frame_copy->Hand(s.cmd.Ring(), true); // PERF-GT7-303: before the submission that reads it
    const bool wrapped = s.wrapped_list != nullptr; // FIX-188: Intel Arc (#65)
    GpuTimeEnd(s, r.scheduler.CurrentTick()); // DIAG-GT7-001
    if (!wrapped) {
        s.list->End();
    }
    r.scheduler.EndRendering();
    if (auto* sidecar=FindParallelRuntime(this); sidecar) {
        const u64 signal=boundary_signal;
        ASSERT_MSG(sidecar->sync_pins.AssignPending(signal),"parallel synchronous pin epoch mismatch");
        sidecar->coordinator->Collect(r.scheduler.GetWorkSemaphore()->KnownGpuTick());
        sidecar->sync_pins.Collect(r.scheduler.GetWorkSemaphore()->KnownGpuTick(),
            [&](auto& callback) noexcept {return Native::Rhi::TryEnqueueCompleted(*device,callback);});
        if(sidecar->coordinator->PendingNodes()) {
#if !defined(NDEBUG)
        const auto parallel_wait_start=std::chrono::steady_clock::now();
#endif

        const bool drained=sidecar->coordinator->Drain(signal,
            [&](Native::Rhi::CommandList* list,Native::Parallel::PassCoordinator::JobPtr,
                Native::Parallel::PassCoordinator::PrefixPtr) noexcept {
                // PERF-GTS-399: a recorder list (raw or ring-recorded) or a worker's raw one.
                r.scheduler.CommandBuffer().executeCommands(StreamCmdOf(*list));
                device->MarkExecuted(list,{timeline.get(),signal});
            });
#if !defined(NDEBUG)
        NATIVE_DIAGNOSTIC(sidecar->drain_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-parallel_wait_start).count());
#endif

        ASSERT_MSG(drained,"parallel node preflight or submission epoch failed");
        }
    }
    if (!wrapped) {
        r.scheduler.CommandBuffer().executeCommands(s.cmd);
    }
    // PERF-GTS-398: every pass of the list has been recorded: its packets' prepared draws go
    // (at the next draw: a draw that is being recorded may have asked for this splice).
    late_bound_done.insert(late_bound_done.end(), late_bound_prepared.begin(),
                           late_bound_prepared.end());
    late_bound_prepared.clear();
    const u64 tick = r.scheduler.CurrentTick();
    QueueCpuWritebacks(tick); // FIX-SGT-266: those not already queued ahead of a fence
    GpuTimeCollect(); // DIAG-GT7-001: lists the GPU finished
    SpliceHudStream(tick); // GT7-UW
    if (!s.remembered_fill_receipts.empty()) {
        // Keep the stream owners until queueing succeeds: allocation failure in
        // the scheduler must not retire a receipt for work already enqueued.
        Native::EnqueueRetainedReceipts(s.remembered_fill_receipts, [&](auto receipts) {
            r.scheduler.DeferPriorityOperationAt(std::max(tick, boundary_signal),
                [receipts = std::move(receipts)] {
                    for (const auto& receipt : receipts) receipt->Complete();
                });
        });
    }
    if (!wrapped) {
        device->MarkExecuted(s.list, {timeline.get(), tick});
    }
    const u64 retire_tick = std::max(tick, boundary_signal);
    SealTemporalPictures(retire_tick);
    CollectTemporalPictures(r.scheduler.GetWorkSemaphore()->KnownGpuTick());
    retired_pipeline_owners.Retire(retire_tick);
    retired_pipeline_owners.Collect(r.scheduler.GetWorkSemaphore()->KnownGpuTick(),
        [&](auto owners) { r.pipeline_cache.ReleaseCompletedPipelineOwners(std::move(owners)); });
    retired_writeback_plans.Retire(s.writeback_plan_leases, retire_tick);
    retired_writeback_plans.Collect(r.scheduler.GetWorkSemaphore()->KnownGpuTick());
    if (auto* direct = r.buffer_cache.GetDirectMemory()) {
        direct->RetireLeasesAfterSplice(s.imported_view_leases, retire_tick);
        direct->ReleaseHeldAfterSplice(retire_tick);
    }
    {
        std::scoped_lock chunk_lock{chunk_mutex};
        RetireUploadChunks(s.chunks, retiring_chunks, s.chunk_used, tick, ChunkSize());
    }
    UploadMemoFor(this).Clear(); // bindings expire before upload chunks can be recycled
    if (Ctx().snapshot_upload_memo) Ctx().snapshot_upload_memo->Clear();
    for (auto& upload : s.flat_uploads) {
        upload.bytes.clear();
        upload.binding = {};
    }
    // The last partial standard chunk remains append-only across lists. The
    // immutable binding memo is still cleared above: only unused bytes survive.
    LeaveBindPart(s, tick); // PERF-GT7-422: the binder needn't be done with it
    if(auto* sidecar=FindParallelRuntime(this);sidecar && sidecar->ahead_context && sidecar->ahead_live) {
        const auto completed=r.scheduler.GetWorkSemaphore()->KnownGpuTick();
        for(auto& flight:sidecar->ahead_flights)if(flight.release) {
            if(!flight.tick) {ASSERT_MSG(flight.lease && flight.lease->lease->MarkUsed(boundary_signal),"ahead descriptor invalid signal");flight.tick=boundary_signal;}
            if(flight.tick<=completed) {flight.lease.reset();if(!Native::Rhi::TryEnqueueCompleted(*device,flight.release))continue;flight.tick=0;--sidecar->ahead_live;}
        }
    }
    for (auto& snapshot : s.pooled_snapshots) {
        if (!snapshot_pool.Retire(snapshot, std::max(tick, boundary_signal)))
            s.keep.push_back(std::move(snapshot));
    }
    s.pooled_snapshots.clear();
    s.keep.clear(); // freed by the device once the GPU ran this list (NAT-107)
    s.gathers.clear(); // PERF-GTS-365: they went with the list
    s.gather_max = 0;
    s.gather_bytes = 0; // FIX-SGT-282
    device->Collect(); // objects the GPU finished with (staging buffers of uploads)
    s.wrapped_list.reset();
    s.list = nullptr;
    s.cmd = CmdBuf{};
    s.rendering = false;
    ++s.serial;        // OPT-015: the list's upload memory retires with it
    ForgetBindings(s); // OPT-014
#if !defined(NDEBUG)
    if(auto* sidecar=FindParallelRuntime(this);sidecar && sidecar->transfer_mode_controller && !sidecar->closing) {
        const auto changed=sidecar->transfer_applied_mode.Apply(sidecar->transfer_mode_controller->Requested(),true);
        if(changed || !sidecar->transfer_mode_initial_logged) {
            sidecar->transfer_mode_initial_logged=true;
            const bool available=sidecar->coordinator->TransferEnabled();
#ifdef _WIN32
            LARGE_INTEGER qpc{},frequency{};SYSTEMTIME utc{};QueryPerformanceCounter(&qpc);QueryPerformanceFrequency(&frequency);GetSystemTime(&utc);
            LOG_INFO(Render_Vulkan,"PARALLEL-TRANSFER-MODE-APPLIED mode={} generation={} signal={} qpc={} frequency={} utc={:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z pool_available={}",
                sidecar->transfer_applied_mode.Enabled() && available,changed?changed->generation:0,boundary_signal,qpc.QuadPart,frequency.QuadPart,
                utc.wYear,utc.wMonth,utc.wDay,utc.wHour,utc.wMinute,utc.wSecond,utc.wMilliseconds,available);
#else
            LOG_INFO(Render_Vulkan,"PARALLEL-TRANSFER-MODE-APPLIED mode={} generation={} signal={} pool_available={}",sidecar->transfer_applied_mode.Enabled() && available,changed?changed->generation:0,boundary_signal,available);
#endif
        }
    }
    if(auto* sidecar=FindParallelRuntime(this);sidecar && sidecar->view_mode_controller && !sidecar->closing) {
        const auto changed=sidecar->view_applied_mode.Apply(sidecar->view_mode_controller->Requested(),true);
        if(changed || !sidecar->view_mode_initial_logged) {
            sidecar->view_mode_initial_logged=true;
#ifdef _WIN32
            LARGE_INTEGER qpc{},frequency{};SYSTEMTIME utc{};
            QueryPerformanceCounter(&qpc);QueryPerformanceFrequency(&frequency);GetSystemTime(&utc);
            LOG_INFO(Render_Vulkan,"PARALLEL-VIEW-MODE-APPLIED mode={} generation={} signal={} qpc={} frequency={} utc={:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z",
                sidecar->view_applied_mode.Enabled(),changed?changed->generation:0,boundary_signal,qpc.QuadPart,frequency.QuadPart,
                utc.wYear,utc.wMonth,utc.wDay,utc.wHour,utc.wMinute,utc.wSecond,utc.wMilliseconds);
#else
            LOG_INFO(Render_Vulkan,"PARALLEL-VIEW-MODE-APPLIED mode={} generation={} signal={}",sidecar->view_applied_mode.Enabled(),changed?changed->generation:0,boundary_signal);
#endif
        }
    }
    // A mode change takes effect only after this stream and all ordered nodes
    // have been appended and owner pins have their submission signal.
    if(auto* sidecar=FindParallelRuntime(this);sidecar && sidecar->mode_controller && !sidecar->closing) {
        const u64 signal=boundary_signal;
        const auto request=sidecar->mode_controller->Requested();
        if(sidecar->ahead_context && !request.enabled) {
            std::scoped_lock ahead_lock{ahead_context_mutex};
            SetAheadMode(*sidecar->ahead_context,false);
        }
        if(sidecar->prepared_proof_context && !request.enabled)sidecar->prepared_proof_context->SetMode(false);
        const auto changed=sidecar->applied_mode.Apply(request,true);
        if(sidecar->ahead_context && sidecar->applied_mode.Enabled()) {
            std::scoped_lock ahead_lock{ahead_context_mutex};
            if(!sidecar->ahead_context->closing.load(std::memory_order_acquire))
                SetAheadMode(*sidecar->ahead_context,true);
        }
        if(sidecar->prepared_proof_context && sidecar->applied_mode.Enabled())sidecar->prepared_proof_context->SetMode(true);
        if((changed || !sidecar->mode_initial_logged) && sidecar->prepared_proof_context) {
            const auto state=sidecar->prepared_proof_context->state.load(std::memory_order_seq_cst);
            const auto active=sidecar->prepared_proof_context->active.load(std::memory_order_seq_cst);
#ifdef _WIN32
            LARGE_INTEGER qpc{},frequency{};SYSTEMTIME utc{};QueryPerformanceCounter(&qpc);QueryPerformanceFrequency(&frequency);GetSystemTime(&utc);
            LOG_INFO(Render_Vulkan,"PARALLEL-PREPARED-VIEW-STATE mode={} generation={} active={} control_generation={} signal={} qpc={} frequency={} utc={:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z",
                bool(state&1),state>>1,active,changed?changed->generation:0,signal,qpc.QuadPart,frequency.QuadPart,
                utc.wYear,utc.wMonth,utc.wDay,utc.wHour,utc.wMinute,utc.wSecond,utc.wMilliseconds);
#else
            LOG_INFO(Render_Vulkan,"PARALLEL-PREPARED-VIEW-STATE mode={} generation={} active={} control_generation={} signal={}",bool(state&1),state>>1,active,changed?changed->generation:0,signal);
#endif
        }
        if((changed || !sidecar->mode_initial_logged) && sidecar->ahead_context) {
            const auto& a=*sidecar->ahead_context;
            LOG_INFO(Render_Vulkan,"PARALLEL-PRODUCER-MODE mode={} preparing={} pool_quiescent={}",
                a.mode.load(std::memory_order_acquire),a.active.load(std::memory_order_acquire),a.pools.Quiescent());
        }
        if(changed || !sidecar->mode_initial_logged) {
            sidecar->mode_initial_logged=true;
#ifdef _WIN32
            LARGE_INTEGER qpc{},frequency{};SYSTEMTIME utc{};
            QueryPerformanceCounter(&qpc);QueryPerformanceFrequency(&frequency);GetSystemTime(&utc);
            LOG_INFO(Render_Vulkan,"PARALLEL-MODE-APPLIED mode={} generation={} signal={} qpc={} frequency={} utc={:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z",
                sidecar->applied_mode.Enabled(),changed?changed->generation:0,signal,qpc.QuadPart,frequency.QuadPart,
                utc.wYear,utc.wMonth,utc.wDay,utc.wHour,utc.wMinute,utc.wSecond,utc.wMilliseconds);
#else
            LOG_INFO(Render_Vulkan,"PARALLEL-MODE-APPLIED mode={} generation={} signal={}",sidecar->applied_mode.Enabled(),changed?changed->generation:0,signal);
#endif
        }
    }
#endif
    NATIVE_DIAGNOSTIC(++stats.splices);
}

void NativeRenderer::CopyDisplayCrop(const Native::ImageEntry& source, Native::ImageEntry& crop,
                                     vk::Extent2D visible) {
    registry->QueueUploadForUse(*const_cast<Native::ImageEntry*>(&source));
    Stream& s = Begin();
    PrepareImages();
    GlobalBarrier();
    const vk::ImageCopy region{
        .srcSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .dstSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
        .extent{visible.width, visible.height, 1},
    };
    CmdBuf{s.cmd}.copyImage(vk::Image{Handle<VkImage_T>(source.image->NativeHandle())},
                            vk::ImageLayout::eGeneral,
                            vk::Image{Handle<VkImage_T>(crop.image->NativeHandle())},
                            vk::ImageLayout::eGeneral, region);
    crop.rewrite = Native::ImageEntry::Rewrite::None;
    Written(&crop);
    // PERF-SGT-466
    s.read.Add(&source, s.hud);
    s.written.Add(&crop, s.hud);
    s.buffers_written = true;
    ++s.commands;
}

const Native::ImageEntry* NativeRenderer::CropDisplay(const Native::ImageEntry& entry,
                                                      vk::Extent2D visible) {
    const auto& info = entry.info;
    if (info.size.width == visible.width && info.size.height == visible.height) {
        return &entry;
    }
    if (visible.width == 0 || visible.height == 0 || info.size.width < visible.width ||
        info.size.height < visible.height || info.num_samples != 1 || info.props.is_depth ||
        info.props.is_block || info.type != AmdGpu::ImageType::Color2D ||
        info.resources.levels != 1 || info.resources.layers != 1) {
        return nullptr;
    }
    auto crop_info = info;
    crop_info.size.width = visible.width;
    crop_info.size.height = visible.height;
    crop_info.UpdateSize();
    auto* crop = registry->Find(crop_info, false, frame);
    if (!crop || !crop->image || crop->info.size.width != visible.width ||
        crop->info.size.height != visible.height) {
        return nullptr;
    }
    CopyDisplayCrop(entry, *crop, visible);
    static std::atomic<u32> logged{};
    if (Sample(logged)) {
        LOG_INFO(Render_Vulkan,
                 "Native display: cropped {}x{} from {}x{} backing at {:#x}, pitch {}",
                 visible.width, visible.height, info.size.width, info.size.height,
                 info.guest_address, info.pitch);
    }
    return crop;
}

std::optional<NativeRenderer::LayeredPicture> NativeRenderer::FindLayeredPicture(VAddr address) {
    std::scoped_lock lock{mutex};
    const Native::ImageEntry* entry = registry->FindExisting(
        address,
        [](const Native::ImageEntry& candidate) {
            return !candidate.from_cpu && !candidate.info.props.is_depth && candidate.image &&
                   candidate.info.num_samples == 1 && candidate.info.resources.layers >= 2 &&
                   candidate.write_version.load(std::memory_order_relaxed) != 0;
        },
        true);
    if (!entry) {
        return std::nullopt;
    }
    return LayeredPicture{
        .image = vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())},
        .width = entry->info.size.width,
        .height = entry->info.size.height,
        .format = entry->info.pixel_format,
        .version = entry->write_version.load(std::memory_order_relaxed),
    };
}

std::optional<NativeRenderer::Display> NativeRenderer::FindDisplay(const VideoCore::ImageInfo& info,
                                                                   vk::Format view_format,
                                                                   vk::Extent2D output_size) {
    Native::OrderedTiming::Scope ordered_timing{Native::OrderedTiming::FindDisplay}; // DIAG-SGT-023
    std::scoped_lock lock{mutex};
    MainJob(0); // PERF-SGT-496
    CollectTemporalPictures(r.scheduler.GetWorkSemaphore()->KnownGpuTick());
    (void)A82CaptureAfterRace(); // Observe race even when target shader does not run.
    if (InPlaceSampled()) {
        for (u32 i = 0; i < in_place.pages.size(); ++i) {
            in_place.total[i] += in_place.pages[i].TakePageCount();
        }
        ++in_place.frames;
    }
    // PERF-GT7-044: this frame's pictures go back after the next global barrier.
    for (auto* entry : frame_writebacks) {
        if (std::ranges::find(writebacks, entry) == writebacks.end()) {
            writebacks.push_back(entry);
        }
    }
    frame_writebacks.clear();
    // Use one routing decision for all draws and the presentation of the same frame.
    const bool finished_wide_menu = center_wide_menu;
    const bool finished_title = g_gt7_title_page; // FEAT-GT7-204 (F04)
    // FIX-SGT-200: also on a screen taller than 16:9 (16:10, 4:3): the menus' 16:9 picture
    // goes between bars at the top and bottom instead of being stretched to the window's height
    // (the race camera's aspect is widened only for races, so menus are drawn for 16:9).
    static const bool fit_gt7_menus = [] {
        const char* setting = std::getenv("RYGT_ULTRAWIDE_MENUS");
        return Common::IsGt7() && RytyDisplayAspect() > 0.0f &&
               !(setting && setting[0] == '0');
    }();
    const u32 native_panel = RytyGt7MenuWidth(info.size.width, info.size.height);
    // FEAT-SGT-243: on a display taller than 16:9 the menus' panel has the display's width and
    // fewer rows (1920x1080 in a 1920x1200 buffer); on a wider one, the display's rows.
    const u32 native_rows = RytyGt7MenuHeight(info.size.width, info.size.height);
    center_wide_menu = native_panel ? RytyGt7MenuActive()
                                    : fit_gt7_menus && RytyGt7RaceHookInstalled() && !RytyGtsInRace();
    {
        // FEAT-GT7-204 (F04): a title frame is drawn and shown as a 16:9 screen (HudSplitNow, and the
        // whole display in the 16:9 middle below).
        const bool title = Gt7TitlePageAfter(frame);
        if (title != g_gt7_title_page) {
            static u32 lines = 0;
            if (lines < 24) {
                ++lines;
                std::fprintf(stderr, "[wide] FEAT-GT7-204 (F04): frame %llu %s\n",
                             static_cast<unsigned long long>(frame + 1),
                             title ? "a title frame: one 16:9 screen, the HUD not split off"
                                   : g_gt7_title_frame == ~0ull
                                         ? "no title seen, the wide menus start"
                                         : "the title is left, the wide menus go on");
                std::fflush(stderr);
            }
        }
        g_gt7_title_page = title;
        center_wide_menu |= title;
    }
    ++frame;
    BufferOrderFrame(); // PERF-SGT-120
    VertexRecordsFrame(); // FEAT-SGT-090
    BufferAreasFrame(); // FEAT-SGT-091
    AsyncTurnsFrame(); // PERF-GT7-321
    SecondQueueFrame(); // PERF-SGT-496
    FrameCopyFrame(); // PERF-GT7-303 (after it: where both mark the card's time, this one's turns count)
    TrimIdleChunks();
    {
        std::scoped_lock watch_lock{fill_watch_mutex};
        const auto expired = registry->RecentFillRanges();
        for (const auto& [begin, end] : expired) {
            retired_watch_ranges.emplace_back(VideoCore::PageManager::GetPageAddr(begin),
                VideoCore::PageManager::GetNextPageAddr(end - 1));
        }
        retired_watch_ranges.insert(retired_watch_ranges.end(), fill_watched_ranges.begin(),
                                    fill_watched_ranges.end());
        fill_watched_ranges.clear();
        registry->ExpireRecentFills(frame);
    }
    shared_frame.store(frame, std::memory_order_relaxed); // OPT-010
    if (RyDiag::Enabled() && !AbOn()) {
        // DIAG-GT7-011: the recorder's stack samples of heavy frames (over 3,300 draws, as GT7's
        // pause menu) go to their own tag in recorder_profile.txt (2; the others 0).
        const u64 drawn = stats.draws >= draws_at_frame ? stats.draws - draws_at_frame : stats.draws;
        draws_at_frame = stats.draws;
        RyDiag::SetProfileTag(drawn > 3300 ? 2 : 0);
    }
    CheckOneOffs(); // DIAG-GT7-008
#ifdef SHADGT_DIAGNOSTICS
    CheckRaceMissing(); // PERF-GTS-493 (diagnostics builds only)
#endif
    // The game's render target there (its layout from the CB registers may differ in details
    // from the video out description), else an image of the display layout.
    // Merge (shadGT): GT7 looks its display up by its exact size, and shows the corner of a larger
    // PS4 Pro surface its own way (NEO-GT7-006/009 below); GT Sport takes a larger picture of the
    // same pitch and crops it (CropDisplay).
    const bool gt7_display = Common::IsGt7();
    Native::ImageEntry* entry =
        registry->FindExisting(info.guest_address, [&](const Native::ImageEntry& candidate) {
            if (gt7_display) {
                return !candidate.from_cpu && !candidate.info.props.is_depth &&
                       ((candidate.info.size.width == info.size.width &&
                         candidate.info.size.height == info.size.height) ||
                        (native_panel && candidate.info.size.width == native_panel &&
                         candidate.info.size.height == native_rows &&
                         candidate.info.pitch == info.pitch)) &&
                       candidate.info.num_bits == info.num_bits;
            }
            return !candidate.from_cpu && !candidate.info.props.is_depth &&
                   candidate.info.size.width >= info.size.width &&
                   candidate.info.size.height >= info.size.height &&
                   candidate.info.num_bits == info.num_bits && candidate.info.pitch == info.pitch &&
                   candidate.info.num_samples == 1 && candidate.info.resources.levels == 1 &&
                   candidate.info.resources.layers == 1;
        }, native_panel != 0); // A flip address can hold either logical size. Show its latest draw.
    // NEO-GT7-006: in the PS4 Pro mode GT7 draws its 3200x1800 picture into the top left corner of
    // a 3840x2160 surface, registered as 3200x1800 with a pitch of 3840: the display shows that
    // corner, copied below into an image of the display's size each frame. A lookup by the
    // registered size found nothing and showed guest memory the GPU never wrote: a black screen.
    // SHADGT_NEO_DISPLAY_CROP=0: as before.
    static const bool neo_display_crop = [] {
        const char* env = std::getenv("SHADGT_NEO_DISPLAY_CROP");
        return Common::IsGt7() && Libraries::Kernel::sceKernelIsNeoMode() != 0 &&
               !(env && env[0] == '0');
    }();
    Native::ImageEntry* corner_of = nullptr;
    if (neo_display_crop) {
        corner_of =
            registry->FindExisting(info.guest_address, [&](const Native::ImageEntry& candidate) {
                return !candidate.from_cpu && !candidate.info.props.is_depth && candidate.image &&
                       candidate.info.num_bits == info.num_bits &&
                       candidate.info.num_samples == 1 &&
                       candidate.info.size.width >= info.size.width &&
                       candidate.info.size.height >= info.size.height &&
                       (candidate.info.size.width > info.size.width ||
                        candidate.info.size.height > info.size.height);
            });
        // NEO-GT7-009: an image of the display's size at the address (the copy's destination
        // below, a render target since the first copy) is shown as it is only when it holds a
        // newer picture than the larger one. Looked up only when none existed, the corner was
        // copied until that destination was in use again; then the last copied frame stayed on
        // screen: the race ran behind the frozen loading screen. Write versions share one clock.
        if (corner_of && entry &&
            entry->write_version.load(std::memory_order_relaxed) >=
                corner_of->write_version.load(std::memory_order_relaxed)) {
            corner_of = nullptr;
        }
    }
    if (!entry) {
#ifdef SHADGT_DIAGNOSTICS // PERF-SGT-356: diagnostics builds only
        static std::atomic<u32> logged{};
        if (!corner_of && Sample(logged)) {
            LOG_WARNING(Render_Vulkan,
                        "NAT-103: nothing drew the display buffer {:#x} ({}x{}, {} bits) yet",
                        info.guest_address, info.size.width, info.size.height, info.num_bits);
        }
#endif
        entry = registry->Find(info, true, frame);
    }
    if (!entry || !entry->image) {
        return std::nullopt;
    }
    if (entry == corner_of) {
        corner_of = nullptr;
    }
    // An uncropped display returns the original entry without the crop path's
    // admission step. Refresh a dirty CPU-backed display before presentation too.
    ApplyRewrite(*entry);
    // (FEAT-GT7-204 (F04): a title frame's screen is the whole display, not the menus' panel in it.)
    const bool narrow_flip = native_panel &&
                             ((entry->info.size.width == native_panel &&
                               entry->info.size.height == native_rows) ||
                              (finished_wide_menu && !finished_title));
    const auto* source = CropDisplay(*entry, {narrow_flip ? native_panel : info.size.width,
                                             narrow_flip ? native_rows : info.size.height});
    if (!source) {
        return std::nullopt;
    }
    VideoCore::ImageViewInfo view_info{};
    view_info.format = view_format;
    view_info.mapping.a = AmdGpu::CompSwizzle::One; // as the presenter: no alpha blending
    const vk::ImageView view = View(*source, view_info, ViewUse::Sampled);
    if (!view) {
        return std::nullopt;
    }
    // A display buffer nothing drew into yet starts in the general layout too.
    if (device->PendingImageInit() || registry->HasPendingUploads()) {
        Begin();
        PrepareImages();
    }
    if (corner_of) { // NEO-GT7-006 (GT7 only: source is entry there)
        Begin();
        GlobalBarrier();
        const vk::ImageSubresourceLayers layer{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        Ctx().stream.cmd.copyImage(vk::Image{Handle<VkImage_T>(corner_of->image->NativeHandle())},
                             vk::ImageLayout::eGeneral,
                             vk::Image{Handle<VkImage_T>(entry->image->NativeHandle())},
                             vk::ImageLayout::eGeneral,
                             vk::ImageCopy{.srcSubresource = layer,
                                           .dstSubresource = layer,
                                           .extent = {info.size.width, info.size.height, 1}});
        GlobalBarrier();
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 3) {
            LOG_WARNING(Render_Vulkan,
                        "NEO-GT7-006: display {:#x} shows the {}x{} corner of the {}x{} picture "
                        "drawn there ({} into {})",
                        info.guest_address, info.size.width, info.size.height,
                        corner_of->info.size.width, corner_of->info.size.height,
                        vk::to_string(corner_of->info.pixel_format),
                        vk::to_string(entry->info.pixel_format));
        }
    }
    ProbeDisplay(*source); // FIX-175 (diagnosis)
    if (capture_frame != ~u64{0} && capture_frame + 1 == frame) {
        CaptureImage(*source, capture_frame, "display"); // DIAG-212 (diagnosis)
    }
    WriteCaptures();      // DIAG-212 (diagnosis)
    StripFrameEnd();      // DIAG-173 (diagnosis)
    ReadDispatchProbes(); // DIAG-175 (diagnosis)
    ReadRefreshProbes();  // DIAG-179 (diagnosis)
    ReadRegionCompares(); // DIAG-211 (diagnosis)
    CheckStaleFlats();    // DIAG-237 (diagnosis)
    ProbeVolume();        // DIAG-180 (diagnosis)
    CheckSmallTextures(); // DIAG-182 (diagnosis)
    ReportProgramTextures(); // DIAG-184 (diagnosis)
    WatchHistoryRanges();    // DIAG-187 (diagnosis)
    // DIAG-174 (diagnosis, SHADGT_NATIVE_REUPLOAD=1): every texture the last frames used, not
    // made of targets, is uploaded from guest memory again before its next use (=2: only those
    // from 0x200000000 to 0x208000000, GT7's per-frame memory).
    static const int reupload = [] {
        const char* env = std::getenv("SHADGT_NATIVE_REUPLOAD");
        return env && *env ? std::atoi(env) : 0;
    }();
    if (reupload) {
        const VAddr lo = reupload == 2 ? 0x200000000 : 0;
        const VAddr hi = reupload == 2 ? 0x208000000 : ~VAddr{0};
        registry->ForEachOverlapping(lo, hi, [&](Native::ImageEntry& texture) {
            if (!texture.from_cpu || texture.info.guest_address < lo ||
                texture.last_use.load(std::memory_order_relaxed) + 2 < frame) {
                return;
            }
            {
                std::scoped_lock lock{texture.sources_mutex};
                if (!texture.sources.empty()) {
                    return;
                }
            }
            registry->RequestUpload(texture);
        });
    }
    if (!draw_probes.empty() || probe_frame != 0) {
        LOG_WARNING(Render_Vulkan, "DIAG-170: frame {} shows {:#x}", frame - 1,
                    info.guest_address);
        ReadDrawProbes();
    }
    Splice();
    Display display{vk::Image{Handle<VkImage_T>(source->image->NativeHandle())}, view,
                    source->info.size.width, source->info.size.height};
    display.center_menu = native_panel ? (narrow_flip || finished_title) : finished_wide_menu;
    display.picture_format = source->info.pixel_format;
    r.scheduler.EndRendering(); // WIDE-042: TakeFrame may blit
#ifndef NDEBUG
    // FIX-SGT-315: the bytes as the display's view reads them. An A8R8G8B8 display buffer is
    // drawn into an R8G8B8A8 picture and shown through a B8G8R8A8 view (GetFrameViewFormat):
    // read with the picture's own format, game-only screenshots (F1, F8, "shot") had red and blue
    // swapped.
    display.capture_format = r.instance.GetSupportedFormat(
        view_format, vk::FormatFeatureFlags2{source->backend_features});
    display.capture_transfer_src =
        bool(source->image->Desc().usage & Native::Rhi::ImageUsageTransferSrc);
#endif
    // PERF-GT7-388: asked first: the command buffer itself is only there once the command thread caught up.
    if (const auto shown = !UiHires::Enabled() ? decltype(UiHires::TakeFrame(r.instance, {}, 0, {}, {}, {})){} :
            UiHires::TakeFrame(r.instance, r.scheduler.DirectCommandBuffer(), info.guest_address,
                               {display.width, display.height}, output_size, view_format,
                               display.image, vk::ImageLayout::eGeneral)) {
        display.output_view = shown->view;
        display.ui_layer = shown->ui;
        display.output_size = shown->size;
        display.dlss_scaled = shown->dlss;
        display.side_x0 = shown->side_x0;
        display.side_x1 = shown->side_x1;
    }
    if (!fsr_display_backend.empty()) {
        static u32 fsr_present_logged{};
        if (fsr_present_logged++ < 16)
            LOG_INFO(Render_Vulkan, "NATIVE-FSR: present clock {} reconstruction clock {} buffer {:#x} reconstructed buffer {:#x}",
                frame, fsr_display_frame, entry->info.guest_address, fsr_display_address);
    }
    if (fsr_display_frame + 1 == frame && fsr_display_address == entry->info.guest_address)
        display.upscaler = fsr_display_backend;
    // GT7-UW: the HUD drawn into this display in the frame just finished (frame counted it).
    if (HudSplitOn()) {
        const auto it = hud_layers.find(info.guest_address);
        // FEAT-GT7-204 (F06): not a HUD that lies under a later scene draw of that frame (see above).
        bool hud_under_scene = false;
        if (it != hud_layers.end() && it->second.clear_pending) {
            const auto over = g_gt7_scene_over.find(info.guest_address);
            hud_under_scene = over != g_gt7_scene_over.end() && over->second + 1 == frame;
        }
        if (it != hud_layers.end() && it->second.black && it->second.white &&
            it->second.hud_frame + 1 == frame && !hud_under_scene) {
            VideoCore::ImageViewInfo hud_view{};
            hud_view.format = view_format;
            display.hud_black = View(*it->second.black, hud_view, ViewUse::Sampled);
            display.hud_white = View(*it->second.white, hud_view, ViewUse::Sampled);
            display.temporal_images[0] = it->second.black;
            display.temporal_images[1] = it->second.white;
            if (it->second.map_frame + 1 == frame && it->second.map_coefficients[0] &&
                it->second.map_coefficients[1]) {
                for (size_t map = 0; map < it->second.map_count; ++map) {
                    const auto& rect = it->second.map_rects[map];
                    display.hud_map_rects[map] = {u32(rect.offset.x), u32(rect.offset.y),
                                                   rect.extent.width, rect.extent.height};
                    for (size_t i = 2 * map; i < 2 * map + 2; ++i) {
                        display.hud_map_coefficients[i] =
                            View(*it->second.map_coefficients[i], hud_view, ViewUse::Sampled);
                        display.temporal_images[4 + i] = it->second.map_coefficients[i];
                    }
                }
            }
            display.hud_race = it->second.race_frame + 1 == frame;
            display.pause_backdrop = it->second.pause_backdrop_frame + 1 == frame;
            // FIX-GT7-861: the recorder reserves the final pair only after the
            // last race map. Keep its views alive through NoteTemporalRead.
            if (display.pause_backdrop && it->second.dialog_frame + 1 == frame) {
                // A blur can precede the first visible dialog by a frame.
                // The underlying pause HUD is already complete in that case.
                display.pause_backdrop = false;
            }
            if (it->second.dialog_frame + 1 == frame && !it->second.dialog_clear_pending) {
                constexpr size_t first = Shader::Gt7Map::MaxPlanes - 2;
                for (size_t i = 0; i < 2; ++i) {
                    const auto& image = it->second.dialog[i];
                    display.hud_map_coefficients[first + i] = View(*image, hud_view, ViewUse::Sampled);
                    display.temporal_images[4 + first + i] = image;
                }
                display.pause_overlay = display.hud_map_coefficients[first] &&
                                        display.hud_map_coefficients[first + 1];
            }
        }
    }
    // DLSS-GT7-001: a result no draw came to replace stays the game's.
    temporal.pending_color = nullptr;
    temporal.pending_out = nullptr;
    if (temporal.swapped_out) {
        TemporalSwapOut(); // no tone mapping came: the result goes back as it was
    }
    // FIX-SGT-186: the temporal pass is matched against the picture shown, not the surface
    // it is cut from. In the PS4 Pro mode on a 1080p TV GT7 draws its display into a 3840x2160
    // surface and shows its 1920x1080 top left corner (CropDisplay, NEO-GT7-006), the size of
    // the race's temporal pass and of its depth and motion vectors; checked against the surface,
    // temporal DLSS gave up after 8 frames and ran on single frames for the whole run.
    const auto& shown_size = source->info.size;
    // DLSS-GT7-001: a frame left as the game drew it is shown from the prototype's own display
    // picture (the tone-mapped un-resolved scene), with the HUD pictures laid over it as in a
    // race. Without that picture the game's display is shown as it is, HUD and all.
    const bool mirror_frame =
        temporal.mirror_frame != ~u64{0} && temporal.mirror_frame + 1 == frame;
    bool raw_shown = false;
    if (mirror_frame && temporal.raw_display && temporal.raw_frame + 1 == frame &&
        temporal.raw_address == entry->info.guest_address &&
        temporal.raw_display->info.size.width == shown_size.width &&
        temporal.raw_display->info.size.height == shown_size.height) {
        if (const vk::ImageView raw = View(*temporal.raw_display, view_info, ViewUse::Sampled)) {
            display.image =
                vk::Image{Handle<VkImage_T>(temporal.raw_display->image->NativeHandle())};
            display.temporal_images[2] = temporal.raw_display;
            display.view = raw;
            raw_shown = true;
        }
    }
    if (mirror_frame && !raw_shown) {
        display.hud_black = vk::ImageView{};
        display.hud_white = vk::ImageView{};
        display.hud_map_coefficients = {};
        display.pause_overlay = false;
    }
    // DLSS-GT7-001: a pass whose result is not the shown picture's size (a picture scaled before
    // it is shown; the PS4 Pro's crop is compared as shown, FIX-SGT-186) cannot give DLSS its
    // inputs, and
    // its replaced result would reach DLSS un-resolved as a single frame: after a few such frames
    // in a row the pass is left to the game for the run.
    if (temporal.frame + 1 == frame && temporal.result && !temporal.size_refused) {
        const bool same_size = temporal.result->info.size.width == shown_size.width &&
                               temporal.result->info.size.height == shown_size.height;
        temporal.size_mismatches = same_size ? 0 : temporal.size_mismatches + 1;
        if (temporal.size_mismatches >= 8) {
            temporal.size_refused = true;
            LOG_WARNING(Render_Vulkan,
                        "DLSS-GT7-001: the temporal pass's result is {}x{}, the display {}x{}: "
                        "left to the game for this run (classic DLSS)",
                        temporal.result->info.size.width, temporal.result->info.size.height,
                        shown_size.width, shown_size.height);
        }
    }
    // DLSS-GT7-001: the depth and motion vectors of the frame just finished, when it had the
    // game's temporal pass, its result was replaced (or drawn beside) and they are the display's
    // size.
    const bool replaced =
        temporal.replaced_frame != ~u64{0} && temporal.replaced_frame + 1 == frame;
    if (Gt7TemporalActive() && (!mirror_frame || raw_shown) &&
        (replaced || raw_shown) && temporal.frame + 1 == frame && temporal.depth &&
        temporal.motion && temporal.depth->info.size.width == shown_size.width &&
        temporal.depth->info.size.height == shown_size.height) {
        VideoCore::ImageViewInfo depth_info{};
        depth_info.format = vk::Format::eR32Sfloat;
        VideoCore::ImageViewInfo motion_info{};
        motion_info.format = vk::Format::eR16G16Sfloat;
        RytyUpscale::TemporalInputs inputs{};
        inputs.depth = vk::Image{Handle<VkImage_T>(temporal.depth->image->NativeHandle())};
        inputs.depth_view = View(*temporal.depth, depth_info, ViewUse::Sampled);
        inputs.depth_format = static_cast<vk::Format>(temporal.depth->image->Desc().format);
        inputs.motion = vk::Image{Handle<VkImage_T>(temporal.motion->image->NativeHandle())};
        inputs.motion_view = View(*temporal.motion, motion_info, ViewUse::Sampled);
        inputs.motion_format = static_cast<vk::Format>(temporal.motion->image->Desc().format);
        inputs.size = vk::Extent2D{shown_size.width, shown_size.height};
        inputs.jitter[0] = temporal.jitter[0];
        inputs.jitter[1] = temporal.jitter[1];
        inputs.mvec_scale[0] = temporal.mvec_scale[0];
        inputs.mvec_scale[1] = temporal.mvec_scale[1];
        inputs.reset = temporal.reset;
        // A menu frame whose interface went through DLSS: the display before its interface,
        // seen through the display's own view (same channel order as what DLSS gets).
        const auto& ui_scene = temporal.ui_scene[temporal.ui_scene_slot];
        if (ui_scene && temporal.ui_scene_frame + 1 == frame &&
            temporal.ui_scene_address == entry->info.guest_address &&
            ui_scene->info.size.width == shown_size.width &&
            ui_scene->info.size.height == shown_size.height &&
            RytyUpscale::TemporalUiMask().load(std::memory_order_relaxed)) {
            inputs.ui_scene_view = View(*ui_scene, view_info, ViewUse::Sampled);
            display.temporal_images[3] = ui_scene;
        }
        if (inputs.depth_view && inputs.motion_view) {
            display.temporal = inputs;
        }
    }
    VerifyMirrors(); // FIX-176 (diagnosis)
    {
        LeanTimer lean_timer{&Native::DrawTicks::evictions, Native::MemoLeanEvictTicks}; // PERF-SGT-472
        EvictImages(); // (the display picture was just used: it stays)
    }
    ReleaseUnusedWatches();
    return display;
}

} // namespace Vulkan
