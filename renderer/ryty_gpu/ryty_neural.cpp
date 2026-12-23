// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ryty_gpu/ryty_neural.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <utility>

#include "common/logging/log.h"
#include "ryty_gpu/ryty_dlss.h"
#include "video_core/host_shaders/neural_encode_comp.h"
#include "video_core/host_shaders/neural_resolve_comp.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan::RytyNeural {

namespace {

constexpr vk::Format WorkFormat = vk::Format::eR8G8B8A8Unorm; // what the model is known to take
constexpr vk::ImageSubresourceRange ColorRange{
    .aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1};

struct Constants {
    float strength;
    u32 swap_rb;
};

float Setting(const char* value, float fallback, float low, float high) {
    if (!value || !*value) {
        return fallback;
    }
    char* end = nullptr;
    const float number = std::strtof(value, &end);
    return end != value && std::isfinite(number) ? std::clamp(number, low, high) : fallback;
}

struct Settings {
    float scale = Setting(std::getenv("SHADGT_DLSS_NEURAL_SCALE"), 0.5f, 0.25f, 1.0f);
    float strength = Setting(std::getenv("SHADGT_DLSS_NEURAL_STRENGTH"), 1.0f, 0.0f, 1.0f);
    float detail = Setting(std::getenv("SHADGT_DLSS_NEURAL_DETAIL"), 1.0f, 0.0f, 1.0f);
    float local_tone = Setting(std::getenv("SHADGT_DLSS_NEURAL_TONE"), 0.0f, 0.0f, 1.0f);
    u32 style = static_cast<u32>(Setting(std::getenv("SHADGT_DLSS_NEURAL_STYLE"), 1.0f, 0.0f, 2.0f));
    bool model_motion = Setting(std::getenv("SHADGT_DLSS_NEURAL_MOTION"), 0.0f, 0.0f, 1.0f) >= 0.5f;
    bool no_history = Setting(std::getenv("SHADGT_DLSS_NEURAL_NO_HISTORY"), 0.0f, 0.0f, 1.0f) >= 0.5f;
    u32 preset =
        static_cast<u32>(Setting(std::getenv("SHADGT_DLSS_NEURAL_PRESET"), 0.0f, 0.0f, 2.0f));
};

const Settings& GetSettings() {
    static const Settings settings;
    return settings;
}

/// The model's working size: even, and never under 64 pixels a side.
vk::Extent2D WorkSize(vk::Extent2D scene) {
    const float scale = GetSettings().scale;
    if (scale >= 1.0f) {
        return scene;
    }
    const auto side = [&](u32 full) {
        const u32 part = static_cast<u32>(std::lround(full * scale)) & ~1u;
        return std::clamp(part, std::min(64u, full), full);
    };
    return {side(scene.width), side(scene.height)};
}

void Transit(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageLayout from, vk::ImageLayout to) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &barrier,
    });
}

} // namespace

bool Requested() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_DLSS_NEURAL");
        return env && env[0] == '1';
    }();
    return on;
}

bool Pass::CreatePipelines(vk::Device device) {
    auto [sampler_result, new_sampler] = device.createSamplerUnique(vk::SamplerCreateInfo{
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    });
    if (sampler_result != vk::Result::eSuccess) {
        return false;
    }
    sampler = std::move(new_sampler);
    std::array<vk::DescriptorSetLayoutBinding, 4> bindings{};
    for (u32 i = 0; i < bindings.size(); ++i) {
        bindings[i] = {.binding = i,
                       .descriptorType = i < 2 ? vk::DescriptorType::eStorageImage
                                               : vk::DescriptorType::eCombinedImageSampler,
                       .descriptorCount = 1,
                       .stageFlags = vk::ShaderStageFlagBits::eCompute};
    }
    auto [set_result, new_set_layout] =
        device.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
    if (set_result != vk::Result::eSuccess) {
        return false;
    }
    set_layout = std::move(new_set_layout);
    const vk::PushConstantRange range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = sizeof(Constants)};
    auto [layout_result, new_layout] =
        device.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1,
            .pSetLayouts = &set_layout.get(),
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        });
    if (layout_result != vk::Result::eSuccess) {
        return false;
    }
    layout = std::move(new_layout);
    const auto build = [&](const auto& code, vk::UniquePipeline& pipeline) {
        const vk::ShaderModule module = CompileSPV(code, device);
        if (!module) {
            return false;
        }
        auto [result, made] =
            device.createComputePipelineUnique({}, vk::ComputePipelineCreateInfo{
                                                       .stage{
                                                           .stage = vk::ShaderStageFlagBits::eCompute,
                                                           .module = module,
                                                           .pName = "main",
                                                       },
                                                       .layout = layout.get(),
                                                   });
        device.destroyShaderModule(module);
        if (result != vk::Result::eSuccess) {
            return false;
        }
        pipeline = std::move(made);
        return true;
    };
    return build(NEURAL_ENCODE_COMP, encode) && build(NEURAL_RESOLVE_COMP, resolve);
}

