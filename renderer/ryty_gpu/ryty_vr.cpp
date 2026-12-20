// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-300, see ryty_vr.h.

#include "ryty_gpu/ryty_vr.h"

#ifdef RYGT_OPENXR

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <windows.h>

#include <vk_mem_alloc.h>

#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "common/elf_info.h"
#include "common/thread.h"
#include "ryty_gpu/native/entry_hook.h"
#include "ryty_gpu/ryty_vr_focus.h"
#include "ryty_gpu/ryty_vr_times.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/host_shaders/vr_focus_comp.h"

namespace Vulkan {
// ryty_game_patch.cpp
bool RytyGt7RaceOnTrack(); // a race, from its countdown to its finish, its pause menu included
u64 RytyGt7RaceFrames(); // the race module's frames so far
}

namespace Vulkan::RytyVr {

void UseOneCpuHalf(bool one); // PERF-GT7-307
u32 EyePixels();
namespace {

template <typename... Args>
void Log(const char* format, Args... args) {
    char line[512];
    if constexpr (sizeof...(args) == 0) {
        std::snprintf(line, sizeof(line), "%s", format);
    } else {
        std::snprintf(line, sizeof(line), format, args...);
    }
    std::fprintf(stderr, "[vr] %s\n", line);
    std::fflush(stderr);
}

#ifdef RYGT_VR_DEV
/// Development builds: SHADGT_VR_TEST names a file, read four times a second, that holds words:
/// "keep" never turns stereo off, "off" turns it off, "shots" writes the headset's pictures beside it.
bool Dev(const char* word) {
    static const char* const path = std::getenv("SHADGT_VR_TEST");
    if (!path) {
        return false;
    }
    static std::mutex mutex;
    static std::string words;
    static std::chrono::steady_clock::time_point read{};
    std::scoped_lock lock{mutex};
    if (const auto now = std::chrono::steady_clock::now();
        now - read > std::chrono::milliseconds(250)) {
        read = now;
        words.clear();
        if (std::FILE* file = std::fopen(path, "rb")) {
            char text[256]{};
            words.assign(text, std::fread(text, 1, sizeof(text) - 1, file));
            std::fclose(file);
        }
    }
    return words.find(word) != std::string::npos;
}
#else
constexpr bool Dev(const char*) {
    return false;
}
#endif

// GT7 1.71 (CUSA24769), addresses in its eboot.
constexpr u64 kPoseGetter = 0x3456bf0;
constexpr u64 kSwitch = 0x30550c0;
constexpr u64 kEyeFov = 0x640c1b0;      // left eye, then right: left, right, up, down tangents
constexpr u64 kFovHeight = 0x640c1d0;   // (up - down) / 2
constexpr u64 kEyePictures = 0x62df3e0; // three descriptors of 0x40 bytes, used in turn
constexpr u64 kManager = 0x6da01e8;     // -> object, +0xc8 -> the frame manager
constexpr u32 kMirrorWidth = 1024, kMirrorHeight = 256; // each eye's picture of the car's mirrors
constexpr u64 kVrOn = 0x62df608, kVrFlat = 0x62df609, kNoHeadset = 0x62df60a;
// In the frame manager: the requests its loop takes, and the state that guards them.
constexpr u64 kState = 0x160, kDisplayRequest = 0x164, kNoHeadsetRequest = 0x174;

/// What the game's pose getter answers.
struct GamePose {
    float position[4];
    float rotation[4];
};
struct GamePoses {
    GamePose device, left, right, head;
    u64 reprojection[2];
    u8 position_tracked;
    u8 tracked;
};
static_assert(offsetof(GamePoses, left) == 0x20 && offsetof(GamePoses, head) == 0x60 &&
              offsetof(GamePoses, position_tracked) == 0x90);

struct Views {
    std::array<XrPosef, 2> eye{};
    std::array<XrFovf, 2> fov{};
    XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    XrVector3f gaze{0, 0, -1}; ///< where the eyes look, seen from the head
    bool gaze_valid = false;
    bool valid = false;
};

u8* g_game{};                  // the game's address 0, once its code was checked
std::atomic<bool> g_running{}; // the session shows frames

std::mutex g_views_mutex;
Views g_views;                     // the newest from the headset
std::array<Views, 3> g_drawn_with; // by eye picture: what the game was told for it

/// Asks the game for its headset-less VR mode or for its normal one, the way its own switch
/// (0x30550c0) does; its frame loop takes the request at its next frame.
bool RequestStereo(bool on) {
    u8* const object = *reinterpret_cast<u8**>(g_game + kManager);
    u8* const manager = object ? *reinterpret_cast<u8**>(object + 0xc8) : nullptr;
    if (!manager) {
        return false;
    }
    const auto request = [&](u64 at) {
        return std::atomic_ref<s32>{*reinterpret_cast<s32*>(manager + at)};
    };
    const s32 display = request(kDisplayRequest).load();
    if ((display != -1 && display != 0) || request(0x16c).load() != -1 ||
        request(0x170).load() != -1) {
        return false; // another change of the display is asked for
    }
    std::atomic_ref<u8> state{manager[kState]};
    u8 idle = 0;
    if (!state.compare_exchange_strong(idle, u8{1})) {
        return false;
    }
    // A display request left at 0 is taken after this one and turns VR off again.
    request(kDisplayRequest).store(-1);
    request(kNoHeadsetRequest).store(on ? 1 : 0);
    state.store(2);
    Log("asked the game to turn stereo %s", on ? "on" : "off");
    return true;
}

// Frames whose end the game was told of before the GPU got there.
std::mutex g_ends_mutex;
std::condition_variable g_ends_cv;
u64 g_ends_early{};
std::atomic<u64> g_frames_begun{};
u64 g_ends_done{};
bool g_end_may_be_early{}; // one per frame the game builds in stereo

/// The game begins to build a frame: not before the GPU is done with the frame whose memory it takes.
void WaitForEarlyEnds() {
    g_frames_begun.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock lock{g_ends_mutex};
    g_end_may_be_early = true;
    const u64 wanted = g_ends_early;
    // Never waits for good: a lost device signals nothing any more.
    g_ends_cv.wait_for(lock, std::chrono::milliseconds(500), [&] { return g_ends_done >= wanted; });
}

using PoseGetter = u64(PS4_SYSV_ABI*)(GamePoses*, s32, u64);
PoseGetter g_pose_getter{};

u64 PS4_SYSV_ABI PoseHook(GamePoses* out, s32 index, u64 time) {
    const u64 result = g_pose_getter(out, index, time);
    if (!g_game || g_game[kNoHeadset] != 1 || index < 0 || index > 2) {
        return result;
    }
    RYVR_TIME('h', index);
    WaitForEarlyEnds();
    RYVR_TIME('H', index); // a frame starts
    // Stereo left on while a race is torn down lost the GPU device (an invalid read, in the second
    // the race ended): off as soon as the race module stands still or the race is over. Not for the
    // pause menu: going off in the moment it opened lost the device too.
    static u64 race_frames = 0;
    static u32 still = 0;
    const u64 frames = RytyGt7RaceFrames();
    still = frames == race_frames ? still + 1 : 0;
    race_frames = frames;
    if (((still >= 3 && still % 3 == 0) || !RytyGt7RaceOnTrack()) && !Dev("keep")) {
        RequestStereo(false);
    }
    std::scoped_lock lock{g_views_mutex};
    g_drawn_with[index] = g_views;
    const Views& views = g_views;
    if (!views.valid || Dev("nopose")) {
        return result; // the game's own fixed pose
    }
    const auto put = [](GamePose& to, const XrPosef& from) {
        to = {{from.position.x, from.position.y, from.position.z, 1.0f},
              {from.orientation.x, from.orientation.y, from.orientation.z, from.orientation.w}};
    };
    put(out->device, views.head);
    put(out->head, views.head);
    put(out->left, views.eye[0]);
    put(out->right, views.eye[1]);
    out->position_tracked = 1;
    out->tracked = 1;
#ifdef RYGT_VR_DEV
    if (Dev("norot")) {
        for (GamePose* pose : {&out->device, &out->left, &out->right, &out->head}) {
            pose->rotation[0] = pose->rotation[1] = pose->rotation[2] = 0.0f, pose->rotation[3] = 1.0f;
        }
    }
    if (Dev("nofov")) {
        return 1;
    }
#endif
    // The frame loop set its fixed field of view just before this call and reads it after.
    float tangents[2][4];
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrFovf& fov = views.fov[eye];
        tangents[eye][0] = std::tan(fov.angleLeft);
        tangents[eye][1] = std::tan(fov.angleRight);
        tangents[eye][2] = std::tan(fov.angleUp);
        tangents[eye][3] = std::tan(fov.angleDown);
    }
    std::memcpy(g_game + kEyeFov, tangents, sizeof(tangents));
    const float height = (tangents[0][2] - tangents[0][3]) * 0.5f;
    std::memcpy(g_game + kFovHeight, &height, sizeof(height));
    return 1;
}

bool Matches(const u8* game, u64 address, std::span<const u8> bytes, const char* name) {
    if (std::memcmp(game + address, bytes.data(), bytes.size()) == 0) {
        return true;
    }
    Log("%s at %#llx is not GT7 1.71's: VR is off", name, static_cast<unsigned long long>(address));
    return false;
}

/// SHADGT_VR_FOVEATION, on unless 0.
bool Foveation() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_FOVEATION");
        return !(env && env[0] == '0');
    }();
    return on;
}

XrVector3f Turn(const XrQuaternionf& q, const XrVector3f& v) {
    const XrVector3f t{2.0f * (q.y * v.z - q.z * v.y), 2.0f * (q.z * v.x - q.x * v.z),
                       2.0f * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + q.y * t.z - q.z * t.y, v.y + q.w * t.y + q.z * t.x - q.x * t.z,
            v.z + q.w * t.z + q.x * t.y - q.y * t.x};
}

// --- OpenXR ----------------------------------------------------------------------------------------

XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system = XR_NULL_SYSTEM_ID;
std::vector<std::string> g_instance_extensions, g_device_extensions; // the renderer keeps pointers
bool g_device_ok = false;
/// The headset takes a wide and a sharp picture for each eye in one layer. Laid over the wide one as a layer
/// of its own, the sharp picture makes Varjo's compositor black out everything around it.
bool g_four_views = false;
bool g_gaze_extension = false; // the runtime can tell where the eyes look

bool Ok(XrResult result, const char* what) {
    if (XR_SUCCEEDED(result)) {
        return true;
    }
    char text[XR_MAX_RESULT_STRING_SIZE] = "?";
    if (g_instance != XR_NULL_HANDLE) {
        xrResultToString(g_instance, result, text);
    }
    Log("%s: %s (%d)", what, text, static_cast<int>(result));
    return false;
}

template <typename Function>
Function Get(const char* name) {
    PFN_xrVoidFunction function{};
    xrGetInstanceProcAddr(g_instance, name, &function);
    return reinterpret_cast<Function>(function);
}

/// The space-separated names the runtime answers.
template <typename Function>
std::vector<std::string> ReadExtensions(const char* name) {
    const auto read = Get<Function>(name);
    u32 size = 0;
    if (!read || !Ok(read(g_instance, g_system, 0, &size, nullptr), name) || size == 0) {
        return {};
    }
    std::string text(size, '\0');
    if (!Ok(read(g_instance, g_system, size, &size, text.data()), name)) {
        return {};
    }
    text.resize(std::strlen(text.c_str()));
    std::vector<std::string> out;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find(' ', at), text.size());
        if (end > at) {
            out.push_back(text.substr(at, end - at));
        }
        at = end + 1;
    }
    return out;
}

