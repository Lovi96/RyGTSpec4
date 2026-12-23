// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"
#include "ryty_gpu/rygt_dlss_api.h"

/// FEAT-SGT-493: NVIDIA DLSS 5 neural rendering (SHADGT_DLSS_NEURAL=1), as VODKA 0.9.1 does it: the
/// model gets an 8-bit copy of the picture with the frame's depth and motion vectors, and its change
/// is laid back on the picture. Here it runs on the scene temporal DLSS rebuilt (GtsDlssPass), before
/// the HUD is drawn. The model is reached through dlss\ryGT_dlss.dll (RygtDlss_EvaluateNeural).
namespace Vulkan::RytyNeural {

bool Requested();

struct Inputs {
    vk::Image scene; ///< RGBA16F, display-encoded SDR, storage usage, general layout; changed in place
    vk::ImageView scene_view;
    vk::Extent2D scene_size;
    bool swap_rb; ///< the scene is held with red and blue exchanged
    RygtDlssImage depth;
    RygtDlssImage motion;
    float motion_scale_x;
    float motion_scale_y;
    bool depth_inverted;
    bool reset;
    u64 frame_id;
};

class Pass {
public:
    /// Records the pass. The scene stays as it was when the model is not there or fails; a failure
    /// ends neural rendering for the run. The scene must be idle when its size changes.
    void Render(vk::Device device, VmaAllocator allocator, vk::CommandBuffer cmdbuf,
                const Inputs& inputs);

private:
    struct Texture {
        VideoCore::UniqueImage image;
        vk::UniqueImageView view;
    };
    bool CreatePipelines(vk::Device device);
    bool CreateTextures(vk::Device device, VmaAllocator allocator, vk::Extent2D scene_size);
    void Dispatch(vk::CommandBuffer cmdbuf, vk::Pipeline pipeline, const Inputs& inputs,
                  vk::Extent2D size);

    vk::UniqueSampler sampler;
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout layout;
    vk::UniquePipeline encode, resolve;
    Texture seen, answer;
    vk::Extent2D scene_size{}, work_size{};
    bool gap = true; ///< the frame before had no pass: the model's history starts over
    bool failed = false;
    bool logged = false;
};

} // namespace Vulkan::RytyNeural
