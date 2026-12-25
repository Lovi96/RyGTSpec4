// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "common/read_once.h"
#include "common/vr_switch.h"
#include "common/types.h"
#include "video_core/amdgpu/regs.h"

namespace AmdGpu {

/// FEAT-SGT-088: the values a recorder's registers have, told apart by numbers: one number for each
/// group of registers that something is made of (a draw's viewports, its targets...). A number is
/// given once and stands for one set of values, so what was made at a number is still right while
/// the group has it. Games write the same values again for most draws; those move no number.
struct RegVersions {
    enum Group : u32 { Viewport, DepthStencil, Primitive, Raster, Blend, Targets, Count };
    static constexpr u32 All = (1u << Count) - 1;

    std::array<u64, Count> at{}; ///< 0: not known
    u64 last = 0;

    /// Numbers of its own for a recorder: no two of them ever give the same one.
    static u64 NewSpace() {
        static std::atomic<u64> spaces{0};
        return (spaces.fetch_add(1, std::memory_order_relaxed) + 1) << 48;
    }
    bool Known() const {
        return at[0] != 0;
    }
    void Touch(u32 groups) {
        for (u32 group = 0; group < Count; ++group) {
            if (groups & (1u << group)) at[group] = ++last;
        }
    }
    void Forget() {
        if (Known()) at = {};
    }
};

/// Which dwords of the register blocks (RegsDelta's, 32 dwords) belong to which groups: the context
/// registers, and the block of the primitive type.
struct RegGroupMasks {
    static constexpr u32 BlockDwords = 32;
    static constexpr u32 First = 0xA000 / BlockDwords;
    static constexpr u32 Blocks = 32;
    static constexpr u32 PrimitiveBlock =
        u32(offsetof(Regs, primitive_type) / sizeof(u32) / BlockDwords);
    using Block = std::array<u32, RegVersions::Count>;
    std::array<Block, Blocks + 1> of{};

    constexpr void Cover(RegVersions::Group group, size_t offset, size_t size) {
        for (size_t dword = offset / sizeof(u32); dword * sizeof(u32) < offset + size; ++dword) {
            const u32 block = u32(dword / BlockDwords);
            // (A register outside these blocks does not compile.)
            of.at(block == PrimitiveBlock ? Blocks : block - First).at(group) |=
                1u << (dword % BlockDwords);
        }
    }
    /// The masks of a block, or null: none of the groups has a register in it.
    constexpr const Block* Of(u32 block) const {
        if (block - First < Blocks) return &of[block - First];
        return block == PrimitiveBlock ? &of[Blocks] : nullptr;
    }
};

inline constexpr RegGroupMasks GroupMasks = [] {
    using G = RegVersions;
    RegGroupMasks m;
#define COVER(group, field) m.Cover(G::group, offsetof(Regs, field), sizeof(Regs::field))
    // Rasterizer::UpdateViewportScissorState
    COVER(Viewport, screen_scissor);
    COVER(Viewport, window_scissor);
    COVER(Viewport, generic_scissor);
    COVER(Viewport, window_offset);
    COVER(Viewport, polygon_control);
    COVER(Viewport, viewport_control);
    COVER(Viewport, viewports);
    COVER(Viewport, viewport_scissors);
    COVER(Viewport, mode_control);
    COVER(Viewport, clipper_control);
    COVER(Viewport, primitive_type);
    COVER(Viewport, depth_buffer);
    COVER(Viewport, depth_control);
    COVER(Viewport, depth_shader_control);
    // UpdateDepthStencilState
    COVER(DepthStencil, depth_control);
    COVER(DepthStencil, depth_buffer);
    COVER(DepthStencil, depth_render_control);
    COVER(DepthStencil, stage_enable);
    COVER(DepthStencil, depth_bounds_min);
    COVER(DepthStencil, depth_bounds_max);
    COVER(DepthStencil, polygon_control);
    COVER(DepthStencil, poly_offset);
    COVER(DepthStencil, stencil_control);
    COVER(DepthStencil, stencil_ref_front);
    COVER(DepthStencil, stencil_ref_back);
    // UpdatePrimitiveState
    COVER(Primitive, enable_primitive_restart);
    COVER(Primitive, primitive_restart_index);
    COVER(Primitive, primitive_type);
    COVER(Primitive, polygon_control);
    COVER(Primitive, clipper_control);
    // UpdateRasterizationState (and the sample positions, SampleLocationPattern)
    COVER(Raster, line_control);
    COVER(Raster, aa_config);
    m.Cover(G::Raster, 0xA2FE * sizeof(u32), 16 * sizeof(u32));
    // UpdateColorBlendingState (RytyGhost::BlendConstantsForDraw)
    COVER(Blend, blend_constants);
    COVER(Blend, color_control);
    COVER(Blend, color_target_mask);
    COVER(Blend, depth_control);
    COVER(Blend, depth_buffer);
    COVER(Blend, depth_shader_control);
    m.Cover(G::Blend, offsetof(Regs, color_buffers), 2 * sizeof(ColorBuffer));
    m.Cover(G::Blend, offsetof(Regs, blend_control), 2 * sizeof(BlendControl));
    m.Cover(G::Blend, 0xA30E * sizeof(u32), 2 * sizeof(u32)); // the sample mask
    // NativeRenderer::ResolveTargets, but for the depth enables and clears (compared there)
    COVER(Targets, color_buffers);
    COVER(Targets, color_target_mask);
    COVER(Targets, color_control);
    COVER(Targets, depth_buffer);
    COVER(Targets, depth_view);
    COVER(Targets, depth_htile_data_base);
#undef COVER
    return m;
}();

/// Copies a block over the registers if any of it differs; the groups with a register that does.
inline u32 CopyChanged(const u32* from, u32* to, const RegGroupMasks::Block& masks) {
    u32 differs = 0;
#if defined(__AVX2__)
    __m256i now[4];
    for (u32 i = 0; i < 4; ++i) {
        now[i] = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(from + i * 8));
        const __m256i was = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(to + i * 8));
        const u32 same =
            u32(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(now[i], was))));
        differs |= (same ^ 0xFFu) << (i * 8);
    }
    if (differs == 0) return 0;
    for (u32 i = 0; i < 4; ++i) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(to + i * 8), now[i]);
    }
