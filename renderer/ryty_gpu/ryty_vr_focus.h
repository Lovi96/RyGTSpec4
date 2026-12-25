// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-300: a second, sharp view of the part of the picture the eyes look at (ryty_vr_focus.cpp).

#pragma once

#include <span>
#include <string>
#include <vector>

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
    float dense = 1.0f; ///< its pixels to one of the headset's
};

#ifdef RYGT_OPENXR
/// Whether there is a sharp view to show at all.
bool FocusReady();
/// The side of its picture.
u32 FocusSide();
/// Star draws the sharp view was asked to repeat since the last call, and how many of them it left out (PERF-GT7-336).
struct StarCounts {
    u64 asked = 0, left_out = 0;
};
StarCounts TakeStarCounts();
/// Both in the order of the commands (CmdBuf::Invoke). Ends a frame; for the next one: the middle of the sharp view in the wide one, and how much it enlarges.
void FocusAim(float x, float y, float zoom_x, float zoom_y, float jitter_x, float jitter_y, float dense);
/// Before that: the sharp picture of the frame's eye picture; false if it was not drawn.
bool FocusPicture(VkCommandBuffer cmd, VkImage wide, FocusShown& shown);
/// Whether it was asked for: SHADGT_VR_FOCUS=1.
bool FocusWanted();
/// Takes over the command functions if so; once, after the device is made.
void FocusStart(VmaAllocator allocator, VkDevice device, u32 side, bool (*word)(const char*));
void FocusNoteImage(VkImage image, const VkImageCreateInfo& info); ///< each native image made
void FocusDropImage(VkImage image); ///< before it is destroyed, the GPU being done with it
/// Its shaders' names; whether its vertices are placed by the viewport's push constants.
struct GlassSet {
    u32 binding = ~0u, set = 0; ///< of the picture; ~0: none
    VkPipelineLayout pipeline_layout{};
    VkDescriptorSetLayout layout{};
    std::vector<VkDescriptorSetLayoutBinding> bindings;
};
void FocusNotePipeline(VkPipeline pipeline, const std::string& name, bool window_places = false, const GlassSet* glass = nullptr);
/// GFX-GT7-452: a pixel shader of glass, which looks at the picture of the frame before where the bent ray hits it: made to find
/// its place in the sharp view's own such picture too. ~0 if it is no such shader, else the picture's binding.
u32 GlassPatch(std::span<const u32> code, std::vector<u32>& out);
void GlassNoteModule(VkShaderModule module, u32 binding); ///< each module made
u32 GlassBindingOf(VkShaderModule module);
/// PERF-GT7-714: a vertex or pixel shader made to read its flat words for the eye it draws, the right one's so many words
/// behind the left one's: returned, 0 if it can't. A draw with a first instance of kBothEyes or more draws both.
u32 EyesPatch(std::span<const u32> code, std::vector<u32>& out);
void EyesNoteModule(VkShaderModule module, u32 words); ///< each module made
u32 EyesWordsOf(VkShaderModule module);
inline constexpr u32 kBothEyes = 1u << 30;
void GlassNext(VkImageView seen, VkImageLayout layout); ///< in the order of the commands: what the next draw's glass looks at
/// PERF-GT7-871 (SHADGT_VR_STEP_CONSTANTS=1): a full-screen step whose constants the sharp view changes.
bool StepReads(u32 program);
inline constexpr u32 kStepBytes = 1024;
/// In the order of the commands: what the buffer the next draw reads its constants from holds there.
void StepNext(VkBuffer buffer, VkDeviceSize offset, std::span<const u8> bytes);
/// A pixel shader that can be told the wide view's places (GFX-GT7-371); false if it needs no change.
bool FocusPatch(std::span<const u32> code, std::vector<u32>& out);
/// GFX-GT7-430: vr_taa.frag for the game's TAA (ps cfa125dd); false for any other shader.
bool TaaPatch(std::span<const u32> code, std::vector<u32>& out);
bool SprayPatch(std::span<const u32> code, std::vector<u32>& out); ///< GFX-GT7-787
bool SprayWanted(); ///< whether SprayPatch puts vr_spray.frag in place of the game's shader (but for several samples a pixel)
bool RainPatch(std::span<const u32> code, std::vector<u32>& out);  ///< PERF-GT7-803
/// FEAT-GT7-730: the interface's lettering and icons with 16 looks a pixel; false for any other shader.
bool InterfacePatch(std::span<const u32> code, std::vector<u32>& out);
void FocusFlip(bool eyes); ///< at each flip; whether the game draws the eyes' pictures
/// This fragment shader's descriptors have to be pushed: the second run exchanges some.
bool FocusPushes(u64 fragment_hash);
#else
inline bool FocusWanted() {
    return false;
}
inline bool FocusReady() {
    return false;
}
inline u32 FocusSide() {
    return 0;
}
inline void FocusAim(float, float, float, float, float, float, float) {}
inline bool FocusPicture(VkCommandBuffer, VkImage, FocusShown&) {
    return false;
}
inline void FocusStart(VmaAllocator, VkDevice, u32, bool (*)(const char*)) {}
inline void FocusNoteImage(VkImage, const VkImageCreateInfo&) {}
inline void FocusDropImage(VkImage) {}
struct GlassSet {
    u32 binding = ~0u, set = 0;
    VkPipelineLayout pipeline_layout{};
    VkDescriptorSetLayout layout{};
    std::vector<VkDescriptorSetLayoutBinding> bindings;
};
inline void FocusNotePipeline(VkPipeline, const std::string&, bool = false, const GlassSet* = nullptr) {}
inline u32 GlassPatch(std::span<const u32>, std::vector<u32>&) {
    return ~0u;
}
inline void GlassNoteModule(VkShaderModule, u32) {}
inline u32 GlassBindingOf(VkShaderModule) {
    return ~0u;
}
inline u32 EyesPatch(std::span<const u32>, std::vector<u32>&) {
    return 0;
}
inline void EyesNoteModule(VkShaderModule, u32) {}
inline u32 EyesWordsOf(VkShaderModule) {
    return 0;
}
inline constexpr u32 kBothEyes = 1u << 30;
inline void GlassNext(VkImageView, VkImageLayout) {}
inline bool StepReads(u32) {
    return false;
}
inline constexpr u32 kStepBytes = 1024;
inline void StepNext(VkBuffer, VkDeviceSize, std::span<const u8>) {}
inline bool FocusPatch(std::span<const u32>, std::vector<u32>&) {
    return false;
}
inline bool RainPatch(std::span<const u32>, std::vector<u32>&) {
    return false;
}
inline bool SprayPatch(std::span<const u32>, std::vector<u32>&) {
    return false;
}
inline bool SprayWanted() {
    return false;
}
inline bool TaaPatch(std::span<const u32>, std::vector<u32>&) {
    return false;
}
inline bool InterfacePatch(std::span<const u32>, std::vector<u32>&) {
    return false;
}
inline void FocusFlip(bool) {}
inline bool FocusPushes(u64) {
    return false;
}
#endif

} // namespace Vulkan::RytyVr
