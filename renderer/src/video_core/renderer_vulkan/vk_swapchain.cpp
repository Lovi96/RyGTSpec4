// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <limits>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <fmt/format.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#endif
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#ifdef RYTY_GPU
#include "core/libraries/system/systemservice.h"
#ifdef _WIN32
#include "ryty_gpu/ryty_dlssg_options.h"
#include "ryty_gpu/streamline/sl.h"
#include "ryty_gpu/streamline/sl_dlss_g.h"
#include "ryty_gpu/streamline/sl_reflex.h"
#endif
#endif
#include "imgui/renderer/imgui_core.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/gpu_markers.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_lost_book.h" // FEAT-SGT-079 (free35): the stall book
#include "video_core/renderer_vulkan/vk_swapchain.h"

#ifdef _WIN32
#include <vulkan/vulkan_win32.h>
#endif

namespace Vulkan {

#if defined(_WIN32) && defined(RYTY_GPU)
namespace RytyFrameGen {
extern std::atomic<u64> g_shown_frames;
}
#endif

static std::atomic<bool> g_swapchain_hdr10{};
static std::atomic<bool> g_hybrid_hdr_active{};
#ifdef RYTY_GPU
static std::atomic<bool> g_hybrid_dlssg_active{};

bool IsHybridDlssGActive() {
    return g_hybrid_dlssg_active.load(std::memory_order_acquire);
}
#endif

bool IsHybridHdrBackendActive() {
    return g_hybrid_hdr_active.load(std::memory_order_acquire);
}

#include "video_core/renderer_vulkan/vk_hybrid_dlssg.inl"
#include "video_core/renderer_vulkan/vk_hybrid_hdr.inl"

// FIX-SGT-068: a presentation provider may impose a deadline on its internal image acquisition.
static bool RecoverSwapchainTimeout(vk::Result result, const char* operation) {
    if (result != vk::Result::eTimeout) {
        return false;
    }
    const char* setting = std::getenv("SHADGT_SWAPCHAIN_TIMEOUT_RECOVERY");
    if (setting && setting[0] == '0' && setting[1] == '\0') {
        return false;
    }
    LOG_WARNING(Render_Vulkan, "Swapchain {} timed out; recreating the swapchain", operation);
    return true;
}

// FIX-SGT-292: after a GPU reset (TDR) NVIDIA's driver may never return from the present call. Seen
// with DLSS frame generation on and RivaTuner hooked: the present thread waited forever inside it
// (sl.dlss_g, rtsshooks64, nvoglv64), never saw the lost device, and the game hung on its last
// picture until killed; the renderer's other threads then waited on its locks, so no device-lost
// path ran. In later runs the same thread hung in the presenter's own wait for a frame fence
// (PrepareLastFrame, no DLSS-G or overlay on the stack). There the driver reported nothing lost:
// Windows kept the adapter (a D3D11 device on it was not removed), the timelines read fine, and the
// waited fence stayed unsignaled for good, the work it stood for dropped by the reset.
// A watcher looks once a second at the calls marked with DeviceWaitWatch (acquire, present, the
// presenter's fence waits, the scheduler's GPU waits). When one has not returned for 5 s it checks
// the device (Windows' removed reason, the GPU timelines, the per-frame fences), and ends the game
// the way the other device-lost paths do (the log line and exit the launcher looks for) when:
// - a check says the device is lost, whatever the call; or
// - a wait for GPU work has not returned for 10 s of the watcher's own ticks
//   (SHADGT_GPU_WAIT_LIMIT): Windows stops any GPU job after about 2 s (TDR), so such a fence never
//   signals. Acquire and present wait for the window as well (minimized, Alt+Tab, a locked
//   screen), so a time alone never ends them; a debugger pause counts as one tick.
// FIX-SGT-481: the 10 s count from the submission. A thread may wait for work the recorder has yet
// to record and submit; when the recorder stood still for 12 s (GT7, building pipelines), that
// closed the game as a lost GPU. Such a wait still has the device checked after 5 s.
namespace {
// The watched calls in progress, one slot each: when it began (steady-clock ns; 0: free), what,
// and what it waits for.
struct WatchSlot {
    std::atomic<s64> since{0};
    std::atomic<const char*> name{""};
    std::atomic<WatchedWork> work{WatchedWork::Window};
};
std::array<WatchSlot, 8> g_watch_slots;
std::mutex g_probe_mutex;
std::vector<vk::Semaphore> g_probe_timelines; // the schedulers' GPU timelines
std::vector<vk::Fence> g_probe_fences;        // fences the presenter submits every frame

#ifdef _WIN32
// Windows' view of the adapter: a D3D11 device made at start on the Vulkan device's adapter
// (matched by LUID). After a GPU reset it reports DXGI_ERROR_DEVICE_RESET or _HUNG/_REMOVED.
struct OsDeviceProbe {
    ID3D11Device* device = nullptr;

    void Create(const Instance& instance) {
        const auto chain = instance.GetPhysicalDevice()
                               .getProperties2<vk::PhysicalDeviceProperties2,
                                               vk::PhysicalDeviceIDProperties>();
        const auto& ids = chain.get<vk::PhysicalDeviceIDProperties>();
        if (!ids.deviceLUIDValid) {
            return;
        }
        using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
        HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
        HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
        const auto create_factory =
            dxgi ? reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1"))
                 : nullptr;
        const auto create_device =
            d3d11 ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(
                        GetProcAddress(d3d11, "D3D11CreateDevice"))
                  : nullptr;
        IDXGIFactory1* factory = nullptr;
        if (!create_factory || !create_device ||
            FAILED(create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
            return;
        }
        IDXGIAdapter1* adapter = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
                std::memcmp(&desc.AdapterLuid, ids.deviceLUID.data(), sizeof(LUID)) == 0) {
                create_device(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                              D3D11_SDK_VERSION, &device, nullptr, nullptr);
                adapter->Release();
                break;
            }
            adapter->Release();
            adapter = nullptr;
        }
        factory->Release();
    }

