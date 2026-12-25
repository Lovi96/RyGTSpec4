// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Include the vulkan platform specific header
#if defined(ANDROID)
#define VK_USE_PLATFORM_ANDROID_KHR
#elif defined(_WIN64)
#define VK_USE_PLATFORM_WIN32_KHR
#elif defined(__APPLE__)
#define VK_USE_PLATFORM_METAL_EXT
#else
#define VK_USE_PLATFORM_WAYLAND_KHR
#define VK_USE_PLATFORM_XLIB_KHR
#endif

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <fmt/ranges.h>

#include "common/assert.h"
#include "common/game_title.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/gpu_markers.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#ifdef RYTY_GPU
#include "ryty_gpu/ryty_dlss.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_xess.h"
#include "ryty_gpu/ryty_dlssg.h"
#endif

#if defined(VK_USE_PLATFORM_WIN32_KHR) && defined(RYTY_GPU)
#include <dxgi1_6.h>
#include <wrl/client.h>
#include "common/scope_exit.h"
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace Vulkan {

static const char* const VALIDATION_LAYER_NAME = "VK_LAYER_KHRONOS_validation";
static const char* const CRASH_DIAGNOSTIC_LAYER_NAME = "VK_LAYER_LUNARG_crash_diagnostic";

static VKAPI_ATTR VkBool32 VKAPI_CALL DebugUtilsCallback(
    vk::DebugUtilsMessageSeverityFlagBitsEXT severity, vk::DebugUtilsMessageTypeFlagsEXT type,
    const vk::DebugUtilsMessengerCallbackDataEXT* callback_data, void* user_data) {

    Common::Log::Level level{};
    switch (severity) {
    case vk::DebugUtilsMessageSeverityFlagBitsEXT::eError:
        level = Common::Log::Level::Error;
        break;
    case vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning:
        level = Common::Log::Level::Info;
        break;
    case vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo:
    case vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose:
        level = Common::Log::Level::Debug;
        break;
    default:
        level = Common::Log::Level::Info;
    }

    LOG_GENERIC(Render_Vulkan, level, "{}: {}",
                callback_data->pMessageIdName ? callback_data->pMessageIdName : "<null>",
                callback_data->pMessage ? callback_data->pMessage : "<null>");

    return VK_FALSE;
}

vk::SurfaceKHR CreateSurface(vk::Instance instance, const Frontend::WindowSDL& emu_window) {
    const auto& window_info = emu_window.GetWindowInfo();
    vk::SurfaceKHR surface{};

#if defined(VK_USE_PLATFORM_WIN32_KHR)
    if (window_info.type == Frontend::WindowSystemType::Windows) {
        const vk::Win32SurfaceCreateInfoKHR win32_ci = {
            .hinstance = nullptr,
            .hwnd = static_cast<HWND>(window_info.render_surface),
        };

        if (instance.createWin32SurfaceKHR(&win32_ci, nullptr, &surface) != vk::Result::eSuccess) {
            LOG_CRITICAL(Render_Vulkan, "Failed to initialize Win32 surface");
            UNREACHABLE();
        }
    }
#elif defined(VK_USE_PLATFORM_XLIB_KHR) || defined(VK_USE_PLATFORM_WAYLAND_KHR)
    if (window_info.type == Frontend::WindowSystemType::X11) {
        const vk::XlibSurfaceCreateInfoKHR xlib_ci = {
            .dpy = static_cast<Display*>(window_info.display_connection),
            .window = reinterpret_cast<Window>(window_info.render_surface),
        };

        if (instance.createXlibSurfaceKHR(&xlib_ci, nullptr, &surface) != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "Failed to initialize Xlib surface");
            UNREACHABLE();
        }
    } else if (window_info.type == Frontend::WindowSystemType::Wayland) {
        if (EmulatorSettings.IsRenderdocEnabled()) {
            LOG_ERROR(Render_Vulkan,
                      "RenderDoc is not compatible with Wayland, use an X11 window instead.");
        }

        const vk::WaylandSurfaceCreateInfoKHR wayland_ci = {
            .display = static_cast<wl_display*>(window_info.display_connection),
            .surface = static_cast<wl_surface*>(window_info.render_surface),
        };

        if (instance.createWaylandSurfaceKHR(&wayland_ci, nullptr, &surface) !=
            vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "Failed to initialize Wayland surface");
            UNREACHABLE();
        }
    }
