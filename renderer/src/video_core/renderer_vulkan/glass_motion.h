// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>

#include "common/types.h"
#include "ryty_gpu/ryty_vr.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"

/// GFX-GT7-456: GT7's glass writes the motion of its car over that of what is seen through it, and the temporal smoothing
/// then looks the signs behind another car's windows up in the wrong place: smeared all over while the cars turn. So in the
/// headset a draw mixed into the picture leaves the motion alone if it leaves the depth alone, or if it is glass. Glass is
/// drawn twice, first a tint that only darkens, then with the same triangles what it reflects, which writes the depth. A
/// fence's mesh does so too, but has no tint: it keeps its motion, or it falls to pieces. SHADGT_VR_GLASS_MOTION=1: as the game does.
namespace Vulkan::GlassMotion {

/// Mixed into the picture, with a motion of its own: whether that is written depends on the draw, not on the pipeline alone.
inline bool Concerns(const GraphicsPipelineKey& key) {
    const auto& motion = key.color_buffers[1];
    if (!key.blend_controls[0].enable || !key.write_masks[1] || motion.data_format != AmdGpu::DataFormat::Format16_16 ||
        motion.num_format != AmdGpu::NumberFormat::Float || !RytyVr::FocusWanted()) {
        return false;
    }
    static const bool as_game = [] {
        const char* const env = std::getenv("SHADGT_VR_GLASS_MOTION");
        return env && env[0] == '1';
    }();
    return !as_game;
}

/// Asked for each draw (again if it is recorded again), in the game's order, on the thread that records them.
inline bool Leaves(const GraphicsPipelineKey& key, const AmdGpu::Regs& regs) {
    if (!Concerns(key)) return false;
    struct Triangles {
        VAddr indices = 0;
        u32 count = 0;
        bool operator==(const Triangles&) const = default;
    };
    static thread_local std::array<Triangles, 64> tinted{}; // the last ones; the reflection comes a few draws later
    static thread_local size_t next = 0;
    const Triangles now{regs.index_base_address.Address<VAddr>(), regs.num_indices};
    if (!regs.depth_control.depth_enable || !regs.depth_control.depth_write_enable) {
        const auto& mix = key.blend_controls[0];
        if (mix.color_src_factor == AmdGpu::BlendControl::BlendFactor::Zero &&
            mix.color_dst_factor == AmdGpu::BlendControl::BlendFactor::SrcColor) {
            tinted[next++ % tinted.size()] = now;
        }
        return true;
    }
    return std::ranges::find(tinted, now) != tinted.end();
}

} // namespace Vulkan::GlassMotion
