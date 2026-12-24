// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "video_core/amdgpu/regs_color.h"

namespace Vulkan::Gt7PauseBackdrop {

// FIX-GT7-287: GT7 samples the scene into a small target before blurring a pause
// button's background. With split HUD, the display still holds the undimmed scene.
constexpr u64 FragmentHash = 0xabe484107e4ac039ull;
constexpr u64 VertexHash = 0xabe4841096315de1ull;
constexpr u32 CaptureWidth = 150;
constexpr u32 CaptureHeight = 64;
constexpr float Brightness = 0.45f;

constexpr AmdGpu::BlendControl AttenuateColor() {
    using Blend = AmdGpu::BlendControl;
    Blend blend{};
    blend.enable = 1;
    blend.color_src_factor = Blend::BlendFactor::ConstantColor;
    blend.separate_alpha_blend = 1;
    blend.alpha_src_factor = Blend::BlendFactor::One;
    return blend;
}

} // namespace Vulkan::Gt7PauseBackdrop