    /// S_OK while the GPU is fine; E_FAIL when there is no probe.
    HRESULT RemovedReason() const {
        return device ? device->GetDeviceRemovedReason() : E_FAIL;
    }
};
#endif

s64 SteadyNanoseconds() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// The watched calls as they are now (since 0: a free slot).
std::array<WatchedCall, std::tuple_size_v<decltype(g_watch_slots)>> WatchedCalls() {
    std::array<WatchedCall, std::tuple_size_v<decltype(g_watch_slots)>> calls;
    for (std::size_t i = 0; i < calls.size(); ++i) {
        const WatchSlot& slot = g_watch_slots[i];
        calls[i].since = slot.since.load(std::memory_order_acquire);
        calls[i].name = slot.name.load(std::memory_order_acquire);
        calls[i].work = slot.work.load(std::memory_order_acquire);
        if (slot.since.load(std::memory_order_relaxed) != calls[i].since) {
            calls[i] = {}; // another call took the slot meanwhile: the next tick sees it
        }
    }
    return calls;
}

/// Seconds a wait for submitted GPU work may take before that work counts as lost (0: never).
s64 GpuWaitLimit() {
    const char* env = std::getenv("SHADGT_GPU_WAIT_LIMIT");
    if (!env || !*env) {
        return 10;
    }
    return std::max<s64>(0, std::strtoll(env, nullptr, 10));
}

void StartPresentWatchdog(const Instance& instance) {
    static std::once_flag started;
    std::call_once(started, [&instance] {
        std::thread([&instance] {
            Common::SetCurrentThreadName("shadGT:PresentWatchdog");
            const vk::Device device = instance.GetDevice();
bool os_check = false;
#ifdef _WIN32
            OsDeviceProbe os_probe;
            os_probe.Create(instance);
            os_check = os_probe.device != nullptr;
#endif
            const s64 limit = GpuWaitLimit();
            LOG_INFO(Render_Vulkan,
                     "FIX-SGT-292: present watchdog on (Windows device check {}, GPU waits end "
                     "the game after {})",
                     os_check ? "on" : "off",
                     limit > 0 ? fmt::format("{} s", limit) : std::string{"never"});
            s64 stalled = 0; // the stalled call's start time, while one is stalled
            u32 ticks = 0;   // the watchdog's own ticks during this stall (a debugger pause is one)
            LostWorkCheck lost_work{limit};
            while (true) {
                std::this_thread::sleep_for(std::chrono::seconds{1});
                const s64 now = SteadyNanoseconds();
                const auto calls = WatchedCalls();
                const bool work_lost = lost_work.Tick(calls, now);
                GpuMarkers::Tick(); // DIAG-SGT-473
                const auto [since, call, work] = OldestCall(calls, false);
                if (since == 0 || (now - since) < 5'000'000'000) {
                    continue;
                }
                if (since != stalled) {
                    stalled = since;
                    ticks = 0;
                }
                ++ticks;
                const s64 seconds = (now - since) / 1'000'000'000;
                bool lost = false;
                long os_reason = 0;
#ifdef _WIN32
                os_reason = static_cast<long>(os_probe.RemovedReason());
                lost = os_reason != S_OK && os_reason != E_FAIL;
#endif
                std::string vulkan;
                {
                    std::scoped_lock lk{g_probe_mutex};
                    for (const vk::Semaphore timeline : g_probe_timelines) {
                        auto [result, value] = device.getSemaphoreCounterValue(timeline);
                        lost |= result == vk::Result::eErrorDeviceLost;
                        vulkan += fmt::format(" timeline {} {}", vk::to_string(result), value);
                    }
                    for (const vk::Fence fence : g_probe_fences) {
                        const vk::Result result = device.getFenceStatus(fence);
                        lost |= result == vk::Result::eErrorDeviceLost;
                        vulkan += fmt::format(" fence {}", vk::to_string(result));
                    }
                }
                if (ticks <= 3 || ticks % 30 == 0 || lost || work_lost) {
                    LOG_WARNING(Render_Vulkan,
                                "FIX-SGT-292: the {} has not returned for {} s{}; Windows "
                                "reports 0x{:08x};{}",
                                call, seconds,
                                work == WatchedWork::NotSubmitted
                                    ? " (FIX-SGT-481: it waits for a renderer thread to submit "
                                      "that work, not for the GPU; no time limit)"
                                    : "",
                                static_cast<u32>(os_reason), vulkan);
                }
                if (ticks == 1) {
                    // DIAG-SGT-473: what the GPU is running at the first warning, while the stall
                    // may still end on its own (AMD's profiling mode, RyGT #289).
                    GpuMarkers::Report(false);
                }
                if (lost || work_lost) {
                    const char* what = lost ? call : lost_work.Wait().name;
                    if (lost) {
                        LOG_CRITICAL(Render_Vulkan,
                                     "FIX-SGT-292: the GPU device was lost and the {} has not "
                                     "returned; closing the game",
                                     what);
                    } else {
                        LOG_CRITICAL(Render_Vulkan,
                                     "FIX-SGT-292: the {} has not returned for {} s: the GPU "
                                     "work it waits for was lost (a GPU reset drops it); closing "
                                     "the game",
                                     what, lost_work.Seconds());
                    }
                    // FEAT-SGT-079 (free35, SHADGT_STALL_BOOK=1): the submits' semaphores now, and the last draws of
                    // the oldest unfinished ones (asks only for semaphore values, on a thread of its own: a driver that
                    // does not answer them either cannot keep the game from closing).
                    if (LostBook::StallBookRequested()) {
                        const VkDevice raw = static_cast<VkDevice>(device);
                        std::thread([raw] { LostBook::StallDump(raw); }).detach();
                        std::this_thread::sleep_for(std::chrono::seconds{2});
                    }
                    Common::Log::Flush();
                    // The fault report asks the driver too, which may not answer either.
                    std::thread([&instance] { instance.LogDeviceFault(); }).detach();
                    std::this_thread::sleep_for(std::chrono::seconds{2});
                    ASSERT_MSG(false, "Device lost during the {} (the driver did not return)",
                               what);
                }
            }
        }).detach();
    });
}
} // namespace