bool CreateInstance() {
    static const bool created = [] {
        std::vector<const char*> extensions{XR_KHR_VULKAN_ENABLE_EXTENSION_NAME};
        u32 offered = 0;
        xrEnumerateInstanceExtensionProperties(nullptr, 0, &offered, nullptr);
        std::vector<XrExtensionProperties> offers(offered, {XR_TYPE_EXTENSION_PROPERTIES});
        xrEnumerateInstanceExtensionProperties(nullptr, offered, &offered, offers.data());
        const auto has = [&](std::string_view name) {
            return std::ranges::any_of(offers, [&](const XrExtensionProperties& offer) {
                return name == offer.extensionName;
            });
        };
        if (FocusWanted() && has(XR_VARJO_QUAD_VIEWS_EXTENSION_NAME)) {
            extensions.push_back(XR_VARJO_QUAD_VIEWS_EXTENSION_NAME);
            g_four_views = true;
        }
        if (Foveation() && has(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME)) {
            extensions.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
            g_gaze_extension = true;
        }
        XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
        std::strcpy(info.applicationInfo.applicationName, "Gran Turismo 7");
        std::strcpy(info.applicationInfo.engineName, "RyGT");
        info.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        info.enabledExtensionCount = static_cast<u32>(extensions.size());
        info.enabledExtensionNames = extensions.data();
        if (!Ok(xrCreateInstance(&info, &g_instance), "xrCreateInstance")) {
            g_instance = XR_NULL_HANDLE;
            return false;
        }
        XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
        xrGetInstanceProperties(g_instance, &properties);
        XrSystemGetInfo system{XR_TYPE_SYSTEM_GET_INFO};
        system.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        if (!Ok(xrGetSystem(g_instance, &system, &g_system), "no headset (xrGetSystem)")) {
            g_system = XR_NULL_SYSTEM_ID;
            return false;
        }
        XrSystemEyeGazeInteractionPropertiesEXT gaze{
            XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
        XrSystemProperties about{XR_TYPE_SYSTEM_PROPERTIES, g_gaze_extension ? &gaze : nullptr};
        xrGetSystemProperties(g_instance, g_system, &about);
        g_gaze_extension = g_gaze_extension && gaze.supportsEyeGazeInteraction;
        if (g_four_views) {
            u32 count = 0;
            xrEnumerateViewConfigurations(g_instance, g_system, 0, &count, nullptr);
            std::vector<XrViewConfigurationType> types(count);
            xrEnumerateViewConfigurations(g_instance, g_system, count, &count, types.data());
            g_four_views = std::ranges::find(types, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO) != types.end();
            Log(g_four_views ? "the headset takes four views" : "the headset takes two views only");
        }
        Log("headset \"%s\" through %s", about.systemName, properties.runtimeName);
        return true;
    }();
    return created;
}

// --- The pictures between the recorder and the headset's thread ------------------------------------

/// A copy of one frame's picture: two layers (the eyes) or one (the flat picture).
struct Picture {
    VkImage image{};
    VmaAllocation memory{};
    u32 width = 0, height = 0, layers = 0;
    vk::Format format{};
    bool swapped = false; ///< the bytes are blue, green, red
    Views views;
    u64 sequence = 0; ///< 0: holds nothing
    u64 tick = 0;     ///< the GPU finished it at this tick; 0: not submitted yet
    bool reading = false;
    VkImage sharp{}; ///< the sharp view's copy, if the frame has one ("shown" set)
    VmaAllocation sharp_memory{};
    VkImageView sharp_view{};
    FocusShown shown;
};
struct Retired {
    VkImage image;
    VmaAllocation memory;
    u64 tick;
    VkImageView view{};
};

std::atomic<float> g_asked_width{6496.0f}, g_asked_height{6427.0f}; // pixels an eye the headset asks for
const Instance* g_vulkan{};
std::mutex g_pictures_mutex;
std::array<Picture, 5> g_pictures;
std::vector<Retired> g_retired;
Picture* g_recorded{};
u64 g_sequence = 0;
vk::Semaphore g_timeline{};

bool MakePicture(Picture& picture, u32 width, u32 height, u32 layers, vk::Format format) {
    if (picture.image && picture.width == width && picture.height == height &&
        picture.layers == layers && picture.format == format) {
        return true;
    }
    if (picture.image) {
        // The last commands that wrote it may still run.
        g_retired.push_back({picture.image, picture.memory, picture.tick});
    }
    if (picture.sharp) {
        g_retired.push_back({picture.sharp, picture.sharp_memory, picture.tick, picture.sharp_view});
    }
    picture = {};
    const VkImageCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = static_cast<VkFormat>(format),
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO};
    if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &allocation, &picture.image, &picture.memory,
                       nullptr) != VK_SUCCESS) {
        picture = {};
        Log("no memory for a %ux%u picture", width, height);
        return false;
    }
    picture.width = width;
    picture.height = height;
    picture.layers = layers;
    picture.format = format;
    return true;
}

/// The copies hold sRGB-encoded bytes. A blit converts by format: from UNORM the game's encoded values
/// go over as they are; linear ones (sRGB formats read linear, floats are) are encoded.
vk::Format CopyFormat(vk::Format from) {
    switch (from) {
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eA2B10G10R10UnormPack32:
    case vk::Format::eA2R10G10B10UnormPack32:
        return vk::Format::eR8G8B8A8Unorm;
    default:
        return vk::Format::eR8G8B8A8Srgb;
    }
}

/// Whether red and blue change places between the formats.
bool Swapped(vk::Format picture, vk::Format view) {
    const auto blue_first = [](vk::Format format) {
        return format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb ||
               format == vk::Format::eA2R10G10B10UnormPack32;
    };
    return blue_first(picture) != blue_first(view);
}

vk::ImageSubresourceLayers Layers(u32 count) {
    return {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = count};
}
vk::ImageSubresourceRange Range(u32 count) {
    return {.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = count};
}

// --- The headset's thread --------------------------------------------------------------------------

class Headset {
public:
    Headset(u32 family_, u32 index_) : family{family_}, index{index_} {}

    void Run() {
        Common::SetCurrentThreadName("shadGT:VR");
        if (!CreateSession()) {
            return;
        }
        while (!lost) {
            Poll();
            if (g_running.load(std::memory_order_relaxed)) {
                Frame();
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            DriveGame();
        }
        g_running = false;
        Log("the headset session ended");
    }

private:
    struct Chain {
        XrSwapchain handle = XR_NULL_HANDLE;
        std::vector<XrSwapchainImageVulkanKHR> images;
        u32 width = 0, height = 0, layers = 0;
        bool swapped = false;
        bool filled = false;
    };

    bool CreateSession() {
        const auto requirements =
            Get<PFN_xrGetVulkanGraphicsRequirementsKHR>("xrGetVulkanGraphicsRequirementsKHR");
        XrGraphicsRequirementsVulkanKHR need{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
        if (!requirements ||
            !Ok(requirements(g_instance, g_system, &need), "xrGetVulkanGraphicsRequirementsKHR")) {
            return false;
        }
        XrGraphicsBindingVulkanKHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
        binding.instance = g_vulkan->GetInstance();
        binding.physicalDevice = g_vulkan->GetPhysicalDevice();
        binding.device = g_vulkan->GetDevice();
        binding.queueFamilyIndex = family;
        binding.queueIndex = index;
        XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO, &binding};
        info.systemId = g_system;
        if (!Ok(xrCreateSession(g_instance, &info, &session), "xrCreateSession")) {
            return false;
        }
        XrReferenceSpaceCreateInfo space_info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        space_info.poseInReferenceSpace.orientation.w = 1.0f;
        space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        if (!Ok(xrCreateReferenceSpace(session, &space_info, &room), "xrCreateReferenceSpace") ||
            !Ok(xrCreateReferenceSpace(session, &space_info, &space), "xrCreateReferenceSpace")) {
            return false;
        }
        space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        if (!Ok(xrCreateReferenceSpace(session, &space_info, &head), "xrCreateReferenceSpace")) {
            return false;
        }
        if (g_gaze_extension) {
            MakeGaze();
        }
        u32 count = 0;
        xrEnumerateSwapchainFormats(session, 0, &count, nullptr);
        std::vector<int64_t> formats(count);
        xrEnumerateSwapchainFormats(session, count, &count, formats.data());
        for (const int64_t format : {int64_t{VK_FORMAT_R8G8B8A8_SRGB}, int64_t{VK_FORMAT_B8G8R8A8_SRGB}}) {
            if (std::ranges::find(formats, format) == formats.end()) {
                Log("the runtime lacks picture format %d", static_cast<int>(format));
                return false;
            }
        }
        const vk::Device device = g_vulkan->GetDevice();
        queue = device.getQueue(family, index);
        const auto [pool_result, made_pool] = device.createCommandPool(
            {.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = family});
        const auto [fence_result, made_fence] = device.createFence({});
        if (pool_result != vk::Result::eSuccess || fence_result != vk::Result::eSuccess) {
            return false;
        }
        pool = made_pool;
        fence = made_fence;
        const auto [buffer_result, buffers] =
            device.allocateCommandBuffers({.commandPool = pool,
                                           .level = vk::CommandBufferLevel::ePrimary,
                                           .commandBufferCount = 1});
        if (buffer_result != vk::Result::eSuccess) {
            return false;
        }
        commands = buffers.front();
        u32 view_count = 0;
        std::array<XrViewConfigurationView, 2> sizes{XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW},
                                                     XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW}};
        if (XR_SUCCEEDED(xrEnumerateViewConfigurationViews(g_instance, g_system,
                                                           XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
                                                           &view_count, sizes.data()))) {
            g_asked_width = float(sizes[0].recommendedImageRectWidth);
            g_asked_height = float(sizes[0].recommendedImageRectHeight);
            Log("session ready; the headset asks for %ux%u, takes up to %ux%u",
                sizes[0].recommendedImageRectWidth, sizes[0].recommendedImageRectHeight,
                sizes[0].maxImageRectWidth, sizes[0].maxImageRectHeight);
        }
        return true;
    }

    /// The eyes' direction as an OpenXR pose action. Without it the middle of the view stays sharp.
    void MakeGaze() {
        XrActionSetCreateInfo set_info{XR_TYPE_ACTION_SET_CREATE_INFO};
        std::strcpy(set_info.actionSetName, "eyes");
        std::strcpy(set_info.localizedActionSetName, "Eyes");
        if (!Ok(xrCreateActionSet(g_instance, &set_info, &actions), "xrCreateActionSet")) {
            return;
        }
        XrActionCreateInfo action_info{XR_TYPE_ACTION_CREATE_INFO};
        std::strcpy(action_info.actionName, "gaze");
        std::strcpy(action_info.localizedActionName, "Where the eyes look");
        action_info.actionType = XR_ACTION_TYPE_POSE_INPUT;
        XrAction action = XR_NULL_HANDLE;
        XrPath profile{}, pose{};
        if (!Ok(xrCreateAction(actions, &action_info, &action), "xrCreateAction") ||
            !Ok(xrStringToPath(g_instance, "/interaction_profiles/ext/eye_gaze_interaction", &profile),
                "the gaze profile") ||
            !Ok(xrStringToPath(g_instance, "/user/eyes_ext/input/gaze_ext/pose", &pose), "the gaze pose")) {
            return;
        }
        const XrActionSuggestedBinding binding{action, pose};
        XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        suggested.interactionProfile = profile;
        suggested.countSuggestedBindings = 1;
        suggested.suggestedBindings = &binding;
        XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        attach.countActionSets = 1;
        attach.actionSets = &actions;
        XrActionSpaceCreateInfo space_info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        space_info.action = action;
        space_info.poseInActionSpace.orientation.w = 1.0f;
        if (!Ok(xrSuggestInteractionProfileBindings(g_instance, &suggested), "the gaze binding") ||
            !Ok(xrAttachSessionActionSets(session, &attach), "xrAttachSessionActionSets") ||
            !Ok(xrCreateActionSpace(session, &space_info, &gaze), "xrCreateActionSpace")) {
            gaze = XR_NULL_HANDLE;
        }
    }

    void LocateGaze(Views& views, XrTime time) {
        if (gaze == XR_NULL_HANDLE) {
            return;
        }
        const XrActiveActionSet active{actions, XR_NULL_PATH};
        XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        XrSpaceLocation at{XR_TYPE_SPACE_LOCATION};
        constexpr XrSpaceLocationFlags need =
            XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
        views.gaze_valid = xrSyncActions(session, &sync) == XR_SUCCESS &&
                           XR_SUCCEEDED(xrLocateSpace(gaze, head, time, &at)) &&
                           (at.locationFlags & need) == need;
        if (views.gaze_valid) {
            views.gaze = Turn(at.pose.orientation, {0, 0, -1});
        }
        if (views.gaze_valid != told_gaze) {
            told_gaze = views.gaze_valid;
            Log(told_gaze ? "eye tracking: sharp where the eyes look"
                          : "eye tracking lost: sharp in the middle");
        }
    }

    void Poll() {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(g_instance, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                lost = true;
            } else if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                XrEventDataSessionStateChanged change;
                std::memcpy(&change, &event, sizeof(change));
                Log("session state %d", static_cast<int>(change.state));
                if (change.state == XR_SESSION_STATE_FOCUSED && !centred) {
                    centred = recentre = true;
                }
                if (change.state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                    begin.primaryViewConfigurationType =
                        g_four_views ? XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO
                                     : XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    g_running = Ok(xrBeginSession(session, &begin), "xrBeginSession");
                } else if (change.state == XR_SESSION_STATE_STOPPING) {
                    g_running = false;
                    Ok(xrEndSession(session), "xrEndSession");
                } else if (change.state == XR_SESSION_STATE_EXITING ||
                           change.state == XR_SESSION_STATE_LOSS_PENDING) {
                    lost = true;
                }
            }
            event = {XR_TYPE_EVENT_DATA_BUFFER};
        }
    }

    /// Makes where the head is and looks now (its turn only, not its tilt) the game's middle. The
    /// runtime's own origin can be anywhere in the room.
    void Recentre(XrTime time) {
        XrSpaceLocation at{XR_TYPE_SPACE_LOCATION};
        constexpr XrSpaceLocationFlags need =
            XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
        if (!XR_SUCCEEDED(xrLocateSpace(head, room, time, &at)) || (at.locationFlags & need) != need) {
            return; // tried again at the next frame
        }
        const XrQuaternionf& q = at.pose.orientation;
        const float yaw = std::atan2(2.0f * (q.w * q.y + q.x * q.z),
                                     1.0f - 2.0f * (q.x * q.x + q.y * q.y));
        XrReferenceSpaceCreateInfo info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        info.poseInReferenceSpace.orientation = {0, std::sin(yaw * 0.5f), 0, std::cos(yaw * 0.5f)};
        info.poseInReferenceSpace.position = at.pose.position;
        XrSpace made = XR_NULL_HANDLE;
        if (!Ok(xrCreateReferenceSpace(session, &info, &made), "xrCreateReferenceSpace")) {
            return;
        }
        xrDestroySpace(space);
        space = made;
        recentre = false;
        told_views = false;
        Log("recentred: %.2f %.2f %.2f in the room, turned %.0f degrees", at.pose.position.x,
            at.pose.position.y, at.pose.position.z, yaw * 57.29578f);
    }

    /// Home, while the game has the keyboard.
    bool HomePressed() {
        DWORD process = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &process);
        const bool down =
            process == GetCurrentProcessId() && (GetAsyncKeyState(VK_HOME) & 0x8000) != 0;
        const bool pressed = down && !home_down;
        home_down = down;
        return pressed;
    }

    /// A line every ten seconds: the frame rates, to judge a run by its log.
    void Report() {
        ++frames;
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - reported).count();
        if (seconds < 10.0) {
            return;
        }
        if (reported.time_since_epoch().count() != 0) {
            Log("%s: %.1f pictures/s from the game, %.1f frames/s in the headset",
                show_eyes ? "stereo" : "flat", double(taken) / seconds, double(frames) / seconds);
            if (show_eyes) {
                Log("pictures shown for 1, 2, 3 and more refreshes: %u %u %u %u", holds[0], holds[1], holds[2],
                    holds[3]);
            }
        }
        reported = now;
        frames = taken = 0;
        holds = {};
    }