#elif defined(VK_USE_PLATFORM_METAL_EXT)
    if (window_info.type == Frontend::WindowSystemType::Metal) {
        const vk::MetalSurfaceCreateInfoEXT macos_ci = {
            .pLayer = static_cast<const CAMetalLayer*>(window_info.render_surface),
        };

        if (instance.createMetalSurfaceEXT(&macos_ci, nullptr, &surface) != vk::Result::eSuccess) {
            LOG_CRITICAL(Render_Vulkan, "Failed to initialize MacOS surface");
            UNREACHABLE();
        }
    }
#endif

    if (!surface) {
        LOG_CRITICAL(Render_Vulkan, "Presentation not supported on this platform");
        UNREACHABLE();
    }

    return surface;
}

static auto GetLayerExtensions(std::vector<const char*>&& extensions,
                               const std::vector<const char*>& layers) {
    auto all_missing_vk_settings = true;

    for (const auto& layer_name : layers) {
        const auto [layer_properties_result, layer_extensions] =
            vk::enumerateInstanceExtensionProperties(std::string(layer_name));
        if (layer_properties_result != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "Failed to query extension properties of {}: {}", layer_name,
                      vk::to_string(layer_properties_result));
        }
        auto found = false;
        for (const auto& extension : layer_extensions) {
            if (extension.extensionName == std::string_view(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME)) {
                found = true;
                all_missing_vk_settings = false;
                break;
            }
        }
        if (!found) {
            LOG_ERROR(Render_Vulkan, "Settings for layer {} not available.", layer_name);
        }
    }

    if (!all_missing_vk_settings) {
        extensions.push_back(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
    }

    return extensions;
}

std::vector<const char*> GetInstanceExtensions(Frontend::WindowSystemType window_type,
                                               bool enable_debug_utils) {
    const auto [properties_result, properties] = vk::enumerateInstanceExtensionProperties();
    if (properties_result != vk::Result::eSuccess || properties.empty()) {
        LOG_ERROR(Render_Vulkan, "Failed to query extension properties: {}",
                  vk::to_string(properties_result));
        return {};
    }

    // Add the windowing system specific extension
    std::vector<const char*> extensions;
    extensions.reserve(7);

    switch (window_type) {
    case Frontend::WindowSystemType::Headless:
        break;
#if defined(VK_USE_PLATFORM_WIN32_KHR)
    case Frontend::WindowSystemType::Windows:
        extensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
        break;
#elif defined(VK_USE_PLATFORM_XLIB_KHR) || defined(VK_USE_PLATFORM_WAYLAND_KHR)
    case Frontend::WindowSystemType::X11:
        extensions.push_back(VK_KHR_XLIB_SURFACE_EXTENSION_NAME);
        break;
    case Frontend::WindowSystemType::Wayland:
        extensions.push_back(VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME);
        break;
#elif defined(VK_USE_PLATFORM_METAL_EXT)
    case Frontend::WindowSystemType::Metal:
        extensions.push_back(VK_EXT_METAL_SURFACE_EXTENSION_NAME);
        break;
#endif
    default:
        LOG_ERROR(Render_Vulkan, "Presentation not supported on this platform");
        break;
    }

    if (window_type != Frontend::WindowSystemType::Headless) {
        extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
    }

    if (EmulatorSettings.IsHdrAllowed()) {
        extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
#ifdef _WIN32
        extensions.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
#endif
    }

    const char* const stop_names = std::getenv("SHADGT_STOP_NAMES"); // PERF-SGT-483: CmdBuf::StopNamesOn
    if (enable_debug_utils || (stop_names && stop_names[0] == '1') ||
        GpuMarkers::Requested()) { // DIAG-GT7-300: address reports
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }
#ifdef RYTY_GPU
    // ryGT: the instance extensions NVIDIA DLSS needs, when the DLSS plugin is used.
    RytyDlss::AddInstanceExtensions(extensions, properties);
    // XESS-200: and Intel XeSS's, when it is the temporal upscaler.
    RytyXess::AddInstanceExtensions(extensions, properties);
    RytyVr::AddInstanceExtensions(extensions); // FEAT-GT7-300
#endif

    // Sanitize extension list
    std::erase_if(extensions, [&](const char* extension) -> bool {
        const auto it =
            std::find_if(properties.begin(), properties.end(), [extension](const auto& prop) {
                return std::strcmp(extension, prop.extensionName) == 0;
            });

        if (it == properties.end()) {
            LOG_INFO(Render_Vulkan, "Candidate instance extension {} is not available", extension);
            return true;
        }
        return false;
    });

    return extensions;
}