DeviceWaitWatch::DeviceWaitWatch(const char* name, WatchedWork work) {
    const s64 now = SteadyNanoseconds();
    for (std::size_t i = 0; i < g_watch_slots.size(); ++i) {
        s64 free = 0;
        if (g_watch_slots[i].since.compare_exchange_strong(free, now, std::memory_order_acq_rel)) {
            g_watch_slots[i].name.store(name, std::memory_order_relaxed);
            g_watch_slots[i].work.store(work, std::memory_order_relaxed);
            slot = static_cast<int>(i);
            return;
        }
    }
}

DeviceWaitWatch::~DeviceWaitWatch() {
    if (slot >= 0) {
        g_watch_slots[slot].since.store(0, std::memory_order_release);
    }
}

void Swapchain::WatchDevice(std::vector<vk::Semaphore> timelines, std::vector<vk::Fence> fences) {
    std::scoped_lock lk{g_probe_mutex};
    g_probe_timelines = std::move(timelines);
    g_probe_fences = std::move(fences);
}

Swapchain::Swapchain(const Instance& instance_, const Frontend::WindowSDL& window_)
    : instance{instance_}, window{window_}, surface{CreateSurface(instance.GetInstance(), window)} {
    StartPresentWatchdog(instance); // FIX-SGT-292
    FindPresentFormat();
    FindPresentMode();
#ifdef RYTY_GPU
    // ryGT: with HDR allowed the swapchain is HDR10 from the start and stays so; SDR frames are
    // converted by the post-process pass. Recreating it when the game switches to HDR broke DLSS
    // frame generation (Streamline's queue submits failed, device lost).
    needs_hdr = supports_hdr;
#endif

    Create(window.GetWidth(), window.GetHeight());
    ImGui::Core::Initialize(instance, window, image_count,
                            needs_hdr ? SURFACE_FORMAT_HDR.format : surface_format.format);
    // FIX-SGT-059: a surface can start directly on HDR10. Select the HDR overlay shader
    // before the first draw, just as on a subsequent surface change.
    if (needs_hdr) {
        ImGui::Core::OnSurfaceFormatChange(SURFACE_FORMAT_HDR.format, true);
    }
}

Swapchain::~Swapchain() {
    Destroy();
#ifdef RYTY_GPU
    RytyDlssG::Shutdown();
#endif
    instance.GetInstance().destroySurfaceKHR(surface);
}

