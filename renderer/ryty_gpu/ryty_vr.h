// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-300: GT7 in a PC headset through OpenXR (SHADGT_VR=1). The PS4 game keeps its PSVR path and
// a mode of it that needs no headset: it draws both eyes into one two-layer picture. In races this turns
// that mode on, answers the game's head pose question with the headset's, and shows the two layers in the
// headset with the pose they were drawn for. Elsewhere the game's flat picture is shown on a screen.
// docs/dev/GT7-VR.md has the addresses. Built only with RYGT_OPENXR_SDK set (RytyGpu.cmake).

#pragma once

#include <chrono>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "common/types.h"
#include "ryty_gpu/gt7_stars.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
class NativeRenderer;
class Rasterizer;
class Scheduler;
} // namespace Vulkan

namespace Vulkan::RytyVr {

/// The box of the draw this thread records now.
inline thread_local StarBox t_star_box;
struct StarBoxScope {
    explicit StarBoxScope(const StarBox& box) { t_star_box = box; }
    ~StarBoxScope() { t_star_box = {}; }
    StarBoxScope(const StarBoxScope&) = delete;
    StarBoxScope& operator=(const StarBoxScope&) = delete;
};

#ifdef RYGT_OPENXR

/// GFX-GT7-366: the sub-pixel jitter of the frame now recorded (of the eye picture's width and height),
/// by which the scene's draws into the eyes are moved and the game's TAA un-jitters; false when off.
bool FrameJitter(float& x, float& y);

/// GFX-GT7-430: how the TAA in the headset blends (vr_taa.frag); false: as the game does.
bool TaaShare(float& share, float& falloff, bool wide = false);
float TaaShareWanted(); ///< SHADGT_VR_TAA_SHARE; 0: the game's TAA stays as it is
float TaaMark();   ///< GFX-GT7-711: over 1: vr_taa.frag is ours; 3: without the count of pictures held
float GlintKnee(); ///< GFX-GT7-798
float SunAsGame(); ///< GFX-GT7-445: 1: vr_taa.frag blends as the game does beside the sun

/// SHADGT_VR=1.
bool Requested();

/// FEAT-GT7-789: whether the headset shows the game, and: where the head is now becomes the middle, as with Home.
bool HeadsetRuns();
void AskRecentre();

/// The hooks and patches in the game's code (DllMain, before the game runs).
void InstallGamePatches(u8* exe_base);

/// The display refreshes per second the game gets in a race, for the headset (SHADGT_VR_RATE, 90), the
/// race's steps made as long; 0: the rate of the settings (menus, replays, no headset).
u32 RaceRefreshRate();
/// The timer behind those refreshes, at each one: it was due then. How much later than usual the next one is to come, a few
/// millionths of a second (SHADGT_VR_LOCK_CLOCK, DIAG-GT7-877).
std::chrono::nanoseconds RaceTickShift(std::chrono::steady_clock::time_point due);

/// The most pictures a second in a race: half the headset's refreshes with SHADGT_VR_HALF_RATE=1, each
/// shown for two of them, so that motion is even where the full rate is out of reach. 0: no limit.
u32 RacePictureLimit();

/// The Vulkan extensions the OpenXR runtime needs (called while the renderer creates them).
void AddInstanceExtensions(std::vector<const char*>& extensions);
void AddDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical_device,
                         const std::function<bool(std::string_view)>& add_extension);
/// Whether OpenXR wants a queue of its own: then the game's submissions need no lock shared with it.
bool WantsQueue();
/// The device exists: starts the headset's thread, which uses only `queue_index`.
void Start(const Instance& instance, u32 queue_family, u32 queue_index, u32 copy_family, u32 copy_index);

/// On the recorder's thread at a flip: copies the frame's picture for the headset. `display` is the
/// game's flat picture, in the general layout; `view_format` tells the order of its colours.
void RecordFrame(NativeRenderer& native, Scheduler& scheduler, vk::Image display, u32 width,
                 u32 height, vk::Format format, vk::Format view_format);
/// In stereo the game may hand over its next frame, built already, as soon as this one is recorded: the
/// GPU works on one frame while the next is recorded. Memory of this frame is only written again once
/// the game builds another, and that (the head pose question) waits for the GPU. Called at a frame's end
/// of pipe event; true: signal it now, and call FrameEndOnGpu when the GPU gets there.
bool TakeEarlyFrameEnd();
void FrameEndOnGpu();
void FrameEndRecorded(Rasterizer& rasterizer); ///< the recorder got to it (PERF-GT7-397)
void FrameEndReplayed(u64 number); ///< and the command thread (FIX-GT7-763)
/// PERF-GT7-395: whether a stereo frame's end is signaled once it is decoded, not only when recorded.
bool EndsAtDecode();
bool DepthReadRuns(); ///< PERF-GT7-426: false with the test word "noruns"