std::vector<const char*> GetInstanceLayers(bool enable_validation, bool enable_crash_diagnostic) {
#ifdef NDEBUG
    return {};
#else
    const auto [properties_result, properties] = vk::enumerateInstanceLayerProperties();
    if (properties_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Failed to query layer properties: {}",
                  vk::to_string(properties_result));
        return {};
    }
    if (properties.empty()) return {};

    std::vector<const char*> layers;
    layers.reserve(2);

    if (enable_validation) {
        layers.push_back(VALIDATION_LAYER_NAME);
    }
    if (enable_crash_diagnostic) {
        layers.push_back(CRASH_DIAGNOSTIC_LAYER_NAME);
    }

    // Sanitize layer list
    std::erase_if(layers, [&](const char* layer) -> bool {
        const auto it = std::ranges::find_if(properties, [layer](const auto& prop) {
            return std::strcmp(layer, prop.layerName) == 0;
        });
        if (it == properties.end()) {
            LOG_ERROR(Render_Vulkan, "Requested layer {} is not available", layer);
            return true;
        }
        return false;
    });

    return layers;
#endif
}

static vk::ApplicationInfo GetApplicationInfo(u32 api_version) {
    // AMD-317: the driver and AMD Software see the game; the engine name is unchanged.
    return {
        .pApplicationName = "Gran Turismo Sport",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "shadPS4 Vulkan",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = api_version,
    };
}

bool HybridHdrAllowed() {
#if defined(VK_USE_PLATFORM_WIN32_KHR) && defined(RYTY_GPU)
    // FIX-SGT-472
    static const bool under_wine = [] {
        const auto kernel = GetModuleHandleW(L"kernel32.dll");
        return kernel && GetProcAddress(kernel, "wine_get_unix_file_name");
    }();
    if (under_wine) {
        return false;
    }
    if (!EmulatorSettings.IsHdrAllowed()) {
        return false;
    }
    // FIX-GT7-270
    if (const char* setting = std::getenv("SHADGT_HYBRID_HDR"); setting && *setting) {
        return std::strcmp(setting, "1") == 0;
    }
    return Common::IsGt7();
#else
    return false;
#endif
}

#if defined(VK_USE_PLATFORM_WIN32_KHR) && defined(RYTY_GPU)
// FIX-GT7-268
static bool WindowOutputIsHdr(HWND hwnd) {
    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
    if (!monitor) {
        return false;
    }
    const HMODULE module = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) {
        return false;
    }
    SCOPE_EXIT { FreeLibrary(module); };
    const auto create_factory = reinterpret_cast<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(module, "CreateDXGIFactory1"));
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (!create_factory || FAILED(create_factory(IID_PPV_ARGS(&factory)))) {
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) == S_OK; ++i) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        for (UINT j = 0; adapter->EnumOutputs(j, output.ReleaseAndGetAddressOf()) == S_OK; ++j) {
            Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
            DXGI_OUTPUT_DESC1 desc{};
            if (SUCCEEDED(output.As(&output6)) && SUCCEEDED(output6->GetDesc1(&desc)) &&
                desc.Monitor == monitor && desc.AttachedToDesktop) {
                return desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            }
        }
    }
    return false;
}

static bool HasExtension(std::span<const vk::ExtensionProperties> extensions, std::string_view name) {
    return std::ranges::any_of(extensions, [name](const auto& extension) {
        return name == extension.extensionName.data();
    });
}