#else
    for (u32 i = 0; i < RegGroupMasks::BlockDwords; ++i) {
        differs |= u32(from[i] != to[i]) << i;
    }
    if (differs == 0) return 0;
    std::memcpy(to, from, RegGroupMasks::BlockDwords * sizeof(u32));
#endif
    u32 groups = 0;
    for (u32 group = 0; group < RegVersions::Count; ++group) {
        groups |= u32((differs & masks[group]) != 0) << group;
    }
    return groups;
}

/// RegsDelta::Apply, which also moves the numbers of the groups whose values it changes.
inline void ApplyVersioned(std::span<const u32> delta, Regs& regs, RegVersions& versions) {
    constexpr u32 BlockDwords = RegGroupMasks::BlockDwords;
    constexpr u32 NumBlocks = Regs::NumRegs / BlockDwords;
    u32 groups = versions.Known() ? 0 : RegVersions::All;
    for (size_t at = 0; at + 2 <= delta.size();) {
        const u32 first = delta[at];
        const u32 blocks = delta[at + 1];
        if (first >= NumBlocks || blocks == 0 || blocks > NumBlocks - first) {
            break;
        }
        const size_t count = size_t{blocks} * BlockDwords;
        if (count > delta.size() - at - 2) break;
        const u32* from = &delta[at + 2];
        u32* to = &regs.reg_array[size_t{first} * BlockDwords];
        for (u32 block = first; block < first + blocks; ++block) {
            if (const auto* masks = GroupMasks.Of(block)) {
                groups |= CopyChanged(from, to, *masks);
            } else {
                std::memcpy(to, from, BlockDwords * sizeof(u32));
            }
            from += BlockDwords;
            to += BlockDwords;
        }
        at += 2 + count;
    }
    if (groups != 0) versions.Touch(groups);
}

/// PERF-GT7-838: a headset's full draws keep dynamic state and pass too (SHADGT_VR_KEEP_SETUP=1; c: both ways,
/// compared, with what differs in the log; unset or 0: at every draw, as before). The two switches below win.
inline bool SetupKeptByDefault() {
    const char* v = std::getenv("SHADGT_VR_KEEP_SETUP");
    return !Common::VrAsked() || (v && (v[0] == '1' || v[0] == 'c'));
}
/// FEAT-SGT-088: a draw's dynamic state is worked out again only where registers it is made of
/// changed (SHADGT_STATE_VERSIONS=0: at every draw, as before; SHADGT_SETUP_AB=1 with
/// SHADGT_SEEN_AB: by phase).
inline std::atomic<bool> g_state_versions{true};
inline bool StateVersionsOn() {
    static constinit Common::ReadOnce<bool> env_once;
    const bool env = env_once([] {
        const char* v = std::getenv("SHADGT_STATE_VERSIONS");
        return v && *v ? v[0] != '0' : SetupKeptByDefault();
    });
    return env && g_state_versions.load(std::memory_order_relaxed);
}
/// FEAT-SGT-089: a draw that goes on with the pass of the draw before takes its targets as they are
/// (SHADGT_KEEP_PASS=0: looks at them again, as before; SHADGT_SETUP_AB: by phase).
inline std::atomic<bool> g_keep_pass{true};
inline bool KeepPassOn() {
    static constinit Common::ReadOnce<bool> env_once;
    const bool env = env_once([] {
        const char* v = std::getenv("SHADGT_KEEP_PASS");
        return v && *v ? v[0] != '0' : SetupKeptByDefault();
    });
    return env && g_keep_pass.load(std::memory_order_relaxed);
}

} // namespace AmdGpu