#ifdef RYGT_VR_DEV
    /// A head that moves without one, by words: "yaw=", "pitch=" in degrees, "x=", "y=", "z=" in cm,
    /// held; "swing" goes to and fro between that and its opposite.
    static void PretendMotion(Views& views) {
        static std::array<float, 5> by{};
        static std::chrono::steady_clock::time_point read{};
        const auto now = std::chrono::steady_clock::now();
        if (now - read > std::chrono::milliseconds(200)) {
            read = now;
            by = {};
            if (const char* path = std::getenv("SHADGT_VR_TEST")) {
                if (std::FILE* file = std::fopen(path, "r")) {
                    char word[64];
                    while (std::fscanf(file, "%63s", word) == 1) {
                        constexpr std::array names{"yaw=", "pitch=", "x=", "y=", "z="};
                        for (size_t n = 0; n < names.size(); ++n) {
                            if (std::strncmp(word, names[n], std::strlen(names[n])) == 0) {
                                by[n] = float(std::atof(word + std::strlen(names[n])));
                            }
                        }
                    }
                    std::fclose(file);
                }
            }
        }
        if (by == std::array<float, 5>{}) {
            return;
        }
        const double t = std::chrono::duration<double>(now.time_since_epoch()).count();
        const float wave = Dev("swing") ? float(std::sin(t * 1.5)) : 1.0f;
        const float yaw = by[0] * wave / 57.29578f * 0.5f, pitch = by[1] * wave / 57.29578f * 0.5f;
        const XrVector3f move{by[2] * wave * 0.01f, by[3] * wave * 0.01f, by[4] * wave * 0.01f};
        const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        const XrQuaternionf turn{cy * sp, sy * cp, -sy * sp, cy * cp};
        const auto apply = [&](XrPosef& pose) {
            const XrVector3f at = Turn(turn, pose.position);
            const XrQuaternionf a = turn, b = pose.orientation;
            pose.position = {at.x + move.x, at.y + move.y, at.z + move.z};
            pose.orientation = {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                                a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                                a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                                a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
        };
        apply(views.head);
        apply(views.eye[0]);
        apply(views.eye[1]);
    }
#endif

    void Locate(XrTime time, XrTime now) {
        Views views;
        XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
        const u32 views_wanted = g_four_views ? 4 : 2; // the wide ones come first
        info.viewConfigurationType = g_four_views ? XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO
                                                  : XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        info.displayTime = time;
        info.space = space;
        XrViewState state{XR_TYPE_VIEW_STATE};
        std::array<XrView, 4> located;
        located.fill({XR_TYPE_VIEW});
        u32 count = 0;
        XrSpaceLocation head_at{XR_TYPE_SPACE_LOCATION};
        constexpr XrViewStateFlags need =
            XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        constexpr XrSpaceLocationFlags need_head =
            XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
        views.valid =
            XR_SUCCEEDED(xrLocateViews(session, &info, &state, views_wanted, &count, located.data())) &&
            count == views_wanted && (state.viewStateFlags & need) == need &&
            XR_SUCCEEDED(xrLocateSpace(head, space, time, &head_at)) &&
            (head_at.locationFlags & need_head) == need_head;
        if (!views.valid) {
            return; // keep the last one
        }
        for (u32 eye = 0; eye < 2; ++eye) {
            views.eye[eye] = located[eye].pose;
            views.fov[eye] = located[eye].fov;
            if (FocusReady()) {
                // Both eyes' sharp views are drawn around the same place in their pictures: straight ahead
                // has to be at the same place in both, so each sees as far in as out.
                const float out = std::max(-views.fov[eye].angleLeft, views.fov[eye].angleRight);
                views.fov[eye].angleLeft = -out;
                views.fov[eye].angleRight = out;
            }
        }
        views.head = head_at.pose;
#ifdef RYGT_VR_DEV
        PretendMotion(views);
#endif
        LocateGaze(views, now);
        if (!told_views) {
            told_views = true;
            for (u32 eye = 0; eye < 2; ++eye) {
                const XrQuaternionf& q = views.eye[eye].orientation;
                const XrVector3f& p = views.eye[eye].position;
                const XrFovf& fov = views.fov[eye];
                Log("eye %u: at %.3f %.3f %.3f, turned %.3f %.3f %.3f %.3f, tangents %.3f %.3f %.3f %.3f",
                    eye, p.x, p.y, p.z, q.x, q.y, q.z, q.w, std::tan(fov.angleLeft),
                    std::tan(fov.angleRight), std::tan(fov.angleUp), std::tan(fov.angleDown));
            }
        }
        std::scoped_lock lock{g_views_mutex};
        g_views = views;
    }

    bool MakeChain(Chain& chain, const Picture& picture) {
        if (chain.handle != XR_NULL_HANDLE && chain.width == picture.width &&
            chain.height == picture.height && chain.layers == picture.layers &&
            chain.swapped == picture.swapped) {
            return true;
        }
        if (chain.handle != XR_NULL_HANDLE) {
            xrDestroySwapchain(chain.handle); // its last copy was waited for
        }
        chain = {};
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                          XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        info.format = picture.swapped ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB;
        info.sampleCount = 1;
        info.width = picture.width;
        info.height = picture.height;
        info.faceCount = 1;
        info.arraySize = picture.layers;
        info.mipCount = 1;
        if (!Ok(xrCreateSwapchain(session, &info, &chain.handle), "xrCreateSwapchain")) {
            chain.handle = XR_NULL_HANDLE;
            return false;
        }
        u32 count = 0;
        xrEnumerateSwapchainImages(chain.handle, 0, &count, nullptr);
        chain.images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        if (!Ok(xrEnumerateSwapchainImages(
                    chain.handle, count, &count,
                    reinterpret_cast<XrSwapchainImageBaseHeader*>(chain.images.data())),
                "xrEnumerateSwapchainImages")) {
            return false;
        }
        chain.width = picture.width;
        chain.height = picture.height;
        chain.layers = picture.layers;
        chain.swapped = picture.swapped;
        Log("%s pictures in the headset: %ux%u", chain.layers == 2 ? "eye" : "flat", chain.width,
            chain.height);
        return true;
    }

    /// Copies a finished picture into the chain's next image.
    bool Fill(Chain& chain, const Picture& picture) {
        if (!MakeChain(chain, picture)) {
            return false;
        }
        u32 at = 0;
        if (!Ok(xrAcquireSwapchainImage(chain.handle, nullptr, &at), "xrAcquireSwapchainImage")) {
            return false;
        }
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = XR_INFINITE_DURATION;
        if (!Ok(xrWaitSwapchainImage(chain.handle, &wait), "xrWaitSwapchainImage")) {
            return false;
        }
        const vk::Image target{chain.images[at].image};
        const auto barrier = [&](vk::ImageLayout from, vk::ImageLayout to, vk::AccessFlags2 before,
                                 vk::AccessFlags2 after) {
            const vk::ImageMemoryBarrier2 image{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = before,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = after,
                .oldLayout = from,
                .newLayout = to,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = target,
                .subresourceRange = Range(picture.layers),
            };
            commands.pipelineBarrier2(
                vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &image});
        };
        (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, {},
                vk::AccessFlagBits2::eTransferWrite);
        const vk::ImageCopy region{.srcSubresource = Layers(picture.layers),
                                   .dstSubresource = Layers(picture.layers),
                                   .extent = {picture.width, picture.height, 1}};
        CmdBuf{commands}.copyImage(vk::Image{picture.image}, vk::ImageLayout::eGeneral, target,
                           vk::ImageLayout::eTransferDstOptimal, region);
        barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eColorAttachmentOptimal,
                vk::AccessFlagBits2::eTransferWrite,
                vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite);
        (void)commands.end();
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &commands};
        const vk::Device device = g_vulkan->GetDevice();
        const bool copied = queue.submit(submit, fence) == vk::Result::eSuccess &&
                            device.waitForFences(fence, true, ~0ull) == vk::Result::eSuccess;
        if (!copied) {
            Log("a copy to the headset failed");
            lost = true; // the device is gone
            return false;
        }
        (void)device.resetFences(fence);
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (!Ok(xrReleaseSwapchainImage(chain.handle, &release), "xrReleaseSwapchainImage")) {
            return false;
        }
        chain.filled = true;
        return true;
    }

#ifdef RYGT_VR_DEV
    /// Writes a picture as it goes to the headset: width, height, layers, then its bytes.
    bool Shoot(const Picture& picture, bool with_last = false) {
        static u32 number = 0;
        static std::chrono::steady_clock::time_point last{};
        const auto now = std::chrono::steady_clock::now();
        if (!with_last && (!Dev("shots") || now - last < std::chrono::milliseconds(1500))) {
            return false;
        }
        last = now;
        const u64 size = u64{picture.width} * picture.height * picture.layers * 4;
        const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                      .size = size,
                                      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        const VmaAllocationCreateInfo host{
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO};
        VkBuffer buffer{};
        VmaAllocation memory{};
        VmaAllocationInfo mapped{};
        if (vmaCreateBuffer(g_vulkan->GetAllocator(), &info, &host, &buffer, &memory, &mapped) !=
            VK_SUCCESS) {
            return false;
        }
        (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        commands.copyImageToBuffer(
            vk::Image{picture.image}, vk::ImageLayout::eGeneral, vk::Buffer{buffer},
            vk::BufferImageCopy{.imageSubresource = Layers(picture.layers),
                                .imageExtent = {picture.width, picture.height, 1}});
        (void)commands.end();
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &commands};
        const vk::Device device = g_vulkan->GetDevice();
        if (queue.submit(submit, fence) == vk::Result::eSuccess &&
            device.waitForFences(fence, true, ~0ull) == vk::Result::eSuccess) {
            (void)device.resetFences(fence);
            vmaInvalidateAllocation(g_vulkan->GetAllocator(), memory, 0, VK_WHOLE_SIZE);
            const std::string path =
                std::string{std::getenv("SHADGT_VR_TEST")} + "." + std::to_string(number++) + ".raw";
            if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
                const u32 head[4]{picture.width, picture.height, picture.layers, picture.swapped};
                std::fwrite(head, sizeof(head), 1, file);
                std::fwrite(mapped.pMappedData, size, 1, file);
                std::fclose(file);
            }
        }
        vmaDestroyBuffer(g_vulkan->GetAllocator(), buffer, memory);
        return true;
    }