static bool CanImportD3D12Resources(vk::PhysicalDevice physical,
                                    const vk::detail::DispatchLoaderDynamic& dispatch) {
    const auto [result, extensions] = physical.enumerateDeviceExtensionProperties(nullptr, dispatch);
    if (result != vk::Result::eSuccess ||
        !HasExtension(extensions, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) ||
        !HasExtension(extensions, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME)) {
        return false;
    }
    const auto features = physical.getFeatures2<vk::PhysicalDeviceFeatures2,
                                                 vk::PhysicalDeviceTimelineSemaphoreFeatures>(
        dispatch);
    if (!features.get<vk::PhysicalDeviceTimelineSemaphoreFeatures>().timelineSemaphore) {
        return false;
    }
    constexpr auto fence_handle = vk::ExternalSemaphoreHandleTypeFlagBits::eD3D12Fence;
    const vk::SemaphoreTypeCreateInfo timeline{.semaphoreType = vk::SemaphoreType::eTimeline};
    const auto fence = physical.getExternalSemaphoreProperties(
        {.pNext = &timeline, .handleType = fence_handle}, dispatch);
    if (!(fence.compatibleHandleTypes & fence_handle) ||
        !(fence.externalSemaphoreFeatures & vk::ExternalSemaphoreFeatureFlagBits::eImportable)) {
        return false;
    }

    constexpr auto image_handle = vk::ExternalMemoryHandleTypeFlagBits::eD3D12Resource;
    const vk::PhysicalDeviceExternalImageFormatInfo external{.handleType = image_handle};
    constexpr auto usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc |
                           vk::ImageUsageFlagBits::eSampled;
    constexpr std::array formats{SURFACE_FORMAT_HDR.format, vk::Format::eR32Sfloat,
                                 vk::Format::eR16G16Sfloat};
    return std::ranges::all_of(formats, [&](vk::Format format) {
        const vk::PhysicalDeviceImageFormatInfo2 info{
            .pNext = &external,
            .format = format,
            .type = vk::ImageType::e2D,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = usage,
        };
        const auto [format_result, image] =
            physical.getImageFormatProperties2<vk::ImageFormatProperties2,
                                               vk::ExternalImageFormatProperties>(info, dispatch);
        const auto& memory =
            image.get<vk::ExternalImageFormatProperties>().externalMemoryProperties;
        return format_result == vk::Result::eSuccess &&
               (memory.compatibleHandleTypes & image_handle) &&
               (memory.externalMemoryFeatures & vk::ExternalMemoryFeatureFlagBits::eImportable);
    });
}

// FIX-GT7-268
static std::string_view HybridHdrUnavailable(const Frontend::WindowSDL& window, s32 device_index,
                                             std::string_view device_uuid) {
    const auto& info = window.GetWindowInfo();
    const auto hwnd = static_cast<HWND>(info.render_surface);
    if (info.type != Frontend::WindowSystemType::Windows || !hwnd) {
        return "no Win32 window";
    }
    if (!WindowOutputsHdr10(window)) {
        return "active HDR10 was not confirmed on the window's monitor";
    }

    const vk::detail::DynamicLoader loader;
    const auto get_proc = loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
    if (!get_proc) {
        return "Vulkan loader unavailable";
    }
    vk::detail::DispatchLoaderDynamic dispatch{get_proc};
    if (!dispatch.vkEnumerateInstanceVersion || !dispatch.vkEnumerateInstanceExtensionProperties ||
        !dispatch.vkCreateInstance) {
        return "Vulkan instance entry points unavailable";
    }
    const auto [version_result, version] = vk::enumerateInstanceVersion(dispatch);
    if (version_result != vk::Result::eSuccess || version < TargetVulkanApiVersion) {
        return "Vulkan 1.3 unavailable";
    }
    const auto [extensions_result, supported] = vk::enumerateInstanceExtensionProperties(nullptr, dispatch);
    if (extensions_result != vk::Result::eSuccess ||
        !HasExtension(supported, VK_KHR_SURFACE_EXTENSION_NAME) ||
        !HasExtension(supported, VK_KHR_WIN32_SURFACE_EXTENSION_NAME)) {
        return "Win32 Vulkan surface extensions unavailable";
    }
    std::vector<const char*> extensions{VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
                                        VK_KHR_SURFACE_EXTENSION_NAME};
    for (const char* extension : {VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME,
                                  VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME}) {
        if (HasExtension(supported, extension)) {
            extensions.push_back(extension);
        }
    }
    const auto app_info = GetApplicationInfo(version);
    const auto [instance_result, instance] = vk::createInstanceUnique(
        {.pApplicationInfo = &app_info,
         .enabledExtensionCount = static_cast<u32>(extensions.size()),
         .ppEnabledExtensionNames = extensions.data()},
        nullptr, dispatch);
    if (instance_result != vk::Result::eSuccess) {
        return "could not create a Vulkan probe instance";
    }
    dispatch.init(*instance);
    if (!dispatch.vkCreateWin32SurfaceKHR || !dispatch.vkDestroySurfaceKHR ||
        !dispatch.vkGetPhysicalDeviceSurfaceFormatsKHR) {
        return "Vulkan surface entry points unavailable";
    }
    const auto hinstance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd, GWLP_HINSTANCE));
    if (!hinstance) {
        return "SDL window instance unavailable";
    }
    const auto [surface_result, surface] = instance->createWin32SurfaceKHRUnique(
        {.hinstance = hinstance, .hwnd = hwnd}, nullptr, dispatch);
    if (surface_result != vk::Result::eSuccess) {
        return "could not create a Vulkan surface for the SDL window";
    }
    const auto [devices_result, devices] = instance->enumeratePhysicalDevices(dispatch);
    if (devices_result != vk::Result::eSuccess) {
        return "Vulkan GPU enumeration failed";
    }
    const auto physical = SelectPhysicalDevice(devices, device_index, device_uuid, dispatch, false);
    if (!physical) {
        return "selected Vulkan GPU unavailable";
    }
    const auto properties = physical.getProperties2<vk::PhysicalDeviceProperties2,
                                                    vk::PhysicalDeviceIDProperties>(dispatch);
    const auto& gpu = properties.get<vk::PhysicalDeviceProperties2>().properties;
    const auto& id = properties.get<vk::PhysicalDeviceIDProperties>();
    if (gpu.vendorID != 0x10de || gpu.apiVersion < TargetVulkanApiVersion ||
        !id.deviceLUIDValid) {
        return "selected Vulkan GPU does not qualify for NVIDIA D3D12 interop";
    }
    const auto [formats_result, formats] = physical.getSurfaceFormatsKHR(*surface, dispatch);
    if (formats_result != vk::Result::eSuccess || formats.empty()) {
        return "Vulkan window formats unavailable";
    }
    if (std::ranges::find(formats, SURFACE_FORMAT_HDR) != formats.end()) {
        return "native Vulkan HDR10 is available";
    }
    if (!CanImportD3D12Resources(physical, dispatch)) {
        return "selected Vulkan GPU cannot import the required D3D12 images and timeline fence";
    }
    return RytyDlssG::HybridDlssgUnavailable(id);
}
#endif

