// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-300: the cost test of a second, sharp view (ryty_vr_focus.cpp). Nothing outside test builds.

#pragma once

#include <string>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

#include <vk_mem_alloc.h>

namespace Vulkan::RytyVr {

/// A frame's sharp picture: two layers, GENERAL. It shows 1 / zoom of the wide one around a place in it (0 to 1).
struct FocusShown {
    VkImage image{};
    VkImageView view{};
    u32 side = 0;
    float x = 0.5f, y = 0.5f, zoom_x = 1.0f, zoom_y = 1.0f;
};

#if defined(RYGT_OPENXR) && defined(RYGT_VR_DEV)
/// Whether there is a sharp view to show at all.
bool FocusReady();
/// Both in the order of the commands (CmdBuf::Invoke). Ends a frame; for the next one: the middle of the sharp view in the wide one, and how much it enlarges.
void FocusAim(float x, float y, float zoom_x, float zoom_y);
/// Before that: the sharp picture of the frame's eye picture; false if it was not drawn.
bool FocusPicture(VkCommandBuffer cmd, VkImage wide, FocusShown& shown);
/// Takes over the command functions (SHADGT_VR_FOCUS_TEST set); once, after the device is made.
void FocusStart(VmaAllocator allocator, VkDevice device, u32 side, bool (*word)(const char*));
void FocusNoteImage(VkImage image, const VkImageCreateInfo& info); ///< each native image made
void FocusNotePipeline(VkPipeline pipeline, const std::string& name); ///< its shaders' names
void FocusFlip();                                                  ///< at each flip
/// This fragment shader's descriptors have to be pushed: the second run exchanges some.
bool FocusPushes(u64 fragment_hash);
#else
inline bool FocusReady() {
    return false;
}
inline void FocusAim(float, float, float, float) {}
inline bool FocusPicture(VkCommandBuffer, VkImage, FocusShown&) {
    return false;
}
inline void FocusStart(VmaAllocator, VkDevice, u32, bool (*)(const char*)) {}
inline void FocusNoteImage(VkImage, const VkImageCreateInfo&) {}
inline void FocusNotePipeline(VkPipeline, const std::string&) {}
inline void FocusFlip() {}
inline bool FocusPushes(u64) {
    return false;
}
#endif

} // namespace Vulkan::RytyVr