#endif

    /// FEAT-GT7-306 (SHADGT_VR_SMOOTH=1, with SHADGT_VR_HALF_RATE=1; word `smooth`): in stereo the runtime
    /// gets a frame only when there is a new picture, not the old one again at each refresh. It then sees a
    /// program at half the rate, for which Varjo's motion smoothing makes the pictures in between.
    static bool Smooth() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_SMOOTH");
            return env && env[0] == '1';
        }();
        return on || Dev("smooth");
    }

    bool NewPicture() const {
        std::scoped_lock lock{g_pictures_mutex};
        if (!g_timeline) {
            return false;
        }
        const auto [result, done] = g_vulkan->GetDevice().getSemaphoreCounterValue(g_timeline);
        return result == vk::Result::eSuccess && std::ranges::any_of(g_pictures, [&](const Picture& picture) {
            return picture.sequence > shown && picture.tick != 0 && picture.tick <= done;
        });
    }

    /// Not for long: the runtime has to hear from us in stalls too.
    void AwaitPicture() const {
        if (!show_eyes || !Smooth() || RacePictureLimit() == 0) {
            return;
        }
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(30);
        while (!NewPicture() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }

    /// Shows the newest picture the GPU finished, if it was not shown yet.
    void TakePicture() {
        if (Dev("nofill")) {
            return;
        }
        ++held;
        if (show_eyes && held < 2 && RacePictureLimit() != 0 && !Smooth()) {
            return; // each picture for two refreshes
        }
        Picture* newest = nullptr;
        {
            std::scoped_lock lock{g_pictures_mutex};
            if (!g_timeline) {
                return;
            }
            const auto [result, done] = g_vulkan->GetDevice().getSemaphoreCounterValue(g_timeline);
            if (result != vk::Result::eSuccess) {
                return;
            }
            const u64 finished = done;
            std::erase_if(g_retired, [&](const Retired& old) {
                if (old.tick > finished) {
                    return false;
                }
                if (old.view) {
                    g_vulkan->GetDevice().destroyImageView(vk::ImageView{old.view});
                }
                vmaDestroyImage(g_vulkan->GetAllocator(), old.image, old.memory);
                return true;
            });
            for (Picture& picture : g_pictures) {
                if (picture.sequence > shown && picture.tick != 0 && picture.tick <= finished &&
                    (!newest || picture.sequence > newest->sequence)) {
                    newest = &picture;
                }
            }
            if (!newest) {
                return;
            }
            newest->reading = true; // the recorder leaves it alone
        }
        const bool eyes = newest->layers == 2;
        if (Fill(eyes ? eye_chain : flat_chain, *newest)) {
            sharp_shown = {};
            if (eyes && newest->shown.side != 0) {
                Picture sharp;
                sharp.image = newest->sharp;
                sharp.width = sharp.height = newest->shown.side;
                sharp.layers = 2;
                sharp.swapped = newest->swapped;
                if (Fill(sharp_chain, sharp)) {
                    sharp_shown = newest->shown;
                }
            }
            show_eyes = eyes;
            ++taken;
            ++holds[std::clamp(held, 1u, 4u) - 1];
            held = 0;
            if (eyes) {
                eye_views = newest->views;
            }
        }
#ifdef RYGT_VR_DEV
        if (Shoot(*newest) && newest->shown.side != 0) {
            Picture sharp;
            sharp.image = newest->sharp;
            sharp.width = sharp.height = newest->shown.side;
            sharp.layers = 2;
            sharp.swapped = newest->swapped;
            Shoot(sharp, true);
            const FocusShown& s = newest->shown;
            Log("sharp picture: around %.3f %.3f, enlarged %.2f %.2f", s.x, s.y, s.zoom_x, s.zoom_y);
        }
#endif
        shown = newest->sequence;
        std::scoped_lock lock{g_pictures_mutex};
        newest->reading = false;
    }

    void Frame() {
        XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState state{XR_TYPE_FRAME_STATE};
        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
        AwaitPicture();
        if (!Ok(xrWaitFrame(session, &wait, &state), "xrWaitFrame") ||
            !Ok(xrBeginFrame(session, &begin), "xrBeginFrame")) {
            lost = true;
            return;
        }
        if (HomePressed()) {
            recentre = true;
        }
        if (recentre) {
            Recentre(state.predictedDisplayTime);
        }
        Report();
        // What the game draws with this shows about two of its frames later.
        Locate(state.predictedDisplayTime + kAhead, state.predictedDisplayTime);
        TakePicture();

        std::array<XrCompositionLayerProjectionView, 4> eyes{}; // the last two: the sharp part, if it goes along
        XrCompositionLayerProjection stereo{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        std::array<XrCompositionLayerProjectionView, 2> sharp_eyes{};
        XrCompositionLayerProjection sharp{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        XrCompositionLayerQuad flat{XR_TYPE_COMPOSITION_LAYER_QUAD};
        std::array<const XrCompositionLayerBaseHeader*, 2> layers{};
        u32 layer_count = 0;
        if (state.shouldRender && show_eyes && eye_chain.filled && eye_views.valid) {
            for (u32 eye = 0; eye < 2; ++eye) {
                eyes[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
                eyes[eye].pose = eye_views.eye[eye];
                eyes[eye].fov = eye_views.fov[eye];
                eyes[eye].subImage.swapchain = eye_chain.handle;
                eyes[eye].subImage.imageRect.extent = {s32(eye_chain.width), s32(eye_chain.height)};
                eyes[eye].subImage.imageArrayIndex = eye;
            }
            stereo.space = space;
            stereo.viewCount = 2;
            stereo.views = eyes.data();
            layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&stereo);
            if (g_four_views) {
                // There have to be four. Without a sharp picture the wide one does for both.
                eyes[2] = eyes[0];
                eyes[3] = eyes[1];
                stereo.viewCount = 4;
            }
            if (sharp_shown.side != 0 && !Dev("nosharp")) {
                // The middle part of the same view again, over it.
                for (u32 eye = 0; eye < 2; ++eye) {
                    sharp_eyes[eye] = eyes[eye];
                    const XrFovf& fov = eyes[eye].fov;
                    const auto part = [](float from, float to, float at) {
                        return std::atan(std::tan(from) + (std::tan(to) - std::tan(from)) * at);
                    };
                    const float x = 0.5f / sharp_shown.zoom_x, y = 0.5f / sharp_shown.zoom_y;
                    sharp_eyes[eye].fov = {part(fov.angleLeft, fov.angleRight, sharp_shown.x - x),
                                           part(fov.angleLeft, fov.angleRight, sharp_shown.x + x),
                                           part(fov.angleUp, fov.angleDown, sharp_shown.y - y),
                                           part(fov.angleUp, fov.angleDown, sharp_shown.y + y)};
                    sharp_eyes[eye].subImage.swapchain = sharp_chain.handle;
                    sharp_eyes[eye].subImage.imageRect.extent = {s32(sharp_chain.width), s32(sharp_chain.height)};
                }
                if (g_four_views) {
                    eyes[2] = sharp_eyes[0];
                    eyes[3] = sharp_eyes[1];
                }
                sharp.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                   XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
                sharp.space = space;
                sharp.viewCount = 2;
                sharp.views = sharp_eyes.data();
                if (!g_four_views) {
                    layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&sharp);
                }
            }
        } else if (state.shouldRender && !show_eyes && flat_chain.filled) {
            flat.space = space;
            flat.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            flat.subImage.swapchain = flat_chain.handle;
            flat.subImage.imageRect.extent = {s32(flat_chain.width), s32(flat_chain.height)};
            flat.pose = {{0, 0, 0, 1}, {0, 0, -2.0f}};
            flat.size = {2.4f, 2.4f * float(flat_chain.height) / float(flat_chain.width)};
            layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&flat);
        }
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = state.predictedDisplayTime;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        end.layerCount = layer_count;
        end.layers = layer_count != 0 ? layers.data() : nullptr;
        if (!Ok(xrEndFrame(session, &end), "xrEndFrame") && ++failed_frames > 100) {
            lost = true;
        }
    }

    /// Stereo in a race and its pause menu, the normal picture elsewhere. The race module also runs behind
    /// the menu before a race, after the finish and in replays: in VR mode the game draws those as a
    /// small flat picture over the old one, with its menus on top.
    void DriveGame() {
        const auto now = std::chrono::steady_clock::now();
        if (const u64 frames = RytyGt7RaceFrames(); frames != race_frames) {
            race_frames = frames;
            race_seen = now;
        }
        bool want = g_running.load(std::memory_order_relaxed) && RytyGt7RaceOnTrack() &&
                          now - race_seen < std::chrono::milliseconds(250);
        if (Dev("off")) {
            want = false;
        } else if (!want && Dev("keep")) {
            return;
        }
        if (want != wanted) {
            wanted = want;
            since = now;
        }
        // A display request of the game's own (a Retry can bring one) turns VR off and leaves the
        // no-headset flag on: then stereo is asked for again.
        const bool on = g_game[kNoHeadset] != 0 && (g_game[kVrOn] != 0 || !want);
        UseOneCpuHalf(on && want);
        // On during the countdown, off at once.
        if ((want && now - since < std::chrono::milliseconds(300)) || now < next_request ||
            on == want) {
            return;
        }
        if (RequestStereo(want) && want) {
            recentre = true;
        }
        next_request = now + std::chrono::milliseconds(want ? 3000 : 100);
    }

    static constexpr XrDuration kAhead = 20'000'000; // ns

    u32 family, index;
    XrSession session = XR_NULL_HANDLE;
    XrSpace room = XR_NULL_HANDLE, space = XR_NULL_HANDLE, head = XR_NULL_HANDLE;
    XrActionSet actions = XR_NULL_HANDLE;
    XrSpace gaze = XR_NULL_HANDLE;
    bool told_gaze = false;
    vk::Queue queue;
    vk::CommandPool pool;
    vk::CommandBuffer commands;
    vk::Fence fence;
    Chain eye_chain, flat_chain, sharp_chain;
    FocusShown sharp_shown; ///< what the sharp chain's newest image shows; no side: nothing
    Views eye_views;
    bool show_eyes = false, told_views = false, lost = false, wanted = false;
    bool recentre = false, centred = false, home_down = false;
    u32 failed_frames = 0, frames = 0, taken = 0;
    u32 held = 0;                 ///< headset frames the newest picture has been up
    std::array<u32, 4> holds{};   ///< pictures by that, since the last report
    u64 shown = 0, race_frames = 0;
    std::chrono::steady_clock::time_point since{}, next_request{}, race_seen{},
        reported{};
};

} // namespace

// --- Foveated rendering ---------------------------------------------------------------------------
// The GPU's shading rate image: one texel for each 16x16 pixels of each eye. It is written at a flip,
// between two frames, so one image serves all of them.

struct Rates {
    static constexpr u32 kTile = 16, kSlots = 16;
    VkImage image{};
    VkBuffer staging{};
    u8* mapped{};
    u32 width = 0, height = 0; ///< of the eye picture
    u32 slot = 0, frames = 0;
    bool written = false;
    std::array<XrVector3f, 2> gaze{};
    std::array<XrFovf, 2> fov{};
    bool tracked = false;
    vk::ImageView view{};
};
Rates g_rates;                                        // the recorder's
std::atomic<VkImageView> g_rate_view{};               // for passes, once written
std::atomic<u64> g_rate_size{};                       // width << 32 | height

bool MakeRates(u32 width, u32 height) {
    if (g_rates.image && g_rates.width == width && g_rates.height == height) {
        return true;
    }
    if (g_rates.width != 0) {
        return false; // the eye size never changes while the game runs
    }
    g_rates.width = width;
    g_rates.height = height;
    const u32 columns = (width + Rates::kTile - 1) / Rates::kTile;
    const u32 rows = (height + Rates::kTile - 1) / Rates::kTile;
    const VkImageCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8_UINT,
        .extent = {columns, rows, 1},
        .mipLevels = 1,
        .arrayLayers = 2,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    const VmaAllocationCreateInfo device_memory{.usage = VMA_MEMORY_USAGE_AUTO};
    const VkBufferCreateInfo buffer{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = u64{columns} * rows * 2 * Rates::kSlots,
                                    .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    const VmaAllocationCreateInfo host{
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                 VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO,
        .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
    VmaAllocation image_memory{}, buffer_memory{};
    VmaAllocationInfo mapped{};
    if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &device_memory, &g_rates.image, &image_memory,
                       nullptr) != VK_SUCCESS ||
        vmaCreateBuffer(g_vulkan->GetAllocator(), &buffer, &host, &g_rates.staging, &buffer_memory,
                        &mapped) != VK_SUCCESS) {
        g_rates.image = {};
        Log("no memory for the shading rates: no foveated rendering");
        return false;
    }
    g_rates.mapped = static_cast<u8*>(mapped.pMappedData);
    const auto [result, view] = g_vulkan->GetDevice().createImageView(
        {.image = vk::Image{g_rates.image},
         .viewType = vk::ImageViewType::e2DArray,
         .format = vk::Format::eR8Uint,
         .subresourceRange = Range(2)});
    if (result != vk::Result::eSuccess) {
        g_rates.image = {};
        return false;
    }
    g_rates.view = view;
    Log("foveated rendering: %ux%u rates for each eye", columns, rows);
    return true;
}

