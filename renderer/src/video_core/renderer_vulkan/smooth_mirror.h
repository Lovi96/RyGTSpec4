// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace AmdGpu {
union Regs;
}
namespace Shader {
struct HwFragmentRuntimeInfo;
}

namespace Vulkan {

class Instance;
struct GraphicsPipelineKey;

/// FEAT-SGT-511 (SHADGT_GT7_WET_MIRROR_SMOOTH=4|8|16|32|64; off): GT7 mirrors the world in a wet road with a picture of
/// 512x256 pixels, one sample each. A lamp far away is smaller than one of them: the picture has it, very bright,
/// or not at all, so its light on the road came and went in waves. With the switch the passes into that picture
/// are drawn with several samples a pixel into pictures of our own and averaged into the game's when a pass ends.
/// The shaders still run once a pixel, and whatever reads the game's pictures finds them as before.
namespace SmoothMirror {

/// The switch counts samples for each of the 512x256 pixels the game plans. From 16 on the picture itself is larger
/// too, in both directions by a power of two: 16 and 32 are 1024x512 with 4 and 8 samples, 64 is 2048x1024 with 4.
struct Choice {
    u32 steps = 0;   ///< powers of two the picture is larger by
    u32 samples = 1; ///< a pixel; 1: off
};
constexpr Choice ChoiceOf(u32 asked) {
    switch (asked) {
    case 4: return {0, 4};
    case 8: return {0, 8};
    case 16: return {1, 4};
    case 32: return {1, 8};
    case 64: return {2, 4};
    default: return {};
    }
}

/// The width the game itself plans: GT7 512, GT Sport 1024 (FEAT-GTS-537, SHADGT_GTS_WET_MIRROR_SMOOTH; its picture is
/// drawn and made smaller as GT7's is). Set once, before the game starts.
inline u32 g_width = 512;
/// The steps the game was made to plan its picture larger by. Set once, before the game starts (Gt7WetMirrorSize).
inline u32 g_steps = 0;
inline u32 Width() noexcept {
    return g_width << g_steps;
}
inline u32 Height() noexcept {
    return Width() / 2;
}

/// The samples a pixel, 1: off (also where the device cannot draw the two formats with that many).
u32 Samples(const Instance& instance) noexcept;
/// The pictures could not be made: off from the next draw on.
void TurnOff() noexcept;
/// Whether the registers' draw goes into a picture of that shape. By the registers alone, so every thread that
/// makes a pipeline key of them gets the same one.
bool Is(const AmdGpu::Regs& regs) noexcept;
/// The pixel shader of such a draw runs once a pixel, also where it asks for its inputs at the sample.
void ShaderRate(const Instance& instance, const AmdGpu::Regs& regs, Shader::HwFragmentRuntimeInfo& fs) noexcept;
/// The pipeline of such a draw rasterizes the samples. After the stages are known: they see the game's one.
void Key(const Instance& instance, const AmdGpu::Regs& regs, GraphicsPipelineKey& key) noexcept;

} // namespace SmoothMirror
} // namespace Vulkan