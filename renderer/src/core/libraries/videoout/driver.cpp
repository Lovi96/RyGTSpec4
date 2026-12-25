// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/assert.h"
#include "common/debug.h"
#include "common/game_title.h"
#include "common/guest_clock.h"
#include "common/thread.h"
#include "common/perf_monitor.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/time.h"
#include "common/nvtx.h"
#include "core/libraries/videoout/driver.h"
#include "core/libraries/videoout/fps_lock.h"
#include "core/libraries/videoout/videoout_error.h"
#include "imgui/renderer/imgui_core.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "ryty_gpu/ryty_diag.h"
#include "ryty_gpu/ryty_vr_times.h"
#ifdef RYTY_GPU
#include "ryty_gpu/gt7_race_rate.h"
#include "ryty_gpu/ryty_pro_mode.h"
#include "ryty_gpu/ryty_vr.h"
#endif

extern std::unique_ptr<Vulkan::Presenter> presenter;
extern std::unique_ptr<AmdGpu::Liverpool> liverpool;
#ifdef RYTY_GPU
namespace Vulkan { bool NativeModeRequested(); void NoteHeldLabelAbFlip(); /* FIX-SGT-273 */ }
#endif

namespace Libraries::VideoOut {

constexpr static bool Is32BppPixelFormat(PixelFormat format) {
    switch (format) {
    case PixelFormat::A8R8G8B8Srgb:
    case PixelFormat::A8B8G8R8Srgb:
    case PixelFormat::A2R10G10B10:
    case PixelFormat::A2R10G10B10Srgb:
    case PixelFormat::A2R10G10B10Bt2020Pq:
        return true;
    default:
        return false;
    }
}

constexpr u32 PixelFormatBpp(PixelFormat pixel_format) {
    switch (pixel_format) {
    case PixelFormat::A16R16G16B16Float:
        return 8;
    default:
        return 4;
    }
}

VideoOutDriver::VideoOutDriver(u32 width, u32 height) {
    Common::FrameQueueTrace::Initialize();
    main_port.resolution.full_width = width;
    main_port.resolution.full_height = height;
    main_port.resolution.pane_width = width;
    main_port.resolution.pane_height = height;
    present_thread = std::jthread([&](std::stop_token token) { PresentThread(token); });
}

VideoOutDriver::~VideoOutDriver() {
    {
        std::scoped_lock lock{mutex};
        present_thread.request_stop();
    }
    request_cv.notify_all();
    if (present_thread.joinable()) present_thread.join();
}

int VideoOutDriver::Open(const ServiceThreadParams* params) {
    std::scoped_lock lock{mutex};
    if (main_port.is_open) {
        return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
    }
    main_port.is_open = true;
    liverpool->SetVoPort(&main_port);
    return 1;
}

void VideoOutDriver::Close(s32 handle) {
    std::scoped_lock lock{mutex};

    main_port.flip_rate.store(0, std::memory_order_relaxed);
    main_port.prev_index = -1;

    // Clear port information
#ifdef RYTY_GPU
    for (std::size_t i = 0; i < main_port.buffer_slots.size(); ++i) {
        Vulkan::SetDisplaySlot(i, 0, {});
    }
#endif
    std::memset(main_port.buffer_labels.data(), 0, sizeof(main_port.buffer_labels));
    std::memset(main_port.groups.data(), 0, sizeof(main_port.groups));
    main_port.flip_status = FlipStatus{};

    // Re-initialize buffers
    std::memset(main_port.buffer_slots.data(), 0, sizeof(main_port.buffer_slots));
    for (auto& buffer : main_port.buffer_slots) {
        buffer.group_index = -1;
    }

    // Clear events
    for (auto event : main_port.flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.flip_events.clear();
    // FIX-GT7-271: driver mutex -> vblank mutex -> kernel queue. The clock never
    // takes the driver mutex, including when the port closes during a pause.
    std::scoped_lock vblank_lock{main_port.vblank_mutex};
    main_port.is_open = false;
    main_port.vblank_status = {};
    main_port.vblank_cv.notify_all();
    for (auto event : main_port.vblank_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.vblank_events.clear();
}

VideoOutPort* VideoOutDriver::GetPort(int handle) {
    if (handle != 1) [[unlikely]] {
        return nullptr;
    }
    return &main_port;
}

int VideoOutDriver::RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses,
                                    s32 bufferNum, const BufferAttribute* attribute) {
    const s32 group_index = port->FindFreeGroup();
    if (group_index >= MaxDisplayBufferGroups) {
        return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    }

    if (startIndex + bufferNum > MaxDisplayBuffers || startIndex > MaxDisplayBuffers ||
        bufferNum > MaxDisplayBuffers) {
        LOG_ERROR(Lib_VideoOut,
                  "Attempted to register too many buffers startIndex = {}, bufferNum = {}",
                  startIndex, bufferNum);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    const s32 end_index = startIndex + bufferNum;
    if (bufferNum > 0 &&
        std::any_of(port->buffer_slots.begin() + startIndex, port->buffer_slots.begin() + end_index,
                    [](auto& buffer) { return buffer.group_index != -1; })) {
        return ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "startIndex = {}, bufferNum = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             startIndex, bufferNum, GetPixelFormatString(attribute->pixel_format),
             attribute->aspect_ratio, static_cast<u32>(attribute->tiling_mode), attribute->width,
             attribute->height, attribute->pitch_in_pixel, attribute->option);

    auto& group = port->groups[group_index];
    std::memcpy(&group.attrib, attribute, sizeof(BufferAttribute));
    group.is_occupied = true;

    for (u32 i = 0; i < bufferNum; i++) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(addresses[i]);
        port->buffer_slots[startIndex + i] = VideoOutBuffer{
            .group_index = group_index,
            .address_left = address,
            .address_right = 0,
        };

        // Reset flip label also when registering buffer
        port->buffer_labels[startIndex + i] = 0;
        port->SignalVoLabel();

#ifdef RYTY_GPU
        Vulkan::SetDisplaySlot(startIndex + i, address, group.attrib);
#endif
        presenter->RegisterVideoOutSurface(group, address);
        LOG_INFO(Lib_VideoOut, "buffers[{}] = {:#x}", i + startIndex, address);
    }

    return group_index;
}

int VideoOutDriver::UnregisterBuffers(VideoOutPort* port, s32 attributeIndex) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    auto& group = port->groups[attributeIndex];
    group.is_occupied = false;

    for (std::size_t i = 0; i < port->buffer_slots.size(); ++i) {
        auto& buffer = port->buffer_slots[i];
        if (buffer.group_index != attributeIndex) {
            continue;
        }
#ifdef RYTY_GPU
        Vulkan::SetDisplaySlot(i, 0, {});
#endif
        buffer.group_index = -1;
    }

    return ORBIS_OK;
}

int VideoOutDriver::ChangeBufferAttribute(VideoOutPort* port, s32 attributeIndex,
                                          const BufferAttribute* attribute) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "attributeIndex = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             attributeIndex, GetPixelFormatString(attribute->pixel_format), attribute->aspect_ratio,
             static_cast<u32>(attribute->tiling_mode), attribute->width, attribute->height,
             attribute->pitch_in_pixel, attribute->option);

    std::unique_lock lock{port->port_mutex};
    std::memcpy(&port->groups[attributeIndex].attrib, attribute, sizeof(BufferAttribute));
