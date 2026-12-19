// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-300: the cost test of a second, sharp view (ryty_vr_focus.cpp). Nothing outside test builds.

#pragma once

#include <string>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

#include <vk_mem_alloc.h>

namespace Vulkan::RytyVr {

#if defined(RYGT_OPENXR) && defined(RYGT_VR_DEV)
/// Takes over the command functions (SHADGT_VR_FOCUS_TEST set); once, after the device is made.
void FocusStart(VmaAllocator allocator, VkDevice device, u32 side, bool (*word)(const char*));
void FocusNoteImage(VkImage image, const VkImageCreateInfo& info); ///< each native image made
void FocusNotePipeline(VkPipeline pipeline, const std::string& name); ///< its shaders' names
void FocusFlip();                                                  ///< at each flip
/// This fragment shader's descriptors have to be pushed: the second run exchanges some.
bool FocusPushes(u64 fragment_hash);
#else
inline void FocusStart(VmaAllocator, VkDevice, u32, bool (*)(const char*)) {}
inline void FocusNoteImage(VkImage, const VkImageCreateInfo&) {}
inline void FocusNotePipeline(VkPipeline, const std::string&) {}
inline void FocusFlip() {}
inline bool FocusPushes(u64) {
    return false;
}
#endif

} // namespace Vulkan::RytyVr