/// Full detail around the gaze, then one shader run for 2x2 pixels, then for 4x4. An eye resolves about
/// 60 / (1 + degrees / 2.3) pixels per degree, so with gaze the rings hide; without it they are wider.
void WriteRates(u8* out, u32 columns, u32 rows, const XrFovf& fov, const XrVector3f& gaze, bool tracked) {
    const float near_cos = std::cos((tracked ? 12.0f : 20.0f) / 57.29578f);
    const float far_cos = std::cos((tracked ? 25.0f : 35.0f) / 57.29578f);
    const float near_2 = near_cos * near_cos, far_2 = far_cos * far_cos;
    const float left = std::tan(fov.angleLeft), right = std::tan(fov.angleRight);
    const float up = std::tan(fov.angleUp), down = std::tan(fov.angleDown);
    for (u32 row = 0; row < rows; ++row) {
        const float y = up + (down - up) * (float(row) + 0.5f) / float(rows);
        for (u32 column = 0; column < columns; ++column) {
            const float x = left + (right - left) * (float(column) + 0.5f) / float(columns);
            const float along = std::max(x * gaze.x + y * gaze.y - gaze.z, 0.0f);
            const float cos_2 = along * along / (x * x + y * y + 1.0f);
            *out++ = cos_2 >= near_2 ? 0x0 : cos_2 >= far_2 ? 0x5 : 0xa; // log2 width << 2 | log2 height
        }
    }
}

/// At a flip: the rates for the next frame.
void UpdateRates(Scheduler& scheduler, u32 width, u32 height) {
    if (!g_vulkan->IsShadingRateAttachmentOn() || !MakeRates(width, height)) {
        return;
    }
    Views views;
    {
        std::scoped_lock lock{g_views_mutex};
        views = g_views;
    }
    if (!views.valid) {
        return;
    }
    if (g_rates.written && ++g_rates.frames == 3) {
        // Passes that other threads still recorded for the frames before are past by now.
        g_rate_size = u64{width} << 32 | height;
        g_rate_view = static_cast<VkImageView>(g_rates.view);
    }
    XrVector3f direction = views.gaze_valid ? views.gaze : XrVector3f{0, 0, -1};
#ifdef RYGT_VR_DEV
    if (Dev("look")) {
        direction = {0.5f, 0.0f, -0.866f}; // 30 degrees to the right
        views.gaze_valid = true;
    }
#endif
    direction = Turn(views.head.orientation, direction);
    std::array<XrVector3f, 2> gaze;
    bool same = g_rates.written && g_rates.tracked == views.gaze_valid;
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrQuaternionf& q = views.eye[eye].orientation;
        gaze[eye] = Turn({-q.x, -q.y, -q.z, q.w}, direction);
        const XrVector3f& old = g_rates.gaze[eye];
        same = same && std::abs(gaze[eye].x - old.x) + std::abs(gaze[eye].y - old.y) < 0.005f &&
               std::memcmp(&g_rates.fov[eye], &views.fov[eye], sizeof(XrFovf)) == 0;
    }
    if (same) {
        return;
    }
    const u32 columns = (width + Rates::kTile - 1) / Rates::kTile;
    const u32 rows = (height + Rates::kTile - 1) / Rates::kTile;
    const u64 size = u64{columns} * rows;
    const u64 offset = size * 2 * g_rates.slot;
    g_rates.slot = (g_rates.slot + 1) % Rates::kSlots;
    for (u32 eye = 0; eye < 2; ++eye) {
        WriteRates(g_rates.mapped + offset + size * eye, columns, rows, views.fov[eye], gaze[eye],
                   views.gaze_valid);
    }
    scheduler.EndRendering();
    const auto commands = scheduler.CommandBuffer();
    vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = g_rates.written ? vk::ImageLayout::eGeneral : vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{g_rates.image},
        .subresourceRange = Range(2),
    };
    commands.pipelineBarrier2(
        vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    commands.copyBufferToImage(vk::Buffer{g_rates.staging}, vk::Image{g_rates.image},
                               vk::ImageLayout::eGeneral,
                               vk::BufferImageCopy{.bufferOffset = offset,
                                                   .imageSubresource = Layers(2),
                                                   .imageExtent = {columns, rows, 1}});
    barrier.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer;
    barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
    barrier.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShadingRateAttachmentKHR;
    barrier.dstAccessMask = vk::AccessFlagBits2::eFragmentShadingRateAttachmentReadKHR;
    barrier.oldLayout = vk::ImageLayout::eGeneral;
    commands.pipelineBarrier2(
        vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    g_rates.written = true;
    g_rates.gaze = gaze;
    g_rates.fov = views.fov;
    g_rates.tracked = views.gaze_valid;
}

/// Where the next frame's sharp view looks. It stays while the eyes move little: each move
/// makes the game's smoothing over time start over at the view's edge.
std::optional<FocusShown> AimSharpView() {
    Views views;
    {
        std::scoped_lock lock{g_views_mutex};
        views = g_views;
    }
    if (!FocusReady() || !views.valid) {
        return std::nullopt;
    }
    XrVector3f direction = views.gaze_valid ? views.gaze : XrVector3f{0, 0, -1};
#ifdef RYGT_VR_DEV
    if (Dev("look")) {
        direction = {0.34f, 0.0f, -0.94f}; // 20 degrees to the right
    } else if (Dev("gazeswing")) {
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        direction = {float(0.4 * std::sin(t)), float(0.2 * std::cos(t * 0.7)), -0.9f};
    }
#endif
    direction = Turn(views.head.orientation, direction);
    float x = 0.0f, y = 0.0f, across = 0.0f, high = 0.0f;
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrQuaternionf& q = views.eye[eye].orientation;
        const XrVector3f gaze = Turn({-q.x, -q.y, -q.z, q.w}, direction);
        const float left = std::tan(views.fov[eye].angleLeft), right = std::tan(views.fov[eye].angleRight);
        const float up = std::tan(views.fov[eye].angleUp), down = std::tan(views.fov[eye].angleDown);
        const float away = std::max(-gaze.z, 0.1f);
        x += 0.5f * (gaze.x / away - left) / (right - left);
        y += 0.5f * (up - gaze.y / away) / (up - down);
        across = right - left;
        high = up - down;
    }
    static float at_x = 0.5f, at_y = 0.5f;
    constexpr float kStill = 0.05f; // tangent, about 3 degrees
    if (std::abs(x - at_x) * across > kStill || std::abs(y - at_y) * high > kStill) {
        at_x = x;
        at_y = y;
    }
    // As many pixels to a degree as the headset asks for. Its own eye views are narrower (Locate).
    const float sharp = static_cast<float>(EyePixels());
    const float density = g_asked_height / high;
    return FocusShown{.x = at_x, .y = at_y, .zoom_x = across * density / sharp, .zoom_y = high * density / sharp};
}

