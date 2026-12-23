// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/types.h"

// FIX-GT7-302: distinct cache key for the GT7 HDR map variant. Original and
// older cached shaders cannot be selected for the two coefficient passes.
namespace Shader::Gt7Map {
// FIX-GT7-854: championship previews precede the main circuit. Two samplers
// per map plus four in the base pass use the 16 guaranteed by Vulkan.
constexpr u32 MaxMaps = 6;
constexpr u32 MaxPlanes = 2 * MaxMaps;
constexpr u64 GuestHash = 0xd9e06b3b;
constexpr u32 CodeWords = 716;
constexpr u64 CodeHash = 0xc5c158b7fc82e87dULL;
constexpr u64 Variant = 0xc5c158b7fc82e87dULL ^ 0x4d41500100000000ULL;
constexpr u32 Foreground = 0xa33a1103;
constexpr u32 Coverage = 0xa33a1104;
} // namespace Shader::Gt7Map
