// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "video_core/amdgpu/regs_color.h"

namespace Vulkan::Gt7PauseBackdrop {

// FIX-GT7-287: GT7 samples the scene into a small target before blurring a pause
// button's background. With split HUD, the display still holds the undimmed scene.
// FIX-GT7-816: the high half belongs to a game version's library shaders: 0xabe48410 in 1.71,
// 0x34c21991 in 1.73. Compared with IsLibraryShader.
constexpr u32 FragmentHash = 0x7e4ac039u;
constexpr u32 VertexHash = 0x96315de1u;
constexpr bool IsLibraryShader(u64 hash, u32 low) {
    return u32(hash) == low && (hash >> 32 == 0xabe48410u || hash >> 32 == 0x34c21991u);
}
constexpr u32 CaptureWidth = 150;
constexpr u32 CaptureHeight = 64;
constexpr float Brightness = 0.45f;
// FIX-GT7-860: the half-resolution dialog capture varies in height by
// submenu. Its background is behind the same 50% dimmer as the paused HUD.
constexpr u32 PanelWidth = 360;
constexpr float PanelBrightness = 0.5f;

constexpr bool IsCaptureHeight(u32 height) {
    // The scratch target stores both blur passes, padded to tile rows.
    return height == CaptureHeight || (height >= 512 && height <= 1088);
}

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