#ifdef RYTY_GPU
    for (std::size_t i = 0; i < port->buffer_slots.size(); ++i) {
        const auto& buffer = port->buffer_slots[i];
        if (buffer.group_index == attributeIndex) {
            Vulkan::SetDisplaySlot(i, buffer.address_left, *attribute);
        }
    }
#endif
    return 0;
}

namespace {
// PERF-075: SHADGT_FPS_LOCK=<fps> (30 in run_gt7.cmd and Run-GTSportPerformance.ps1) paces
// flips evenly at that rate; GT Sport's races vary between 25 and 40 FPS, which shows as judder.
u32 FpsLock() {
    static const u32 fps_lock = [] {
        const char* env = std::getenv("SHADGT_FPS_LOCK");
        const u32 fps = env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0;
        if (fps != 0) {
            LOG_WARNING(Lib_VideoOut, "PERF-075: flips locked to at most {} per second", fps);
        }
        return fps;
    }();
    return fps_lock;
}

// The refreshes a second the game gets while a race is on the track: the headset's (FEAT-GT7-300) or at most
// those of SHADGT_RACE_RATE (FEAT-GT7-317, FEAT-GTS-536). 0: those of the settings.
u32 RaceRefreshRate() {
#ifdef RYTY_GPU
    const u32 headset = Vulkan::RytyVr::RaceRefreshRate();
    return headset ? headset : Gt7RaceRate::Refreshes();
#else
    return 0;
#endif
}
u32 RefreshRate() {
    const u32 race = RaceRefreshRate();
    return race ? race : EmulatorSettings.GetVblankFrequency();
}

// SHADGT_FPS_LOCK_AFTER=<seconds>: the lock starts that long after the first vblank or flip (a
// test can go through the menus at full rate first).
bool FpsLockActive() {
    static const auto lock_from = [] {
        const char* env = std::getenv("SHADGT_FPS_LOCK_AFTER");
        return std::chrono::steady_clock::now() +
               std::chrono::seconds(env ? std::strtoul(env, nullptr, 10) : 0);
    }();
    // FEAT-GT7-317: a race that takes more steps a second than the game's 60 is there to pass the lock.
    return FpsLock() != 0 && RaceRefreshRate() == 0 && std::chrono::steady_clock::now() >= lock_from;
}
} // namespace