bool WindowOutputsHdr10(const Frontend::WindowSDL& window) {
#if defined(VK_USE_PLATFORM_WIN32_KHR) && defined(RYTY_GPU)
    const auto info = window.GetWindowInfo();
    return info.type == Frontend::WindowSystemType::Windows && info.render_surface &&
           WindowOutputIsHdr(static_cast<HWND>(info.render_surface));
#else
    return false;
#endif
}

/// FIX-GT7-898 (SHADGT_DRIVER_CACHE_DIR=<folder>, or that folder as the only line of driver-cache.txt beside the stored shaders; SHADGT_DRIVER_CACHE_DIR=0:
/// off): NVIDIA's driver keeps its own cache of shaders there, not under %LOCALAPPDATA%\\NVIDIA. It takes our stored pipelines only while the cache they were
/// made beside is still there (PERF-GT7-865), and in the usual place a full disk or a cleaning tool empties it. Known from a test (617.42): the driver obeys
/// __GL_SHADER_DISK_CACHE_PATH, and it begins anew when the files in the folder were copied there. So a store and its folder stay together, where they were made.
static void UseOwnDriverCache() {
#ifdef _WIN32
    if (!Common::IsGt7()) return;
    std::string folder;
    if (const char* const env = std::getenv("SHADGT_DRIVER_CACHE_DIR"); env && *env) {
        if (env[0] == '0' && env[1] == 0) return;
        folder = env;
    } else if (std::ifstream file{Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / "driver-cache.txt"}) {
        std::getline(file, folder);
        while (!folder.empty() && (folder.back() == '\r' || folder.back() == ' ')) folder.pop_back();
    }
    if (folder.empty()) return;
    if (GetModuleHandleW(L"nvoglv64.dll") != nullptr) { // the OpenXR runtime or a layer had it loaded: it has read its settings
        LOG_WARNING(Render_Vulkan, "FIX-GT7-898: the driver is loaded already, its cache stays in the usual place");
        return;
    }
    const std::filesystem::path path{reinterpret_cast<const char8_t*>(folder.c_str())};
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (ec) {
        LOG_WARNING(Render_Vulkan, "FIX-GT7-898: {} can't be used: {}", folder, ec.message());
        return;
    }
    SetEnvironmentVariableW(L"__GL_SHADER_DISK_CACHE", L"1");
    SetEnvironmentVariableW(L"__GL_SHADER_DISK_CACHE_PATH", path.c_str());
    SetEnvironmentVariableW(L"__GL_SHADER_DISK_CACHE_SKIP_CLEANUP", L"1");
    LOG_WARNING(Render_Vulkan, "FIX-GT7-898: the driver's own cache is kept in {}", folder);
#endif
}

