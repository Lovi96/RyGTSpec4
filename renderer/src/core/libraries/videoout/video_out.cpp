// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <optional>
#include <string_view>
#include "common/assert.h"
#include "common/elf_info.h"
#include "common/game_title.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/libraries/system/userservice.h"
#include "core/libraries/videoout/driver.h"
#include "core/libraries/videoout/video_out.h"
#include "core/libraries/videoout/videoout_error.h"
#include "core/platform.h"
#ifdef RYTY_GPU
#include "core/libraries/kernel/process.h"
#include "ryty_gpu/ryty_pro_mode.h"
#include "ryty_gpu/ryty_hdr_ui.h"
#endif
#include "ryty_gpu/ryty_diag.h"
#include "ryty_gpu/ryty_vr_times.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#ifdef RYTY_GPU
#include "common/ryty_param_sfo.h"
#include "core/file_format/psf.h"
#include "ryty_gpu/ryty_gt7_hdr_status.h"
#endif

extern std::unique_ptr<Vulkan::Presenter> presenter;

#ifdef RYTY_GPU
namespace Vulkan {
void RytyPrepareFrameTick(); // FEAT-SGT-389, ryty_game_patch.cpp
}
#endif

namespace Libraries::VideoOut {

static std::unique_ptr<VideoOutDriver> driver;

static bool GameSupportsHdr() {
    const auto& game_info = Common::ElfInfo::Instance();
#ifdef RYTY_GPU
    // The converted-title shim retains Sport's hardcoded attributes. Only query
    // the real title's HDR bit after the host has offered HDR; do not change Neo
    // or any other title attribute, or the SDR-only host path.
    if (presenter->IsHDRSupported()) {
        static const bool mounted = Common::RytyMountedMetadataEnabled();
        static const auto title_hdr = [&]() -> std::optional<bool> {
            PSF param_sfo;
            // FIX-GT7-146: GT7 only. Any other title with the HDR bit in its param.sfo (GT
            // Sport has HDR on a console) would be offered HDR10 with nothing of this path
            // tried on it.
            const auto path = mounted ? Common::RytyParamSfoPath()
                                      : game_info.GetGameFolder() / "sce_sys" / "param.sfo";
            const auto title_id = param_sfo.Open(path) ? param_sfo.GetString("TITLE_ID") : std::nullopt;
            // FEAT-GT7-315: the European edition too.
            if (title_id == "CUSA24769" || title_id == "CUSA24767") {
                if (const auto attributes = param_sfo.GetInteger("ATTRIBUTE")) {
                    Common::PSFAttributes game_attributes{};
                    game_attributes.raw = static_cast<u32>(*attributes);
                    return game_attributes.support_hdr.Value() != 0;
                }
            }
            return std::nullopt;
        }();
        // FIX-SGT-058: keep the existing capability fallback for other editions. Only the
        // verified title and its own HDR bit may enable its status compatibility hook.
        const bool supported = title_hdr.value_or(game_info.GetPSFAttributes().support_hdr.Value() != 0);
        RytySetGt7HdrStatusCompatibility(mounted ? title_hdr.value_or(false) : supported);
        return supported;
    }
#endif
#ifdef RYTY_GPU
    RytySetGt7HdrStatusCompatibility(false);
#endif
    return game_info.GetPSFAttributes().support_hdr.Value() != 0;
}

void PS4_SYSV_ABI sceVideoOutSetBufferAttribute(BufferAttribute* attribute, PixelFormat pixelFormat,
                                                u32 tilingMode, u32 aspectRatio, u32 width,
                                                u32 height, u32 pitchInPixel) {
    LOG_INFO(Lib_VideoOut,
             "pixelFormat = {}, tilingMode = {}, aspectRatio = {}, width = {}, height = {}, "
             "pitchInPixel = {}",
             GetPixelFormatString(pixelFormat), tilingMode, aspectRatio, width, height,
             pitchInPixel);

    std::memset(attribute, 0, sizeof(BufferAttribute));
    attribute->pixel_format = static_cast<PixelFormat>(pixelFormat);
    attribute->tiling_mode = static_cast<TilingMode>(tilingMode);
    attribute->aspect_ratio = aspectRatio;
    attribute->width = width;
    attribute->height = height;
    attribute->pitch_in_pixel = pitchInPixel;
    attribute->option = SCE_VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_NONE;
}

s32 PS4_SYSV_ABI sceVideoOutAddFlipEvent(Kernel::OrbisKernelEqueue eq, s32 handle, void* udata) {
    LOG_INFO(Lib_VideoOut, "handle = {}", handle);

    auto* port = driver->GetPort(handle);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    auto equeue = Kernel::GetEqueue(eq);
    if (equeue == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }

    Kernel::EqueueEvent event{};
    event.event.ident = static_cast<u64>(OrbisVideoOutInternalEventId::Flip);
    event.event.filter = Kernel::OrbisKernelEvent::Filter::VideoOut;
    event.event.flags = Kernel::OrbisKernelEvent::Flags::Add;
    event.event.udata = udata;
    event.event.fflags = 0;
    event.event.data = 0;
    event.data = port;
    equeue->AddEvent(event);

    port->flip_events.push_back(eq);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutDeleteFlipEvent(Kernel::OrbisKernelEqueue eq, s32 handle) {
    auto* port = driver->GetPort(handle);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    auto equeue = Kernel::GetEqueue(eq);
    if (equeue == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }
    equeue->RemoveEvent(handle, Kernel::OrbisKernelEvent::Filter::VideoOut);
    port->flip_events.erase(find(port->flip_events.begin(), port->flip_events.end(), eq));
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutAddVblankEvent(Kernel::OrbisKernelEqueue eq, s32 handle, void* udata) {
    LOG_INFO(Lib_VideoOut, "handle = {}", handle);

    auto* port = driver->GetPort(handle);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    std::scoped_lock lock{port->vblank_mutex};
    if (!port->is_open) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    auto equeue = Kernel::GetEqueue(eq);
    if (equeue == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }

    Kernel::EqueueEvent event{};
    event.event.ident = static_cast<u64>(OrbisVideoOutInternalEventId::Vblank);
    event.event.filter = Kernel::OrbisKernelEvent::Filter::VideoOut;
    event.event.flags = Kernel::OrbisKernelEvent::Flags::Add;
    event.event.udata = udata;
    event.event.fflags = 0;
    event.event.data = 0;
    event.data = port;
    // FIX-GT7-271: update the kernel event and its subscription as one operation.
    if (!equeue->AddEvent(event)) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }
    if (std::ranges::find(port->vblank_events, eq) == port->vblank_events.end()) {
        port->vblank_events.push_back(eq);
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutDeleteVblankEvent(Kernel::OrbisKernelEqueue eq, s32 handle) {
    auto* port = driver->GetPort(handle);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    std::scoped_lock lock{port->vblank_mutex};
    if (!port->is_open) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    auto equeue = Kernel::GetEqueue(eq);
    if (equeue == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }
    equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                        Kernel::OrbisKernelEvent::Filter::VideoOut);
    std::erase(port->vblank_events, eq);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutRegisterBuffers(s32 handle, s32 startIndex, void* const* addresses,
                                            s32 bufferNum, const BufferAttribute* attribute) {
    if (!addresses || !attribute) {
        LOG_ERROR(Lib_VideoOut, "Addresses are null");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }

    auto* port = driver->GetPort(handle);
    if (!port || !port->is_open) {
        LOG_ERROR(Lib_VideoOut, "Invalid handle = {}", handle);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

#ifdef RYTY_GPU
    if (Ryty::IsProMode(Ryty::GetProMode())) {
        LOG_INFO(Lib_VideoOut,
                 "PRO-EXPERIMENT: registering {} buffers at index {}, {}x{} pitch {}, format {:#x}, tiling {}",
                 bufferNum, startIndex, attribute->width, attribute->height,
                 attribute->pitch_in_pixel, static_cast<u32>(attribute->pixel_format),
                 static_cast<s32>(attribute->tiling_mode));
    }
#endif
#ifdef RYTY_GPU
    for (s32 i = 0; i < bufferNum; ++i) {
        Ryty::AddDisplayAddress(reinterpret_cast<u64>(addresses[i])); // HDR-UI
    }
#endif
    return driver->RegisterBuffers(port, startIndex, addresses, bufferNum, attribute);
}

s32 PS4_SYSV_ABI sceVideoOutSetFlipRate(s32 handle, s32 rate) {
    LOG_TRACE(Lib_VideoOut, "called");
    driver->GetPort(handle)->flip_rate.store(rate, std::memory_order_relaxed);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutIsFlipPending(s32 handle) {
    LOG_TRACE(Lib_VideoOut, "called");
    auto* port = driver->GetPort(handle);
    std::unique_lock lock{port->port_mutex};
    s32 pending = port->flip_status.flip_pending_num;
    return pending;
}

s32 PS4_SYSV_ABI sceVideoOutSubmitFlip(s32 handle, s32 bufferIndex, s32 flipMode, s64 flipArg) {
#ifdef RYTY_GPU
    Vulkan::RytyPrepareFrameTick(); // FEAT-SGT-389: the game's own thread, each frame
#endif
    auto* port = driver->GetPort(handle);
    if (!port) {
        LOG_ERROR(Lib_VideoOut, "Invalid handle = {}", handle);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    if (flipMode != 1) {
        // Games submit every frame with the same mode; report each distinct value only once.
        static std::atomic<u32> logged_modes{};
        const u32 mode_bit = flipMode >= 0 && flipMode < 32 ? 1u << flipMode : 0u;
        if (mode_bit == 0 || (logged_modes.fetch_or(mode_bit) & mode_bit) == 0) {
            LOG_WARNING(Lib_VideoOut, "flipmode = {}", flipMode);
        }
    }

    if (bufferIndex < -1 || bufferIndex > 15) {
        LOG_ERROR(Lib_VideoOut, "Invalid bufferIndex = {}", bufferIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_INDEX;
    }

    if (bufferIndex != -1 && port->buffer_slots[bufferIndex].group_index < 0) {
        LOG_ERROR(Lib_VideoOut, "Slot in bufferIndex = {} is not registered", bufferIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_INDEX;
    }

    LOG_DEBUG(Lib_VideoOut, "bufferIndex = {}, flipMode = {}, flipArg = {}", bufferIndex, flipMode,
              flipArg);

    if (!driver->SubmitFlip(port, bufferIndex, flipArg)) {
        LOG_ERROR(Lib_VideoOut, "Flip queue is full");
        return ORBIS_VIDEO_OUT_ERROR_FLIP_QUEUE_FULL;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutGetEventId(const Kernel::OrbisKernelEvent* ev) {
    if (ev == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    if (ev->filter != Kernel::OrbisKernelEvent::Filter::VideoOut) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT;
    }

    OrbisVideoOutInternalEventId internal_event_id =
        static_cast<OrbisVideoOutInternalEventId>(ev->ident);
    switch (internal_event_id) {
    case OrbisVideoOutInternalEventId::Flip:
        return static_cast<s32>(OrbisVideoOutEventId::Flip);
    case OrbisVideoOutInternalEventId::Vblank:
    case OrbisVideoOutInternalEventId::SysVblank:
        return static_cast<s32>(OrbisVideoOutEventId::Vblank);
    case OrbisVideoOutInternalEventId::PreVblankStart:
        return static_cast<s32>(OrbisVideoOutEventId::PreVblankStart);
    case OrbisVideoOutInternalEventId::SetMode:
        return static_cast<s32>(OrbisVideoOutEventId::SetMode);
    case OrbisVideoOutInternalEventId::Position:
        return static_cast<s32>(OrbisVideoOutEventId::Position);
    default: {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT;
    }
    }
}

s32 PS4_SYSV_ABI sceVideoOutGetEventData(const Kernel::OrbisKernelEvent* ev, s64* data) {
    if (ev == nullptr || data == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    if (ev->filter != Kernel::OrbisKernelEvent::Filter::VideoOut) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT;
    }

    auto event_data = ev->data >> 0x10;
    if (ev->ident != static_cast<s32>(OrbisVideoOutInternalEventId::Flip) || ev->data >= 0) {
        *data = event_data;
    } else {
        *data = event_data | 0xffff000000000000;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutGetEventCount(const Kernel::OrbisKernelEvent* ev) {
    if (ev == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    if (ev->filter != Kernel::OrbisKernelEvent::Filter::VideoOut) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT;
    }

    auto event_data = static_cast<OrbisVideoOutEventData>(ev->data);
    return event_data.count;
}

s32 PS4_SYSV_ABI sceVideoOutGetFlipStatus(s32 handle, FlipStatus* status) {
    if (!status) {
        LOG_ERROR(Lib_VideoOut, "Flip status is null");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }

    auto* port = driver->GetPort(handle);
    if (!port) {
        LOG_ERROR(Lib_VideoOut, "Invalid port handle = {}", handle);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    {
        std::unique_lock lock{port->port_mutex};
        *status = port->flip_status;
    }

    LOG_TRACE(Lib_VideoOut,
              "count = {}, processTime = {}, tsc = {}, submitTsc = {}, flipArg = {}, gcQueueNum = "
              "{}, flipPendingNum = {}, currentBuffer = {}",
              status->count, status->process_time, status->tsc, status->submit_tsc,
              status->flip_arg, status->gc_queue_num, status->flip_pending_num,
              status->current_buffer);

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutGetVblankStatus(int handle, SceVideoOutVblankStatus* status) {
    if (status == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }

    auto* port = driver->GetPort(handle);
    if (!port) {
        LOG_ERROR(Lib_VideoOut, "Invalid port handle = {}", handle);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    std::unique_lock lock{port->vblank_mutex};
    *status = port->vblank_status;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutGetResolutionStatus(s32 handle, SceVideoOutResolutionStatus* status) {
    LOG_INFO(Lib_VideoOut, "called");
    auto* port = driver->GetPort(handle);
    if (!port || !port->is_open) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    *status = port->resolution;
#ifdef RYTY_GPU
    if (Ryty::IsProMode(Ryty::GetProMode())) {
        LOG_INFO(Lib_VideoOut, "PRO-EXPERIMENT: game queried output {}x{}; pane {}x{}",
                 status->full_width, status->full_height, status->pane_width, status->pane_height);
    }
#endif
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutOpen(Libraries::UserService::OrbisUserServiceUserId userId, s32 busType,
                                 s32 index, const void* param) {
    LOG_INFO(Lib_VideoOut, "called");
    ASSERT(busType == SCE_VIDEO_OUT_BUS_TYPE_MAIN);

    if (index != 0) {
        LOG_ERROR(Lib_VideoOut, "Index != 0");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    auto* params = reinterpret_cast<const ServiceThreadParams*>(param);
    int handle = driver->Open(params);

    if (handle < 0) {
        LOG_ERROR(Lib_VideoOut, "All available handles are open");
        return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
    }

    return handle;
}

s32 PS4_SYSV_ABI sceVideoOutClose(s32 handle) {
    driver->Close(handle);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutUnregisterBuffers(s32 handle, s32 attributeIndex) {
    auto* port = driver->GetPort(handle);
    if (!port || !port->is_open) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    return driver->UnregisterBuffers(port, attributeIndex);
}

s32 PS4_SYSV_ABI sceVideoOutGetBufferLabelAddress(s32 handle, uintptr_t* label_addr) {
    if (label_addr == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    *label_addr = reinterpret_cast<uintptr_t>(port->buffer_labels.data());
    return 16;
}

s32 sceVideoOutSubmitEopFlip(s32 handle, u32 buf_id, u32 mode, s64 flip_arg, void** unk) {
    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    const u64 anti_lag_frame = driver->AntiLagInput();
    RYVR_TIME('E', buf_id);
    // DIAG-GT7-007: the game asks for a flip at the end of the command buffers it submits next.
    RyDiag::Timeline('E', RyDiag::Seconds(std::chrono::steady_clock::now()), 0.0, 0.0, 0.0, buf_id);

    Platform::IrqC::Instance()->RegisterOnce(
        Platform::InterruptId::GfxFlip, [=](Platform::InterruptId irq) {
            ASSERT_MSG(irq == Platform::InterruptId::GfxFlip, "An unexpected IRQ occured");
            ASSERT_MSG(port->buffer_labels[buf_id] == 1, "Out of order flip IRQ");
            const auto result = driver->SubmitFlip(port, buf_id, flip_arg, true, anti_lag_frame);
            ASSERT_MSG(result, "EOP flip submission failed");
        });
    driver->NoteEopFlipRequested(); // PERF-111

    return ORBIS_OK;
}

void PaceFlipSubmit() {
    driver->PaceFlipSubmit();
}

s32 PS4_SYSV_ABI sceVideoOutGetDeviceCapabilityInfo(
    s32 handle, SceVideoOutDeviceCapabilityInfo* pDeviceCapabilityInfo) {
    pDeviceCapabilityInfo->capability = 0;
    const bool hdr_available = presenter->IsHDRSupported();
    // PERF-SGT-025: logged when the answer changes, not at each query (GT7's job threads ask
    // about 500 times a second).
    static std::atomic<int> logged_hdr{-1};
    if (logged_hdr.exchange(int(hdr_available), std::memory_order_relaxed) != int(hdr_available)) {
        LOG_INFO(Lib_VideoOut, "HDR: capability query (swapchain HDR {}, game flag {})",
                 hdr_available, Common::ElfInfo::Instance().GetPSFAttributes().support_hdr.Value());
    }
#ifdef RYTY_GPU
    if (!hdr_available && Common::IsGt7()) {
        RytySetGt7HdrStatusCompatibility(false);
    }
#endif
    if (hdr_available) {
        // GT7: the real title's HDR bit (FIX-GT7-146).
        bool game_hdr = false;
        if (Common::IsGt7()) {
            game_hdr = GameSupportsHdr();
        } else {
            // ryGT: the converted GT Sport carries no PSF HDR attribute, but the game has HDR10
            // output; with HDR allowed (GPU.hdr_allowed) it is offered anyway.
            game_hdr = Common::ElfInfo::Instance().GetPSFAttributes().support_hdr;
#ifdef RYTY_GPU
            game_hdr = true;
#endif
        }
        if (game_hdr) {
            pDeviceCapabilityInfo->capability |= ORBIS_VIDEO_OUT_DEVICE_CAPABILITY_BT2020_PQ;
        }
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutWaitVblank(s32 handle) {
    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    std::unique_lock lock{port->vblank_mutex};
    const auto prev_counter = port->vblank_status.count;
    port->vblank_cv.wait(lock, [&] {
        return !port->is_open || prev_counter != port->vblank_status.count;
    });
    return port->is_open ? ORBIS_OK : ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
}

s32 PS4_SYSV_ABI sceVideoOutColorSettingsSetGamma(SceVideoOutColorSettings* settings, float gamma) {
    if (gamma < 0.1f || gamma > 2.0f) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    settings->gamma = gamma;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutAdjustColor(s32 handle, const SceVideoOutColorSettings* settings) {
    if (settings == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }

    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    presenter->GetPPSettingsRef().gamma = settings->gamma;
    return ORBIS_OK;
}

struct Mode {
    u32 size;
    u8 encoding;
    u8 range;
    u8 colorimetry;
    u8 depth;
    u64 refresh_rate;
    u64 resolution;
    u8 reserved[8];
};

void PS4_SYSV_ABI sceVideoOutModeSetAny_(Mode* mode, u32 size) {
    std::memset(mode, 0xff, size);
    mode->size = size;
}

s32 PS4_SYSV_ABI sceVideoOutConfigureOutputMode_(s32 handle, u32 reserved, const Mode* mode,
                                                 const void* options, u32 size_mode,
                                                 u32 size_options) {
    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    if (reserved != 0) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    LOG_INFO(Lib_VideoOut, "HDR: output mode colorimetry {} (swapchain HDR {})",
             static_cast<u32>(mode->colorimetry), presenter->IsHDRSupported());
    switch (mode->colorimetry) {
    case OrbisVideoOutColorimetry::Any:
        port->is_hdr = false;
#ifdef RYTY_GPU
        Ryty::g_hdr_output = false;
#endif
        break;
    case OrbisVideoOutColorimetry::Bt2020PQ:
#ifdef RYTY_GPU
        if (Common::IsGt7()) {
            // FIX-GT7-146: the real title's HDR bit. Ryty::g_hdr_output stays off: GT7's
            // interface is already PQ-encoded (FIX-GT7-143), GT Sport's HDR-UI layer is not
            // for it.
            if (GameSupportsHdr()) {
                port->is_hdr = true;
            }
        } else {
            // ryGT: see sceVideoOutGetDeviceCapabilityInfo
            port->is_hdr = presenter->IsHDRSupported();
            Ryty::g_hdr_output = port->is_hdr;
        }
#else
        if (GameSupportsHdr()) {
            port->is_hdr = true;
        }
#endif
        break;
    default:
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutSubmitChangeBufferAttribute(s32 handle, s32 attributeIndex,
                                                        const BufferAttribute* attribute) {
    auto* port = driver->GetPort(handle);
    if (!port || !port->is_open) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    return driver->ChangeBufferAttribute(port, attributeIndex, attribute);
}

s32 PS4_SYSV_ABI sceVideoOutSetWindowModeMargins(s32 handle, s32 top, s32 bottom) {
    LOG_ERROR(Lib_VideoOut, "(STUBBED) called top = {}, bottom = {}", top, bottom);
    return ORBIS_OK;
}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
#ifdef RYTY_GPU
    u32 port_width = EmulatorSettings.GetInternalScreenWidth();
    u32 port_height = EmulatorSettings.GetInternalScreenHeight();
    // NEO-GT7-001: in the PS4 Pro mode the port reports a 2160p TV, as a Pro on a 4K set does:
    // both games pick their 3200x1800 checkerboard picture from the TV height (GT7's video init
    // 0x1417a6ea0, GT Sport's 0x141c6de30: the same choice, and 3840x2160 display surfaces on a
    // Pro). The base mode keeps the configured port.
    // NEO-GT7-013: SHADGT_NEO_TV=1080 reports a 1080p TV instead, as a Pro on a 1080p set: both
    // draw 1920x1080 without the checkerboard; GT7 takes its third preset, GT7_PS4Pro_2K (60 fps
    // replays and photo mode, motion blur in the race; NEO-GT7-014 in ryty_game_patch.cpp).
    // NEO-GTS-505: one port for both games. GT7's Pro mode is its runtime's answer; GT Sport's
    // runtime has none, so the renderer decides it (ryty_pro_mode.h) and answers the game.
    if (Libraries::Kernel::sceKernelIsNeoMode()) {
        bool tv_1080;
        if (Common::IsGt7()) {
            const char* tv = std::getenv("SHADGT_NEO_TV");
            tv_1080 = tv && std::string_view{tv} == "1080";
        } else {
            tv_1080 = Ryty::GetProMode() == Ryty::ProMode::Neo1080;
        }
        port_width = tv_1080 ? 1920 : 3840;
        port_height = tv_1080 ? 1080 : 2160;
        LOG_WARNING(Lib_VideoOut, "{}: video port {}x{} (PS4 Pro on a {} TV)",
                    tv_1080 ? "NEO-GT7-013" : "NEO-GT7-001", port_width, port_height,
                    tv_1080 ? "1080p" : "2160p");
    }
    if (!Common::IsGt7()) {
        LIB_FUNCTION("WslcK1FQcGI", "libkernel", 1, "libkernel", Kernel::sceKernelIsNeoMode);
    }
    driver = std::make_unique<VideoOutDriver>(port_width, port_height);
#else
    driver = std::make_unique<VideoOutDriver>(EmulatorSettings.GetInternalScreenWidth(),
                                              EmulatorSettings.GetInternalScreenHeight());
#endif

    LIB_FUNCTION("SbU3dwp80lQ", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutGetFlipStatus);
    LIB_FUNCTION("U46NwOiJpys", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutSubmitFlip);
    LIB_FUNCTION("w3BY+tAEiQY", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutRegisterBuffers);
    LIB_FUNCTION("HXzjK9yI30k", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutAddFlipEvent);
    LIB_FUNCTION("Xru92wHJRmg", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutAddVblankEvent);
    LIB_FUNCTION("CBiu4mCE1DA", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutSetFlipRate);
    LIB_FUNCTION("i6-sR91Wt-4", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutSetBufferAttribute);
    LIB_FUNCTION("6kPnj51T62Y", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutGetResolutionStatus);
    LIB_FUNCTION("8XGijEoThE0", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutGetResolutionStatus); // sceVideoOutSysGetResolutionStatus
    LIB_FUNCTION("Ek+VR4lcJQI", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutAddVblankEvent); // sceVideoOutSysAddVblankEvent
    LIB_FUNCTION("Up36PTk687E", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutOpen);
    LIB_FUNCTION("zgXifHT9ErY", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutIsFlipPending);
    LIB_FUNCTION("N5KDtkIjjJ4", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutUnregisterBuffers);
    LIB_FUNCTION("OcQybQejHEY", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutGetBufferLabelAddress);
    LIB_FUNCTION("uquVH4-Du78", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutClose);
    LIB_FUNCTION("1FZBKy8HeNU", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutGetVblankStatus);
    LIB_FUNCTION("d1AjT2uZJn0", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutGetVblankStatus);
    LIB_FUNCTION("kGVLc3htQE8", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutGetDeviceCapabilityInfo);
    LIB_FUNCTION("j6RaAUlaLv0", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutWaitVblank);
    LIB_FUNCTION("U2JJtSqNKZI", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutGetEventId);
    LIB_FUNCTION("rWUTcKdkUzQ", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutGetEventData);
    LIB_FUNCTION("Mt4QHHkxkOc", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutGetEventCount);
    LIB_FUNCTION("DYhhWbJSeRg", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutColorSettingsSetGamma);
    LIB_FUNCTION("pv9CI5VC+R0", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutAdjustColor);
    LIB_FUNCTION("-Ozn0F1AFRg", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutDeleteFlipEvent);
    LIB_FUNCTION("oNOQn3knW6s", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutDeleteVblankEvent);
    LIB_FUNCTION("pjkDsgxli6c", "libSceVideoOut", 1, "libSceVideoOut", sceVideoOutModeSetAny_);
    LIB_FUNCTION("N1bEoJ4SRw4", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutConfigureOutputMode_);
    LIB_FUNCTION("MTxxrOCeSig", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutSetWindowModeMargins);
    LIB_FUNCTION("IOdgHlCGU-k", "libSceVideoOut", 1, "libSceVideoOut",
                 sceVideoOutSubmitChangeBufferAttribute);
}

} // namespace Libraries::VideoOut