void Swapchain::Create(u32 width_, u32 height_) {
    width = width_;
    height = height_;
    needs_recreation = false;

    const bool was_hybrid = IsHybridHDR();

    Destroy();

    if (surface_lost) {
        RecreateSurface();
    }
    // FIX-SGT-472
    const bool formats_known = RefreshSurfaceFormat(was_hybrid);
    if (was_hybrid && !formats_known) {
        supports_hdr = false;
        needs_hdr = false;
        g_swapchain_hdr10.store(false, std::memory_order_relaxed);
    }
    SetSurfaceProperties();

#ifdef _WIN32
    const bool try_hybrid = formats_known && !supports_hdr && HybridHdrAllowed() &&
                            WindowOutputsHdr10(window);
    if (try_hybrid) {

        const auto [er, extensions] =
            instance.GetPhysicalDevice().enumerateDeviceExtensionProperties();

        const auto has_extension = [&](const char* name) {
            return er == vk::Result::eSuccess &&
                std::ranges::any_of(extensions, [&](const auto& e) {
                    return std::strcmp(e.extensionName.data(), name) == 0;
                });
        };

        const bool keyed_mutex = has_extension("VK_KHR_win32_keyed_mutex");
        bool try_dlssg = false;
#ifdef RYTY_GPU
        try_dlssg = !hybrid_dlssg_failed && RytyDlssG::HybridRequested() &&
                    has_extension("VK_KHR_external_semaphore_win32");
#endif
        const bool compatible = has_extension("VK_KHR_external_memory_win32") &&
                                (keyed_mutex || try_dlssg);

        if (compatible) {
            auto candidate =
                std::make_unique<HybridHdrBackend>(instance);

            const auto hwnd =
                static_cast<HWND>(window.GetWindowInfo().render_surface);

            // FIX-SGT-472
            HybridDlssGBackend* session = nullptr;
#ifdef RYTY_GPU
            if (try_dlssg) {
                if (!dlssg_session) {
                    dlssg_session = std::make_unique<HybridDlssGBackend>(instance);
                    hybrid_dlssg_failed = !dlssg_session->Initialize();
                }
                if (!hybrid_dlssg_failed && dlssg_session->CreateOutput(hwnd, extent)) {
                    session = dlssg_session.get();
                } else {
                    hybrid_dlssg_failed = true;
                    dlssg_session.reset();
                    LOG_WARNING(Render_Vulkan, "HYBRID-DLSSG: falling back to regular HDR output");
                }
            }
#endif
            if (candidate->Create(hwnd, extent.width, extent.height, keyed_mutex, session,
                                  present_mode) &&
                candidate->CreateRenderImages(images)) {

                hybrid_hdr = std::move(candidate);
                g_hybrid_hdr_active.store(true, std::memory_order_release);

                supports_hdr = true;
                needs_hdr = true;

                g_swapchain_hdr10.store(
                    true, std::memory_order_relaxed);

#ifdef RYTY_GPU
                g_hybrid_dlssg_active.store(hybrid_hdr->UsesDlssG(), std::memory_order_release);
                framegen_deferred =
                    RytyFrameGen::Requested() &&
                    Libraries::SystemService::IsSplashVisible();

                if (RytyFrameGen::Requested() && !framegen_deferred) {
                    framegen.CreateManual(instance, extent, SURFACE_FORMAT_HDR.format);
                }
#endif

                frame_index = 0;
                image_index = 0;

                SetupImages();

                LOG_INFO(Render_Vulkan,
                    "HYBRID-HDR3: active, native Vulkan presentation bypassed");

                return;
            }
#ifdef RYTY_GPU
            if (session) {
                hybrid_dlssg_failed = true;
                dlssg_session.reset();
            }
#endif
        }

        LOG_WARNING(Render_Vulkan,
            "HYBRID-HDR3: initialization failed, falling back to Vulkan");
    }

#ifdef RYTY_GPU
    if (dlssg_session && !dlssg_session->Suspend()) {
        hybrid_dlssg_failed = true;
        dlssg_session.reset();
    }
#endif
    if (try_hybrid) {
        images.clear();
    }
#endif

    const std::array queue_family_indices = {
        instance.GetGraphicsQueueFamilyIndex(),
        instance.GetPresentQueueFamilyIndex(),
    };

    const bool exclusive = queue_family_indices[0] == queue_family_indices[1];
    const u32 queue_family_indices_count = exclusive ? 1u : 2u;
    const vk::SharingMode sharing_mode =
        exclusive ? vk::SharingMode::eExclusive : vk::SharingMode::eConcurrent;
    const auto format = needs_hdr ? SURFACE_FORMAT_HDR : surface_format;
    vk::SwapchainCreateInfoKHR swapchain_info = {
        .surface = surface,
        .minImageCount = image_count,
        .imageFormat = format.format,
        .imageColorSpace = format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = vk::ImageUsageFlagBits::eColorAttachment |
                      vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
        .imageSharingMode = sharing_mode,
        .queueFamilyIndexCount = queue_family_indices_count,
        .pQueueFamilyIndices = queue_family_indices.data(),
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = present_mode,
        .clipped = true,
        .oldSwapchain = nullptr,
    };

#ifdef RYTY_GPU
    // FIX-102: frame generation starts once the splash screen is gone. With it on during the
    // splash screen's pipeline builds, its presenter thread and the window thread deadlocked
    // inside the NVIDIA driver (the presenter held the driver lock while DWM waited on a window
    // message, the window thread waited for the lock), and every pipeline build then waited for
    // that lock too.
    framegen_deferred =
        RytyFrameGen::Requested() && Libraries::SystemService::IsSplashVisible();
    // ryGT: FSR 3.1 frame generation makes the swapchain when it is on.
    if (framegen_deferred || !framegen.CreateSwapchain(instance, swapchain_info, swapchain))
#endif
    {
        auto [swapchain_result, chain] = instance.GetDevice().createSwapchainKHR(swapchain_info);
        if (swapchain_result == vk::Result::eErrorFormatNotSupported ||
            swapchain_result == vk::Result::eErrorSurfaceLostKHR) {
            // FIX-SGT-296: switching GT7 to windowed on an AMD APU sometimes made this fail with
            // ErrorFormatNotSupported while the surface still listed the format. Query the
            // surface again (format, present mode, capabilities), or replace it if it was lost,
            // and try once more.
            LOG_WARNING(Render_Vulkan, "FIX-SGT-296: swapchain create failed ({}); retrying",
                        vk::to_string(swapchain_result));
            LogCreateFailure(swapchain_info);
            if (swapchain_result == vk::Result::eErrorSurfaceLostKHR) {
                RecreateSurface();
            } else {
                RefreshSurfaceFormat(true);
                // The present modes a surface offers can differ between fullscreen and windowed.
                FindPresentMode();
            }
            SetSurfaceProperties();
            const auto retry_format = needs_hdr ? SURFACE_FORMAT_HDR : surface_format;
            swapchain_info.surface = surface;
            swapchain_info.imageFormat = retry_format.format;
            swapchain_info.imageColorSpace = retry_format.colorSpace;
            swapchain_info.imageExtent = extent;
            swapchain_info.minImageCount = image_count;
            swapchain_info.preTransform = transform;
            swapchain_info.compositeAlpha = composite_alpha;
            swapchain_info.presentMode = present_mode;
            const auto retry = instance.GetDevice().createSwapchainKHR(swapchain_info);
            swapchain_result = retry.result;
            chain = retry.value;
            if (swapchain_result != vk::Result::eSuccess) {
                LOG_ERROR(Render_Vulkan, "FIX-SGT-296: retry failed too ({})",
                          vk::to_string(swapchain_result));
                LogCreateFailure(swapchain_info);
            }
        }
        ASSERT_MSG(swapchain_result == vk::Result::eSuccess, "Failed to create swapchain: {}",
                   vk::to_string(swapchain_result));
        swapchain = chain;
    }

    SetupImages();
    RefreshSemaphores();
    frame_index = 0; // FIX-SGT-068: the replacement can have fewer images and a fresh semaphore ring.
}

#ifdef RYTY_GPU
bool Swapchain::FrameGenStartDue() const {
    return framegen_deferred && !Libraries::SystemService::IsSplashVisible();
}
#endif