// PERF-DIAG-002: flip pacing. Submit-to-flip latency, Present() time, and queued flips at each
// vblank, reported every 2 s.
#ifndef NDEBUG
namespace {
struct FlipStats {
    std::mutex mutex;
    std::chrono::steady_clock::time_point window{};
    u32 flips{}, vblanks{}, idle_vblanks{}, max_queue{}, early_flips{};
    double latency_ms{}, max_latency_ms{}, present_ms{}, max_present_ms{};
    u32 paced{}, pace_timeouts{}; // PERF-111
    double paced_ms{};
};
FlipStats g_flip_stats;

void ReportFlipStats() {
    auto& s = g_flip_stats;
    const auto now = std::chrono::steady_clock::now();
    if (s.window == std::chrono::steady_clock::time_point{}) {
        s.window = now;
        return;
    }
    if (now - s.window < std::chrono::seconds{2}) {
        return;
    }
    LOG_WARNING(Lib_VideoOut,
                "Flips in {:.1f} s: {} flips ({} between vblanks), {} vblanks ({} with no flip ready), max queued {}, "
                "submit-to-flip avg {:.2f} ms max {:.2f} ms, Present avg {:.2f} ms max {:.2f} ms; "
                "PERF-111: {} submits paced, avg wait {:.2f} ms, {} timeouts",
                std::chrono::duration<double>(now - s.window).count(), s.flips, s.early_flips, s.vblanks,
                s.idle_vblanks, s.max_queue, s.flips ? s.latency_ms / s.flips : 0.0,
                s.max_latency_ms, s.flips ? s.present_ms / s.flips : 0.0, s.max_present_ms,
                s.paced, s.paced ? s.paced_ms / s.paced : 0.0, s.pace_timeouts);
    s.flips = s.vblanks = s.idle_vblanks = s.max_queue = s.early_flips = 0;
    s.latency_ms = s.max_latency_ms = s.present_ms = s.max_present_ms = 0;
    s.paced = s.pace_timeouts = 0;
    s.paced_ms = 0;
    s.window = now;
}
} // namespace
#endif

