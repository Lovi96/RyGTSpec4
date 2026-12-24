// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/diagnostics.h"
#include "common/types.h"

#include <atomic>
#include <cstdlib>

namespace Shader {

/// FIX-SGT-289 (RyGT #220): relaxed float's default when SHADGT_RELAXED_FLOAT is not set. The
/// pipeline cache sets it from the GPU before any shader is translated: off on NVIDIA drivers
/// 600 and newer, where GT7's tyres drew black with it; on everywhere else.
inline std::atomic<bool> relaxed_float_default{true};

/// PERF-GT7-318: whether multiply-adds are joined when SHADGT_JOINED_MAD is not set. The pipeline cache sets it before
/// any shader is translated: on where it was measured (GT7, NVIDIA, bindless), off everywhere else.
inline std::atomic<bool> joined_mad_default{false};

/// PERF-SGT-479 (SHADGT_JOINED_MAD=1 or 0; unset: joined_mad_default; graphics stages): the PS4's multiply-add
/// instructions (V_MAC, V_MAD, V_MADMK, V_MADAK) as one fused operation instead of a multiply and an
/// add, which NVIDIA's compiler never joins under NoContraction. The PS4 rounds after the multiply
/// too, so last bits may differ: two shaders that work the same position out by different instructions
/// may no longer agree. Own shader store.
inline bool JoinedMad() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_JOINED_MAD");
        if (env && (env[0] == '0' || env[0] == '1')) {
            return env[0] == '1';
        }
        return joined_mad_default.load(std::memory_order_relaxed);
    }();
    return on;
}

/// PERF-SGT-263 (on by default since PERF-SGT-269, except on NVIDIA drivers 600+ since
/// FIX-SGT-289; SHADGT_RELAXED_FLOAT=0 turns it off, =1 on): float operations are translated without NoContraction
/// and without the denorm-preserve and signed-zero/inf/NaN-preserve modes, so the driver may fuse
/// and reorder them. GT7's median pixel shaders compiled 9.9% faster on an RTX 4070 (566.36);
/// results may differ in the last bits. Flush-to-zero and rounding modes stay. Own shader store.
inline bool RelaxedFloat() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RELAXED_FLOAT");
        if (env && (env[0] == '0' || env[0] == '1')) {
            return env[0] == '1';
        }
        return relaxed_float_default.load(std::memory_order_relaxed); // FIX-SGT-289
    }();
    return on;
}

/// PERF-SGT-264 (off by default again since PERF-SGT-270; SHADGT_INTERP_BY_ATTRIBUTE=1 turns it on): where pixel inputs are interpolated by hand
/// (NVIDIA by default), only the attributes the program also reads with V_INTERP_MOV are; the
/// others use the GPU's interpolation, as AMD's older compiler already does (PERF-SGT-151).
/// About 13% of a median GT7 pixel shader's value operations were hand interpolation.
inline bool InterpByAttribute() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_INTERP_BY_ATTRIBUTE");
        return env && env[0] == '1'; // PERF-SGT-270: off by default (GT Sport loading-screen artifacts)
    }();
    return on;
}