vk::UniqueInstance CreateInstance(const Frontend::WindowSDL& window, bool enable_validation,
                                  bool enable_crash_diagnostic, s32 physical_device_index,
                                  std::string_view device_uuid) {
#if defined(VK_USE_PLATFORM_WIN32_KHR) && defined(RYTY_GPU)
    if (RytyDlssG::HybridEligible()) {
        const auto refusal = HybridHdrUnavailable(window, physical_device_index, device_uuid);
        if (refusal.empty()) {
            RytyDlssG::SetHybridRequested(true);
            LOG_INFO(Render_Vulkan, "HYBRID-DLSSG: selecting D3D12 Streamline for Hybrid HDR10");
        } else {
            LOG_INFO(Render_Vulkan, "HYBRID-DLSSG: keeping the Vulkan route because {}", refusal);
        }
    }
#endif
    return CreateInstance(window.GetWindowInfo().type, enable_validation, enable_crash_diagnostic);
}

vk::UniqueInstance CreateInstance(Frontend::WindowSystemType window_type, bool enable_validation,
                                  bool enable_crash_diagnostic) {
    LOG_INFO(Render_Vulkan, "Creating vulkan instance");

#if defined(__APPLE__)
    // Initialize the environment with the path to the included ICD, so that the loader will
    // find it.
    static const auto icd_path = [] {
        char path[PATH_MAX];
        u32 length = PATH_MAX;
        _NSGetExecutablePath(path, &length);
        return std::filesystem::path(path).parent_path();
    }();
    setenv("VK_DRIVER_FILES", icd_path.c_str(), true);
#endif

    UseOwnDriverCache();
    static vk::detail::DynamicLoader dl;
#ifdef RYTY_GPU
    // ryGT: with DLSS frame generation on, Streamline's interposer stands in for vulkan-1.dll.
    if (const auto streamline = RytyDlssG::LoadInterposer()) {
        VULKAN_HPP_DEFAULT_DISPATCHER.init(streamline);
    } else
#endif
    VULKAN_HPP_DEFAULT_DISPATCHER.init(
        dl.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));

    const auto [available_version_result, available_version] =
        VULKAN_HPP_DEFAULT_DISPATCHER.vkEnumerateInstanceVersion
            ? vk::enumerateInstanceVersion()
            : vk::ResultValue(vk::Result::eSuccess, VK_API_VERSION_1_0);
    ASSERT_MSG(available_version_result == vk::Result::eSuccess,
               "Failed to query Vulkan API version: {}", vk::to_string(available_version_result));
    ASSERT_MSG(available_version >= TargetVulkanApiVersion,
               "Vulkan {}.{} is required, but only {}.{} is supported by instance!",
               VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion),
               VK_VERSION_MAJOR(available_version), VK_VERSION_MINOR(available_version));

    const auto layers = GetInstanceLayers(enable_validation, enable_crash_diagnostic);
    const auto extensions = GetLayerExtensions(GetInstanceExtensions(window_type, true), layers);

    const auto application_info = GetApplicationInfo(available_version);

    const std::string extensions_string = fmt::format("{}", fmt::join(extensions, ", "));
    const std::string layers_string = fmt::format("{}", fmt::join(layers, ", "));
    LOG_INFO(Render_Vulkan, "Enabled instance extensions: {}", extensions_string);
    LOG_INFO(Render_Vulkan, "Enabled instance layers: {}", layers_string);

    // Validation settings
    vk::Bool32 enable_core = EmulatorSettings.IsVkValidationCoreEnabled() ? vk::True : vk::False;
    vk::Bool32 enable_sync = EmulatorSettings.IsVkValidationSyncEnabled() ? vk::True : vk::False;
    vk::Bool32 enable_gpuav = EmulatorSettings.IsVkValidationGpuEnabled() ? vk::True : vk::False;

    // Crash diagnostics settings
    static const auto crash_diagnostic_path =
        Common::FS::GetUserPathString(Common::FS::PathType::LogDir);
    const char* log_path = crash_diagnostic_path.c_str();
    vk::Bool32 enable_force_barriers = vk::True;

    const std::array layer_setings = {
        vk::LayerSettingEXT{
            .pLayerName = VALIDATION_LAYER_NAME,
            .pSettingName = "validate_core",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_core,
        },
        vk::LayerSettingEXT{
            .pLayerName = VALIDATION_LAYER_NAME,
            .pSettingName = "validate_sync",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_sync,
        },
        vk::LayerSettingEXT{
            .pLayerName = VALIDATION_LAYER_NAME,
            .pSettingName = "syncval_submit_time_validation",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_sync,
        },
        vk::LayerSettingEXT{
            .pLayerName = VALIDATION_LAYER_NAME,
            .pSettingName = "gpuav_enable",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_gpuav,
        },
        vk::LayerSettingEXT{
            .pLayerName = VALIDATION_LAYER_NAME,
            .pSettingName = "gpuav_descriptor_checks",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_gpuav,
        },
        vk::LayerSettingEXT{
            .pLayerName = VALIDATION_LAYER_NAME,
            .pSettingName = "gpuav_buffers_validation",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_gpuav,
        },
        vk::LayerSettingEXT{
            .pLayerName = VALIDATION_LAYER_NAME,
            .pSettingName = "gpuav_indirect_draws_buffers",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_gpuav,
        },
        vk::LayerSettingEXT{
            .pLayerName = VALIDATION_LAYER_NAME,
            .pSettingName = "gpuav_indirect_dispatches_buffers",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_gpuav,
        },
        vk::LayerSettingEXT{
            .pLayerName = VALIDATION_LAYER_NAME,
            .pSettingName = "gpuav_indirect_trace_rays_buffers",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_gpuav,
        },
        vk::LayerSettingEXT{
            .pLayerName = VALIDATION_LAYER_NAME,
            .pSettingName = "gpuav_buffer_copies",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_gpuav,
        },
        vk::LayerSettingEXT{
            .pLayerName = "lunarg_crash_diagnostic",
            .pSettingName = "output_path",
            .type = vk::LayerSettingTypeEXT::eString,
            .valueCount = 1,
            .pValues = &log_path,
        },
        vk::LayerSettingEXT{
            .pLayerName = "lunarg_crash_diagnostic",
            .pSettingName = "sync_after_commands",
            .type = vk::LayerSettingTypeEXT::eBool32,
            .valueCount = 1,
            .pValues = &enable_force_barriers,
        },
    };

    vk::StructureChain<vk::InstanceCreateInfo, vk::LayerSettingsCreateInfoEXT> instance_ci_chain = {
        vk::InstanceCreateInfo{
            .pApplicationInfo = &application_info,
            .enabledLayerCount = static_cast<u32>(layers.size()),
            .ppEnabledLayerNames = layers.data(),
            .enabledExtensionCount = static_cast<u32>(extensions.size()),
            .ppEnabledExtensionNames = extensions.data(),
        },
        vk::LayerSettingsCreateInfoEXT{
            .settingCount = layer_setings.size(),
            .pSettings = layer_setings.data(),
        },
    };

    auto [instance_result, instance] = vk::createInstanceUnique(instance_ci_chain.get());
    ASSERT_MSG(instance_result == vk::Result::eSuccess, "Failed to create instance: {}",
               vk::to_string(instance_result));

    VULKAN_HPP_DEFAULT_DISPATCHER.init(*instance);

    return std::move(instance);
}

vk::UniqueDebugUtilsMessengerEXT CreateDebugCallback(vk::Instance instance) {
    const vk::DebugUtilsMessengerCreateInfoEXT msg_ci = {
        .messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo |
                           vk::DebugUtilsMessageSeverityFlagBitsEXT::eError |
                           vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
                           vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose,
        .messageType = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral |
                       vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation |
                       vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance,
        .pfnUserCallback = DebugUtilsCallback,
    };
    auto [messenger_result, messenger] = instance.createDebugUtilsMessengerEXTUnique(msg_ci);
    ASSERT_MSG(messenger_result == vk::Result::eSuccess, "Failed to create debug callback: {}",
               vk::to_string(messenger_result));
    return std::move(messenger);
}

} // namespace Vulkan
