// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_vulkan/present_watchdog.h"
#include "video_core/renderer_vulkan/vk_common.h"
#ifdef RYTY_GPU
#include "ryty_gpu/ryty_dlssg.h"
#include "ryty_gpu/ryty_framegen.h"
#endif

namespace Frontend {
class WindowSDL;
}

namespace Vulkan {

class Instance;
class Scheduler;
class HybridHdrBackend;
class HybridDlssGBackend;
#ifdef RYTY_GPU
bool IsHybridDlssGActive();
#endif

/// FIX-SGT-292: marks a driver call the present watchdog watches while it runs: one that does not
/// return for 5 s makes the watchdog check the device, and a lost device ends the game. A call
/// that waits for submitted GPU work only (a fence or timeline) also ends it past
/// SHADGT_GPU_WAIT_LIMIT: that work counts as lost. Acquire and present, which wait for the window
/// too, and waits for work not submitted yet (FIX-SGT-481) have no such limit.
class DeviceWaitWatch {
public:
    explicit DeviceWaitWatch(const char* name, WatchedWork work);
    ~DeviceWaitWatch();
    DeviceWaitWatch(const DeviceWaitWatch&) = delete;
    DeviceWaitWatch& operator=(const DeviceWaitWatch&) = delete;

private:
    int slot = -1;
};

class Swapchain {
public:
    explicit Swapchain(const Instance& instance, const Frontend::WindowSDL& window);
    ~Swapchain();

    /// FIX-SGT-292: the GPU timelines and per-frame fences the present watchdog checks for a lost
    /// device while an acquire or present does not return.
    static void WatchDevice(std::vector<vk::Semaphore> timelines, std::vector<vk::Fence> fences);

    /// Creates (or recreates) the swapchain with a given size.
    void Create(u32 width, u32 height);

    /// Recreates the swapchain with a given size and current surface.
    void Recreate(u32 width, u32 height);

#ifdef RYTY_GPU
    /// FIX-102: frame generation is on and waited for the splash screen, which is now gone.
    bool FrameGenStartDue() const;
#endif

    /// Acquires the next image in the swapchain.
    bool AcquireNextImage();

    /// Presents the current image and move to the next one
    bool Present(u64 anti_lag_frame = 0);
    bool WaitForHybridPresent();

    vk::SurfaceKHR GetSurface() const {
        return surface;
    }

    vk::Image Image() const {
        return images[image_index];
    }

    vk::ImageView ImageView() const {
        return images_view[image_index];
    }

    vk::SurfaceFormatKHR GetSurfaceFormat() const {
        return surface_format;
    }

    vk::SwapchainKHR GetHandle() const {
        return swapchain;
    }

    u32 GetWidth() const {
        return width;
    }

    u32 GetHeight() const {
        return height;
    }

    u32 GetImageCount() const {
        return image_count;
    }

    u32 GetFrameIndex() const {
        return frame_index;
    }

    vk::Extent2D GetExtent() const {
        return extent;
    }

    [[nodiscard]] vk::Semaphore GetImageAcquiredSemaphore() const {
        return image_acquired[frame_index];
    }

    [[nodiscard]] vk::Semaphore GetPresentReadySemaphore() const {
        return present_ready[image_index];
    }

    bool IsHybridHDR() const {
#ifdef _WIN32
        return hybrid_hdr != nullptr;
#else
        return false;
#endif
    }

    bool HasHDR() const {
        return supports_hdr;
    }

    void SetHDR(bool hdr);

    bool GetHDR() const {
        return needs_hdr;
    }

    /// ryGT: frame generation's per-frame preparation, recorded before the present submit.
#ifdef RYTY_GPU
    void PrepareFrameGeneration(vk::CommandBuffer cmdbuf,
                                const RytyFrameGen::SceneInputs* scene = nullptr,
                                bool fresh_frame = true, vk::Rect2D picture = {});
#else
    void PrepareFrameGeneration(vk::CommandBuffer) {}
#endif

private:
#ifdef RYTY_GPU
    bool hybrid_generated_ready{};
    bool hybrid_dlssg_failed{};
    std::optional<RytyFrameGen::SceneInputs> hybrid_dlssg_scene;

#endif

    /// Selects the best available swapchain image format
    void FindPresentFormat();
    void SelectPresentFormat(std::span<const vk::SurfaceFormatKHR> formats);

    /// Selects the best available present mode
    void FindPresentMode();

    /// FIX-218: replaces a lost surface and queries its formats and present modes again.
    void RecreateSurface();

    /// FIX-SGT-296: picks a new format when the surface no longer lists the current one (or
    /// always, with force).
    bool RefreshSurfaceFormat(bool force);

    /// FIX-SGT-296: logs a refused swapchain's create info beside the surface's capabilities.
    void LogCreateFailure(const vk::SwapchainCreateInfoKHR& info);

    /// Sets the surface properties according to device capabilities
    void SetSurfaceProperties();

    /// Destroys current swapchain resources
    void Destroy();

    /// Performs creation of image views and framebuffers from the swapchain images
    void SetupImages();

    /// Creates the image acquired and present ready semaphores
    void RefreshSemaphores();

private:
#ifdef _WIN32
#ifdef RYTY_GPU
    std::unique_ptr<HybridDlssGBackend> dlssg_session;
#endif
    std::unique_ptr<HybridHdrBackend> hybrid_hdr;
#endif

    const Instance& instance;
    const Frontend::WindowSDL& window;
    vk::SwapchainKHR swapchain{};
    vk::SurfaceKHR surface{};
    vk::SurfaceFormatKHR surface_format;
    vk::Format view_format;
    vk::PresentModeKHR present_mode;
    vk::Extent2D extent;
    vk::SurfaceTransformFlagBitsKHR transform;
    vk::CompositeAlphaFlagBitsKHR composite_alpha;
    std::vector<vk::Image> images;
    std::vector<vk::ImageView> images_view;
    std::vector<vk::Semaphore> image_acquired;
    std::vector<vk::Semaphore> present_ready;
    u32 width = 0;
    u32 height = 0;
    u32 image_count = 0;
    u32 image_index = 0;
    u32 frame_index = 0;
    bool needs_recreation = true;
    bool surface_lost = false; ///< FIX-218: the next Create() makes a new surface.
    bool needs_hdr = false;    // The game requested HDR swapchain
    bool supports_hdr = false; // SC supports HDR output
#ifdef RYTY_GPU
    RytyFrameGen::FrameGen framegen; // ryGT: FSR 3.1 frame generation's swapchain when on
    bool framegen_deferred = false;  // FIX-102: on, but waiting for the splash screen to end
#endif
};

} // namespace Vulkan