void VideoOutDriver::Flip(const Request& req) {
#ifndef NDEBUG
    Common::FrameQueueTrace::Row trace{};
    trace.ticket = req.trace;
    if (trace.ticket.generation) {
        trace.flip_begin = Common::FrameQueueTrace::Now(trace.ticket);
        trace.ready_semaphore =
            reinterpret_cast<std::uintptr_t>(static_cast<VkSemaphore>(req.frame->ready_semaphore));
        trace.ready_tick = req.frame->ready_tick;
        trace.frame_id = req.frame->id;
    }
    Common::FrameQueueTrace::Scope trace_scope{trace.ticket.generation ? &trace : nullptr};
#endif
    // Update HDR status before presenting.
    if (!Common::IsGt7() || !presenter->IsHDRSupported()) {
        presenter->SetHDR(req.port->is_hdr); // GT Sport, and the SDR-only path
    } else if (req.index >= 0) {
        // Blank flips during GT7's display transaction do not carry a new encoding.
        // A real buffer must agree with the requested mode before selecting HDR10.
        const auto& slot = req.port->buffer_slots[req.index];
        if (slot.group_index >= 0) {
            const bool buffer_hdr = req.port->groups[slot.group_index].attrib.pixel_format ==
                                    PixelFormat::A2R10G10B10Bt2020Pq;
            presenter->SetHDR(buffer_hdr && req.port->is_hdr);
        } else {
            presenter->SetHDR(req.port->is_hdr);
        }
    }
    // FIX-193: the game learns of the flip once the GPU has drawn the frame.
#ifndef NDEBUG
    const auto wait_start = std::chrono::steady_clock::now(); // DIAG-GT7-007
#endif
    if (req.index != -1) {
        presenter->WaitFrameDrawn(req.frame);
    }

    // Present the frame.
#ifndef NDEBUG
    const auto present_start = std::chrono::steady_clock::now();
    Common::Nvtx::Mark("flip"); // DIAG-056
#endif
    {
        Common::Nvtx::Scope nvtx{"present"};
        presenter->Present(req.frame, false, true, req.anti_lag_frame);
    }
    #ifndef NDEBUG
    {
        const auto now = std::chrono::steady_clock::now();
        RyDiag::Timeline('P', RyDiag::Seconds(req.submitted), RyDiag::Seconds(wait_start),
                         RyDiag::Seconds(present_start), RyDiag::Seconds(now),
                         u64(u32(req.index))); // DIAG-GT7-007
        std::scoped_lock lk{g_flip_stats.mutex};
        auto& st = g_flip_stats;
        const double present_ms =
            std::chrono::duration<double, std::milli>(now - present_start).count();
        const double latency_ms =
            std::chrono::duration<double, std::milli>(now - req.submitted).count();
        ++st.flips;
        st.present_ms += present_ms;
        st.max_present_ms = std::max(st.max_present_ms, present_ms);
        st.latency_ms += latency_ms;
        st.max_latency_ms = std::max(st.max_latency_ms, latency_ms);
    }

    if (trace.ticket.generation) {
        auto& work = Common::GetWorkCounters();
        trace.draws = work.draws.load(std::memory_order_relaxed);
        trace.dispatches = work.dispatches.load(std::memory_order_relaxed);
        trace.shaders = work.shaders_compiled.load(std::memory_order_relaxed);
        trace.pipelines = work.pipelines_compiled.load(std::memory_order_relaxed);
        trace.uploads = work.uploads.load(std::memory_order_relaxed);
        trace.upload_bytes = work.upload_bytes.load(std::memory_order_relaxed);
        trace.protects = work.protects.load(std::memory_order_relaxed);
        trace.protect_bytes = work.protect_bytes.load(std::memory_order_relaxed);
        Common::FrameQueueTrace::Complete(trace);
    }
#endif
    RYVR_TIME('P', u64(u32(req.index)));
    // Update flip status.
    auto* port = req.port;
    {
        std::unique_lock lock{port->port_mutex};
        auto& flip_status = port->flip_status;
        flip_status.count++;
        flip_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
        flip_status.tsc = Libraries::Kernel::sceKernelReadTsc();
        flip_status.flip_arg = req.flip_arg;
        flip_status.current_buffer = req.index;
        if (req.eop) {
            --flip_status.gc_queue_num;
        }
        --flip_status.flip_pending_num;
    }
#ifdef RYTY_GPU
    Vulkan::NoteHeldLabelAbFlip(); // FIX-SGT-273: flips by arm with SHADGT_HELD_LABEL_FLUSH=2
#endif

    // Trigger flip events for the port.
    for (auto event : port->flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->TriggerEvent(
                static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                Kernel::OrbisKernelEvent::Filter::VideoOut,
                reinterpret_cast<void*>(static_cast<u64>(OrbisVideoOutInternalEventId::Flip) |
                                        (req.flip_arg << 16)));
        }
    }

    // Reset prev flip label
    if (port->prev_index != -1) {
        port->buffer_labels[port->prev_index] = 0;
        port->SignalVoLabel();
    }
    // save to prev buf index
    port->prev_index = req.index;

    if (req.eop) {
        // PERF-111: a submit-and-flip waiting for this frame to be shown goes on.
        if (eop_flips_in_flight.fetch_sub(1, std::memory_order_acq_rel) <= 0) {
            eop_flips_in_flight.store(0, std::memory_order_release);
        }
        std::scoped_lock lk{pace_mutex};
        pace_cv.notify_all();
    }
}

void VideoOutDriver::NoteEopFlipRequested() {
    eop_flips_in_flight.fetch_add(1, std::memory_order_acq_rel);
}

void VideoOutDriver::PaceFlipSubmit() {
    // Opt-in while untested: SHADGT_FPS_PACE=1.
    static const bool pace = [] {
        const char* env = std::getenv("SHADGT_FPS_PACE");
        return env && env[0] == '1';
    }();
    if (!pace || !FpsLockActive()) {
        return;
    }
    // The frame just submitted may stay in flight; the ones before it must be on screen. A flip
    // that does not come (frames held for a compile, a closed port) holds the game a few frames
    // at most.
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now();
#endif
    bool shown = true;
    {
        std::unique_lock lk{pace_mutex};
        shown = pace_cv.wait_for(lk, std::chrono::milliseconds(250), [this] {
            return eop_flips_in_flight.load(std::memory_order_acquire) <= 1;
        });
    }
#ifndef NDEBUG
    const double waited_ms = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - start)
                                 .count();
    std::scoped_lock lk{g_flip_stats.mutex};
    ++g_flip_stats.paced;
    g_flip_stats.paced_ms += waited_ms;
    if (!shown) {
        ++g_flip_stats.pace_timeouts;
    }
#else
    (void)shown;
#endif
}

void VideoOutDriver::DrawBlankFrame() {
    const auto empty_frame = presenter->PrepareBlankFrame(true);
    presenter->Present(empty_frame, false, false);
}

bool VideoOutDriver::DrawLastFrame() {
    const auto frame = presenter->PrepareLastFrame();
    if (frame != nullptr) {
        presenter->Present(frame, true);
        return true;
    }
    return false;
}

u64 VideoOutDriver::AntiLagInput() {
    return presenter->AntiLagInput();
}