struct Profile {
    /// D2: guest buffers that are only read are read through the direct-memory page table.
    bool direct_buffers{};
    u32 max_viewport_width{};
    u32 max_viewport_height{};
    u32 max_shared_memory_size{};
    u32 supported_spirv{0x00010000};
    u32 subgroup_size{};
    u32 sparse_page_shift{};
    bool support_int8{};
    bool support_int16{};
    bool support_int64{};
    bool support_float16{};
    bool support_float64{};
    bool supports_denorm_behavior_independence{};
    bool supports_rounding_mode_independence{};
    bool support_fp16_denorm_preserve{};
    bool support_fp16_denorm_flush{};
    bool support_fp16_round_to_zero{};
    bool support_fp32_denorm_preserve{};
    bool discard_kills{}; ///< FIX-223
    bool support_fp32_denorm_flush{};
    bool support_fp32_round_to_zero{};
    bool support_fp64_denorm_preserve{};
    bool support_fp64_denorm_flush{};
    bool support_fp64_round_to_zero{};
    bool support_fp16_signed_zero_inf_nan_preserve{};
    bool support_fp32_signed_zero_inf_nan_preserve{};
    bool support_fp64_signed_zero_inf_nan_preserve{};
    bool supports_image_load_store_lod{};
    bool supports_native_cube_calc{};
    bool native_cube_sampling{};
    bool supports_trinary_minmax{};
    bool supports_buffer_fp32_atomic_min_max{};
    bool supports_image_fp32_atomic_min_max{};
    bool supports_buffer_int64_atomics{};
    bool supports_shared_int64_atomics{};
    bool supports_workgroup_explicit_memory_layout{};
    bool supports_amd_shader_explicit_vertex_parameter{};
    bool supports_fragment_shader_barycentric{};
    bool supports_shader_subgroup_clock{};
    /// AMD-311: which of the six vertex orders per-vertex reads use with AMD's explicit vertex
    /// parameter extension (index into AmdVertexOrders in spirv_emit_context.cpp; 0 as before).
    u32 amd_vertex_order{};
    /// AMD-313: FIX-215/216's NaN rules for MED3/MIN3/MAX3 on AMD's trinary path (default on).
    bool amd_nan_rules{true};
    /// FIX-GT7-138: FIX-215's NaN rule for MED3 on GPUs without the trinary extension too (NVIDIA,
    /// Intel; default on, SHADGT_MED3_NAN=0 turns it off).
    bool med3_nan_rule{true};
    /// AMD-306: pixel shaders keep whole quads and reconverge at the end of branches
    /// (VK_KHR_shader_quad_control, VK_KHR_shader_maximal_reconvergence), so texture samples in
    /// branches get their derivatives from all four pixels as on the PS4.
    bool supports_quad_derivatives{};
    /// AMD-307: with AMD's explicit vertex parameter extension, per-vertex reads find the vertex
    /// order matching the barycentrics per triangle. Stages that write the position also write it
    /// to OrderCheckRefLocation (interpolated) and OrderCheckVertexLocation (per vertex); the
    /// pixel shader keeps the order whose blend of the per-vertex copy equals the interpolated one.
    bool vertex_order_check{};
    bool has_broken_spirv_clamp{};
    bool lower_left_origin_mode{};
    bool needs_manual_interpolation{};
    /// PERF-SGT-151: AMD's older compiler interpolates by hand only the attributes the program
    /// also reads with V_INTERP_MOV (SHADGT_MANUAL_INTERP_ALL=1: every attribute).
    bool manual_interp_mov_only{};
    bool needs_lds_barriers{};
    /// FIX-188: #65's Intel Arc translation (memory-only compute barriers, 64-bit shared memory
    /// as two 32-bit halves); other GPUs keep the translation they had before it.
    bool intel_arc_workarounds{};
    bool needs_buffer_offsets{};
    bool needs_unorm_fixup{};
    bool needs_clip_distance_emulation{};
    bool supports_shader_stencil_export{};
    /// FEAT-SGT-082 (SHADGT_BINDLESS=1): buffers through the per-stage table of device addresses,
    /// pictures and samplers through the heap (set 0); no per-stage descriptor sets.
    bool bindless{};
    /// DIAG-GTS-459 (SHADGT_DIAG_LDS_READS=1): GPU address of 64 slots of two u32 counters a hull
    /// shader's emulated LDS reads add to (reads, reads outside the patch); 0: off.
    u64 lds_read_counters{};
    /// FIX-SGT-143 (RyGT #86): extra per-vertex attributes hull and domain shaders declare and
    /// keep in use (Vulkan::TessAttrPad(); AMD 1).
    u32 tess_attr_pad{};
    /// DIAG-SGT-144 (RyGT #86, SHADGT_DIAG_TES_DUMP=<hex hash>): GPU address of a host-visible dump
    /// buffer the domain shader `tes_dump_hash` appends its output vertices and patches to.
    u64 tes_dump_address{};
    u64 tes_dump_hash{};

    bool TesDump(u64 pgm_hash) const {
        // Diagnostics builds only: a constant false in Release drops every dump and trace.
        return Common::DiagnosticsBuilt && tes_dump_address != 0 && pgm_hash == tes_dump_hash;
    }

    bool operator==(const Profile&) const = default;
};

} // namespace Shader
