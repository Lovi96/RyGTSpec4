// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include <condition_variable>

#include "core/libraries/videoout/buffer.h"
#include "imgui/imgui_texture.h"
#include "video_core/renderer_vulkan/host_passes/fsr_pass.h"
#include "video_core/renderer_vulkan/host_passes/pp_pass.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/texture_cache/texture_cache.h"
#ifdef RYTY_GPU
#include "ryty_gpu/ryty_dlss.h"
#include "ryty_gpu/ryty_fsr3.h"
#endif

namespace Frontend {
class WindowSDL;
}

namespace AmdGpu {
struct Liverpool;
}

namespace Vulkan {

#ifdef RYTY_GPU
/// GT7-UW: a display buffer's address, for the native renderer (vk_rasterizer_native.cpp, which
/// only the Ryty renderer library builds).
void SetDisplaySlot(std::size_t slot, VAddr address, const Libraries::VideoOut::BufferAttribute& view);
#endif

struct Frame {
    u32 width;
    u32 height;
    VmaAllocation allocation;
    vk::Image image;
    vk::ImageView image_view;
    vk::Format image_view_format{vk::Format::eUndefined};
    vk::Fence present_done;
    vk::Semaphore ready_semaphore;
    u64 ready_tick;
    Scheduler* ready_scheduler{}; // PERF-084: submits the work signaling ready_tick
    bool is_hdr{false};
    u8 id{};

#ifdef RYTY_GPU
    RytyFrameGen::SceneSnapshot framegen_scene;
#endif
    ImTextureID imgui_texture;
};

enum SchedulerType {
    Draw,
    Present,
    CpuFlip,
};

class Rasterizer;

class NativeRenderer;

class Presenter {
public:
    Presenter(Frontend::WindowSDL& window, AmdGpu::Liverpool* liverpool);
    ~Presenter();

    HostPasses::PostProcessingPass::Settings& GetPPSettingsRef() {
        return pp_settings;
    }

    HostPasses::FsrPass::Settings& GetFsrSettingsRef() {
        return fsr_settings;
    }

    Frontend::WindowSDL& GetWindow() const {
        return window;
    }

    u64 AntiLagInput() {
        return instance.AntiLagInput(); // PERF-210
    }

    Rasterizer& GetRasterizer() const {
        return *rasterizer.get();
    }

    bool IsHDRSupported() const {
        return swapchain.HasHDR();
    }

    // FIX-GT7-302: publish the game's output mode to its draw recorder.
    bool CanComposeGt7Maps() const;
    bool CanComposeGt7Dialog() const { return pp_pass.HasGt7DialogPipeline(); }

    void SetHDR(bool enable) {
        if (!IsHDRSupported()) {
            game_hdr.store(false, std::memory_order_release);
            return;
        }
#ifndef RYTY_GPU
        if (enable != swapchain.GetHDR()) {
            // FIX-218: this waits for the device and remakes the swapchain, as Present's recreate.
            std::scoped_lock submit_lock{Scheduler::submit_mutex};
            swapchain.SetHDR(enable);
        }
        pp_settings.hdr = enable ? 1 : 0;
#endif
        // FIX-GT7-303: Flip publishes the mode. Only frame preparation writes
        // the Ryty post-process settings, shared by the HUD-less and final passes.
        game_hdr.store(enable, std::memory_order_release);
    }

    VideoCore::Image& RegisterVideoOutSurface(
        const Libraries::VideoOut::BufferAttributeGroup& attribute, VAddr cpu_address) {
        vo_buffers_addr.emplace_back(cpu_address);
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        const auto image_id = texture_cache.FindImage(desc);
        auto& image = texture_cache.GetImage(image_id);
        image.usage.vo_surface = 1u;
        return image;
    }

    bool IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const;

    Frame* PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                        VAddr cpu_address);

    Frame* PrepareBlankFrame(bool present_thread, Frame* frame = nullptr);
#ifdef RYTY_GPU
    /// NAT-100: PrepareFrame for native mode (the picture native mode drew there).
    Frame* PrepareNativeFrame(NativeRenderer& native,
                              const Libraries::VideoOut::BufferAttributeGroup& attribute,
                              VAddr cpu_address);
#endif

    void Present(Frame* frame, bool is_reusing_frame = false, bool is_game_frame = true,
                 u64 anti_lag_frame = 0);
    Frame* PrepareLastFrame();

    /// FIX-193: in native mode, waits until the GPU has drawn the frame (a flip is only
    /// reported to the game after that).
    void WaitFrameDrawn(const Frame* frame);

private:
    Frame* GetRenderFrame();
#ifdef RYTY_GPU
    void PrepareHudlessReference(Frame& frame, vk::CommandBuffer cmd, vk::Format input_format,
                                 vk::ImageView scene_view = {}, vk::Extent2D scene_size = {});
#endif

    void RecreateFrame(Frame* frame, u32 width, u32 height);

    void SetExpectedGameSize(s32 width, s32 height);

private:
    float expected_ratio{1920.0 / 1080.0f};
    vk::Rect2D framegen_picture{}; ///< FIX-SGT-199: where the game picture was drawn last

    u32 expected_frame_width{1920};
    u32 expected_frame_height{1080};
    vk::Extent2D logged_dlss_display_size{};

    Frontend::WindowSDL& window;
    Instance instance;
    HostPasses::FsrPass fsr_pass;
#ifdef RYTY_GPU
    RytyDlss::Pass dlss_pass; // ryGT: NVIDIA DLSS through the optional plugin, before FSR
    RytyFsr3::Pass fsr3_pass; // ryGT: AMD FSR 3.1 in place of FSR 1 when fsr3_enabled is on
#endif
    HostPasses::FsrPass::Settings fsr_settings{};
    std::atomic_bool game_hdr{};
    HostPasses::PostProcessingPass::Settings pp_settings{};
    HostPasses::PostProcessingPass pp_pass;
    AmdGpu::Liverpool* liverpool;
    vk::UniqueCommandPool monitor_pool; ///< before the scheduler: it goes after the work is done
    Scheduler draw_scheduler;
    /// PERF-GT7-388: secondary command buffers for the monitor's picture in VR, each until the card ran it.
    struct MonitorList {
        vk::CommandBuffer commands;
        u64 tick;
    };
    std::vector<MonitorList> monitor_lists;
    vk::CommandBuffer BeginMonitorList();
    Scheduler present_scheduler;
    Scheduler flip_scheduler;
    Swapchain swapchain;
    Runtime runtime;
    std::unique_ptr<Rasterizer> rasterizer;
    VideoCore::TextureCache& texture_cache;
    vk::UniqueCommandPool command_pool;
    std::vector<Frame> present_frames;
    std::queue<Frame*> free_queue;
    Frame* last_submit_frame{};

public:
    /// True once a frame has been shown (it can be shown again).
    bool HasLastFrame() const {
        return last_submit_frame != nullptr;
    }

private:
    /// PERF-100: the last frame shown again, taken out of the free queue meanwhile, so the GPU
    /// thread cannot take it for a new frame (and reset its fence) while it is redrawn.
    Frame* reusing_frame{};
    std::mutex free_mutex;
    std::condition_variable free_cv;
    std::condition_variable_any frame_cv;
    std::optional<ImGui::RefCountedTexture> splash_img;
    std::vector<VAddr> vo_buffers_addr;
};

} // namespace Vulkan