bool VideoOutDriver::SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg,
                                bool is_eop, u64 anti_lag_frame) {
    RYVR_TIME('R', u64(u32(index)));
    auto trace = Common::FrameQueueTrace::Start();
    RyDiag::Mark(RyDiag::Zone::GameFlip, u64(index));
    RyDiag::Timeline('R', RyDiag::Seconds(std::chrono::steady_clock::now()), 0.0, 0.0, 0.0,
                     u64(u32(index)) | (u64(is_eop) << 32)); // DIAG-GT7-007
    {
        std::unique_lock lock{port->port_mutex};
        if (index != -1 && port->flip_status.flip_pending_num > 16) {
            LOG_ERROR(Lib_VideoOut, "Flip queue is full");
            return false;
        }

        if (is_eop) {
            ++port->flip_status.gc_queue_num;
        }
        ++port->flip_status.flip_pending_num; // integral GPU and CPU pending flips counter
        port->flip_status.submit_tsc = Libraries::Kernel::sceKernelReadTsc();
    }
    if (!is_eop) anti_lag_frame = presenter->AntiLagInput();

    if (!is_eop) {
        // Non EOP flips can arrive from any thread so ask GPU thread to perform them
        liverpool->SendCommand<false, true>( // PERF-SGT-484: a flip
            [=, this]() { SubmitFlipInternal(port, index, flip_arg, is_eop, trace, anti_lag_frame); });
    } else {
        SubmitFlipInternal(port, index, flip_arg, is_eop, trace, anti_lag_frame);
    }

    return true;
}

void VideoOutDriver::SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop,
                                        Common::FrameQueueTrace::Ticket trace, u64 anti_lag_frame) {
#ifndef NDEBUG
    if (trace.generation)
        Common::FrameQueueTrace::Prepare(trace);
#endif
    Vulkan::Frame* frame;
    if (index == -1) {
        frame = presenter->PrepareBlankFrame(false);
    } else {
        const auto& buffer = port->buffer_slots[index];
        ASSERT_MSG(buffer.group_index >= 0, "Trying to flip an unregistered buffer!");
        const auto& group = port->groups[buffer.group_index];
        frame = presenter->PrepareFrame(group, buffer.address_left);
    }

    {
        std::scoped_lock lock{mutex};
#ifndef NDEBUG
        if (trace.generation)
            Common::FrameQueueTrace::Enqueue(trace);
#endif
        requests.push({
            .frame = frame,
            .port = port,
            .flip_arg = flip_arg,
            .index = index,
            .eop = is_eop,
            .anti_lag_frame = anti_lag_frame,
            .trace = trace,
#ifndef NDEBUG
            .submitted = std::chrono::steady_clock::now(),
#endif
        });
        request_depth.store(static_cast<u32>(requests.size()), std::memory_order_release);
    }
#ifndef NDEBUG
    RyDiag::Timeline('Q', RyDiag::Seconds(std::chrono::steady_clock::now()), 0.0, 0.0, 0.0,
                     u64(u32(index)) | (u64(is_eop) << 32)); // DIAG-GT7-007
#endif
    request_cv.notify_one();
}

// FIX-GT7-139: bound catch-up after a host stall to six vblank periods on either clock.
static void LimitVblankCatchUp(std::chrono::steady_clock::time_point& deadline,
                               std::chrono::nanoseconds period) {
    static const bool limit = [] {
        const char* env = std::getenv("SHADGT_VBLANK_CATCHUP");
        return !(env && env[0] == '0');
    }();
    if (limit) {
        deadline = std::max(deadline, std::chrono::steady_clock::now() - period * 6);
    }
}