/// Into the frame's command list: the sharp view's copy for the headset, with its soft edge.
void CopySharpView(vk::CommandBuffer commands, Picture& picture, vk::Image wide) {
    picture.shown = {};
    FocusShown shown;
    if (!FocusPicture(commands, wide, shown)) {
        return;
    }
    const vk::Device device = g_vulkan->GetDevice();
    static vk::DescriptorSetLayout set_layout;
    static vk::PipelineLayout layout;
    static vk::Pipeline pipeline;
    static bool made = false;
    if (!made) {
        made = true;
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{
            {{0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
             {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute}}};
        const vk::DescriptorSetLayoutCreateInfo set_info{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = 2,
            .pBindings = bindings.data()};
        const vk::ShaderModule module = CompileSPV(VR_FOCUS_COMP, device);
        if (module && device.createDescriptorSetLayout(&set_info, nullptr, &set_layout) == vk::Result::eSuccess) {
            const vk::PipelineLayoutCreateInfo layout_info{.setLayoutCount = 1, .pSetLayouts = &set_layout};
            if (device.createPipelineLayout(&layout_info, nullptr, &layout) == vk::Result::eSuccess) {
                const vk::ComputePipelineCreateInfo info{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
                    .layout = layout};
                (void)device.createComputePipelines({}, 1, &info, nullptr, &pipeline);
            }
        }
        device.destroyShaderModule(module);
        Log(pipeline ? "the sharp view goes to the headset" : "the sharp view's copy could not be built");
    }
    if (!pipeline) {
        return;
    }
    if (!picture.sharp) {
        const VkImageCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {shown.side, shown.side, 1},
            .mipLevels = 1,
            .arrayLayers = 2,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
        };
        const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO};
        if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &allocation, &picture.sharp, &picture.sharp_memory,
                           nullptr) != VK_SUCCESS) {
            picture.sharp = {};
            return;
        }
        const auto [result, view] = device.createImageView({.image = vk::Image{picture.sharp},
                                                            .viewType = vk::ImageViewType::e2DArray,
                                                            .format = vk::Format::eR8G8B8A8Unorm,
                                                            .subresourceRange = Range(2)});
        if (result != vk::Result::eSuccess) {
            vmaDestroyImage(g_vulkan->GetAllocator(), picture.sharp, picture.sharp_memory);
            picture.sharp = {};
            return;
        }
        picture.sharp_view = view;
    }
    const vk::ImageMemoryBarrier2 target{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{picture.sharp},
        .subresourceRange = Range(2),
    };
    commands.pipelineBarrier2(
        vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &target});
    const vk::DescriptorImageInfo from{.imageView = vk::ImageView{shown.view},
                                       .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo to{.imageView = vk::ImageView{picture.sharp_view},
                                     .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 2> writes{
        {{.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &from},
         {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &to}}};
    commands.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
    commands.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
    commands.dispatch((shown.side + 7) / 8, (shown.side + 7) / 8, 2);
    picture.shown = shown;
}

bool WantsFoveation() {
    return g_device_ok && Foveation();
}

std::optional<vk::RenderingFragmentShadingRateAttachmentInfoKHR> PassRates(u32 width, u32 height,
                                                                           u32 layers, bool depth) {
    const VkImageView view = g_rate_view.load(std::memory_order_acquire);
    if (!view) {
        return std::nullopt;
    }
    const bool eyes = g_rate_size.load(std::memory_order_relaxed) == (u64{width} << 32 | height);
#ifdef RYGT_VR_DEV
    static std::mutex mutex;
    static std::vector<std::array<u32, 3>> told;
    {
        std::scoped_lock lock{mutex};
        const std::array<u32, 3> size{width, height, layers};
        if (std::ranges::find(told, size) == told.end()) {
            told.push_back(size);
            Log("pass of %ux%u, %u layers%s", width, height, layers, eyes ? ", an eye's size" : "");
        }
    }
    if (Dev("norates")) {
        return std::nullopt;
    }
#endif
    if (!eyes || layers != 2 || !(depth || Dev("allrates"))) {
        return std::nullopt;
    }
    return vk::RenderingFragmentShadingRateAttachmentInfoKHR{
        .imageView = vk::ImageView{view},
        .imageLayout = vk::ImageLayout::eGeneral,
        .shadingRateAttachmentTexelSize = {Rates::kTile, Rates::kTile},
    };
}

bool Requested() {
    static const bool requested = [] {
        const char* env = std::getenv("SHADGT_VR");
        return env && env[0] == '1';
    }();
    return requested;
}

/// The side of the game's square eye pictures. Its own are 1344x1512, 1.4 times PSVR's panel: coarse on
/// a headset with a wider view and a finer panel.
u32 EyePixels() {
    static const u32 pixels = [] {
        const char* const env = std::getenv("SHADGT_VR_EYE_PIXELS");
        const int wanted = env ? std::atoi(env) : 0;
        if (wanted <= 0 && FocusWanted()) {
            return 2048u; // the sharp view needs a square one
        }
        return wanted <= 0 ? 0u : static_cast<u32>(std::clamp(wanted, 960, 4096)) & ~15u;
    }();
    return pixels;
}

/// The game makes its eye pictures (0x1783300) with 960x1080 times a scale, 1.4 unless its "vrscale"
/// argument says otherwise, and sizes everything else it draws a race with by them. Two constants of our
/// own, in the padding before that function, take the place of its 960 and 1080.
void SetEyeSize(u8* game) {
    static constexpr u64 kConstants = 0x17832f8, kWidth = 0x1783311, kHeight = 0x1783319;
    static constexpr std::array<u8, 8> padding{0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    static constexpr std::array<u8, 8> width{0xc5, 0xfa, 0x59, 0x0d, 0x9f, 0xc0, 0x7c, 0x02};
    static constexpr std::array<u8, 8> height{0xc5, 0xfa, 0x59, 0x05, 0x9b, 0xc0, 0x7c, 0x02};
    if (EyePixels() == 0 || !Matches(game, kConstants, padding, "the space for the eye size") ||
        !Matches(game, kWidth, width, "the eye width") ||
        !Matches(game, kHeight, height, "the eye height")) {
        return;
    }
    u8* const start = game + kConstants;
    constexpr size_t size = kHeight + 8 - kConstants;
    DWORD old = 0;
    if (!VirtualProtect(start, size, PAGE_EXECUTE_READWRITE, &old)) {
        Log("the game's code cannot be changed: its own eye size stays");
        return;
    }
    // All of a race's pictures lie in one block (0x27ba9e0): 176 MiB, 443 on a PS4 Pro. It is full at
    // about 2200x2200; past that the reflection map is missing and the game reads null.
    static constexpr u64 kProBlock = 0x27ba9f2, kBlock = 0x27baa03;
    static constexpr std::array<u8, 5> pro_block{0xb9, 0x00, 0x00, 0xb0, 0x1b};
    static constexpr std::array<u8, 5> block{0xb8, 0x00, 0x00, 0x00, 0x0b};
    const u64 pixels = u64{EyePixels()} * EyePixels();
    if (pixels > 2048 * 2048) {
        DWORD was = 0;
        u8* const code = game + kProBlock;
        constexpr size_t length = kBlock + 5 - kProBlock;
        if (Matches(game, kProBlock, pro_block, "the block of a Pro's race pictures") &&
            Matches(game, kBlock, block, "the block of the race's pictures") &&
            VirtualProtect(code, length, PAGE_EXECUTE_READWRITE, &was)) {
            const u32 bytes = static_cast<u32>(
                (std::min<u64>(0x0b000000 * pixels / (1344 * 1512), 0x7f000000) + 0x1fffff) & ~0x1fffffull);
            const u32 pro_bytes = std::max(bytes, 0x1bb00000u);
            std::memcpy(game + kProBlock + 1, &pro_bytes, sizeof(pro_bytes));
            std::memcpy(game + kBlock + 1, &bytes, sizeof(bytes));
            VirtualProtect(code, length, was, &was);
            FlushInstructionCache(GetCurrentProcess(), code, length);
            Log("%u MiB for the race's pictures", bytes >> 20);
        }
    }
    const float side = (static_cast<float>(EyePixels()) + 0.5f) / 1.4f; // the game cuts the fraction off
    const std::array<float, 2> constants{side, side};
    const s32 to_width = static_cast<s32>(kConstants) - static_cast<s32>(kWidth + 8);
    const s32 to_height = static_cast<s32>(kConstants + 4) - static_cast<s32>(kHeight + 8);
    std::memcpy(start, constants.data(), sizeof(constants));
    std::memcpy(game + kWidth + 4, &to_width, sizeof(to_width));
    std::memcpy(game + kHeight + 4, &to_height, sizeof(to_height));
    VirtualProtect(start, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), start, size);
    Log("eye pictures of %ux%u asked for", EyePixels(), EyePixels());
}

/// The reflection map's filter (0x27ea910) leaves when its source object is not there, but not when that
/// object has no data yet, as happened with eye pictures of 2304 and more (a read of null). Now it leaves
/// then too.
void SkipEmptyReflections(Native::NearCode& code, u8* game) {
    static constexpr u64 kTest = 0x27ea97e, kGoOn = 0x27ea98b, kLeave = 0x27ed94c;
    // mov rax, [rsi+0x58]; test rax, rax; je kLeave
    static constexpr std::array<u8, 13> test{0x48, 0x8b, 0x46, 0x58, 0x48, 0x85, 0xc0,
                                             0x0f, 0x84, 0xc1, 0x2f, 0x00, 0x00};
    if (!Matches(game, kTest, test, "the reflection filter's test")) {
        return;
    }
    u8* const cave = code.Alloc(32);
    u8* const at = game + kTest;
    DWORD old = 0;
    if (!cave || !VirtualProtect(at, test.size(), PAGE_EXECUTE_READWRITE, &old)) {
        return;
    }
    const auto jump = [](u8* from, const u8* to) {
        const s32 distance = static_cast<s32>(to - (from + 4));
        std::memcpy(from, &distance, sizeof(distance));
    };
    std::memcpy(cave, test.data(), test.size());
    jump(cave + 9, game + kLeave);
    // cmp qword ptr [rax+0xe8], 0; je kLeave; jmp kGoOn
    static constexpr std::array<u8, 10> data{0x48, 0x83, 0xb8, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x84};
    std::memcpy(cave + 13, data.data(), data.size());
    jump(cave + 23, game + kLeave);
    cave[27] = 0xe9;
    jump(cave + 28, game + kGoOn);
    at[0] = 0xe9;
    jump(at + 1, cave);
    VirtualProtect(at, test.size(), old, &old);
    FlushInstructionCache(GetCurrentProcess(), cave, 32);
    FlushInstructionCache(GetCurrentProcess(), at, test.size());
}

/// The interface inside the car is drawn with a view kept level with the world, while the scene's leans
/// with the car: on a banked turn it was rotated by the whole lean. It now takes the scene's view. The
/// view objects' byte +0x24 says which; both makers (the panels, the marks on cars) clear it.
void LeanInterface(u8* game) {
    // xor eax, eax; then al goes to the view object's +0x18 (written again later) and +0x24.
    static constexpr std::array<u8, 14> panels{0x31, 0xc0, 0x88, 0x85, 0xa8, 0xfe, 0xff,
                                               0xff, 0x88, 0x85, 0xb4, 0xfe, 0xff, 0xff};
    static constexpr std::array<u8, 8> marks{0x31, 0xc0, 0x88, 0x47, 0x18, 0x88, 0x47, 0x24};
    static constexpr u64 kPanels = 0x36dbed0, kMarks = 0x3709e6e;
    if (!Matches(game, kPanels, panels, "the panels' view") ||
        !Matches(game, kMarks, marks, "the marks' view")) {
        return;
    }
    for (const u64 address : {kPanels, kMarks}) {
        u8* const at = game + address;
        DWORD old = 0;
        if (VirtualProtect(at, 2, PAGE_EXECUTE_READWRITE, &old)) {
            at[0] = 0xb0, at[1] = 0x01; // mov al, 1
            VirtualProtect(at, 2, old, &old);
            FlushInstructionCache(GetCurrentProcess(), at, 2);
        }
    }
}

/// The race steps once per display refresh: 1/60 s of physics and one tick of its clock, whatever the
/// refresh rate. At the headset's rate a step is one refresh long. The clock's ticks stay 1/60 s
/// everywhere (lap times, rules, replays): the steps that would put it ahead give none. What moves by
/// the clock (the cars' places) reads it in milliseconds, so those also count the time since the tick.
using RaceSteps = void(PS4_SYSV_ABI*)(u8*, int);
RaceSteps g_race_steps{};
u32 g_race_rate = 60;                    // steps per second now
float g_step_seconds = 0.016683333f;     // the next step's length
u64* g_since_tick{};                     // in 1/3 ms, as the game's ticks * 50; next to its code
// mov dword ptr [reg + offset], 1.001f / 60: the same step for the race's other modules.
constexpr std::array<u64, 3> kStepConstants{0x1e9a637, 0x1edc112, 0x1eedf68};

/// The refresh rate changed: the step's constants, and the number of refreshes in 1/60 s that most of
/// the game's effects and cameras divide theirs by.
void SetRaceRate(u32 rate) {
    g_race_rate = rate;
    g_step_seconds = 1.001f / rate;
    *g_since_tick = 0;
    for (const u64 at : kStepConstants) {
        DWORD old = 0;
        if (VirtualProtect(g_game + at, 4, PAGE_EXECUTE_READWRITE, &old)) {
            std::memcpy(g_game + at, &g_step_seconds, 4);
            VirtualProtect(g_game + at, 4, old, &old);
            FlushInstructionCache(GetCurrentProcess(), g_game + at, 4);
        }
    }
    if (u8* const scale = *reinterpret_cast<u8**>(g_game + 0x58faaf0)) {
        *reinterpret_cast<float*>(scale + 0x20) = rate / 60.0f;
    }
    Log("the race steps at %u Hz", rate);
}

/// 0x1ee71c0 sets up a frame's steps: their length (+0x10) and number.
void PS4_SYSV_ABI RaceStepsHook(u8* race, int steps) {
    g_race_steps(race, steps);
    const u32 wanted = RaceRefreshRate();
    if ((wanted ? wanted : 60) != g_race_rate) {
        SetRaceRate(wanted ? wanted : 60);
    }
    if (g_race_rate != 60) {
        *reinterpret_cast<float*>(*reinterpret_cast<u8**>(race + 0x2e8b8) + 0x10) = g_step_seconds;
    }
}

/// The clock ticks the step that ends now gives (the game: +0x7e4, always 1). +0x7e1: the race runs.
int PS4_SYSV_ABI RaceTicks(u8* session) {
    if (g_race_rate == 60) {
        return *reinterpret_cast<int*>(session + 0x7e4);
    }
    static u32 since = 0, rest = 0; // the time since the last tick, in 1/(60 * rate) s
    since = since % g_race_rate + 60;
    const int ticks = since >= g_race_rate ? 1 : 0;
    since -= ticks * g_race_rate;
    if (session[0x7e1]) {
        *g_since_tick = since * 50 / g_race_rate;
    }
    // The game also counts time in whole 1/3000 s: lengths that leave nothing out.
    rest = rest % g_race_rate + 3000;
    g_step_seconds = rest / g_race_rate * (1.001f / 3000);
    *reinterpret_cast<float*>(*reinterpret_cast<u8**>(session + 0x1228) + 0x10) = g_step_seconds;
    return ticks;
}

void HookRaceSteps(Native::NearCode& code, u8* exe_base, u8* game) {
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                              0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 4> step{0x7c, 0xab, 0x88, 0x3c};
    // movsxd r14, dword ptr [rax+0x7e4]
    static constexpr u64 kTicks = 0x1f1fea2;
    static constexpr std::array<u8, 7> ticks{0x4c, 0x63, 0xb0, 0xe4, 0x07, 0x00, 0x00};
    // imul rax, qword ptr [rax+0x7c8], 50 (then / 3): the clock in milliseconds. +0x7d0 also counts
    // before the start.
    static constexpr std::array<u8, 8> race_ms{0x48, 0x6b, 0x80, 0xc8, 0x07, 0x00, 0x00, 0x32};
    static constexpr std::array<u8, 8> session_ms{0x48, 0x6b, 0x80, 0xd0, 0x07, 0x00, 0x00, 0x32};
    static constexpr std::array<u64, 11> kClocks{0x1f1d43b, 0x1f19d05, 0x1f1d407, 0x1f2dc79,
                                                 0x1f2df6c, 0x1f36230, 0x1f3657d, 0x1f3b19d,
                                                 0x1f9be62, 0x1f9c1e9, 0x2440eae};
    bool known = Matches(game, 0x1ee71c0, entry, "the race's step") &&
                 Matches(game, kTicks, ticks, "the race's clock");
    for (const u64 at : kStepConstants) {
        known = known && Matches(game, at, step, "the race's step");
    }
    for (const u64 at : kClocks) {
        known = known && Matches(game, at, at == kClocks[0] ? session_ms : race_ms, "the race's clock");
    }
    u8* const cave = known ? code.Alloc(128) : nullptr;
    if (!cave) {
        return;
    }
    // At 0 the time since the tick; at 8 and 32 the two clocks, at 64 the ticks.
    g_since_tick = reinterpret_cast<u64*>(cave);
    const auto clock = [&](u8* at, const std::array<u8, 8>& multiply) {
        // imul rax, qword ptr [rax+clock], 50; add rax, qword ptr [rip+cave]; ret
        std::memcpy(at, multiply.data(), multiply.size());
        at[8] = 0x48, at[9] = 0x03, at[10] = 0x05;
        const s32 back = s32(cave - (at + 15));
        std::memcpy(at + 11, &back, 4);
        at[15] = 0xc3;
    };
    clock(cave + 8, session_ms);
    clock(cave + 32, race_ms);
    // push rax, rdi, rsi, rdx, rcx; mov rdi, rax; mov rax, RaceTicks; call rax; movsxd r14, eax; pop; ret
    static constexpr std::array<u8, 10> before{0x50, 0x57, 0x56, 0x52, 0x51, 0x48, 0x89, 0xc7, 0x48, 0xb8};
    static constexpr std::array<u8, 11> after{0xff, 0xd0, 0x4c, 0x63, 0xf0, 0x59,
                                              0x5a, 0x5e, 0x5f, 0x58, 0xc3};
    const auto give = &RaceTicks;
    std::memcpy(cave + 64, before.data(), before.size());
    std::memcpy(cave + 74, &give, 8);
    std::memcpy(cave + 82, after.data(), after.size());
    FlushInstructionCache(GetCurrentProcess(), cave, 128);

    g_race_steps = reinterpret_cast<RaceSteps>(Native::HookEntry(
        code, exe_base, 0x1ee71c0, entry, reinterpret_cast<void*>(&RaceStepsHook), "GT7 race step"));
    if (!g_race_steps) {
        return;
    }
    const auto call = [&](u64 where, size_t size, const u8* to) {
        u8* const at = game + where;
        DWORD old = 0;
        if (!VirtualProtect(at, size, PAGE_EXECUTE_READWRITE, &old)) {
            return;
        }
        const s32 distance = s32(to - (at + 5));
        at[0] = 0xe8;
        std::memcpy(at + 1, &distance, 4);
        std::memset(at + 5, 0x90, size - 5);
        VirtualProtect(at, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), at, size);
    };
    call(kTicks, ticks.size(), cave + 64);
    for (const u64 at : kClocks) {
        call(at, race_ms.size(), at == kClocks[0] ? cave + 8 : cave + 32);
    }
}