/// In stereo the car's mirrors are drawn every other frame (SHADGT_VR_MIRROR_HALF, on by default): they
/// take a fifth of the frame's draws, for both eyes. Asked by the command processor before it spends
/// anything on a draw, with the size of its target; true: leave the draw out, the mirrors keep their
/// picture.
bool SkipMirrorDraw(u32 width, u32 height);
/// The size of each eye's picture of the car's mirrors: 1024x256 times SHADGT_VR_MIRROR_SCALE (GFX-GT7-733). Set once
/// before the game starts.
inline u32 mirror_width = 1024, mirror_height = 256;
/// The picture of the car's mirrors, a layer an eye.
inline bool IsMirrorPicture(u32 width, u32 height, u32 layers) {
    return width == mirror_width && height == mirror_height && layers == 2;
}
/// The next draw of these commands, replayed on this thread, is of stars inside `seen`: the sharp view leaves it
/// out when that is outside its window (SHADGT_VR_STAR_SKIP_SHARP=0: never, PERF-GT7-336).
void StarsNext(const StarBox& seen);
/// The game draws both eyes for the headset now: a race, not the menus. From any thread.
bool InStereo();
#ifdef RYGT_VR_DEV
/// Test words on the small tessellated quads drawn into the eyes; state: what tells one run of them from another.
bool SkipGlowDraw(u32 width, u32 height, u64 colour, u64 depth, u32 blend, u32 depth_control, u64 shader, u32 count);
#endif

/// SHADGT_VR_MONITOR_EVERY=n (PERF-GT7-317): in stereo the desktop window shows every n-th picture, 0: none.
/// Asked once for each picture it would show.
bool MonitorPictureDue();

/// GFX-GT7-433: width to height of the game's monitor picture while it shows both eyes side by side; 0: its own shape.
float MonitorAspect();
/// The commands of RecordFrame were submitted and signal `tick`.
void FrameSubmitted(Scheduler& scheduler, u64 tick);

/// Foveated rendering (SHADGT_VR_FOVEATION, on by default): fewer pixel shader runs away from where
/// the eyes look. Every game pipeline must then allow a shading rate attachment.
bool WantsFoveation();
/// The shading rates for a pass that draws both eyes' scene; nothing for any other pass. Passes without
/// depth put the finished picture together: cheap, and coarse there turns every edge into blocks. From
/// any thread.
std::optional<vk::RenderingFragmentShadingRateAttachmentInfoKHR> PassRates(u32 width, u32 height,
                                                                           u32 layers, bool depth, bool soft = false);
/// PERF-GT7-845: whether a pixel program draws something so soft that one run for 2x2 pixels shows no difference: falling rain,
/// some 36 layers of streaks over each pixel of the sharp view. Its outlines stay as fine as they are. Passes of both eyes only.
bool SoftProgram(u32 hash);
/// Whether a pass was given the rates of soft things (the sharp view's own pass then gets them too).
bool IsSoftRates(const void* chained);

#else

inline bool Requested() {
    return false;
}
inline bool FrameJitter(float&, float&) {
    return false;
}
inline bool TaaShare(float&, float&, bool = false) {
    return false;
}
inline float TaaMark() {
    return 0.0f;
}
inline float SunAsGame() {
    return 0.0f;
}
inline float GlintKnee() {
    return 0.0f;
}
inline bool HeadsetRuns() {
    return false;
}
inline void AskRecentre() {}
inline void InstallGamePatches(u8*) {}
inline float MonitorAspect() {
    return 0.0f;
}
inline u32 RaceRefreshRate() {
    return 0;
}
inline std::chrono::nanoseconds RaceTickShift(std::chrono::steady_clock::time_point) {
    return {};
}
inline u32 RacePictureLimit() {
    return 0;
}
inline void AddInstanceExtensions(std::vector<const char*>&) {}
inline void AddDeviceExtensions(vk::Instance, vk::PhysicalDevice,
                                const std::function<bool(std::string_view)>&) {}
inline bool WantsQueue() {
    return false;
}
inline void Start(const Instance&, u32, u32, u32, u32) {}
inline void RecordFrame(NativeRenderer&, Scheduler&, vk::Image, u32, u32, vk::Format, vk::Format) {}
inline bool MonitorPictureDue() {
    return true;
}
inline void FrameSubmitted(Scheduler&, u64) {}
inline bool IsMirrorPicture(u32, u32, u32) {
    return false;
}
inline bool SkipMirrorDraw(u32, u32) {
    return false;
}
inline bool InStereo() {
    return false;
}
inline void StarsNext(const StarBox&) {}
inline bool SkipGlowDraw(u32, u32, u64, u64, u32, u32, u64, u32) {
    return false;
}
inline bool TakeEarlyFrameEnd() {
    return false;
}
inline void FrameEndOnGpu() {}
inline void FrameEndRecorded(Rasterizer&) {}
inline bool DepthReadRuns() {
    return true;
}
inline bool EndsAtDecode() {
    return false;
}
inline bool WantsFoveation() {
    return false;
}
inline std::optional<vk::RenderingFragmentShadingRateAttachmentInfoKHR> PassRates(u32, u32, u32,
                                                                                  bool, bool = false) {
    return std::nullopt;
}
inline bool SoftProgram(u32) {
    return false;
}

#endif

/// PERF-GT7-321: whether GT7's race code runs, on the monitor or in the headset: in stereo, or without a headset during a race
/// or a replay. For what was made for the headset and serves a monitor as well: the short waits between the game's queues and
/// the lanes past the graphics work. In the menus those queues carry other programs, with pictures. From any thread.
bool SceneRuns();

/// The game draws the night sky's 123160 stars at any hour, by day too, a few stars a draw: some 280 draws for
/// each eye or for the monitor, most of them behind the viewer or under the ground. True: none of this draw's stars can be
/// seen (SHADGT_VR_STAR_SKIP=0 draws them all, PERF-GT7-332). user_data: the vertex stage's, first: its first star.
/// False: `seen` is around those that can be, if the sharp view wants to know.
bool SkipStars(u64 vertex_shader, const u32* user_data, u32 first, u32 count, StarBox& seen);

} // namespace Vulkan::RytyVr