void VideoOutDriver::PresentThread(std::stop_token token) {
    u32 vblank_rate = RefreshRate();
    std::chrono::nanoseconds vblank_period(1000000000 / vblank_rate);
    // FAST-FLIP (ryGT): a frame finished between two vblanks is flipped at once instead of at
    // the next vblank, so a 25 ms frame shows after 25 ms rather than 33 ms (GT Sport's races
    // otherwise snap to 30 fps). Enqueue wakes the thread between four scheduled ticks per
    // vblank; the game's vblank events and status still come once per vblank.
    // The native renderer defaults to this path without FSR frame generation; an explicit
    // GPU.fast_flips setting or SHADGT_FAST_FLIPS overrides that default. The elapsed-time
    // limit still honors the guest flip rate and the configured FPS lock.
    // FIX-SGT-290: DLSS frame generation takes this path too. Held to the vblank, a game under
    // 60 FPS flipped 16.7, 16.7 then 33.3 ms apart, and DLSS-G spread its generated frames over
    // that uneven cadence (GT7 Tokyo replay at ~55 FPS: displayed-frame stdev 4.8 -> 2.6 ms,
    // p99 28.2 -> 15.4 ms).
    static const u32 ticks_per_vblank = [] {
        std::optional<bool> configured;
        bool native = false;
#ifdef RYTY_GPU
        configured = Ryty::ConfigBool("fast_flips");
        native = Vulkan::NativeModeRequested();
#endif
        const bool fsr_frame_generation =
            EmulatorSettings.IsFrameGenEnabled() && !EmulatorSettings.IsDlssgEnabled();
        const bool fast = FastFlipsEnabled(std::getenv("SHADGT_FAST_FLIPS"), configured, native,
                                           fsr_frame_generation);
        if (fast) {
            LOG_INFO(Lib_VideoOut, "FAST-FLIP: frames flip when ready, between vblanks");
        }
        return fast ? 4u : 1u;
    }();
    auto tick_period = vblank_period / ticks_per_vblank;
    u32 tick = 0;

    // FIX-GT7-271: FSR can block Present for two refreshes. GT7 still expects a guest
    // vblank every refresh. Keep the 30 fps race lock on the existing pacing path.
    // FIX-GT7-439: in a headset too: a flip waits here for the card (WaitFrameDrawn), and the refreshes that passed meanwhile
    // came late and two at once. The game counts such two as one, and its race then takes one step for both.
    // SHADGT_VR_OWN_VBLANK=0: as before.
    static const bool vr_clock = [] {
        const char* env = std::getenv("SHADGT_VR_OWN_VBLANK");
        return Common::IsGt7() && Vulkan::RytyVr::Requested() && !(env && env[0] == '0');
    }();
    // FEAT-GT7-317: a race with more steps a second needs its refreshes on time too.
#ifdef RYTY_GPU
    const bool race_rate = Gt7RaceRate::Installed();
#else
    constexpr bool race_rate = false;
#endif
    const bool independent = vr_clock || race_rate ||
                             (Common::IsGt7() && EmulatorSettings.IsFrameGenEnabled() &&
                              !EmulatorSettings.IsDlssgEnabled() &&
                              EmulatorSettings.GetVblankFrequency() == 60 &&
                              (FpsLock() == 0 || FpsLock() >= 60));
    // Local ownership stops and joins the clock before this thread returns, outside all locks.
    std::jthread guest_clock;
    if (independent) {
        guest_clock = std::jthread([this, vblank_period](std::stop_token stop) {
            VblankThread(stop, vblank_period);
        });
    }
    u64 present_vblank = 0;

    Common::SetCurrentThreadName("shadGT:PresentThread");
    Common::SetCurrentThreadRealtime(tick_period);

    using Clock = std::chrono::steady_clock;
    auto next_tick = Clock::now();
    auto last_flip_time = Clock::time_point{};
    const auto current_flip_rate = [&] {
        // PERF-075: SHADGT_FPS_LOCK, from SHADGT_FPS_LOCK_AFTER seconds on.
        if (const u32 limit = Vulkan::RytyVr::RacePictureLimit(); limit != 0) {
            return LockedFlipRate(main_port.flip_rate.load(std::memory_order_relaxed), limit, vblank_rate);
        }
        return LockedFlipRate(main_port.flip_rate.load(std::memory_order_relaxed),
                              FpsLockActive() && vblank_rate == EmulatorSettings.GetVblankFrequency()
                                  ? FpsLock()
                                  : 0,
                              vblank_rate);
    };
    const auto early_allowed = [&] {
        return ticks_per_vblank > 1 && !DebugState.IsGuestThreadsPaused() &&
               !Common::GuestClock::IsPaused();
    };
    // PERF-GTS-410 (SHADGT_FLIP_BUFFER_FRAMES=0, 1 or 2, default 1): the presenter keeps that many
    // frames queued behind the one it shows. Before PERF-GTS-406 it kept three by accident
    // (flips 17.2 ms apart against a game at 60), which hid every game stall shorter than the
    // queue at the cost of 58 fps and 51 ms from submit to flip; with 406 the queue stays at one
    // frame and every stall longer than a frame shows. With the target met, flips come a vblank
    // apart; above it 1 ms sooner (the queue drains); below it 0.5 ms later, so a game running
    // at 60 refills it in about half a second a frame. Implies PERF-GTS-406's timing.
    static const u32 buffer_frames = [] {
        const char* env = std::getenv("SHADGT_FLIP_BUFFER_FRAMES");
        const unsigned long value = env && *env ? std::strtoul(env, nullptr, 10) : 1;
        return static_cast<u32>(std::min<unsigned long>(value, 2));
    }();
    // PERF-GT7-358: a stereo race at the full rate has its own picture to spare (PERF-GT7-357), and a
    // game right at the headset's rate never fills this queue: the extra 0.5 ms held it under 90.
    // SHADGT_FLIP_BUFFER_FRAMES or SHADGT_FLIP_PACE_EXACT being set keeps the rules above.
    static const bool flip_rules_set =
        std::getenv("SHADGT_FLIP_BUFFER_FRAMES") || std::getenv("SHADGT_FLIP_PACE_EXACT");
    const auto vr_plain = [&] {
        return !flip_rules_set && Vulkan::RytyVr::RaceRefreshRate() != 0 &&
               Vulkan::RytyVr::RacePictureLimit() == 0;
    };
    // `depth`: the flips queued, the one to flip next included.
    const auto flip_interval = [&](u32 depth) -> std::chrono::nanoseconds {
        const int rate = current_flip_rate();
        // FEAT-GT7-317: a race with a rate of its own seldom has pictures to spare either.
        if (buffer_frames == 0 || vr_plain() || Gt7RaceRate::Refreshes() != 0) {
            return FastFlipInterval(vblank_period, rate);
        }
        const std::chrono::nanoseconds whole = vblank_period * (rate + 1);
        if (depth > buffer_frames + 1) {
            return whole - std::chrono::milliseconds{1};
        }
        return depth == buffer_frames + 1 ? whole : whole + std::chrono::microseconds{500};
    };
    const auto flip_allowed_at = [&] {
        return last_flip_time + flip_interval(request_depth.load(std::memory_order_acquire));
    };
    // PERF-GTS-406 (SHADGT_FLIP_PACE_EXACT=1): a frame that was waiting for its time counts from
    // that time, not from when its flip returned. Counting from the return adds the flip's own
    // duration and the late wake to every interval: with frames queued the flips came 17.2 ms
    // apart at Tokyo, so a game running at 60 filled the queue (3 frames, 51 ms from submit to
    // flip) and was then held at 58.
    static const bool pace_exact = [] {
        const char* env = std::getenv("SHADGT_FLIP_PACE_EXACT");
        return env && env[0] == '1' && env[1] == '\0';
    }();
    const auto flip_paced = [&](const Request& request) {
        // The request is taken off the queue already: count it in.
        const auto due = last_flip_time +
                         flip_interval(request_depth.load(std::memory_order_acquire) + 1);
        const auto began = Clock::now();
        Flip(request);
        if (!pace_exact && buffer_frames == 0 && !vr_plain()) {
            last_flip_time = Clock::now();
        } else if (began >= due && began - due <= std::chrono::milliseconds{2}) {
            last_flip_time = due;
        } else {
            last_flip_time = began;
        }
    };

    const auto receive_request = [this] -> Request {
        std::scoped_lock lk{mutex};
        if (!requests.empty()) {
            auto request = requests.front();
            requests.pop();
            request_depth.store(static_cast<u32>(requests.size()), std::memory_order_release);
#ifndef NDEBUG
            if (request.trace.generation)
                Common::FrameQueueTrace::Dequeue(request.trace);
#endif
            return request;
        }
        return {};
    };

    while (!token.stop_requested()) {
        auto now = Clock::now();
        if (now < next_tick) {
            if (early_allowed()) {
                std::unique_lock lock{mutex};
                if (requests.empty()) {
                    request_cv.wait_until(lock, next_tick,
                                          [&] { return token.stop_requested() || !requests.empty(); });
                } else if (const auto allowed = flip_allowed_at(); Clock::now() < allowed) {
                    request_cv.wait_until(lock, std::min(next_tick, allowed));
                }
                lock.unlock();
                if (token.stop_requested()) {
                    break;
                }
                now = Clock::now();
                if (now < next_tick && early_allowed()) {
                    if (now >= flip_allowed_at()) {
                        if (const auto request = receive_request()) {
#ifndef NDEBUG
                            {
                                std::scoped_lock stats_lock{g_flip_stats.mutex};
                                ++g_flip_stats.early_flips;
                            }
#endif
                            flip_paced(request);
                            FRAME_END;
                        }
                    }
                    continue; // early wakes do not advance the vblank deadline
                }
            }
            now = Clock::now();
            if (now < next_tick) {
                Common::AccurateSleep(next_tick - now, nullptr, false);
            }
        }
        if (token.stop_requested()) {
            break;
        }
        if (const u32 rate = RefreshRate(); rate != vblank_rate) {
            vblank_rate = rate;
            vblank_period = std::chrono::nanoseconds(1000000000 / rate);
            tick_period = vblank_period / ticks_per_vblank;
        }
        LimitVblankCatchUp(next_tick, vblank_period);
        const bool overdue = Clock::now() > next_tick;
        next_tick += tick_period;

        if (DebugState.IsGuestThreadsPaused()) {
            DrawLastFrame();
            continue;
        }
        if (Common::GuestClock::IsPaused()) {
            // FIX-044: no vblank passes while the guest clocks are held for a shader or
            // pipeline compile, as no time passes for the game. PERF-100: the last frame is
            // shown again, with the compile notice drawn over it (PERF-102: or the splash
            // screen, before the game's first frame).
            if (overdue) {
                // Before the game's first frame a blank frame, which shows the splash screen
                // and the precompile bar; after it the last frame (skipped while it is taken).
                // DIAG-126 (SHADGT_NO_LAST_FRAME=1): compile pauses after the first frame keep
                // what is on screen instead of showing the last frame again.
#ifndef NDEBUG
                static const bool no_last_frame = [] {
                    const char* env = std::getenv("SHADGT_NO_LAST_FRAME");
                    return env && env[0] == '1';
                }();
#else
                constexpr bool no_last_frame = false;
#endif
                if (!main_port.is_open || !presenter->HasLastFrame()) {
                    DrawBlankFrame();
                } else if (!no_last_frame) {
                    DrawLastFrame();
                }
            }
            continue;
        }

        // Check if it's time to take a request.
        const int flip_rate = current_flip_rate();
        const bool vblank_tick = tick++ % ticks_per_vblank == 0;
        if (!vblank_tick) {
            // FAST-FLIP: between vblanks, only a ready frame is flipped.
            if (Clock::now() >= flip_allowed_at()) {
                if (const auto request = receive_request()) {
#ifndef NDEBUG
                    {
                        std::scoped_lock lk{g_flip_stats.mutex};
                        ++g_flip_stats.early_flips;
                    }
#endif
                    flip_paced(request);
                    FRAME_END;
                }
            }
            continue;
        }
        // A blocked present can span multiple guest ticks. Keep flip eligibility
        // on the present schedule so a skipped tick cannot starve alternate flips.
        u64 count;
        if (independent) {
            count = present_vblank++;
        } else {
            std::scoped_lock lock{main_port.vblank_mutex};
            count = main_port.vblank_status.count;
        }
        if (count % (flip_rate + 1) == 0) {
#ifndef NDEBUG
            const auto tick_start = Clock::now();
            size_t queued_flips = 0; // DIAG-GT7-007
            {
                std::scoped_lock lk{mutex, g_flip_stats.mutex};
                ++g_flip_stats.vblanks;
                queued_flips = requests.size();
                g_flip_stats.max_queue =
                    std::max<u32>(g_flip_stats.max_queue, static_cast<u32>(requests.size()));
                if (requests.empty()) {
                    ++g_flip_stats.idle_vblanks;
                }
                ReportFlipStats();
            }
#endif
            const auto request = ticks_per_vblank == 1 || Clock::now() >= flip_allowed_at()
                                     ? receive_request() : Request{};
#ifndef NDEBUG
            RyDiag::Timeline('V', RyDiag::Seconds(tick_start), double(queued_flips), 0.0, 0.0,
                             request ? 1 : 0); // DIAG-GT7-007
#endif
            if (!request) {
                if (overdue) { // Dont draw too fast
                    if (!main_port.is_open) {
                        DrawBlankFrame();
                    } else if (ImGui::Core::MustKeepDrawing()) {
                        DrawLastFrame();
                    }
                }
            } else {
                flip_paced(request);
                FRAME_END;
            }
        }

        if (!independent) {
            DeliverVblank();
        }
    }
}

