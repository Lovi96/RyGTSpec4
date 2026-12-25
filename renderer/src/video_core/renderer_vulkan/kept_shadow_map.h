// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace Vulkan {

// FIX-GT7-153: the shape of GT7's whole-circuit shadow map, one per track: a square 16-bit depth
// picture of 2048 to 9216 texels, one layer, one sample (9216x9216 at Le Mans). The real-time
// cascades (1024x1024 32-bit, four layers) and the cars' shadows (1024x1024) do not match. Square
// 16-bit depth pictures of 256 to 1792 seen at the same addresses look like placeholders: the 2048
// cut-off is a heuristic, read from one PC's learned pictures.
constexpr std::uint32_t KeptShadowMapMinSize = 2048;

constexpr bool IsKeptShadowMapShape(bool depth_z16, std::uint32_t pitch, std::uint32_t height,
                                    std::uint32_t layers, std::uint32_t samples) {
    return depth_z16 && layers == 1 && samples == 1 && height >= KeptShadowMapMinSize &&
           pitch == height;
}

// FIX-GT7-337: the shape of the pictures that hold all of a circuit's baked light probes: square colour
// faces, six a probe, of every probe in one array (858 layers of 32x32 and 1024 of 128x128 with mips
// at Autopolis). The single cubes and the sets of up to 64 layers GT7 draws again as it needs them
// don't match; the 64 is a heuristic, from the pictures seen on one PC.
constexpr bool IsBakedProbeArrayShape(bool depth, std::uint32_t width, std::uint32_t height,
                                      std::uint32_t layers, std::uint32_t samples) {
    return !depth && width == height && width >= 8 && width <= 512 && layers > 64 && samples == 1;
}

// GFX-GT7-454: GT7 has two such maps on a track: the circuit's own (5120 at Lago Maggiore) and one of the whole
// surroundings (2048), which the hills read with one plain sample: a texel is metres wide there, and a tree's shadow
// became a blurred square. The shaders read it by fractions of its size, so the picture alone grows, four times each way
// (128 MB), with the viewports of what is drawn into it. The circuit's own stays as it is: a compute pass carries it from
// one picture to the next texel by texel (FIX-212). It is the larger of the two, so a map grows only while a larger one
// was drawn lately. SHADGT_GT7_FAR_SHADOW=<longest side>, 0: as the game has it; unset: 16384 in VR.
struct FarShadow {
    std::atomic<std::uint32_t> circuit_side{};  ///< the largest one drawn lately...
    std::atomic<std::uint64_t> circuit_frame{}; ///< ...and when
    std::atomic<bool> off{};                    ///< one that grew was carried over by a compute pass

    void Drawn(std::uint32_t side, std::uint64_t frame) {
        if (side >= circuit_side.load(std::memory_order_relaxed) || !Lately(frame)) {
            circuit_side.store(side, std::memory_order_relaxed);
            circuit_frame.store(frame, std::memory_order_relaxed);
        }
    }
    bool Lately(std::uint64_t frame) const {
        return frame <= circuit_frame.load(std::memory_order_relaxed) + 300;
    }
    std::uint32_t Scale(std::uint32_t side, std::uint64_t frame) const {
        static const std::uint32_t longest = [] {
            const char* const own = std::getenv("SHADGT_GT7_FAR_SHADOW");
            const char* const vr = std::getenv("SHADGT_VR");
            return own && *own ? std::uint32_t(std::strtoul(own, nullptr, 10)) : vr && !std::strcmp(vr, "1") ? 16384u : 0u;
        }();
        // Never above 2048, the surroundings' on every track: after a change of track the circuit's own may be the smaller one.
        if (!side || side > 2048 || off.load(std::memory_order_relaxed) || !Lately(frame) ||
            circuit_side.load(std::memory_order_relaxed) <= side) {
            return 1;
        }
        return std::clamp(std::min(longest, 16384u) / side, 1u, 4u);
    }
};
inline FarShadow g_far_shadow;

} // namespace Vulkan