void Swapchain::Recreate(u32 width_, u32 height_) {
    LOG_DEBUG(Render_Vulkan, "Recreate the swapchain: width={} height={} HDR={}", width_, height_,
              needs_hdr);
    const auto previous = needs_hdr ? SURFACE_FORMAT_HDR : surface_format;
    const bool previous_hdr = needs_hdr;
    Create(width_, height_);
    const auto current = needs_hdr ? SURFACE_FORMAT_HDR : surface_format;
    if (previous.format != current.format || previous_hdr != needs_hdr) {
        ImGui::Core::OnSurfaceFormatChange(current.format, needs_hdr);
    }
}

void Swapchain::SetHDR(bool hdr) {
    if (needs_hdr == hdr) {
        return;
    }

    auto result = instance.GetDevice().waitIdle();
    if (result != vk::Result::eSuccess) {
        LOG_WARNING(ImGui, "Failed to wait for Vulkan device idle on mode change: {}",
                    vk::to_string(result));
    }

    needs_hdr = hdr;
    Create(width, height);
    ImGui::Core::OnSurfaceFormatChange(
        needs_hdr ? SURFACE_FORMAT_HDR.format : surface_format.format, needs_hdr);
}

void Swapchain::RecreateSurface() {
    // A lost VkSurfaceKHR cannot be used again: Destroy() has already released the swapchain
    // made from it, so it is replaced, and its formats and present modes are queried again
    // (SetSurfaceProperties() then queries the capabilities).
    const vk::Instance vk_instance = instance.GetInstance();
    vk_instance.destroySurfaceKHR(surface);
    surface = CreateSurface(vk_instance, window);
    surface_lost = false;
    const auto [support_result, supported] = instance.GetPhysicalDevice().getSurfaceSupportKHR(
        instance.GetPresentQueueFamilyIndex(), surface);
    if (support_result != vk::Result::eSuccess || !supported) {
        LOG_ERROR(Render_Vulkan, "FIX-218: the new surface does not support presentation: {}",
                  vk::to_string(support_result));
    }
    FindPresentFormat();
    FindPresentMode();
    // FindPresentFormat() rechecked HDR10 support; the new surface may not advertise it, so the
    // swapchain must not keep requesting it.
#ifdef RYTY_GPU
    needs_hdr = supports_hdr;
#else
    needs_hdr = needs_hdr && supports_hdr;
#endif
    LOG_WARNING(Render_Vulkan, "FIX-218: surface lost; created a new surface (HDR={})", needs_hdr);
}

bool Swapchain::AcquireNextImage() {
#ifdef _WIN32
    if (hybrid_hdr) {
        image_index = frame_index;
        return !needs_recreation;
    }
#endif

    if (needs_recreation) {
        return false;
    }
    vk::Device device = instance.GetDevice();
    const DeviceWaitWatch watched{"swapchain acquire", WatchedWork::Window}; // FIX-SGT-292
#ifdef RYTY_GPU
    vk::Result result =
        framegen.Active()
            ? framegen.Acquire(device, swapchain, image_acquired[frame_index], &image_index)
            : device.acquireNextImageKHR(swapchain, std::numeric_limits<u64>::max(),
                                         image_acquired[frame_index], VK_NULL_HANDLE,
                                         &image_index);
#else
    vk::Result result =
        device.acquireNextImageKHR(swapchain, std::numeric_limits<u64>::max(),
                                   image_acquired[frame_index], VK_NULL_HANDLE, &image_index);
#endif

    if (RecoverSwapchainTimeout(result, "acquisition")) {
        needs_recreation = true;
        return false;
    }
    switch (result) {
    case vk::Result::eSuccess:
        break;
    case vk::Result::eErrorSurfaceLostKHR:
        surface_lost = true; // FIX-218
        needs_recreation = true;
        break;
    case vk::Result::eSuboptimalKHR:
    case vk::Result::eErrorOutOfDateKHR:
    case static_cast<vk::Result>(VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT): // FIX-218
    case vk::Result::eErrorUnknown:
        needs_recreation = true;
        break;
    default:
        LOG_CRITICAL(Render_Vulkan, "Swapchain acquire returned unknown result {}",
                     vk::to_string(result));
        UNREACHABLE();
        break;
    }

    return !needs_recreation;
}

#ifdef RYTY_GPU
// FEAT-GT7-263
void Swapchain::PrepareFrameGeneration(vk::CommandBuffer cmdbuf,
                                       const RytyFrameGen::SceneInputs* scene, bool fresh_frame,
                                       vk::Rect2D picture) {
    if (IsHybridHDR()) {
        hybrid_generated_ready = false;
        hybrid_dlssg_scene.reset();
#ifdef _WIN32
        if (hybrid_hdr->UsesDlssG()) {
            if (fresh_frame && needs_hdr && scene && scene->valid) {
                hybrid_dlssg_scene = *scene;
            }
            return;
        }
#endif
        if (framegen.ManualActive()) {
            framegen.Prepare(cmdbuf, {}, extent, needs_hdr, scene, fresh_frame, picture);
            hybrid_generated_ready = framegen.GenerateManual(cmdbuf, images[image_index]);
        }
        return;
    }
    framegen.Prepare(cmdbuf, swapchain, extent, needs_hdr, scene, fresh_frame, picture);
    RytyDlssG::Prepare(instance.GetDevice(), instance.GetAllocator(), cmdbuf, extent, scene);
}
#endif

// FIX-SGT-472
bool Swapchain::WaitForHybridPresent() {
#ifdef _WIN32
    u32 count = 1;
#ifdef RYTY_GPU
    count += hybrid_generated_ready;
#endif
    if (hybrid_hdr && !hybrid_hdr->WaitForSpace(count)) {
#ifdef RYTY_GPU
        hybrid_dlssg_failed |= hybrid_hdr->UsesDlssG();
#endif
        needs_recreation = true;
        return false;
    }
#endif
    return true;
}

