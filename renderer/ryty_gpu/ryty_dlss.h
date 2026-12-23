// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// ryGT: NVIDIA DLSS upscaling, loaded at run time only when the config has "dlss_enabled":
// through Streamline's sl.dlss.dll (NVIDIA's signed files, which the launcher downloads from
// NVIDIA's GitHub; see ryty_dlssg.h), or else through the optional self-built plugin
// dlss\ryGT_dlss.dll (see rygt_dlss_api.h). NVIDIA's DLSS SDK cannot be part of this GPL library.

#pragma once

#include <functional>
#include <string_view>
#include <vector>

#include "common/types.h"
#include "ryty_gpu/ryty_upscale.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"
#include "ryty_gpu/rygt_dlss_api.h"

namespace Vulkan { struct DlssTiming; }

namespace Vulkan::RytyDlss {

/// Loads the plugin when DLSS is on; true when it is loaded.
bool Load();

/// Adds the instance extensions DLSS needs that the system offers.
void AddInstanceExtensions(std::vector<const char*>& extensions,
                           const std::vector<vk::ExtensionProperties>& available);

/// Adds the device extensions DLSS needs through add_extension (which checks availability).
void AddDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical_device,
                         const std::function<bool(std::string_view)>& add_extension);

/// Starts DLSS on the created device. False (DLSS off) when the plugin or NGX refuses.
bool Init(vk::Instance instance, vk::PhysicalDevice physical_device, vk::Device device);

/// Releases DLSS; the device must be idle.
void Shutdown();

bool TemporalRequested();
bool TemporalEnabled();
RygtDlssQuality Quality();
bool GetOptimalSettings(u32 width, u32 height, RygtDlssQuality quality,
                        RygtDlssOptimalSettings& settings);
bool EvaluateTemporal(vk::CommandBuffer cmdbuf, const RygtDlssFrame& frame);
/// FEAT-SGT-493: DLSS 5 neural rendering through the plugin: 0 done, 2 not this frame, 1 failed.
int EvaluateNeural(vk::CommandBuffer cmdbuf, const RygtDlssNeuralFrame& frame);
/// Whether DLSS can scale input_size to output_size now.
bool CanScale(vk::Extent2D input_size, vk::Extent2D output_size);

/// UI-HIRES: scales the game picture (readable by shaders) into an R16G16B16A16 output image
/// with storage usage, left in the general layout. False when DLSS is off or failed.
bool ScaleInto(vk::CommandBuffer cmdbuf, vk::Image input_image, vk::ImageView input,
               vk::Format input_format, vk::Extent2D input_size, vk::Image output_image,
               vk::ImageView output, vk::Extent2D output_size);

/// Scales the game picture into an output image at the window size, like the FSR pass.
class Pass {
public:
    void Create(vk::Device device, VmaAllocator allocator, u32 num_images);

    /// Returns the scaled picture, or input when DLSS is off or cannot scale this size.
    /// temporal (DLSS-GT7-001, may be null): the frame's depth, motion vectors and jitter.
    vk::ImageView Render(vk::CommandBuffer cmdbuf, vk::Image input_image, vk::ImageView input,
                         vk::Format input_format, vk::Extent2D input_size,
                         vk::Extent2D output_size,
                         const RytyUpscale::TemporalInputs* temporal = nullptr, DlssTiming* timing = nullptr);

private:
    struct Img {
        u8 id{};
        bool dirty{true};
        VideoCore::UniqueImage output_image;
        vk::UniqueImageView output_image_view;
    };

    void CreateImages(Img& img) const;

    vk::Device device{};
    VmaAllocator allocator{};
    vk::Extent2D cur_size{};
    u32 cur_image{};
    std::vector<Img> available_imgs;
    bool failed{};
};

} // namespace Vulkan::RytyDlss