bool Pass::CreateTextures(vk::Device device, VmaAllocator allocator, vk::Extent2D size) {
    scene_size = size;
    work_size = WorkSize(size);
    gap = true;
    for (Texture* texture : {&seen, &answer}) {
        texture->view.reset();
        texture->image.Destroy();
        texture->image = VideoCore::UniqueImage(device, allocator);
        texture->image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = WorkFormat,
            .extent{.width = work_size.width, .height = work_size.height, .depth = 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
                     vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        auto [result, view] = device.createImageViewUnique(vk::ImageViewCreateInfo{
            .image = texture->image,
            .viewType = vk::ImageViewType::e2D,
            .format = WorkFormat,
            .subresourceRange = ColorRange,
        });
        if (result != vk::Result::eSuccess) {
            return false;
        }
        texture->view = std::move(view);
    }
    return true;
}

void Pass::Dispatch(vk::CommandBuffer cmdbuf, vk::Pipeline pipeline, const Inputs& inputs,
                    vk::Extent2D size) {
    // Each shader only reads the bindings it declares a use of; the others' layouts do not matter.
    const std::array<vk::DescriptorImageInfo, 4> images{{
        {.imageView = inputs.scene_view, .imageLayout = vk::ImageLayout::eGeneral},
        {.imageView = *seen.view, .imageLayout = vk::ImageLayout::eGeneral},
        {.sampler = *sampler,
         .imageView = *seen.view,
         .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        {.sampler = *sampler,
         .imageView = *answer.view,
         .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
    }};
    std::array<vk::WriteDescriptorSet, 4> writes{};
    for (u32 i = 0; i < writes.size(); ++i) {
        writes[i] = {.dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType = i < 2 ? vk::DescriptorType::eStorageImage
                                             : vk::DescriptorType::eCombinedImageSampler,
                     .pImageInfo = &images[i]};
    }
    const Constants constants{GetSettings().strength, inputs.swap_rb ? 1u : 0u};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *layout, 0, writes);
    cmdbuf.pushConstants(*layout, vk::ShaderStageFlagBits::eCompute, 0,
                         static_cast<u32>(sizeof(constants)), &constants);
    cmdbuf.dispatch((size.width + 7) / 8, (size.height + 7) / 8, 1);
}

void Pass::Render(vk::Device device, VmaAllocator allocator, vk::CommandBuffer cmdbuf,
                  const Inputs& inputs) {
    if (failed) {
        return;
    }
    if ((!resolve && !CreatePipelines(device)) ||
        (inputs.scene_size != scene_size && !CreateTextures(device, allocator, inputs.scene_size))) {
        failed = true;
        LOG_ERROR(Render_Vulkan, "FEAT-SGT-493: DLSS 5 off, its passes could not be made");
        return;
    }
    // Both pictures are written whole every frame: what they held is dropped. The scene, written by
    // DLSS just before, is made visible by the same (all commands) barrier.
    Transit(cmdbuf, inputs.scene, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral);
    Transit(cmdbuf, seen.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral);
    Transit(cmdbuf, answer.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral);
    Dispatch(cmdbuf, *encode, inputs, work_size);
    Transit(cmdbuf, seen.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal);

    const Settings& settings = GetSettings();
    const auto image = [&](Texture& texture) {
        return RygtDlssImage{static_cast<VkImage>(static_cast<vk::Image>(texture.image)),
                             static_cast<VkImageView>(*texture.view),
                             static_cast<VkFormat>(WorkFormat), work_size.width, work_size.height};
    };
    RygtDlssNeuralFrame frame{};
    frame.struct_size = sizeof(frame);
    frame.version = RYGT_DLSS_NEURAL_API_VERSION;
    frame.frame_id = inputs.frame_id;
    frame.color = image(seen);
    frame.depth = inputs.depth;
    frame.motion = inputs.motion;
    frame.output = image(answer);
    frame.flags = (inputs.depth_inverted ? RYGT_DLSS_NEURAL_DEPTH_INVERTED : 0u) |
                  (inputs.reset || gap || settings.no_history ? RYGT_DLSS_NEURAL_RESET : 0u);
    // In pixels of the motion picture, as DLSS takes them (and VODKA passes them). Whether the model
    // wants pixels of its own size instead is not documented: the switch is there to find out.
    frame.motion_scale_x = inputs.motion_scale_x;
    frame.motion_scale_y = inputs.motion_scale_y;
    if (settings.model_motion && inputs.motion.width && inputs.motion.height) {
        frame.motion_scale_x *= float(work_size.width) / float(inputs.motion.width);
        frame.motion_scale_y *= float(work_size.height) / float(inputs.motion.height);
    }
    frame.preset = settings.preset;
    frame.style = settings.style;
    frame.detail = settings.detail;
    frame.local_tone = settings.local_tone;
    const int result = RytyDlss::EvaluateNeural(cmdbuf, frame);
    gap = result != 0;
    if (result != 0) {
        if (result != 2) {
            failed = true;
            LOG_WARNING(Render_Vulkan, "FEAT-SGT-493: DLSS 5 neural rendering is off for this run");
        }
        return;
    }
    Transit(cmdbuf, answer.image, vk::ImageLayout::eGeneral,
            vk::ImageLayout::eShaderReadOnlyOptimal);
    Dispatch(cmdbuf, *resolve, inputs, scene_size);
    Transit(cmdbuf, inputs.scene, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral);
    if (!logged) {
        logged = true;
        LOG_WARNING(Render_Vulkan,
                    "FEAT-SGT-493: DLSS 5 neural rendering on: scene {}x{}, model at {}x{}, style {}, "
                    "preset {}, strength {:.2f}, motion in {} pixels{}",
                    scene_size.width, scene_size.height, work_size.width, work_size.height,
                    settings.style, settings.preset, settings.strength,
                    settings.model_motion ? "model" : "scene",
                    settings.no_history ? ", no history" : "");
    }
}

} // namespace Vulkan::RytyNeural