bool Swapchain::Present(u64 anti_lag_frame) {
#ifdef _WIN32
    if (hybrid_hdr) {
        const DeviceWaitWatch watched{"hybrid HDR present", WatchedWork::Window};

        instance.AntiLagPresent(anti_lag_frame);

#ifdef RYTY_GPU
        if (hybrid_hdr->UsesDlssG()) {
            const auto* scene = hybrid_dlssg_scene ? &*hybrid_dlssg_scene : nullptr;
            const bool result = hybrid_hdr->PresentDlssG(images[image_index], scene);
            hybrid_dlssg_scene.reset();
            hybrid_dlssg_failed = !result;
            needs_recreation = !result;
            frame_index = (frame_index + 1) % image_count;
            return result;
        }

        if (hybrid_generated_ready) {
            hybrid_generated_ready = false;

            const bool generated_presented =
                hybrid_hdr->Present(
                    static_cast<VkImage>(
                        framegen.GetGeneratedImage()));

            RytyFrameGen::ReportWorking(generated_presented);
        }
#endif

#ifdef RYTY_GPU
        const bool sl_present_started =
            RytyDlssG::HybridPresentStart(
                instance.GetPresentQueue());
#endif

        const bool result = hybrid_hdr->Present(
            static_cast<VkImage>(images[image_index]));

#ifdef RYTY_GPU
        if (sl_present_started) {
            RytyDlssG::HybridPresentEnd();
        }
#endif

        frame_index = (frame_index + 1) % image_count;
        needs_recreation = !result;

        return result;
    }
#endif

    const vk::PresentInfoKHR present_info = {
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &present_ready[image_index],
        .swapchainCount = 1,
        .pSwapchains = &swapchain,
        .pImageIndices = &image_index,
    };

    instance.AntiLagPresent(anti_lag_frame); // PERF-210
    // The raw-result overload also returns provider-specific statuses in debug builds.
    vk::Result result;
    {
        const DeviceWaitWatch watched{"swapchain present", WatchedWork::Window}; // FIX-SGT-292
#ifdef RYTY_GPU
        RytyDlssG::PresentStart();
        result = framegen.Active() ? framegen.Present(instance.GetPresentQueue(), present_info)
                                   : instance.GetPresentQueue().presentKHR(&present_info);
        RytyDlssG::PresentEnd();
#else
        result = instance.GetPresentQueue().presentKHR(&present_info);
#endif
    }
    // FEAT-SGT-079 (free55, SHADGT_STALL_BOOK): in the stall book's queue order (its wait is binary).
    LostBook::NoteQueueOp(LostBook::OpPresent, reinterpret_cast<u64>(static_cast<VkQueue>(instance.GetPresentQueue())),
                          s32(result), 1, 0,
                          {{reinterpret_cast<u64>(static_cast<VkSemaphore>(present_ready[image_index])), 0}}, {});
    // FIX-218: a lost surface or exclusive fullscreen (Alt+Tab) recreates the swapchain too,
    // instead of stopping the game; a lost surface is replaced as well.
    if (RecoverSwapchainTimeout(result, "presentation")) {
        // FIX-SGT-068: Streamline can time out acquiring its real image inside presentKHR,
        // even with generation suspended. Retire this chain and its binary semaphores
        // under the presenter's submit lock. The wait on present_ready may be unconsumed.
        needs_recreation = true;
    } else if (result == vk::Result::eErrorSurfaceLostKHR) {
        surface_lost = true;
        needs_recreation = true;
    } else if (result == vk::Result::eErrorOutOfDateKHR || result == vk::Result::eSuboptimalKHR ||
               result == static_cast<vk::Result>(VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT)) {
        needs_recreation = true;
    } else {
        ASSERT_MSG(result == vk::Result::eSuccess, "Swapchain presentation failed: {}",
                   vk::to_string(result));
    }

    frame_index = (frame_index + 1) % image_count;

    return !needs_recreation;
}

// FIX-SGT-134: whether the output can be HDR10 (the display offers it and the launcher's HDR box
// is ticked), for the splash precompile's start gate, decided before the presenter is published.


bool SwapchainOffersHdr10() {
    return g_swapchain_hdr10.load(std::memory_order_relaxed);
}

void Swapchain::LogCreateFailure(const vk::SwapchainCreateInfoKHR& info) {
    // FIX-SGT-296: only on a failed create, to see what the surface refused.
    const auto physical = instance.GetPhysicalDevice();
    const auto [caps_result, caps] = physical.getSurfaceCapabilitiesKHR(surface);
    const auto [modes_result, modes] = physical.getSurfacePresentModesKHR(surface);
    const auto [formats_result, formats] = physical.getSurfaceFormatsKHR(surface);
    std::string mode_list;
    for (const auto mode : modes) {
        mode_list += vk::to_string(mode) + " ";
    }
    std::string format_list;
    for (const auto& f : formats) {
        format_list += vk::to_string(f.format) + "/" + vk::to_string(f.colorSpace) + " ";
    }
    LOG_ERROR(Render_Vulkan,
              "FIX-SGT-296: asked {}/{} {}x{} images {} usage {} transform {} alpha {} present {}",
              vk::to_string(info.imageFormat), vk::to_string(info.imageColorSpace),
              info.imageExtent.width, info.imageExtent.height, info.minImageCount,
              vk::to_string(info.imageUsage), vk::to_string(info.preTransform),
              vk::to_string(info.compositeAlpha), vk::to_string(info.presentMode));
    LOG_ERROR(Render_Vulkan,
              "FIX-SGT-296: surface ({}) current {}x{} min {}x{} max {}x{} images {}..{} usage {} "
              "transforms {} alpha {}",
              vk::to_string(caps_result), caps.currentExtent.width, caps.currentExtent.height,
              caps.minImageExtent.width, caps.minImageExtent.height, caps.maxImageExtent.width,
              caps.maxImageExtent.height, caps.minImageCount, caps.maxImageCount,
              vk::to_string(caps.supportedUsageFlags), vk::to_string(caps.supportedTransforms),
              vk::to_string(caps.supportedCompositeAlpha));
    LOG_ERROR(Render_Vulkan, "FIX-SGT-296: surface present modes ({}): {}; formats ({}): {}",
              vk::to_string(modes_result), mode_list, vk::to_string(formats_result), format_list);
}