#ifdef RYGT_VR_DEV
/// Logs the large pictures the game makes and every one it could not (0x178df80).
using MakeTarget = bool(PS4_SYSV_ABI*)(u64*, u32, u32, u32, u32, u32, u32, u32, u32);
MakeTarget g_make_target{};
bool PS4_SYSV_ABI MakeTargetHook(u64* out, u32 width, u32 height, u32 format, u32 a4, u32 a5, u32 a6,
                                 u32 a7, u32 a8) {
    const bool made = g_make_target(out, width, height, format, a4, a5, a6, a7, a8);
    static std::atomic<u32> logged{};
    if ((!made || width >= 1000) && logged.fetch_add(1) < 600) {
        Log("target %ux%u format %#x, %u %u %#x %#x %u: %s, from %#llx", width, height, format, a4, a5, a6,
            a7, a8, made ? "made" : "REFUSED",
            static_cast<unsigned long long>(static_cast<u8*>(__builtin_return_address(0)) - g_game));
    }
    return made;
}
#endif

#ifdef RYGT_VR_DEV
#endif

#ifdef RYGT_VR_DEV
void StartWatch(u8* game); // ryty_vr_watch.cpp
#endif
/// The mirrors take their detail from the eyes' own settings (0x1c34f20). Word 0: detail of the mirrors
/// (above 1 is coarser), 1: of the reflection cube, 2: distance of the mirrors, 3: of the cube. At 16: the settings.
float* g_side_views{};
void LeanSideViews(Native::NearCode& code, u8* game) {
    static constexpr std::array<u8, 13> lod{0xc5, 0xfa, 0x11, 0x4e, 0x34, 0xc5, 0xfa, 0x10, 0x8d, 0x50, 0xfe, 0xff, 0xff};
    static constexpr std::array<u8, 5> mirror_far{0xc5, 0xfa, 0x10, 0x63, 0x38};
    static constexpr std::array<u8, 6> mirror_world{0x48, 0x8d, 0x43, 0x44, 0xeb, 0x51};
    static constexpr std::array<u8, 5> env_far{0xc5, 0xfa, 0x10, 0x6b, 0x1c};
    static constexpr std::array<u8, 7> env_world{0xc4, 0xa1, 0x7a, 0x10, 0x4c, 0x83, 0x20};
    if (!Matches(game, 0x1c35188, lod, "a view's detail") || !Matches(game, 0x1c37982, mirror_far, "the mirrors' distance") ||
        !Matches(game, 0x1c395fe, mirror_world, "the mirrors' distance") || !Matches(game, 0x1c36e18, env_far, "the cube's distance") ||
        !Matches(game, 0x1c36fc5, env_world, "the cube's distance")) return;
    u8* const cave = code.Alloc(256);
    if (!cave) return;
    g_side_views = reinterpret_cast<float*>(cave);
    const auto env = [](const char* name) { const char* v = std::getenv(name); return v && *v ? std::strtof(v, nullptr) : 1.0f; };
    g_side_views[0] = env("SHADGT_VR_MIRROR_LOD"), g_side_views[1] = env("SHADGT_VR_CUBE_LOD");
    g_side_views[2] = env("SHADGT_VR_MIRROR_FAR"), g_side_views[3] = env("SHADGT_VR_CUBE_FAR");
    u8* at = cave + 32;
    const auto put = [&](std::initializer_list<int> bytes) { for (int b : bytes) *at++ = u8(b); };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    u8* const do_lod = at;
    put({0x48, 0x89, 0x1d}), rel(cave + 16);                           // mov [settings], rbx
    put({0x41, 0x83, 0xfb, 0x04, 0x75, 0x08});                         // cmp r11d, 4; jne +8
    put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave);                          // vmulss xmm1, xmm1, [word 0]
    put({0x80, 0xbd, 0x9c, 0xfe, 0xff, 0xff, 0x00, 0x74, 0x08});       // cmp byte [rbp-0x164], 0; je +8
    put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 4);                      // vmulss xmm1, xmm1, [word 1]
    for (u8 b : lod) *at++ = b;
    put({0xc3});
    u8* const do_mirror_far = at;
    for (u8 b : mirror_far) *at++ = b;
    put({0xc5, 0xda, 0x59, 0x25}), rel(cave + 8), put({0xc3});         // vmulss xmm4, xmm4, [word 2]; ret
    u8* const do_mirror_world = at;
    put({0xc5, 0xfa, 0x10, 0x4b, 0x44, 0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 8); // xmm1 = [rbx+0x44] * word 2
    put({0x48, 0x8b, 0xbd, 0xa0, 0xfe, 0xff, 0xff, 0xe9}), rel(game + 0x1c36fcc); // mov rdi, [rbp-0x160]; jmp
    u8* const do_env_far = at;
    for (u8 b : env_far) *at++ = b;
    put({0xc5, 0xd2, 0x59, 0x2d}), rel(cave + 12), put({0xc3});        // vmulss xmm5, xmm5, [word 3]; ret
    u8* const do_env_world = at;
    for (u8 b : env_world) *at++ = b;
    put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 12), put({0xc3});        // vmulss xmm1, xmm1, [word 3]; ret
    FlushInstructionCache(GetCurrentProcess(), cave, 256);
    const auto patch = [&](u64 where, size_t size, u8 op, const u8* to) { // op: 0xe8 call, 0xe9 jmp
        u8* const p = game + where; DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        const s32 d = s32(to - (p + 5));
        p[0] = op; std::memcpy(p + 1, &d, 4); std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old); FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    patch(0x1c35188, 13, 0xe8, do_lod);           patch(0x1c37982, 5, 0xe8, do_mirror_far);
    patch(0x1c395fe, 6, 0xe9, do_mirror_world);   patch(0x1c36e18, 5, 0xe8, do_env_far);
    patch(0x1c36fc5, 7, 0xe8, do_env_world);
}

/// PERF-GT7-307: on a processor with two or more level 3 caches of 16 threads each (a Ryzen with two
/// dies) the process keeps to one of them while a race is in the headset: the game, the recorder and
/// the threads behind it pass every draw along, and across the caches that took a quarter of the rate
/// (9950X3D2, race start: 64 pictures/s on the second half, 55 on the first, 52 on both).
/// SHADGT_VR_CPU_HALF: 0 off, 1, 2... that cache; else the largest, of equals the last (the first takes
/// most interrupts and other programs' threads).
void UseOneCpuHalf(bool one) {
    static const std::pair<DWORD_PTR, DWORD_PTR> masks = []() -> std::pair<DWORD_PTR, DWORD_PTR> { // one, as it was
        const char* const env = std::getenv("SHADGT_VR_CPU_HALF");
        const int wanted = env && *env ? std::atoi(env) : -1;
        DWORD_PTR process = 0, system = 0;
        if (wanted == 0 || GetActiveProcessorGroupCount() != 1 ||
            !GetProcessAffinityMask(GetCurrentProcess(), &process, &system) || process != system) {
            return {}; // off, over 64 processors, or limited from outside
        }
        DWORD bytes = 0;
        GetLogicalProcessorInformationEx(RelationCache, nullptr, &bytes);
        std::vector<u8> buffer(bytes);
        if (bytes == 0 || !GetLogicalProcessorInformationEx(
                RelationCache, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &bytes)) {
            return {};
        }
        std::vector<std::pair<DWORD_PTR, DWORD>> caches;
        for (DWORD at = 0; at < bytes;) {
            const auto& entry = *reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + at);
            if (entry.Size == 0) {
                break;
            }
            if (entry.Relationship == RelationCache && entry.Cache.Level == 3) {
                caches.emplace_back(entry.Cache.GroupMask.Mask & process, entry.Cache.CacheSize);
            }
            at += entry.Size;
        }
        std::ranges::sort(caches);
        DWORD_PTR best = 0;
        DWORD size = 0;
        for (size_t i = 0; i < caches.size(); ++i) {
            if (caches.size() > 1 && std::popcount(caches[i].first) >= 16 &&
                (wanted > 0 ? i + 1 == size_t(wanted) : caches[i].second >= size)) {
                best = caches[i].first, size = caches[i].second;
            }
        }
        return {best, process};
    }();
    static bool applied = false; // the headset's thread only
    if (masks.first == 0 || one == applied) {
        return;
    }
    if (SetProcessAffinityMask(GetCurrentProcess(), one ? masks.first : masks.second)) {
        Log("the process runs on processors %#llx", static_cast<unsigned long long>(one ? masks.first : masks.second));
    }
    applied = one;
}

using DrawPass = u64(PS4_SYSV_ABI*)(void*, u8*);
DrawPass g_draw_pass{};
std::array<std::atomic<u32>, 6> g_skip_passes{}; // by kind of view: 0 the eyes, 4 and 5 the mirrors
u64 PS4_SYSV_ABI DrawPassHook(void* handler, u8* view) {
    u32 kind, pass;
    std::memcpy(&kind, view + 0x120, 4);
    std::memcpy(&pass, view + 0x124, 4);
    if (kind < g_skip_passes.size() && (g_skip_passes[kind].load(std::memory_order_relaxed) & pass)) {
        return 0;
    }
    return g_draw_pass(handler, view);
}

/// The eyes without the game's early depth pass (its draws go, and the opaque ones test depth as usual),
/// and the mirrors without their transparent passes.
void SkipPasses(Native::NearCode& code, u8* exe_base, u8* game) {
    const auto wanted = [](const char* name) {
        const char* const env = std::getenv(name);
        return env && env[0] == '1';
    };
    // PERF-GT7-309: without the early pass by default (468 draws a frame at a race start, 6,500 pixels).
    const char* const keep = std::getenv("SHADGT_VR_NO_DEPTH_FILL");
    const bool fill = !(keep && keep[0] == '0'), plain = wanted("SHADGT_VR_MIRROR_PLAIN");
    if (!fill && !plain) {
        return;
    }
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 4> mask{0x47, 0x20, 0x08, 0x10}, all{0xff, 0xff, 0xff, 0xff};
    // Objects the early pass drew are drawn later in a state that expects their depth. Six tests choose it,
    // each skipped for the passes in this mask: with every pass in it, the state stays the usual one.
    static constexpr std::array<u64, 6> at{0x2398793, 0x23979d3, 0x2398b33, 0x3435a82, 0x20e41a2, 0x25725f1};
    for (const u64 a : at) {
        if (!Matches(game, a, mask, "the depth fill's test")) {
            return;
        }
    }
    g_draw_pass = reinterpret_cast<DrawPass>(Native::HookEntry(
        code, exe_base, 0x3641e80, entry, reinterpret_cast<void*>(&DrawPassHook), "GT7 pass draw"));
    if (!g_draw_pass) {
        return;
    }
    if (plain) {
        g_skip_passes[4] = 0x80003;
        g_skip_passes[5] = 0x80003;
    }
    if (!fill) {
        return;
    }
    for (const u64 a : at) {
        DWORD old = 0;
        if (VirtualProtect(game + a, 4, PAGE_EXECUTE_READWRITE, &old)) {
            std::memcpy(game + a, all.data(), 4);
            VirtualProtect(game + a, 4, old, &old);
            FlushInstructionCache(GetCurrentProcess(), game + a, 4);
        }
    }
    g_skip_passes[0] = 0x10000040;
}