void VideoOutDriver::VblankThread(std::stop_token token, std::chrono::nanoseconds period) {
    Common::SetCurrentThreadName("shadGT:VblankThread");
    Common::SetCurrentThreadRealtime(period);
    using Clock = std::chrono::steady_clock;
    auto next = Clock::now();
    while (!token.stop_requested()) {
        if (const auto now = Clock::now(); now < next) {
            Common::AccurateSleep(next - now, nullptr, false);
        }
        if (token.stop_requested()) {
            break;
        }
#ifdef RYTY_GPU
        next = Gt7RaceRate::Refresh(next); // FEAT-GT7-317: a race's refresh waits for the next picture
#endif
        period = std::chrono::nanoseconds(1000000000 / RefreshRate());
        // Advance the deadline even when paused. Never replay paused time on resume.
        LimitVblankCatchUp(next, period);
#ifdef RYTY_GPU
        next += Vulkan::RytyVr::RaceTickShift(next); // DIAG-GT7-877: a race's steps against the headset's refreshes
#endif
        next += period;
        if (!DebugState.IsGuestThreadsPaused() && !Common::GuestClock::IsPaused()) {
            DeliverVblank();
        }
    }
}

void VideoOutDriver::DeliverVblank() {
    std::scoped_lock lock{main_port.vblank_mutex};
    auto& vblank_status = main_port.vblank_status;
    for (auto event : main_port.vblank_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->TriggerEvent(
                static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                Kernel::OrbisKernelEvent::Filter::VideoOut,
                reinterpret_cast<void*>(
                    static_cast<u64>(OrbisVideoOutInternalEventId::Vblank) |
                    (vblank_status.count << 16)));
        }
    }

    // Update vblank status
    vblank_status.count++;
    vblank_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
    vblank_status.tsc = Libraries::Kernel::sceKernelReadTsc();
    main_port.vblank_cv.notify_all();
}

} // namespace Libraries::VideoOut
