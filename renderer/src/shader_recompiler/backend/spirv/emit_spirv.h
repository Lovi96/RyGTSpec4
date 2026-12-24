// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/profile.h"

namespace Shader::Backend::SPIRV {

/// FIX-226: float atomic min/max without VK_EXT_shader_atomic_float2 run only the integer atomic
/// the value's sign picks (SHADGT_FLOAT_ATOMIC_EXACT=0: both, as before).
bool FloatAtomicExact();

/// PERF-GTS-473: reads of a direct-eligible buffer share one direct/SSBO branch per run of reads
/// Off by default (PERF-GTS-487); SHADGT_DIRECT_LOAD_GROUPS=1 turns it on, with a store of its own.
bool DirectLoadGroupsEnabled();

/// PERF-SGT-476: bindless reads walk the direct-memory page table behind a branch, only for a
/// guest address. On by default; SHADGT_BINDLESS_WALK_BRANCH=0: on every read, as before (each
/// has a store of its own).
bool BindlessWalkBranchEnabled();

[[nodiscard]] std::vector<u32> EmitSPIRV(const Profile& profile, const RuntimeInfo& runtime_info,
                                         const IR::Program& program, Bindings& binding);

} // namespace Shader::Backend::SPIRV
