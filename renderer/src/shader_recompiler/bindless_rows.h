// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdlib>
#include "shader_recompiler/direct_learning.h"
#include "shader_recompiler/info.h"

namespace Shader {

/// PERF-SGT-478 (SHADGT_BINDLESS_CONSTANTS, on by default; =0 off; bindless only): a stage's
/// flattened user data is read by its device address, without a bounds check. Every read is at an
/// offset fixed in the translation, inside what the binder always uploads. In GT7's heaviest domain
/// shader, whose 90 buffer reads are all such constants, the draw took 28-32% less GPU time (RTX 4070
/// Laptop, a test of its own). Own shader store.
inline bool BindlessConstantsByAddress() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_BINDLESS_CONSTANTS");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// Whether a buffer's row in its stage's bindless table holds a device address (mode 2; mode 1, a
/// guest address, where the shader walks the page table) and not a slot of the heap (mode 3). The
/// translation reads the buffer that way without looking at the row, so whatever writes rows must
/// ask here too.
inline bool BindlessAddressRow(const Info& info, const BufferResource& desc) {
    if (desc.buffer_type == BufferType::Flatbuf) {
        return BindlessConstantsByAddress();
    }
    return info.uses_direct &&
           (desc.IsDirectEligible() ||
            // PERF-SGT-477: no page table, but the address stays: hulls read faster through it.
            (DirectLearning::TessInPlace() && DirectLearning::IsTessStage(info.sw_stage) &&
             desc.IsDirectCandidate()));
}

/// The row a binder keeps for a bound buffer until its table is written: {offset to add, 0, whether
/// the shader reads it unchecked (then it must be bound), mode}.
inline std::array<u32, 4> BindlessBoundRow(const Info& info, const BufferResource& desc, u32 adjust) {
    const bool address = BindlessAddressRow(info, desc);
    return {adjust, 0u, address && desc.buffer_type == BufferType::Flatbuf ? 1u : 0u, address ? 2u : 3u};
}

} // namespace Shader
