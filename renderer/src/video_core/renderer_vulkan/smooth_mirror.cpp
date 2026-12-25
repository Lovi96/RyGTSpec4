// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstdlib>

#include "common/game_title.h"
#include "common/logging/log.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/smooth_mirror.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"

namespace Vulkan::SmoothMirror {

namespace {

std::atomic<bool> g_off{false};

u32 Asked(const Instance& instance) {
    const char* const env = std::getenv(Common::IsGt7() ? "SHADGT_GT7_WET_MIRROR_SMOOTH" : "SHADGT_GTS_WET_MIRROR_SMOOTH");
    const Choice choice = ChoiceOf(env ? u32(std::strtoul(env, nullptr, 10)) : 0);
    if ((!Common::IsGt7() && g_width == 512) || choice.samples == 1) { // (GT Sport: 1024 once its plan is changed)
        return 1;
    }
    // The larger picture could not be planned (another version of the game): the most samples in its own.
    const u32 asked = choice.steps == g_steps ? choice.samples : 8;
    const auto flag = static_cast<vk::SampleCountFlagBits>(asked);
    const auto takes = [&](vk::Format format, vk::ImageUsageFlags usage) {
        const auto answer = instance.GetPhysicalDevice().getImageFormatProperties(
            format, vk::ImageType::e2D, vk::ImageTiling::eOptimal, usage, {});
        return answer.result == vk::Result::eSuccess && bool(answer.value.sampleCounts & flag);
    };
    const bool can = bool(instance.GetColorSampleCounts() & flag) && bool(instance.GetDepthSampleCounts() & flag) &&
                     takes(vk::Format::eB10G11R11UfloatPack32, vk::ImageUsageFlagBits::eColorAttachment) &&
                     takes(vk::Format::eD32SfloatS8Uint, vk::ImageUsageFlagBits::eDepthStencilAttachment);
    LOG_WARNING(Render_Vulkan, "FEAT-SGT-511: the wet road's mirror, {}x{}, with {} samples a pixel: {}", Width(), Height(), asked,
                can ? "on" : "not possible on this graphics card");
    return can ? asked : 1;
}

} // namespace

u32 Samples(const Instance& instance) noexcept {
    static const u32 samples = Asked(instance);
    return g_off.load(std::memory_order_relaxed) ? 1 : samples;
}

void TurnOff() noexcept {
    g_off.store(true, std::memory_order_relaxed);
}

bool Is(const AmdGpu::Regs& regs) noexcept {
    const auto& depth = regs.depth_buffer;
    const bool has_depth = depth.DepthValid();
    if (has_depth ? depth.z_info.format != AmdGpu::DepthBuffer::ZFormat::Z32Float || !depth.StencilValid() ||
                        depth.NumSamples() != 1 || depth.Pitch() != Width() || depth.Height() != Height()
                  : depth.StencilValid()) {
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable) {
        return has_depth;
    }
    const auto drawn = [&](u32 cb) {
        return bool(regs.color_buffers[cb]) && regs.color_target_mask.GetMask(cb) != 0;
    };
    for (u32 cb = 1; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        if (drawn(cb)) {
            return false;
        }
    }
    if (!drawn(0)) {
        return has_depth;
    }
    const auto& color = regs.color_buffers[0];
    return color.Pitch() == Width() && color.Height() == Height() && color.NumSamples() == 1 &&
           color.GetDataFmt() == AmdGpu::DataFormat::Format10_11_11 &&
           color.GetNumberFmt() == AmdGpu::NumberFormat::Float;
}

[[gnu::noinline]] void ShaderRate(const Instance& instance, const AmdGpu::Regs& regs,
                                  Shader::HwFragmentRuntimeInfo& fs) noexcept {
    if (Samples(instance) == 1 || !(fs.addr_flags.persp_sample_ena || fs.addr_flags.linear_sample_ena) ||
        !Is(regs)) {
        return;
    }
    fs.mrtz_mask |= Shader::HwFragmentRuntimeInfo::MrtzPixelRate;
}

[[gnu::noinline]] void Key(const Instance& instance, const AmdGpu::Regs& regs, GraphicsPipelineKey& key) noexcept {
    const u32 samples = Samples(instance);
    if (samples == 1 || key.num_samples != 1 || !Is(regs)) {
        return;
    }
    key.num_samples = static_cast<u8>(samples);
    if (regs.depth_buffer.DepthValid()) {
        key.depth_samples = static_cast<u8>(samples);
    }
    if (key.color_samples[0] != 0) {
        key.color_samples[0] = static_cast<u8>(samples);
    }
}

} // namespace Vulkan::SmoothMirror