bool Swapchain::RefreshSurfaceFormat(bool force) {
    // FIX-SGT-296: keep the current format while the surface still lists it; otherwise pick a
    // new one as RecreateSurface() does.
    const auto current = needs_hdr ? SURFACE_FORMAT_HDR : surface_format;
    const auto [formats_result, formats] =
        instance.GetPhysicalDevice().getSurfaceFormatsKHR(surface);
    if (formats_result != vk::Result::eSuccess || formats.empty()) {
        LOG_WARNING(Render_Vulkan, "FIX-SGT-296: surface format query failed: {}",
                    vk::to_string(formats_result));
        return false;
    }
    const bool listed = formats[0].format == vk::Format::eUndefined ||
                        std::ranges::find(formats, current) != formats.end();
    const bool hdr_available = EmulatorSettings.IsHdrAllowed() &&
                               std::ranges::find(formats, SURFACE_FORMAT_HDR) != formats.end();
    if (listed && !force && hdr_available == supports_hdr) {
        return true;
    }
    SelectPresentFormat(formats);
#ifdef RYTY_GPU
    needs_hdr = supports_hdr;
#else
    needs_hdr = needs_hdr && supports_hdr;
#endif
    const auto next = needs_hdr ? SURFACE_FORMAT_HDR : surface_format;
    if (!force && next != current) {
        LOG_WARNING(Render_Vulkan, "FIX-SGT-296: surface format {} {} -> {} {} (HDR={})",
                    vk::to_string(current.format), vk::to_string(current.colorSpace),
                    vk::to_string(next.format), vk::to_string(next.colorSpace), needs_hdr);
    }
    return true;
}

void Swapchain::FindPresentFormat() {
    const auto [formats_result, formats] =
        instance.GetPhysicalDevice().getSurfaceFormatsKHR(surface);
    ASSERT_MSG(formats_result == vk::Result::eSuccess, "Failed to query surface formats: {}",
               vk::to_string(formats_result));

    SelectPresentFormat(formats);
}

void Swapchain::SelectPresentFormat(std::span<const vk::SurfaceFormatKHR> formats) {
    // Check if the device supports HDR formats. Here we care of Rec.2020 PQ only as it is expected
    // game output. Other variants as e.g. linear Rec.2020 will require additional color space
    // rotation
    supports_hdr =
        std::find_if(formats.begin(), formats.end(), [](const vk::SurfaceFormatKHR& format) {
            return format == SURFACE_FORMAT_HDR;
        }) != formats.end();
    // Also make sure that user allowed us to use HDR
    supports_hdr &= EmulatorSettings.IsHdrAllowed();
    g_swapchain_hdr10.store(supports_hdr, std::memory_order_relaxed); // FIX-SGT-134

    // If there is a single undefined surface format, the device doesn't care, so we'll just use
    // RGBA sRGB.
    if (formats[0].format == vk::Format::eUndefined) {
        surface_format.format = vk::Format::eR8G8B8A8Unorm;
        surface_format.colorSpace = vk::ColorSpaceKHR::eSrgbNonlinear;
        return;
    }

    // Try to find a suitable format.
    for (const vk::SurfaceFormatKHR& sformat : formats) {
        vk::Format format = sformat.format;
        if (format != vk::Format::eR8G8B8A8Unorm && format != vk::Format::eB8G8R8A8Unorm) {
            continue;
        }

        surface_format.format = format;
        surface_format.colorSpace = sformat.colorSpace;
        return;
    }

    UNREACHABLE_MSG("Unable to find required swapchain format!");
}

void Swapchain::FindPresentMode() {
    const auto [modes_result, modes] =
        instance.GetPhysicalDevice().getSurfacePresentModesKHR(surface);
    if (modes_result != vk::Result::eSuccess) {
        LOG_ERROR(Render, "Failed to query available present modes, falling back to Fifo as "
                          "guaranteed supported option.");
        present_mode = vk::PresentModeKHR::eFifo;
        return;
    }

    const auto requested_mode = EmulatorSettings.GetPresentMode();
    if (requested_mode == "Mailbox") {
        present_mode = vk::PresentModeKHR::eMailbox;
    } else if (requested_mode == "Fifo") {
        present_mode = vk::PresentModeKHR::eFifo;
    } else if (requested_mode == "Immediate") {
        present_mode = vk::PresentModeKHR::eImmediate;
    } else {
        LOG_ERROR(Render_Vulkan, "Unknown present mode {}, defaulting to Mailbox.",
                  EmulatorSettings.GetPresentMode());
        present_mode = vk::PresentModeKHR::eMailbox;
    }

    if (std::ranges::find(modes, present_mode) == modes.cend()) {
        // FIFO is guaranteed to be supported by the Vulkan spec.
        constexpr auto fallback = vk::PresentModeKHR::eFifo;
        LOG_WARNING(Render, "Requested present mode {} is not supported, falling back to {}.",
                    vk::to_string(present_mode), vk::to_string(fallback));
        present_mode = fallback;
    }
}