void InstallGamePatches(u8* exe_base) {
    if (!Requested() || !Common::IsGt7()) {
        return;
    }
    u8* const game = exe_base + Native::kEbootToExe;
    static constexpr std::array<u8, 20> getter{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                               0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48,
                                               0x81, 0xec, 0x48, 0x06, 0x00, 0x00};
    static constexpr std::array<u8, 10> loop{0x41, 0x8b, 0x87, 0x74, 0x01,
                                             0x00, 0x00, 0x83, 0xf8, 0x01};
    // The interface draws the second eye to the surface at +0x790 of its drawing context, which this
    // version never makes (a crash). Both eyes take the first one, +0x780.
    static constexpr std::array<u8, 7> surface_1{0x49, 0x8d, 0x86, 0x90, 0x07, 0x00, 0x00};
    static constexpr std::array<u8, 7> surface_2{0x48, 0x8b, 0xb0, 0x90, 0x07, 0x00, 0x00};
    static constexpr std::array<u64, 2> surfaces{0x1a1597a, 0x1947a56};
    // The getter, the switch and the frame loop: the code the addresses above were read from.
    if (!Matches(game, kPoseGetter, getter, "the head pose getter") ||
        !Matches(game, kSwitch, std::span{getter}.first(13), "the VR switch") ||
        !Matches(game, 0x3052973, loop, "the frame loop") ||
        !Matches(game, surfaces[0], surface_1, "the second eye's surface") ||
        !Matches(game, surfaces[1], surface_2, "the second eye's surface")) {
        return;
    }
    for (const u64 surface : surfaces) {
        u8* const offset = game + surface + 3;
        DWORD old = 0;
        if (!VirtualProtect(offset, 1, PAGE_EXECUTE_READWRITE, &old)) {
            Log("the game's code cannot be changed: VR is off");
            return;
        }
        *offset = 0x80;
        VirtualProtect(offset, 1, old, &old);
        FlushInstructionCache(GetCurrentProcess(), offset, 1);
    }
    static Native::NearCode code{exe_base};
    g_pose_getter = reinterpret_cast<PoseGetter>(
        Native::HookEntry(code, exe_base, kPoseGetter, std::span{getter}.first(13),
                          reinterpret_cast<void*>(&PoseHook), "GT7 head pose"));
    if (g_pose_getter) {
        SetEyeSize(game);
        SkipEmptyReflections(code, game);
        LeanInterface(game);
        HookRaceSteps(code, exe_base, game);
        LeanSideViews(code, game);
    SkipPasses(code, exe_base, game);
#ifdef RYGT_VR_DEV
        g_make_target = reinterpret_cast<MakeTarget>(
            Native::HookEntry(code, exe_base, 0x178df80, std::span{getter}.first(6),
                              reinterpret_cast<void*>(&MakeTargetHook), "GT7 render targets"));
#endif
#ifdef RYGT_VR_DEV
        StartWatch(game);
#endif
        g_game = game;
        Log("the game's VR path is ready");
    }
}

u32 RaceRefreshRate() {
    static const u32 rate = [] {
        const char* const env = std::getenv("SHADGT_VR_RATE");
        const unsigned long value = env && *env ? std::strtoul(env, nullptr, 10) : 90;
        return value > 60 ? u32(std::min(value, 120ul)) : 0u;
    }();
    return g_race_steps && RytyGt7RaceOnTrack() ? rate : 0;
}

u32 RacePictureLimit() {
    static const bool half = [] {
        const char* const env = std::getenv("SHADGT_VR_HALF_RATE");
        return env && env[0] == '1';
    }();
    return half || Dev("half") ? RaceRefreshRate() / 2 : 0;
}

void AddInstanceExtensions(std::vector<const char*>& extensions) {
    if (!g_game || !CreateInstance()) {
        return;
    }
    g_instance_extensions =
        ReadExtensions<PFN_xrGetVulkanInstanceExtensionsKHR>("xrGetVulkanInstanceExtensionsKHR");
    for (const std::string& name : g_instance_extensions) {
        if (std::ranges::none_of(extensions, [&](const char* have) { return name == have; })) {
            extensions.push_back(name.c_str());
        }
    }
}

void AddDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical_device,
                         const std::function<bool(std::string_view)>& add_extension) {
    g_device_ok = false;
    if (g_system == XR_NULL_SYSTEM_ID) {
        return;
    }
    const auto device_of = Get<PFN_xrGetVulkanGraphicsDeviceKHR>("xrGetVulkanGraphicsDeviceKHR");
    VkPhysicalDevice wanted{};
    if (!device_of ||
        !Ok(device_of(g_instance, g_system, instance, &wanted), "xrGetVulkanGraphicsDeviceKHR")) {
        return;
    }
    if (wanted != static_cast<VkPhysicalDevice>(physical_device)) {
        Log("the headset is on another graphics card than the game: VR is off");
        return;
    }
    g_device_extensions =
        ReadExtensions<PFN_xrGetVulkanDeviceExtensionsKHR>("xrGetVulkanDeviceExtensionsKHR");
    g_device_ok = true;
    for (const std::string& name : g_device_extensions) {
        if (!add_extension(name)) {
            Log("the driver lacks %s: VR is off", name.c_str());
            g_device_ok = false;
        }
    }
}

bool WantsQueue() {
    return g_device_ok;
}

void Start(const Instance& instance, u32 queue_family, u32 queue_index) {
    g_vulkan = &instance;
    FocusStart(instance.GetAllocator(), instance.GetDevice(), EyePixels(), &Dev);
    // The game ends with TerminateProcess: the thread runs until then.
    std::thread{[queue_family, queue_index] { Headset{queue_family, queue_index}.Run(); }}.detach();
}

bool SkipMirrorDraw(u32 width, u32 height) {
    // Command processor's thread only. The mirrors are one stretch of a frame's draws, about 800 among
    // 3400 others: the first one after a longer stretch of others starts a frame's mirrors.
    static u32 others = 0;
    static bool skip = false;
    if (width != kMirrorWidth || height != kMirrorHeight) {
        ++others;
        return false;
    }
    if (std::exchange(others, 0) > 500) {
        static const char* const env = std::getenv("SHADGT_VR_MIRROR_HALF");
        static const bool wanted = !(env && env[0] == '0');
        const bool stereo = g_game && g_game[kVrOn] && !g_game[kVrFlat] &&
                            g_running.load(std::memory_order_relaxed);
        skip = stereo && wanted && !Dev("mirrorall") && !skip;
    }
    return skip;
}

#ifdef RYGT_VR_DEV
bool SkipGlowDraw(u32 width, u32 height, u64 colour, u64 depth, u32 blend, u32 depth_control, u64 shader, u32 count) {
    // Command processor's thread only.
    if (width != EyePixels() || height != EyePixels()) {
        return false;
    }
    static u64 frame = 0, logged = 0;
    static std::vector<std::pair<std::array<u64, 4>, std::array<u64, 2>>> runs;
    const u64 now = g_frames_begun.load(std::memory_order_relaxed);
    if (now != frame) {
        if (Dev("glowlog") && !runs.empty() && now > logged + 100) {
            logged = now;
            for (const auto& [key, seen] : runs) {
                Log("glow run: %u draws, %u points, colour %llx depth %llx blend %08x depth control %08x shader %llx",
                    u32(seen[0]), u32(seen[1]), key[0], key[1], u32(key[2]), u32(key[2] >> 32), key[3]);
            }
        }
        frame = now;
        runs.clear();
    }
    const std::array<u64, 4> key{colour, depth, u64(depth_control) << 32 | blend, shader};
    auto at = std::ranges::find(runs, key, [](const auto& run) { return run.first; });
    if (at == runs.end()) {
        at = runs.insert(runs.end(), {key, {}});
    }
    ++at->second[0];
    at->second[1] += count;
    return Dev("glowall") || (Dev("glowtwo") && at != runs.begin());
}
#endif

bool TakeEarlyFrameEnd() {
    if (!Dev("early")) {
        return false;
    }
    std::scoped_lock lock{g_ends_mutex};
    if (!std::exchange(g_end_may_be_early, false)) {
        return false;
    }
    ++g_ends_early;
    return true;
}

void FrameEndOnGpu() {
    {
        std::scoped_lock lock{g_ends_mutex};
        ++g_ends_done;
    }
    g_ends_cv.notify_all();
}

void RecordFrame(NativeRenderer& native, Scheduler& scheduler, vk::Image display, u32 width,
                 u32 height, vk::Format format, vk::Format view_format) {
    FocusFlip(g_game && g_game[kVrOn] && !g_game[kVrFlat] && g_running.load(std::memory_order_relaxed));
#ifdef RYGT_VR_DEV
    RyVr::g_compute_not_held = Dev("nohold");
    if (Dev("timesall") && !RyVr::g_times_file.load()) {
        RyVr::g_times_file = std::fopen((std::string{std::getenv("SHADGT_VR_TEST")} + ".all").c_str(), "w");
    }
    RyVr::TimesFrame(Dev("times") && !Dev("timesall"), std::getenv("SHADGT_VR_TEST"));
#endif
    if (!g_running.load(std::memory_order_relaxed) || Dev("noblit")) {
        return;
    }
    // Each frame draws its eyes into the next of three pictures; the newest one is this frame's.
    static u64 last_version = 0;
    vk::Image source = display;
    u32 layers = 1;
    Views views;
    if (g_game[kVrOn] && !g_game[kVrFlat]) {
        std::optional<NativeRenderer::LayeredPicture> eyes;
        u32 of = 0;
        for (u32 i = 0; i < 3; ++i) {
            u32 base = 0; // the address / 256
            std::memcpy(&base, g_game + kEyePictures + i * 0x40, sizeof(base));
            const auto found = base ? native.FindLayeredPicture(u64{base} << 8)
                                    : std::optional<NativeRenderer::LayeredPicture>{};
            if (found && found->version > last_version &&
                (!eyes || found->version > eyes->version)) {
                eyes = found;
                of = i;
            }
        }
        if (!eyes) {
            static u32 told = 0;
            if (told++ < 5) {
                Log("stereo is on but this frame drew no eye picture");
            }
            return; // the last one stays
        }
        last_version = eyes->version;
        source = eyes->image;
        width = eyes->width;
        height = eyes->height;
        format = eyes->format; // seen as the display is: red and blue change places there too
        layers = 2;
        {
            std::scoped_lock lock{g_views_mutex};
            views = g_drawn_with[of];
        }
        UpdateRates(scheduler, width, height);
    }
    if (width == 0 || height == 0) {
        return;
    }
    static std::array<vk::Format, 2> told_format{};
    if (told_format[layers - 1] != format) {
        told_format[layers - 1] = format;
        Log("%s picture from the game: %ux%u %s, seen as %s", layers == 2 ? "eye" : "flat", width,
            height, vk::to_string(format).c_str(), vk::to_string(view_format).c_str());
    }

    std::scoped_lock lock{g_pictures_mutex};
    g_recorded = nullptr;
    u64 newest = 0;
    for (const Picture& candidate : g_pictures) {
        newest = std::max(newest, candidate.sequence);
    }
    Picture* picture = nullptr;
    for (Picture& candidate : g_pictures) {
        if (!candidate.reading && (candidate.sequence == 0 || candidate.sequence != newest) &&
            (!picture || candidate.sequence < picture->sequence)) {
            picture = &candidate;
        }
    }
    if (!picture || !MakePicture(*picture, width, height, layers, CopyFormat(format))) {
        return;
    }
    picture->sequence = ++g_sequence;
    picture->tick = 0;
    picture->views = views;
    picture->swapped = Swapped(format, view_format);
    g_recorded = picture;

    scheduler.EndRendering();
    const auto commands = scheduler.CommandBuffer();
    const vk::ImageMemoryBarrier2 target{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{picture->image},
        .subresourceRange = Range(layers),
    };
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                 .pMemoryBarriers = &written,
                                                 .imageMemoryBarrierCount = 1,
                                                 .pImageMemoryBarriers = &target});
    const std::array<vk::Offset3D, 2> corners{
        {{.x = 0, .y = 0, .z = 0}, {.x = s32(width), .y = s32(height), .z = 1}}};
    const vk::ImageBlit region{.srcSubresource = Layers(layers),
                               .srcOffsets = corners,
                               .dstSubresource = Layers(layers),
                               .dstOffsets = corners};
    commands.blitImage(source, vk::ImageLayout::eGeneral, vk::Image{picture->image},
                       vk::ImageLayout::eGeneral, region, vk::Filter::eNearest);
    picture->shown = {};
    if (layers == 2) {
        if (const auto aim = AimSharpView()) {
            commands.Invoke([picture, source, aim = *aim](vk::CommandBuffer list) {
                CopySharpView(list, *picture, source);
                FocusAim(aim.x, aim.y, aim.zoom_x, aim.zoom_y);
            });
        }
    }
    const vk::MemoryBarrier2 copied{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer | vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderStorageWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    commands.pipelineBarrier2(
        vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
}

void FrameSubmitted(Scheduler& scheduler, u64 tick) {
    std::scoped_lock lock{g_pictures_mutex};
    if (g_recorded) {
        g_timeline = scheduler.GetWorkSemaphore()->Handle();
        g_recorded->tick = tick;
        g_recorded = nullptr;
    }
}

} // namespace Vulkan::RytyVr

#endif // RYGT_OPENXR