void Swapchain::SetSurfaceProperties() {
    const auto [capabilities_result, capabilities] =
        instance.GetPhysicalDevice().getSurfaceCapabilitiesKHR(surface);
    ASSERT_MSG(capabilities_result == vk::Result::eSuccess,
               "Failed to query surface capabilities: {}", vk::to_string(capabilities_result));

    extent = capabilities.currentExtent;
    if (capabilities.currentExtent.width == std::numeric_limits<u32>::max()) {
        extent.width = std::max(capabilities.minImageExtent.width,
                                std::min(capabilities.maxImageExtent.width, width));
        extent.height = std::max(capabilities.minImageExtent.height,
                                 std::min(capabilities.maxImageExtent.height, height));
    }

    // Select number of images in swap chain, we prefer one buffer in the background to work on
    image_count = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0) {
        image_count = std::min(image_count, capabilities.maxImageCount);
    }

    // Prefer identity transform if possible
    transform = vk::SurfaceTransformFlagBitsKHR::eIdentity;
    if (!(capabilities.supportedTransforms & transform)) {
        transform = capabilities.currentTransform;
    }

    // Opaque is not supported everywhere.
    composite_alpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
    if (!(capabilities.supportedCompositeAlpha & vk::CompositeAlphaFlagBitsKHR::eOpaque)) {
        composite_alpha = vk::CompositeAlphaFlagBitsKHR::eInherit;
    }
}

void Swapchain::Destroy() {
    vk::Device device = instance.GetDevice();
    const auto wait_result = device.waitIdle();
    if (wait_result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "Failed to wait for device to become idle: {}",
                    vk::to_string(wait_result));
    }

#ifdef RYTY_GPU
    hybrid_generated_ready = false;
    hybrid_dlssg_scene.reset();
    g_hybrid_dlssg_active.store(false, std::memory_order_release);
#endif

    for (auto& image_view : images_view) {
        device.destroyImageView(image_view);
    }
    images_view.clear();

#ifdef _WIN32
    if (hybrid_hdr) {
        g_hybrid_hdr_active.store(false, std::memory_order_release);
#ifdef RYTY_GPU
        if (hybrid_hdr->UsesDlssG()) {
            hybrid_dlssg_failed |= !dlssg_session->ReleaseOutput();
            if (hybrid_dlssg_failed) {
                dlssg_session.reset();
            }
        }
#endif
        hybrid_hdr.reset();
        images.clear();
    }
#endif


#ifdef RYTY_GPU
    if (framegen.ManualActive()) {
        framegen.Destroy();
    }

    if (framegen.Active()) {
        framegen.Destroy(); // also destroys its swapchain
        swapchain = nullptr;
    }
#endif
    if (swapchain) {
        device.destroySwapchainKHR(swapchain);
    }
    swapchain = nullptr;

    for (const auto& sem : image_acquired) {
        device.destroySemaphore(sem);
    }
    for (const auto& sem : present_ready) {
        device.destroySemaphore(sem);
    }

    image_acquired.clear();
    present_ready.clear();
}

void Swapchain::RefreshSemaphores() {
    const vk::Device device = instance.GetDevice();
    image_acquired.resize(image_count);
    present_ready.resize(image_count);

    for (vk::Semaphore& semaphore : image_acquired) {
        auto [semaphore_result, sem] = device.createSemaphore({});
        ASSERT_MSG(semaphore_result == vk::Result::eSuccess,
                   "Failed to create image acquired semaphore: {}",
                   vk::to_string(semaphore_result));
        semaphore = sem;
    }
    for (vk::Semaphore& semaphore : present_ready) {
        auto [semaphore_result, sem] = device.createSemaphore({});
        ASSERT_MSG(semaphore_result == vk::Result::eSuccess,
                   "Failed to create present ready semaphore: {}", vk::to_string(semaphore_result));
        semaphore = sem;
    }

    for (u32 i = 0; i < image_count; ++i) {
        SetObjectName(device, image_acquired[i], "Swapchain Semaphore: image_acquired {}", i);
        SetObjectName(device, present_ready[i], "Swapchain Semaphore: present_ready {}", i);
    }
}

void Swapchain::SetupImages() {
    vk::Device device = instance.GetDevice();

    if (!IsHybridHDR()) {
#ifdef RYTY_GPU
    if (framegen.Active()) {
        const auto images_result = framegen.GetImages(device, swapchain, images);
        ASSERT_MSG(images_result == vk::Result::eSuccess, "Failed to get swapchain images: {}",
                   vk::to_string(images_result));
    } else
#endif
    {
        auto [images_result, imgs] = device.getSwapchainImagesKHR(swapchain);
        ASSERT_MSG(images_result == vk::Result::eSuccess, "Failed to create swapchain images: {}",
                   vk::to_string(images_result));
        images = std::move(imgs);
    }
    }

    image_count = static_cast<u32>(images.size());
    images_view.resize(image_count);
    for (u32 i = 0; i < image_count; ++i) {
        if (images_view[i]) {
            device.destroyImageView(images_view[i]);
        }
        auto [im_view_result, im_view] = device.createImageView(vk::ImageViewCreateInfo{
            .image = images[i],
            .viewType = vk::ImageViewType::e2D,
            .format = needs_hdr ? SURFACE_FORMAT_HDR.format : surface_format.format,
            .subresourceRange =
                {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .levelCount = 1,
                    .layerCount = 1,
                },
        });
        ASSERT_MSG(im_view_result == vk::Result::eSuccess, "Failed to create image view: {}",
                   vk::to_string(im_view_result));
        images_view[i] = im_view;
    }

    for (u32 i = 0; i < image_count; ++i) {
        SetObjectName(device, images[i], "Swapchain Image {}", i);
        SetObjectName(device, images_view[i], "Swapchain ImageView {}", i);
    }
}

} // namespace Vulkan
