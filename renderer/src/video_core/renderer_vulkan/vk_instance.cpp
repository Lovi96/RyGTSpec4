// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/bindless_switch.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cstring>

#include <array>
#include <boost/container/static_vector.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include "common/assert.h"
#include "common/game_title.h"
#include "core/memory.h"
#include "common/path_util.h"
#include "common/ryty_config.h"
#include "common/debug.h"
#include "common/perf_monitor.h"
#include "common/types.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/process.h"
#include "imgui/renderer/imgui_core.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/buffer_families.h"
#include "video_core/renderer_vulkan/card_writes.h"
#include "video_core/renderer_vulkan/gpu_markers.h"
#include "video_core/renderer_vulkan/gpu_memory_placement.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/native_mode.h"
#include "video_core/renderer_vulkan/sample_locations.h"
#include "video_core/renderer_vulkan/vk_bindless_heap.h"
#include "video_core/renderer_vulkan/vk_async_compute.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/image_allocation.h"
#include "video_core/renderer_vulkan/single_sample_barycentric.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#ifdef RYTY_GPU
#include "ryty_gpu/ryty_dlss.h"
#include "ryty_gpu/ryty_dlssg.h"
#include "ryty_gpu/native/card_trail.h"
#include "ryty_gpu/native/gpu_checkpoints.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_xess.h"
#endif

#include <vk_mem_alloc.h>
#ifdef _WIN32
#include <windows.h> // FIX-SGT-016: GetModuleHandleW
#endif

namespace Vulkan {

static StoreGpuFamily g_store_gpu_family{StoreGpuFamily::Other}; // AMD-312

StoreGpuFamily GetStoreGpuFamily() {
    return g_store_gpu_family;
}

static bool g_radv_rdna3_or_newer{false}; // FIX-SGT-410

bool IsRadvRdna3OrNewer() {
    return g_radv_rdna3_or_newer;
}

namespace {

std::vector<vk::PhysicalDevice> EnumeratePhysicalDevices(vk::UniqueInstance& instance) {
    auto [devices_result, devices] = instance->enumeratePhysicalDevices();
    ASSERT_MSG(devices_result == vk::Result::eSuccess, "Failed to enumerate physical devices: {}",
               vk::to_string(devices_result));
    return std::move(devices);
}

std::vector<std::string> GetSupportedExtensions(vk::PhysicalDevice physical) {
    const auto [extensions_result, extensions] = physical.enumerateDeviceExtensionProperties();
    if (extensions_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Could not query supported extensions: {}",
                  vk::to_string(extensions_result));
        return {};
    }
    std::vector<std::string> supported_extensions;
    supported_extensions.reserve(extensions.size());
    for (const auto& extension : extensions) {
        supported_extensions.emplace_back(extension.extensionName.data());
    }
    return supported_extensions;
}

vk::FormatProperties3 GetFormatProperties(vk::PhysicalDevice physical, vk::Format format) {
    vk::FormatProperties3 properties3{};
    vk::FormatProperties2 properties2 = {
        .pNext = &properties3,
    };
    physical.getFormatProperties2(format, &properties2);
    return properties3;
}

std::unordered_map<vk::Format, vk::FormatProperties3> GetFormatProperties(
    vk::PhysicalDevice physical) {
    std::unordered_map<vk::Format, vk::FormatProperties3> format_properties;
    for (const auto& format_info : LiverpoolToVK::SurfaceFormats()) {
        const auto format = format_info.vk_format;
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    for (const auto& format_info : LiverpoolToVK::DepthFormats()) {
        const auto format = format_info.vk_format;
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    // Other miscellaneous formats, e.g. for color buffers, swizzles, or compatibility
    static constexpr std::array misc_formats = {
        vk::Format::eA2R10G10B10UnormPack32,
        vk::Format::eB8G8R8A8Unorm,
        vk::Format::eB8G8R8A8Srgb,
        vk::Format::eD24UnormS8Uint,
    };
    for (const auto& format : misc_formats) {
        if (!format_properties.contains(format)) {
            format_properties.emplace(format, GetFormatProperties(physical, format));
        }
    }
    return format_properties;
}

std::string GetReadableVersion(u32 version) {
    return fmt::format("{}.{}.{}", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version),
                       VK_VERSION_PATCH(version));
}

// AMD-300 (SHADGT_SIMULATE_GPU=gcn|rdna1|rdna2): the device reports only what an older Radeon's
// Windows driver offers (gpuinfo.org: RX 580/RX Vega 2.0.283, RX 5700 XT/RX 6800 2.0.353), so a
// newer card exercises the paths those cards take. It cannot change the hardware's wave size
// nor the vendor ID.
enum class SimulatedGpu { None, Gcn, Rdna1, Rdna2 };

SimulatedGpu GetSimulatedGpu() {
    static const SimulatedGpu simulated = [] {
        const char* env = std::getenv("SHADGT_SIMULATE_GPU");
        const std::string_view name = env ? env : "";
        if (name == "gcn" || name == "polaris" || name == "vega") {
            return SimulatedGpu::Gcn;
        }
        if (name == "rdna1") {
            return SimulatedGpu::Rdna1;
        }
        if (name == "rdna2") {
            return SimulatedGpu::Rdna2;
        }
        return SimulatedGpu::None;
    }();
    return simulated;
}

/// AMD-300: SHADGT_SIMULATE_SKIP=<item>,... keeps items real: extension names, f16, gpl, v3d,
/// af2, sub, push.
bool Simulates(std::string_view item) {
    static const std::string skip = [] {
        const char* env = std::getenv("SHADGT_SIMULATE_SKIP");
        return std::string{env ? env : ""};
    }();
    for (size_t pos = 0; pos <= skip.size();) {
        const size_t end = std::min(skip.find(',', pos), skip.size());
        if (std::string_view{skip}.substr(pos, end - pos) == item) {
            return false;
        }
        pos = end + 1;
    }
    return true;
}

void HideSimulatedExtensions(std::vector<std::string>& extensions) {
    std::vector<std::string_view> hidden;
    switch (GetSimulatedGpu()) {
    case SimulatedGpu::Gcn:
        hidden = {VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
                  VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
                  VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME,
                  VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME,
                  VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME,
                  VK_EXT_SHADER_OBJECT_EXTENSION_NAME,
                  VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME,
                  VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME};
        break;
    case SimulatedGpu::Rdna1:
        hidden = {VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME};
        break;
    default:
        return;
    }
    std::erase_if(extensions, [&](const std::string& name) {
        const bool driver_side = name == VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME ||
                                 name == VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME;
        return std::ranges::find(hidden, std::string_view{name}) != hidden.end() &&
               Simulates(name) && (!driver_side || Simulates("driver"));
    });
}

} // Anonymous namespace

// FIX-GT7-268
vk::PhysicalDevice SelectPhysicalDevice(std::span<const vk::PhysicalDevice> physical_devices,
                                        s32 physical_device_index, std::string_view device_uuid,
                                        const vk::detail::DispatchLoaderDynamic& dispatch,
                                        bool log_uuid_choice) {
    if (physical_devices.empty()) {
        return {};
    }

    // FIX-SGT-328: the launcher saves its Vulkan device choice by deviceUUID as well as by list
    // position. Windows can list the devices in another order in the game's process (each program
    // has its own GPU preference), so gpu_id alone could start the game on the other GPU (RyGT #154).
    // The UUID wins when it names a device here; else gpu_id, as before.
    if (!device_uuid.empty()) {
        s32 match = -1;
        for (std::size_t i = 0; i < physical_devices.size() && match < 0; ++i) {
            const auto id = physical_devices[i]
                                .getProperties2<vk::PhysicalDeviceProperties2,
                                                vk::PhysicalDeviceIDProperties>(dispatch)
                                .get<vk::PhysicalDeviceIDProperties>();
            std::string hex;
            hex.reserve(2 * VK_UUID_SIZE);
            for (const u8 byte : id.deviceUUID) {
                constexpr char digits[] = "0123456789abcdef";
                hex.push_back(digits[byte >> 4]);
                hex.push_back(digits[byte & 15]);
            }
            if (std::equal(hex.begin(), hex.end(), device_uuid.begin(), device_uuid.end(),
                           [](char a, char b) { return a == std::tolower(static_cast<unsigned char>(b)); })) {
                match = static_cast<s32>(i);
            }
        }
        if (match >= 0) {
            if (log_uuid_choice && match != physical_device_index) {
                LOG_INFO(Render_Vulkan,
                         "FIX-SGT-328: the chosen Vulkan device is number {} here, not {}; using it",
                         match, physical_device_index);
            }
            return physical_devices[match];
        } else if (log_uuid_choice) {
            LOG_WARNING(Render_Vulkan,
                        "FIX-SGT-328: no Vulkan device has the chosen UUID {}; using gpu_id {}",
                        device_uuid, physical_device_index);
        }
    }

    if (physical_device_index < 0) {
        std::vector<
            std::tuple<size_t, vk::PhysicalDeviceProperties2, vk::PhysicalDeviceMemoryProperties>>
            properties2{};
        for (auto const& physical : physical_devices) {
            properties2.emplace_back(properties2.size(), physical.getProperties2(dispatch),
                                     physical.getMemoryProperties(dispatch));
        }
        std::sort(properties2.begin(), properties2.end(), [](const auto& left, const auto& right) {
            const vk::PhysicalDeviceProperties& left_prop = std::get<1>(left).properties;
            const vk::PhysicalDeviceProperties& right_prop = std::get<1>(right).properties;
            const bool left_supports_api = left_prop.apiVersion >= TargetVulkanApiVersion;
            const bool right_supports_api = right_prop.apiVersion >= TargetVulkanApiVersion;
            if (left_supports_api != right_supports_api) {
                return left_supports_api;
            }

            const bool left_is_discrete =
                left_prop.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
            const bool right_is_discrete =
                right_prop.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
            if (left_is_discrete != right_is_discrete) {
                return left_is_discrete;
            }

            // Software renderers advertise system memory as device local, so they
            // would win the memory comparison below against real hardware.
            const bool left_is_cpu = left_prop.deviceType == vk::PhysicalDeviceType::eCpu;
            const bool right_is_cpu = right_prop.deviceType == vk::PhysicalDeviceType::eCpu;
            if (left_is_cpu != right_is_cpu) {
                return right_is_cpu;
            }

            constexpr auto get_mem = [](const vk::PhysicalDeviceMemoryProperties& mem) -> size_t {
                size_t max = 0;
                for (u32 i = 0; i < mem.memoryHeapCount; i++) {
                    const vk::MemoryHeap& heap = mem.memoryHeaps[i];
                    if (heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal && heap.size > max) {
                        max = heap.size;
                    }
                }
                return max;
            };
            size_t left_mem_size = get_mem(std::get<2>(left));
            size_t right_mem_size = get_mem(std::get<2>(right));
            return left_mem_size > right_mem_size;
        });
        return physical_devices[std::get<0>(properties2[0])];
    }
    return static_cast<std::size_t>(physical_device_index) < physical_devices.size()
               ? physical_devices[physical_device_index]
               : vk::PhysicalDevice{};
}

Instance::Instance(bool enable_validation, bool enable_crash_diagnostic)
    : instance{CreateInstance(Frontend::WindowSystemType::Headless, enable_validation,
                              enable_crash_diagnostic)},
      physical_devices{EnumeratePhysicalDevices(instance)} {}

Instance::Instance(Frontend::WindowSDL& window, s32 physical_device_index,
                   bool enable_validation /*= false*/, bool enable_crash_diagnostic /*= false*/,
                   const std::string& device_uuid /*= {}*/)
    : instance{CreateInstance(window, enable_validation, enable_crash_diagnostic,
                              physical_device_index, device_uuid)},
      physical_devices{EnumeratePhysicalDevices(instance)} {
    if (enable_validation) {
        debug_callback = CreateDebugCallback(*instance);
    }
    ASSERT_MSG(!physical_devices.empty(), "No physical devices found");
    LOG_INFO(Render_Vulkan, "Found {} physical devices", physical_devices.size());
    physical_device = SelectPhysicalDevice(physical_devices, physical_device_index, device_uuid,
                                           VULKAN_HPP_DEFAULT_DISPATCHER, true);
    ASSERT_MSG(physical_device, "Invalid physical device index {} provided when only {} devices exist",
               physical_device_index, physical_devices.size());

    available_extensions = GetSupportedExtensions(physical_device);
    HideSimulatedExtensions(available_extensions); // AMD-300
    format_properties = GetFormatProperties(physical_device);
    properties = physical_device.getProperties();
    memory_properties = physical_device.getMemoryProperties();
    CollectDeviceParameters();
    ASSERT_MSG(properties.apiVersion >= TargetVulkanApiVersion,
               "Vulkan {}.{} is required, but only {}.{} is supported by device!",
               VK_VERSION_MAJOR(TargetVulkanApiVersion), VK_VERSION_MINOR(TargetVulkanApiVersion),
               VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion));

    CreateDevice();
    CollectPhysicalMemoryInfo();
    ApplyVideoMemorySetting();
    CollectImageFormatInfo();
    CollectToolingInfo();
}

Instance::~Instance() {
    // Pipeline producers must already be stopped by the renderer. Ensure no
    // queue still executes these shared shader objects before destroying them.
    if (shader_object && device) std::ignore = device->waitIdle();
    shader_object_builds.Drain([](const auto&) {});
    if (device) ClearModuleCode(*device);
    ImGui::Core::Shutdown(GetDevice());
    VideoCore::ClearRecycledImages(allocator);
    DestroySmallImageAllocationPools(allocator);
    vmaDestroyAllocator(allocator);
}

std::string Instance::GetDriverVersionName() {
    // Extracted from
    // https://github.com/SaschaWillems/vulkan.gpuinfo.org/blob/5dddea46ea1120b0df14eef8f15ff8e318e35462/functions.php#L308-L314
    const u32 version = properties.driverVersion;
    if (driver_id == vk::DriverId::eNvidiaProprietary) {
        const u32 major = (version >> 22) & 0x3ff;
        const u32 minor = (version >> 14) & 0x0ff;
        const u32 secondary = (version >> 6) & 0x0ff;
        const u32 tertiary = version & 0x003f;
        return fmt::format("{}.{}.{}.{}", major, minor, secondary, tertiary);
    }
    if (driver_id == vk::DriverId::eIntelProprietaryWindows) {
        const u32 major = version >> 14;
        const u32 minor = version & 0x3fff;
        return fmt::format("{}.{}", major, minor);
    }
    return GetReadableVersion(version);
}

bool Instance::CreateDevice() {
    vk::StructureChain feature_chain = physical_device.getFeatures2<
        vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan11Features,
        vk::PhysicalDeviceVulkan12Features, vk::PhysicalDeviceVulkan13Features,
        vk::PhysicalDeviceRobustness2FeaturesEXT,
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT,
        vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT,
        vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT,
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR,
        vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT, vk::PhysicalDeviceShaderClockFeaturesKHR,
        vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT,
        vk::PhysicalDeviceMemoryPriorityFeaturesEXT,
        vk::PhysicalDevicePageableDeviceLocalMemoryFeaturesEXT,
        vk::PhysicalDeviceShaderMaximalReconvergenceFeaturesKHR,
        vk::PhysicalDeviceShaderQuadControlFeaturesKHR,
        vk::PhysicalDeviceShaderObjectFeaturesEXT,
        vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT,
        vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT,
        vk::PhysicalDeviceExtendedDynamicState2FeaturesEXT,
        vk::PhysicalDeviceConditionalRenderingFeaturesEXT>();
    features = feature_chain.get().features;
    struct Maintenance11Features {
        VkStructureType sType;
        void* pNext;
        VkBool32 maintenance11;
    } maintenance11_features{static_cast<VkStructureType>(1000657000), nullptr, VK_FALSE};
    // AMD-300: the features an older Radeon's driver turns off.
    if (const auto simulated = GetSimulatedGpu(); simulated != SimulatedGpu::None) {
        auto& vk11 = feature_chain.get<vk::PhysicalDeviceVulkan11Features>();
        auto& vk12 = feature_chain.get<vk::PhysicalDeviceVulkan12Features>();
        vk11.storagePushConstant16 = false;
        if (simulated == SimulatedGpu::Gcn) {
            vk12.shaderFloat16 = vk12.shaderFloat16 && !Simulates("f16");
            if (Simulates("gpl")) {
                feature_chain.get<vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT>()
                    .graphicsPipelineLibrary = false;
            }
            if (Simulates("v3d")) {
                auto& view_of_3d = feature_chain.get<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
                view_of_3d.image2DViewOf3D = false;
                view_of_3d.sampler2DViewOf3D = false;
            }
            if (Simulates("af2")) {
                auto& atomic_float2 =
                    feature_chain.get<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
                atomic_float2.shaderBufferFloat32AtomicMinMax = false;
                atomic_float2.shaderSharedFloat32AtomicMinMax = false;
                atomic_float2.shaderImageFloat32AtomicMinMax = false;
            }
        }
        LOG_WARNING(Render_Vulkan, "AMD-300: simulating an older Radeon ({})",
                    simulated == SimulatedGpu::Gcn     ? "GCN: RX 400/500, Vega"
                    : simulated == SimulatedGpu::Rdna1 ? "RDNA 1: RX 5000"
                                                       : "RDNA 2: RX 6000");
    }

    const vk::StructureChain properties_chain = physical_device.getProperties2<
        vk::PhysicalDeviceProperties2, vk::PhysicalDeviceVulkan11Properties,
        vk::PhysicalDeviceVulkan12Properties, vk::PhysicalDeviceVulkan13Properties,
        vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    vk11_props = properties_chain.get<vk::PhysicalDeviceVulkan11Properties>();
    vk12_props = properties_chain.get<vk::PhysicalDeviceVulkan12Properties>();
    vk13_props = properties_chain.get<vk::PhysicalDeviceVulkan13Properties>();
    push_descriptor_props = properties_chain.get<vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    if (const auto simulated = GetSimulatedGpu(); simulated != SimulatedGpu::None) {
        // AMD-300: before RDNA 3 only compute takes a required subgroup size, and GCN runs 64 only.
        if (Simulates("sub")) {
            vk13_props.requiredSubgroupSizeStages = vk::ShaderStageFlagBits::eCompute;
        }
        if (simulated == SimulatedGpu::Gcn && Simulates("sub")) {
            vk13_props.minSubgroupSize = 64;
        }
        if (simulated == SimulatedGpu::Gcn && Simulates("push")) {
            properties.limits.maxPushConstantsSize = 128;
        }
    }
    LOG_INFO(Render_Vulkan, "Physical device subgroup size {}", vk11_props.subgroupSize);

    if (available_extensions.empty()) {
        LOG_CRITICAL(Render_Vulkan, "No extensions supported by device.");
        return false;
    }

    // NEO-GTS-508: room for every extension asked for below (over 48 call sites).
    boost::container::static_vector<const char*, 64> enabled_extensions;
    const auto add_extension = [&](std::string_view extension) -> bool {
        const auto result =
            std::find_if(available_extensions.begin(), available_extensions.end(),
                         [&](const std::string& name) { return name == extension; });
        // Already enabled (the DLSS plugin may ask for one the renderer uses).
        if (std::ranges::any_of(enabled_extensions,
                                [&](const char* name) { return extension == name; })) {
            return true;
        }

        if (result != available_extensions.end()) {
            LOG_INFO(Render_Vulkan, "Enabling extension: {}", extension);
            enabled_extensions.push_back(extension.data());
            return true;
        }

        LOG_WARNING(Render_Vulkan, "Extension {} unavailable.", extension);
        return false;
    };

#ifdef _WIN32
    if (HybridHdrAllowed()) {
        add_extension("VK_KHR_external_memory_win32");
        add_extension("VK_KHR_win32_keyed_mutex");
#ifdef RYTY_GPU
        if (RytyDlssG::HybridRequested()) {
            add_extension("VK_KHR_external_semaphore_win32"); // FEAT-GT7-263
        }
#endif
    }
#endif

    // Required
    ASSERT_MSG(add_extension(VK_KHR_SWAPCHAIN_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}",
               VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    ASSERT_MSG(add_extension(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME),
               "Required Vulkan extension unavailable: {}", VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);

    const auto robustness2_features = feature_chain.get<vk::PhysicalDeviceRobustness2FeaturesEXT>();
    ASSERT_MSG(robustness2_features.robustBufferAccess2,
               "Required Vulkan feature unavailable: robustBufferAccess2");
    ASSERT_MSG(robustness2_features.robustImageAccess2,
               "Required Vulkan feature unavailable: robustImageAccess2");
    ASSERT_MSG(robustness2_features.nullDescriptor,
               "Required Vulkan feature unavailable: nullDescriptor");

    // Optional
    maintenance_5 = add_extension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    maintenance_8 = add_extension(VK_KHR_MAINTENANCE_8_EXTENSION_NAME);
    // PERF-210 (SHADGT_ANTI_LAG=1): AMD Anti-Lag, see AntiLagUpdate.
    if (const char* env = std::getenv("SHADGT_ANTI_LAG"); env && env[0] == '1') {
        const auto chain = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2,
                                                        vk::PhysicalDeviceAntiLagFeaturesAMD>();
        anti_lag = chain.get<vk::PhysicalDeviceAntiLagFeaturesAMD>().antiLag &&
                   add_extension(VK_AMD_ANTI_LAG_EXTENSION_NAME);
        LOG_WARNING(Render_Vulkan, "PERF-210: AMD Anti-Lag {}",
                    anti_lag ? "on" : "not supported by this driver");
    }
    // BIN-001: pipeline binaries. AMD's Windows driver keeps
    // nothing of its compiles in a VkPipelineCache, so every launch compiled every pipeline
    // again; the renderer can store the driver's binaries itself and reuse them. Disabled on
    // AMD (BIN-003): on an RX 7600 libraries captured or made from binaries no longer fast
    // linked (0.0 ms on average before, 27-1394 ms with it) and the driver refused many stored
    // binaries with ErrorOutOfHostMemory.
    // PERF-376-GTS: opt in only; AMD remains disabled after the observed driver failures.
    const char* pipeline_binary_env = std::getenv("SHADGT_PIPELINE_BINARIES");
    // PERF-GTS-482 (prototype, opt-in): AMD's driver keeps no whole pipeline with dynamic vertex
    // input in a VkPipelineCache (every whole pipeline here), so each launch compiled them all
    // again. With SHADGT_AMD_WHOLE_BINARIES=1 whole pipelines are stored as pipeline binaries;
    // libraries stay off them (BIN-003).
    // PERF-GTS-486: on by default on RDNA2 (measured on a Radeon 610M), together with whole
    // prewarm below; SHADGT_AMD_WHOLE_BINARIES=0 turns both defaults off.
    const char* amd_whole_binaries_env = std::getenv("SHADGT_AMD_WHOLE_BINARIES");
    const bool amd_whole_binaries_set = amd_whole_binaries_env && *amd_whole_binaries_env;
    whole_pipeline_binaries_only =
        properties.vendorID == 0x1002 &&
        (amd_whole_binaries_set ? amd_whole_binaries_env[0] == '1' : IsAmdRdna2());
    // FIX-SGT-192: still opt-in off AMD. On an RTX 4070 (617.42) every pipeline made from stored
    // binaries kept its own copy of a 2 MB binary the driver gives all of them: GT7 went from
    // 11.9 to 17.4 GB in four minutes. SHADGT_PIPELINE_CACHE_FILES (below) is the default instead.
    const bool pipeline_binary_set = pipeline_binary_env && *pipeline_binary_env;
    const bool request_pipeline_binaries = (properties.vendorID != 0x1002 && pipeline_binary_set &&
        pipeline_binary_env[0] == '1' && pipeline_binary_env[1] == '\0') ||
        whole_pipeline_binaries_only;
    if (request_pipeline_binaries && maintenance_5) {
        const auto chain = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2,
                                                        vk::PhysicalDevicePipelineBinaryFeaturesKHR>();
        pipeline_binary = chain.get<vk::PhysicalDevicePipelineBinaryFeaturesKHR>().pipelineBinaries &&
                          add_extension(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
        if (pipeline_binary) {
            const auto props = physical_device.getProperties2<
                vk::PhysicalDeviceProperties2, vk::PhysicalDevicePipelineBinaryPropertiesKHR>();
            const auto& p = props.get<vk::PhysicalDevicePipelineBinaryPropertiesKHR>();
            LOG_WARNING(Render_Vulkan,
                        "BIN-001: pipeline binaries on (internal cache {}, prefers internal "
                        "cache {}, precompiled internal cache {}, compressed {})",
                        bool(p.pipelineBinaryInternalCache),
                        bool(p.pipelineBinaryPrefersInternalCache),
                        bool(p.pipelineBinaryPrecompiledInternalCache),
                        bool(p.pipelineBinaryCompressedData));
            // FIX-SGT-192: a driver that prefers its internal cache is not asked for binaries
            // (the spec: such an app should not capture them) unless the switch says 1.
            if (p.pipelineBinaryPrefersInternalCache && !pipeline_binary_set &&
                !whole_pipeline_binaries_only) {
                pipeline_binary = false;
                LOG_WARNING(Render_Vulkan, "FIX-SGT-192: the driver prefers its internal cache; "
                                           "pipeline binaries are not stored");
            }
            // FIX-SGT-192 (SHADGT_PIPELINE_BINARY_INTERNAL_CACHE=0): the driver's own cache of
            // binaries off, where the driver lets it be (NVIDIA does).
            const char* internal_env = std::getenv("SHADGT_PIPELINE_BINARY_INTERNAL_CACHE");
            pipeline_binary_internal_cache_off = p.pipelineBinaryInternalCacheControl &&
                                                 internal_env && internal_env[0] == '0';
            if (pipeline_binary_internal_cache_off) {
                LOG_WARNING(Render_Vulkan, "FIX-SGT-192: the driver's internal binary cache is off");
            }
        } else {
            LOG_WARNING(Render_Vulkan, "BIN-001: pipeline binaries not supported by this driver");
        }
    }
    whole_pipeline_binaries_only = whole_pipeline_binaries_only && pipeline_binary;
    // FIX-SGT-192 (SHADGT_PIPELINE_CACHE_FILES): without pipeline binaries (Intel Arc on Windows
    // has none), a driver cache file per pipeline instead of one file loaded whole into memory.
    // On by default off AMD; 0 turns it off, 1 turns it on anywhere. On AMD, unset, the pipeline
    // cache chooses at its start by the single file's size (SHADGT_PIPELINE_CACHE_FILES_MB): a
    // small one (the 610M's GT7 file, 89 MB) builds libraries in half the time of the files, but
    // an RX 9050's GT Sport file reached 935 MB, held whole in memory on 16 GB of RAM (RyGT #104).
    // With RDNA2 whole binaries (PERF-GTS-482) the files stay off.
    {
        const char* files_env = std::getenv("SHADGT_PIPELINE_CACHE_FILES");
        const bool files_set = files_env && *files_env;
        pipeline_cache_files = files_set ? files_env[0] == '1' : properties.vendorID != 0x1002;
        pipeline_cache_files = pipeline_cache_files && !whole_pipeline_binaries_only;
        pipeline_cache_files_by_size =
            !files_set && properties.vendorID == 0x1002 && !whole_pipeline_binaries_only;
        LOG_WARNING(Render_Vulkan,
                    "FIX-SGT-192: pipelines kept as {}",
                    pipeline_binary && !whole_pipeline_binaries_only
                        ? "pipeline binaries, a file each"
                    : pipeline_cache_files ? "driver cache files, one per pipeline"
                    : pipeline_cache_files_by_size
                        ? "one driver cache file, or a file per pipeline once it is big"
                        : "one driver cache file");
    }
    // PERF-GT7-865 (SHADGT_DRIVER_SHADER_CACHE=1: left on): NVIDIA's own cache of shaders on the disk (GLCache) off for this device, while the
    // pipelines are kept as files of ours. The driver begins that cache anew when it is full, and from then on refuses every file
    // that was written beside the old one: GT7's 216,000 were worthless at once.
    if (const char* env = std::getenv("SHADGT_DRIVER_SHADER_CACHE"); (env && *env ? env[0] == '0' : Common::IsGt7() && properties.vendorID == 0x10de && pipeline_cache_files) &&
        !pipeline_binary && maintenance_5) {
        const auto has = physical_device.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDevicePipelineBinaryFeaturesKHR>();
        const auto can = physical_device.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDevicePipelineBinaryPropertiesKHR>();
        driver_cache_off = has.get<vk::PhysicalDevicePipelineBinaryFeaturesKHR>().pipelineBinaries &&
                           can.get<vk::PhysicalDevicePipelineBinaryPropertiesKHR>().pipelineBinaryInternalCacheControl &&
                           add_extension(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
        LOG_WARNING(Render_Vulkan, "PERF-GT7-865: the driver's own cache of shaders is {}", driver_cache_off ? "off" : "on, it can't be turned off");
    }
    if (whole_pipeline_binaries_only) {
        LOG_WARNING(Render_Vulkan, "PERF-GTS-482: whole pipelines are stored as pipeline binaries "
                                   "(libraries are not)");
    }
    // PERF-GTS-486: whole prewarm is the RDNA2 default only when those binaries are in use;
    // without them the driver would compile every whole pipeline again on each launch.
    {
        const char* whole_prewarm_env = std::getenv("SHADGT_PREWARM_WHOLE_PIPELINES");
        whole_prewarm = whole_prewarm_env && *whole_prewarm_env
                            ? whole_prewarm_env[0] == '1'
                            : whole_pipeline_binaries_only &&
                                  IsAmdRdna2();
        LOG_INFO(Render_Vulkan, "PERF-GTS-486: RDNA2 {}, whole prewarm {}, whole binaries {}",
                 IsAmdRdna2(), whole_prewarm, whole_pipeline_binaries_only);
    }
    attachment_feedback_loop =
        feature_chain.get<vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT>().attachmentFeedbackLoopLayout &&
        feature_chain.get<vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT>().attachmentFeedbackLoopDynamicState &&
        add_extension(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
    if (attachment_feedback_loop) {
        attachment_feedback_loop =
            add_extension(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
        if (!attachment_feedback_loop) {
            // We want both extensions so remove the first if the second isn't available
            enabled_extensions.pop_back();
        }
    }
    depth_range_unrestricted = add_extension(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
    dynamic_state_3 = add_extension(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    // PERF-017: build runtime pipelines from separately compiled stage libraries.
    if (feature_chain.get<vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT>()
            .graphicsPipelineLibrary &&
        Common::PerfFeatureEnabled(17) && add_extension(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME)) {
        graphics_pipeline_library = add_extension(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
    }
    if (dynamic_state_3) {
        dynamic_state_3_features =
            feature_chain.get<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- extendedDynamicState3ColorWriteMask: {}",
                 dynamic_state_3_features.extendedDynamicState3ColorWriteMask);
    }
    custom_border_color = add_extension(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    depth_clip_control = add_extension(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
    // FIX-GTS-443 (off by default: it broke the cars' tessellation and fixed nothing): with
    // SHADGT_DEPTH_CLIP_CONTROL=0, -1..1 depth is converted in the vertex shader (as without the
    // extension). The extension stays enabled: shader objects then set 0..1.
    if (const char* env = std::getenv("SHADGT_DEPTH_CLIP_CONTROL"); env && env[0] == '0') {
        depth_clip_in_shader = true;
        LOG_INFO(Render_Vulkan, "FIX-GTS-443: -1..1 depth converted in the vertex shader");
    }
    depth_clip_enable = add_extension(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
    // FIX-SGT-314: GNM's occlusion predication (SET_PREDICATION on a ZPASS count) is drawn as
    // conditional rendering on the count of a Vulkan occlusion query.
    conditional_rendering =
        feature_chain.get<vk::PhysicalDeviceConditionalRenderingFeaturesEXT>()
            .conditionalRendering &&
        add_extension(VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME);
    vertex_input_dynamic_state = add_extension(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    // SO-001: VK_EXT_shader_object. Plain pipelines (no tessellation or geometry shader) are drawn
    // with vertex and fragment shader objects and dynamic state instead of a compiled pipeline: no
    // driver pipeline compile for them. Needs the dynamic states of extended_dynamic_state3 that
    // those pipelines otherwise fix.
    // FIX-419-GTS (follows FIX-GT7-136, replaces FIX-366-GTS/FIX-374-GTS) turned them off by
    // default on AMD GPUs (crashes reported there).
    // FIX-GTS-366 (as shadgt7's FIX-GT7-147): off by default on every GPU. With them on, an
    // RTX GPU lost the device while a Nurburgring race loaded (a shader that never finished) and
    // the renderer's video memory grew to 12 to 20 GB of a 6.7 GB budget at the start, with
    // frames of 300 ms to 3.5 s; with pipelines the same start had no long frames and stayed near
    // 4 GB. In GT7 (FIX-GT7-147), on an RTX 4070, the small icons of the car interiors (garage)
    // lost pieces with shader objects and were whole with pipelines, on three renderers
    // (f26615ed, a283e27e, 422deef9). SHADGT_SHADER_OBJECT=1 turns them on, on any GPU; =0 and
    // any other value leave them off.
    // SO-012: a start that wants shader objects after a lost device with shader objects on uses
    // pipelines once (the marker is removed, so the next start that wants them tries them again).
    // A start that doesn't want them leaves the marker for that next one.
    const char* shader_object_env = std::getenv("SHADGT_SHADER_OBJECT");
    const char shader_object_forced = shader_object_env ? shader_object_env[0] : '\0';
    const bool shader_object_asked = shader_object_forced == '1';
    bool after_loss = false;
    if (shader_object_asked) {
        const auto lost_marker = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
                                 "shader_objects" / "device_lost.txt";
        std::error_code ec;
        if (std::filesystem::exists(lost_marker, ec)) {
            after_loss = true;
            std::filesystem::remove(lost_marker, ec);
            LOG_WARNING(Render_Vulkan, "SO-012: the GPU device was lost in the last run with shader "
                                       "objects: this run builds pipelines");
        }
    } else if (shader_object_forced == '0') {
        LOG_WARNING(Render_Vulkan, "SO-001: shader objects off (SHADGT_SHADER_OBJECT=0)");
    } else {
        LOG_WARNING(Render_Vulkan, "SO-001: shader objects off (FIX-GTS-366: off by default, "
                                   "SHADGT_SHADER_OBJECT=1 turns them on)");
    }
    if (shader_object_asked && !after_loss) {
        const auto& d3 = dynamic_state_3_features;
        const bool states = dynamic_state_3 && d3.extendedDynamicState3DepthClampEnable &&
                            d3.extendedDynamicState3PolygonMode &&
                            d3.extendedDynamicState3RasterizationSamples &&
                            d3.extendedDynamicState3SampleMask &&
                            d3.extendedDynamicState3AlphaToCoverageEnable &&
                            d3.extendedDynamicState3LogicOpEnable &&
                            d3.extendedDynamicState3ColorBlendEnable &&
                            d3.extendedDynamicState3ColorBlendEquation &&
                            d3.extendedDynamicState3ColorWriteMask &&
                            d3.extendedDynamicState3DepthClipEnable &&
                            d3.extendedDynamicState3DepthClipNegativeOneToOne &&
                            d3.extendedDynamicState3ProvokingVertexMode;
        if (states && feature_chain.get<vk::PhysicalDeviceShaderObjectFeaturesEXT>().shaderObject &&
            vertex_input_dynamic_state && graphics_pipeline_library) {
            shader_object = add_extension(VK_EXT_SHADER_OBJECT_EXTENSION_NAME);
        }
        // SO-003: tessellated pipelines too. VK_EXT_shader_object itself provides the patch
        // control point and domain origin commands its shaders need (AMD's driver reports no
        // extendedDynamicState2PatchControlPoints feature, which only pipelines need).
        // SO-011: whenever shader objects are on (only with SHADGT_SHADER_OBJECT=1 since
        // FIX-GTS-366), tessellated pipelines are shader objects too, now that shader objects are
        // linked, cached on disk and set only changed state. SHADGT_SHADER_OBJECT_TESS=0 keeps them
        // pipelines.
        // SO-006: VK_KHR_maintenance11's VK_SHADER_CREATE_INDEPENDENT_SETS_BIT_KHR lets shader
        // objects use the independent-sets layouts the pipelines bind their sets with (newer
        // than these headers: enabled by its name, feature structure type and flag value).
        if (shader_object) {
            if (add_extension("VK_KHR_maintenance11")) {
                VkPhysicalDeviceFeatures2 maintenance_features{
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                    .pNext = &maintenance11_features,
                };
                VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceFeatures2(
                    static_cast<VkPhysicalDevice>(physical_device), &maintenance_features);
                shader_independent_sets = maintenance11_features.maintenance11 != VK_FALSE;
            }
            // DIAG-GTS-428: SHADGT_SO_WITHOUT_MAINT11=1 keeps shader objects on without
            // VK_KHR_maintenance11 (no independent-set shader objects), e.g. under RenderDoc,
            // which does not expose it.
            static const bool without_maint11 = [] {
                const char* env = std::getenv("SHADGT_SO_WITHOUT_MAINT11");
                return env && env[0] == '1';
            }();
            shader_object = shader_independent_sets || without_maint11;
        }
        const char* tess = std::getenv("SHADGT_SHADER_OBJECT_TESS");
        shader_object_tessellation = shader_object && !(tess && tess[0] == '0');
        if (shader_object) {
            const auto properties = physical_device.getProperties2<
                vk::PhysicalDeviceProperties2, vk::PhysicalDeviceShaderObjectPropertiesEXT>();
            shader_object_properties = properties.get<vk::PhysicalDeviceShaderObjectPropertiesEXT>();
        }
        LOG_WARNING(Render_Vulkan, "SO-006: shader objects with independent sets: {}",
                    shader_independent_sets ? "yes" : "no (using pipelines)");
        LOG_WARNING(Render_Vulkan,
                    "SO-001: shader objects {} (SHADGT_SHADER_OBJECT=1); tessellated pipelines {}",
                    shader_object ? "on" : "not available (driver lacks a needed feature)",
                    shader_object_tessellation ? "too (SO-003)" : "as pipelines");
    }
    // Games excessively leave restart enabled with lists when it isn't actually needed, and it
    // slows down KosmicKrisp due to unrolling. Revisit if KosmicKrisp moves this to mesh shaders.
    list_restart = driver_id != vk::DriverId::eMesaKosmickrisp &&
                   add_extension(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME);
    if (list_restart) {
        list_restart_features =
            feature_chain.get<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- primitiveTopologyListRestart: {}",
                 list_restart_features.primitiveTopologyListRestart);
        LOG_INFO(Render_Vulkan, "- primitiveTopologyPatchListRestart: {}",
                 list_restart_features.primitiveTopologyPatchListRestart);
    }
    // AMD-311: SHADGT_AMD_VERTEX_ORDER=0..5 picks the vertex order of AMD's per-vertex reads
    // (see spirv_emit_context.cpp); 0, the order an RX 7600 uses, unless set.
    if (const char* order_env = std::getenv("SHADGT_AMD_VERTEX_ORDER");
        order_env && order_env[0] >= '0' && order_env[0] <= '5') {
        amd_vertex_order = u32(order_env[0] - '0');
    }
    LOG_INFO(Render_Vulkan, "AMD-311: vertex order of AMD per-vertex reads: {}",
             amd_vertex_order);
    amd_shader_explicit_vertex_parameter =
        add_extension(VK_AMD_SHADER_EXPLICIT_VERTEX_PARAMETER_EXTENSION_NAME);
    {
        // FIX-GT7-061: KHR barycentrics are off unless asked for (the launcher's option, off by
        // default): an RX 6600 XT failed to build shaders with them on. FIX-419-GTS: replaces
        // AMD-314's on-by-default for RX 7000 and newer.
        const std::string model{GetModelName()};
        // FEAT-GTS-483: on by default on the RX 90XX (RDNA4).
        AmdBarycentricDefault() = IsAmdRx90();
        LOG_INFO(Render_Vulkan, "FIX-GT7-061: AMD barycentric fix default {} ({}), in use {}",
                 AmdBarycentricDefault() ? "on" : "off", model,
                 properties.vendorID == 0x1002 && SingleSampleBarycentricRequested());
    }
    const bool direct_barycentric_candidate =
        properties.vendorID == 0x1002 && SingleSampleBarycentricRequested();
    if (!amd_shader_explicit_vertex_parameter || direct_barycentric_candidate) {
        // Keep AMD explicit-vertex support for multisampled shaders; the opt-in candidate
        // additionally enables KHR for separately specialized one-sample fragments.
        fragment_shader_barycentric =
            add_extension(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
    }
    {
        // AMD-307: with AMD's barycentric extension and its older shader compiler (RX 6000 and
        // older), per-vertex reads find the driver's vertex order per triangle.
        // SHADGT_VERTEX_ORDER=0 turns it off, =1 turns it on with AMD's extension on any driver.
        // FEAT-GTS-483: off by default on the RX 90XX (RDNA4), whatever its shader compiler.
        const char* order_env = std::getenv("SHADGT_VERTEX_ORDER");
        vertex_order_check =
            amd_shader_explicit_vertex_parameter &&
            (order_env ? order_env[0] == '1' : IsAmdLegacyShaderCompiler() && !IsAmdRx90());
        LOG_INFO(Render_Vulkan, "AMD-307: barycentrics from {}, vertex order check {}",
                 amd_shader_explicit_vertex_parameter ? "VK_AMD_shader_explicit_vertex_parameter"
                 : fragment_shader_barycentric        ? "VK_KHR_fragment_shader_barycentric"
                                                      : "none",
                 vertex_order_check);
    }
    provoking_vertex = add_extension(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
    shader_stencil_export = add_extension(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME);
    image_load_store_lod = add_extension(VK_AMD_SHADER_IMAGE_LOAD_STORE_LOD_EXTENSION_NAME);
    amd_gcn_shader = add_extension(VK_AMD_GCN_SHADER_EXTENSION_NAME);
    amd_shader_trinary_minmax = add_extension(VK_AMD_SHADER_TRINARY_MINMAX_EXTENSION_NAME);
    // AMD-302: translated shaders that use 16-bit floats declare Float16, which needs
    // shaderFloat16 or AMD's half-float extension. RX 400/500 (Polaris) have only the extension.
    if (!feature_chain.get<vk::PhysicalDeviceVulkan12Features>().shaderFloat16) {
        add_extension(VK_AMD_GPU_SHADER_HALF_FLOAT_EXTENSION_NAME);
    }
    nv_framebuffer_mixed_samples = add_extension(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
    amd_mixed_attachment_samples = add_extension(VK_AMD_MIXED_ATTACHMENT_SAMPLES_EXTENSION_NAME);
    // NEO-GT7-016: the PS4 Pro mode's checkerboard draws rasterize two samples into one colour
    // fragment. With VK_AMD_mixed_attachment_samples on the same GCN hardware (TRUNCATE by
    // default) the fragment's colour follows sample 0 only. NVIDIA's mixed samples default to
    // MERGE: the colour is written when either sample is covered, so a pixel an edge splits gets
    // both triangles, and blended glass was blended twice along every shared edge (a light
    // wireframe on the car windows). VK_NV_coverage_reduction_mode lets those pipelines ask for
    // TRUNCATE (vk_graphics_pipeline.cpp). NVIDIA lists only mixed combinations; the other
    // pipelines keep the implicit MERGE (not checked by the validation layers without the
    // structure). Only in the PS4 Pro mode: sceKernelIsNeoMode is answered (and kept) before the
    // device is made, and the base mode has no mixed-sample draws.
    // SHADGT_NEO_COVERAGE_TRUNCATE=0: MERGE, as before.
    // NEO-GTS-505: in both games' Pro mode.
    if (nv_framebuffer_mixed_samples && !amd_mixed_attachment_samples &&
        Libraries::Kernel::sceKernelIsNeoMode() != 0) {
        const char* env = std::getenv("SHADGT_NEO_COVERAGE_TRUNCATE");
        const bool wanted = !(env && env[0] == '0');
        const bool available = std::ranges::any_of(available_extensions, [](const auto& name) {
            return name == VK_NV_COVERAGE_REDUCTION_MODE_EXTENSION_NAME;
        });
        if (wanted && available) {
            const auto chain =
                physical_device.getFeatures2<vk::PhysicalDeviceFeatures2,
                                             vk::PhysicalDeviceCoverageReductionModeFeaturesNV>();
            nv_coverage_reduction =
                chain.get<vk::PhysicalDeviceCoverageReductionModeFeaturesNV>()
                    .coverageReductionMode &&
                add_extension(VK_NV_COVERAGE_REDUCTION_MODE_EXTENSION_NAME);
        }
        LOG_WARNING(Render_Vulkan, "NEO-GT7-016: colour coverage of mixed-sample draws: {}",
                    !wanted                 ? "MERGE (SHADGT_NEO_COVERAGE_TRUNCATE=0)"
                    : nv_coverage_reduction ? "TRUNCATE where the driver lists it"
                                            : "MERGE (no VK_NV_coverage_reduction_mode)");
    }
    // NEO-GTS-508: in the PS4 Pro mode both games set their own sample positions for multi-sample
    // draws (PA_SC_AA_SAMPLE_LOCS_PIXEL_*: the checkerboard, a 4-sample pass). With
    // VK_EXT_sample_locations multi-sample pipelines take them (vk_graphics_pipeline.cpp, set per
    // draw by DynamicState). Only when the device takes every position the game can ask for
    // (1/16 pixel, 0..0.9375), lets them change from draw to draw, has the standard positions
    // (what draws it cannot express keep), and takes the depth images' flag. The extension is
    // enabled only then. Off with shader objects: their draws would keep the standard positions
    // while pipelines draw into the same depth target with the game's, and depth tested at other
    // positions than it was written with is undefined.
    // SHADGT_SAMPLE_LOCATIONS=0: Vulkan's standard positions, as before.
    {
        std::string off;
        if (Libraries::Kernel::sceKernelIsNeoMode() == 0) {
            off = "not the PS4 Pro mode";
        } else if (const char* env = std::getenv("SHADGT_SAMPLE_LOCATIONS"); env && env[0] == '0') {
            off = "SHADGT_SAMPLE_LOCATIONS=0";
        } else if (const char* reason = SampleLocations::BackendDisableReason(NativeModeRequested(),
                                                                              shader_object)) {
            off = reason;
        } else if (std::ranges::none_of(available_extensions, [](const auto& name) {
                       return name == VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME;
                   })) {
            off = "no VK_EXT_sample_locations";
        } else {
            const auto chain =
                physical_device.getProperties2<vk::PhysicalDeviceProperties2,
                                               vk::PhysicalDeviceSampleLocationsPropertiesEXT>();
            const auto& p = chain.get<vk::PhysicalDeviceSampleLocationsPropertiesEXT>();
            if (!p.variableSampleLocations) {
                off = "positions cannot change between draws (variableSampleLocations)";
            } else if (p.sampleLocationSubPixelBits < 4) {
                off = fmt::format("{} sub-pixel bits", p.sampleLocationSubPixelBits);
            } else if (p.sampleLocationCoordinateRange[0] > 0.0f ||
                       p.sampleLocationCoordinateRange[1] < 0.9375f) {
                off = fmt::format("range {}..{}", p.sampleLocationCoordinateRange[0],
                                  p.sampleLocationCoordinateRange[1]);
            } else if (!properties.limits.standardSampleLocations) {
                off = "no standard sample locations";
            } else if (!VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceMultisamplePropertiesEXT) {
                off = "no vkGetPhysicalDeviceMultisamplePropertiesEXT";
            }
            // The depth formats the renderer makes, with the usage and flags it makes them with
            // (UsageOf, ImageUsageFlags; formats the device lacks are left out). Each must take
            // the flag with its multi-sample counts, else no pipeline gets custom positions: a
            // depth attachment without the flag would break VUID-vkCmdDraw-sampleLocationsEnable-02689.
            vk::ImageUsageFlags depth_usage =
                vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eDepthStencilAttachment;
            if (attachment_feedback_loop) {
                depth_usage |= vk::ImageUsageFlagBits::eAttachmentFeedbackLoopEXT;
            }
            constexpr vk::ImageCreateFlags depth_flags =
                vk::ImageCreateFlagBits::eMutableFormat | vk::ImageCreateFlagBits::eExtendedUsage;
            for (const vk::Format format : {vk::Format::eD16Unorm, vk::Format::eD32Sfloat,
                                            vk::Format::eD24UnormS8Uint,
                                            vk::Format::eD32SfloatS8Uint}) {
                if (!off.empty()) {
                    break;
                }
                vk::PhysicalDeviceImageFormatInfo2 info{
                    .format = format,
                    .type = vk::ImageType::e2D,
                    .tiling = vk::ImageTiling::eOptimal,
                    .usage = depth_usage,
                    .flags = depth_flags,
                };
                const auto plain = physical_device.getImageFormatProperties2(info);
                if (plain.result != vk::Result::eSuccess) {
                    continue;
                }
                info.flags |= vk::ImageCreateFlagBits::eSampleLocationsCompatibleDepthEXT;
                const auto flagged = physical_device.getImageFormatProperties2(info);
                const auto counts = plain.value.imageFormatProperties.sampleCounts;
                if (flagged.result != vk::Result::eSuccess ||
                    (flagged.value.imageFormatProperties.sampleCounts & counts) != counts) {
                    off = fmt::format("{} images refuse the sample-locations flag",
                                      vk::to_string(format));
                }
            }
            if (off.empty()) {
                sample_locations = add_extension(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);
                if (!sample_locations) {
                    off = "the extension could not be enabled";
                }
            }
            if (sample_locations) {
                // NEO-GTS-511: SHADGT_SAMPLE_LOCATIONS_2X=0 keeps every 2-sample draw at the
                // standard positions (the checkerboard and its depth passes), as 9d6b3efa did.
                const char* two = std::getenv("SHADGT_SAMPLE_LOCATIONS_2X");
                two_sample_locations = !(two && two[0] == '0');
                depth_flag_usage = depth_usage;
                sample_locations_properties = p;
                sample_locations_properties.pNext = nullptr;
                for (u32 i = 1; i < sample_location_grids.size(); ++i) {
                    const auto count = static_cast<vk::SampleCountFlagBits>(1u << i);
                    if (p.sampleLocationSampleCounts & count) {
                        sample_location_grids[i] =
                            physical_device.getMultisamplePropertiesEXT(count)
                                .maxSampleLocationGridSize;
                    }
                }
            }
        }
        std::string grids;
        for (u32 i = 1; i < sample_location_grids.size(); ++i) {
            if (sample_location_grids[i].width != 0) {
                grids += fmt::format(" {}x: grid {}x{};", 1u << i, sample_location_grids[i].width,
                                     sample_location_grids[i].height);
            }
        }
        LOG_WARNING(Render_Vulkan, "NEO-GTS-508: the game's sample positions: {}",
                    sample_locations
                        ? fmt::format("on,{} 2-sample draws {} (on a 1x1 grid, 2-sample draws "
                                      "and draws whose quad pixels differ keep the standard "
                                      "positions)",
                                      grids,
                                      !two_sample_locations ? "standard (SHADGT_SAMPLE_LOCATIONS_2X=0)"
                                      : HasSampleLocationQuadGrid(2) ? "at the game's positions"
                                                                     : "standard (1x1 grid)")
                                     : fmt::format("off ({})", off));
    }
    shader_atomic_float = add_extension(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME);
    shader_atomic_float2 = add_extension(VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME);
    if (shader_atomic_float2) {
        shader_atomic_float2_features =
            feature_chain.get<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
        // AMD-308: of the features the shader translator uses, the only one an RX 6000 (RDNA2)
        // has and an RX 7600 (RDNA3) lacks is float min/max on images; the format arrays of the
        // two are the same. With AMD's older shader compiler, image float min/max is made from
        // integer atomics as on the RX 7600, so both run the same translated shaders there.
        // SHADGT_FP32_IMAGE_ATOMICS=1 keeps the native atomics.
        if (const char* env = std::getenv("SHADGT_FP32_IMAGE_ATOMICS");
            env ? env[0] == '0' : IsAmdLegacyShaderCompiler()) {
            shader_atomic_float2_features.shaderImageFloat32AtomicMinMax = false;
            LOG_INFO(Render_Vulkan, "AMD-308: image float min/max from integer atomics");
        }
        LOG_INFO(Render_Vulkan, "- shaderBufferFloat32AtomicMinMax: {}",
                 shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax);
        LOG_INFO(Render_Vulkan, "- shaderImageFloat32AtomicMinMax: {}",
                 shader_atomic_float2_features.shaderImageFloat32AtomicMinMax);
    }
    // P1 (prototype): guest memory imported into Vulkan, for the GPU to read in place.
    external_memory_host = add_extension(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    // FEAT-RT-161: SHARED_DMABUF=1 forces dma-bufs, another set value turns them off; unset, they
    // are on when the runtime turned them on by default (under Wine, one GPU, AMD) and the device
    // picked here is AMD and the one the runtime exports its dma-bufs from (same UUID).
    {
        const char* env = std::getenv("SHARED_DMABUF");
        const bool set = env && env[0];
        bool runtime_on = false, same_device = false;
#ifdef _WIN32
        if (!set) {
            using EnabledFn = int (*)();
            using DeviceFn = int (*)(std::uint8_t*, char*, std::uint64_t);
            const HMODULE kernel = GetModuleHandleA("libkernel.prx");
            const auto enabled =
                kernel ? reinterpret_cast<EnabledFn>(GetProcAddress(kernel, "RygtDmabufEnabled"))
                       : EnabledFn{};
            const auto device =
                kernel ? reinterpret_cast<DeviceFn>(GetProcAddress(kernel, "RygtDmabufDevice"))
                       : DeviceFn{};
            runtime_on = enabled && enabled() == 1;
            std::uint8_t uuid[VK_UUID_SIZE]{};
            char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE]{};
            if (runtime_on && device && device(uuid, name, sizeof(name)) == 1) {
                const auto ours = physical_device
                                      .getProperties2<vk::PhysicalDeviceProperties2,
                                                      vk::PhysicalDeviceIDProperties>()
                                      .get<vk::PhysicalDeviceIDProperties>();
                same_device = std::memcmp(uuid, ours.deviceUUID.data(), VK_UUID_SIZE) == 0;
            }
        }
#endif
        const bool amd = properties.vendorID == 0x1002;
        const bool wanted = set ? env[0] == '1' : runtime_on && amd && same_device;
        if (wanted) {
            external_memory_dma_buf = add_extension(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
                                      add_extension(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        }
        LOG_WARNING(Render_Vulkan, "FEAT-RT-161: dma-buf imports {} ({})",
                    external_memory_dma_buf ? "on" : "off",
                    set ? (env[0] == '1' ? (external_memory_dma_buf
                                                ? "SHARED_DMABUF=1"
                                                : "SHARED_DMABUF=1, but this device lacks the extensions")
                                         : "SHARED_DMABUF set, not 1")
                    : !runtime_on  ? "default: the runtime has them off (on by default only under Wine with one AMD GPU; see stderr [FEAT-RT-087])"
                    : !amd         ? "default: this device is not AMD"
                    : !same_device ? "default: this is not the device the runtime's dma-bufs come from"
                    : external_memory_dma_buf ? "default under Wine with an AMD GPU"
                                              : "default, but this device lacks the extensions");
    }
    workgroup_memory_explicit_layout =
        add_extension(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
    if (workgroup_memory_explicit_layout) {
        workgroup_memory_explicit_layout_features =
            feature_chain.get<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- workgroupMemoryExplicitLayout: {}",
                 workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout);
        LOG_INFO(Render_Vulkan, "- workgroupMemoryExplicitLayoutScalarBlockLayout: {}",
                 workgroup_memory_explicit_layout_features
                     .workgroupMemoryExplicitLayoutScalarBlockLayout);
        LOG_INFO(
            Render_Vulkan, "- workgroupMemoryExplicitLayout16BitAccess: {}",
            workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess);
    }
    image_2d_view_of_3d = add_extension(VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME);
    if (image_2d_view_of_3d) {
        image_2d_view_of_3d_features =
            feature_chain.get<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
        LOG_INFO(Render_Vulkan, "- image2DViewOf3D: {}",
                 image_2d_view_of_3d_features.image2DViewOf3D);
        LOG_INFO(Render_Vulkan, "- sampler2DViewOf3D: {}",
                 image_2d_view_of_3d_features.sampler2DViewOf3D);
    }
    image_view_min_lod = add_extension(VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME);
    supports_memory_budget = add_extension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    const char* paging_setting = std::getenv("SHADGT_PAGEABLE_VRAM");
    const bool pageable_memory =
        (!paging_setting || paging_setting[0] != '0') &&
        feature_chain.get<vk::PhysicalDeviceMemoryPriorityFeaturesEXT>().memoryPriority &&
        feature_chain.get<vk::PhysicalDevicePageableDeviceLocalMemoryFeaturesEXT>()
            .pageableDeviceLocalMemory &&
        add_extension(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME) &&
        add_extension(VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME);
    LOG_INFO(Render_Vulkan,
             "VRAM paging enabled={}: supported device-local allocations may spill to system RAM",
             pageable_memory);
    memory_priority = pageable_memory; // AMD-VRAM-003
    // AMD-VRAM-002: AMD's driver may refuse device memory past the physical VRAM size by its own
    // policy; VK_AMD_memory_overallocation_behavior set to "allowed" lets it page instead (the
    // 8 GB RX 7600 failed allocations in races). SHADGT_AMD_OVERALLOCATION=0 leaves the default.
    const char* overallocation_setting = std::getenv("SHADGT_AMD_OVERALLOCATION");
    amd_overallocation = properties.vendorID == 0x1002 &&
                         !(overallocation_setting && overallocation_setting[0] == '0') &&
                         add_extension(VK_AMD_MEMORY_OVERALLOCATION_BEHAVIOR_EXTENSION_NAME);
    LOG_INFO(Render_Vulkan, "AMD-VRAM-002: memory overallocation allowed: {}", amd_overallocation);
    shader_clock = add_extension(VK_KHR_SHADER_CLOCK_EXTENSION_NAME);
    // DIAG-243: SHADGT_DEVICE_FAULT=1 enables VK_EXT_device_fault, so a lost device reports the
    // faulting address and the driver's description, and the renderer notes its last draws.
    {
        const char* env = std::getenv("SHADGT_DEVICE_FAULT");
        note_fault_draws = env && env[0] == '1';
    }
    if (note_fault_draws) {
        const auto fault_chain =
            physical_device.getFeatures2<vk::PhysicalDeviceFeatures2,
                                         vk::PhysicalDeviceFaultFeaturesEXT>();
        if (fault_chain.get<vk::PhysicalDeviceFaultFeaturesEXT>().deviceFault) {
            device_fault = add_extension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-243: VK_EXT_device_fault {}",
                    device_fault ? "enabled" : "not available");
    }
    // DIAG-SGT-473: SHADGT_GPU_MARKERS=1: markers around each draw and dispatch (gpu_markers.h).
    // On AMD the device-coherent memory feature lets the GPU write them past its caches, so a hung
    // GPU's last writes are not left in them.
    bool gpu_markers = false, gpu_markers_coherent = false;
    bool address_reports = false; // DIAG-GT7-300
#ifdef RYTY_GPU
    if (CardTrail::Wanted() && !GpuMarkers::Requested()) add_extension(VK_AMD_BUFFER_MARKER_EXTENSION_NAME); // DIAG-GT7-737
#endif
    if (GpuMarkers::Requested()) {
        address_reports =
            physical_device
                .getFeatures2<vk::PhysicalDeviceFeatures2,
                              vk::PhysicalDeviceAddressBindingReportFeaturesEXT>()
                .get<vk::PhysicalDeviceAddressBindingReportFeaturesEXT>()
                .reportAddressBinding &&
            add_extension(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
        if (address_reports) {
            GpuMarkers::ListenToAddresses(*instance);
        }
        gpu_markers = add_extension(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
        if (gpu_markers) {
            const auto coherent_chain =
                physical_device.getFeatures2<vk::PhysicalDeviceFeatures2,
                                             vk::PhysicalDeviceCoherentMemoryFeaturesAMD>();
            gpu_markers_coherent =
                coherent_chain.get<vk::PhysicalDeviceCoherentMemoryFeaturesAMD>()
                    .deviceCoherentMemory &&
                add_extension(VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-SGT-473: VK_AMD_buffer_marker {}{}",
                    gpu_markers ? "enabled" : "not available: GPU markers stay off",
                    gpu_markers_coherent ? ", with device-coherent memory" : "");
    }
    if (shader_clock) {
        shader_clock_features = feature_chain.get<vk::PhysicalDeviceShaderClockFeaturesKHR>();
        LOG_INFO(Render_Vulkan, "- shaderSubgroupClock: {}",
                 shader_clock_features.shaderSubgroupClock);
    }
    // AMD-306: with AMD's older shader compiler (RX 6000 and older) pixel shaders keep whole
    // quads in branches (see emit_spirv.cpp). RX 7000 and newer compile with LLPC, which drew
    // these textures right without it, and an RX 7600's driver crashed compiling GT Sport's
    // garage shaders with it. SHADGT_QUAD_CONTROL=0 turns it off, =1 turns it on for any GPU.
    {
        const char* quad_env = std::getenv("SHADGT_QUAD_CONTROL");
        const bool wanted = quad_env ? quad_env[0] == '1' : IsAmdLegacyShaderCompiler();
        quad_control =
            wanted &&
            feature_chain.get<vk::PhysicalDeviceShaderMaximalReconvergenceFeaturesKHR>()
                .shaderMaximalReconvergence &&
            feature_chain.get<vk::PhysicalDeviceShaderQuadControlFeaturesKHR>().shaderQuadControl &&
            (GetSimulatedGpu() == SimulatedGpu::None ||
             !Simulates(VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME)) &&
            add_extension(VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME) &&
            add_extension(VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME);
        LOG_INFO(Render_Vulkan, "AMD-306: whole quads in pixel shader branches: {} (driver {})",
                 quad_control, driver_info);
    }
    // AMD-316: one line naming the Radeon generation, the shader compiler and the AMD fixes this
    // device runs with, so a log shows at once which path a card took.
    if (driver_id == vk::DriverId::eAmdProprietary) {
        const std::string model{GetModelName()};
        const auto has = [&](std::string_view text) {
            return model.find(text) != std::string::npos;
        };
        const char* generation = has("Radeon RX 9")   ? "RDNA4 (RX 9000)"
                                 : has("Radeon RX 7") ? "RDNA3 (RX 7000)"
                                 : has("Radeon RX 6") ? "RDNA2 (RX 6000)"
                                 : has("Radeon RX 55") || has("Radeon RX 56") || has("Radeon RX 57")
                                     ? "RDNA1 (RX 5000)"
                                 : has("Vega")                              ? "GCN 5 (Vega)"
                                 : has("Radeon RX 4") || has("Radeon RX 5") ? "GCN 4 (RX 400/500)"
                                 // "Radeon (TM) RX 480 Graphics" has "(TM)" in the middle.
                                 : IsAmdGcn() ? "GCN"
                                              : "other Radeon";
        const bool legacy = IsAmdLegacyShaderCompiler();
        LOG_INFO(Render_Vulkan,
                 "AMD-316: {} on driver {} ({}), shader compiler {}; quad control {}, vertex "
                 "order check {}, KHR barycentrics {}",
                 generation, GetDriverVersionName(), driver_info,
                 legacy ? "older (non-LLPC)" : "LLPC", quad_control, vertex_order_check,
                 fragment_shader_barycentric);
        if (legacy && !quad_control && !std::getenv("SHADGT_QUAD_CONTROL")) {
            LOG_WARNING(Render_Vulkan,
                        "AMD-316: this driver has no VK_KHR_shader_quad_control; textures in "
                        "shader branches may pick wrong mip levels. Updating the AMD driver may "
                        "help.");
        }
    }
    const bool calibrated_timestamps =
        TRACY_GPU_ENABLED ? add_extension(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) : false;
#ifdef RYTY_GPU
    // ryGT: the device extensions NVIDIA DLSS needs, when the DLSS plugin is used.
    RytyDlss::AddDeviceExtensions(*instance, physical_device,
                                  [&](std::string_view name) { return add_extension(name); });
#endif
    // DIAG-206: the driver's report of what faulted when the device is lost.
    device_fault = add_extension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
#ifdef RYTY_GPU
#ifndef NDEBUG
    if (Native::GpuCheckpoints::Requested()) {
        const bool enabled = add_extension(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
        Native::GpuCheckpoints::supported.store(enabled, std::memory_order_relaxed);
        if (enabled) (void)Native::GpuCheckpoints::Slots(); // Allocate diagnostics before recording begins.
        LOG_INFO(Render_Vulkan, "GPU-CHECKPOINT: diagnostic requested, supported={}", enabled);
    }
#endif
#endif
    // XESS-200: Intel XeSS's device extensions and features, only when it is the upscaler.
    bool xess = false;
    bool xess_mutable_descriptor = false;
#ifdef RYTY_GPU
    xess = RytyXess::Load();
    RytyXess::AddDeviceExtensions(*instance, physical_device, [&](std::string_view name) {
        const bool added = add_extension(name);
        xess_mutable_descriptor |= added && name == VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME;
        return added;
    });
    RytyVr::AddDeviceExtensions(*instance, physical_device, add_extension); // FEAT-GT7-300
    if (RytyVr::WantsFoveation()) {
        const auto rates =
            physical_device
                .getFeatures2<vk::PhysicalDeviceFeatures2,
                              vk::PhysicalDeviceFragmentShadingRateFeaturesKHR>()
                .get<vk::PhysicalDeviceFragmentShadingRateFeaturesKHR>();
        shading_rate_attachment = rates.pipelineFragmentShadingRate &&
                                  rates.attachmentFragmentShadingRate &&
                                  add_extension(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
    }
#endif

    const auto family_properties = physical_device.getQueueFamilyProperties();

    if (family_properties.empty()) {
        LOG_CRITICAL(Render_Vulkan, "Physical device reported no queues.");
        return false;
    }

    bool graphics_queue_found = false;
    for (std::size_t i = 0; i < family_properties.size(); i++) {
        const u32 index = static_cast<u32>(i);
        if (family_properties[i].queueFlags & vk::QueueFlagBits::eGraphics) {
            queue_family_index = index;
            graphics_queue_found = true;
        }
    }

    if (!graphics_queue_found) {
        LOG_CRITICAL(Render_Vulkan, "Unable to find graphics and/or present queues.");
        return false;
    }

    // ryGT: with frame generation on, three more queues of the graphics family for its
    // swapchain's own threads (async compute, present, image acquire), when the family has them.
    static constexpr std::array queue_priorities = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    const u32 num_queues = EmulatorSettings.IsFrameGenEnabled() &&
                                   family_properties[queue_family_index].queueCount >= 4
                               ? 4u
                               : 1u;
    // The family that computes but does not draw: the card runs its queues beside the draws. Tested for PERF-SGT-496 on an RTX
    // 4070 laptop beside GT7-like draws: small and medium jobs there cost the frame 4 to 36% of what they cost between the draws,
    // but on a second queue of the graphics family 34 to 59% more than between them.
    u32 beside = ~0u;
    for (u32 i = 0; i < u32(family_properties.size()); ++i) {
        const auto flags = family_properties[i].queueFlags;
        if ((flags & vk::QueueFlagBits::eCompute) && !(flags & vk::QueueFlagBits::eGraphics) &&
            family_properties[i].queueCount != 0) {
            beside = i;
            break;
        }
    }
    u32 vr_queues = 0, beside_queues = 0;
    bool second = false;
#ifdef RYTY_GPU
    // Of that family one queue for the lanes (PERF-GT7-318, 321) and one for PERF-SGT-496. Where it has only one they share it:
    // the command thread submits for both.
    // PERF-GT7-329: both are used by default where they were tried: GT7 on a monitor, bindless, NVIDIA (1.71 and 1.73).
    g_compute_queues_by_default = VideoCore::CurrentTitleDefaults().compute_queues && Common::BindlessOn() &&
                                  driver_id == vk::DriverId::eNvidiaProprietary && beside != ~0u;
    const char lanes = AsyncCompute::Asked();
    second = SecondQueueMode() != 0 && lanes != '4';
    if (lanes == '4') {
        async_compute_family = queue_family_index; // PERF-GT7-342: the graphics queue itself
    } else if ((lanes != '0' || second) && beside != ~0u) {
        async_compute_family = beside;
        beside_queues = std::min(u32(lanes != '0') + u32(second), family_properties[beside].queueCount);
    } else if (lanes != '0' || second) {
        LOG_WARNING(Render_Vulkan, "SHADGT_VR_PARTICLE_QUEUE (PERF-GT7-318) or SHADGT_ASYNC_COMPUTE (PERF-SGT-496) is set, but this GPU "
                                   "has no compute-only queue");
    }
    // FEAT-GT7-300: one more for the headset's thread.
    if (RytyVr::WantsQueue() && family_properties[queue_family_index].queueCount > num_queues) {
        vr_queues = 1;
        // PERF-GT7-369 (SHADGT_VR_COPY_QUEUE=0: off): NVIDIA's graphics queues take turns, so the finished
        // pictures' copies to the headset waited 3 to 13 ms behind the game's drawing. Its compute queues run
        // beside it. Only there: these pictures change queue families without a transfer of ownership.
        const char* const copies = std::getenv("SHADGT_VR_COPY_QUEUE");
        if (driver_id == vk::DriverId::eNvidiaProprietary && !(copies && copies[0] == '0') && beside != ~0u) {
            if (family_properties[beside].queueCount > beside_queues) { // (of its own: another thread submits there)
                vr_copy_family = beside;
                vr_copy_index = beside_queues;
            }
        }
    }
#endif
    const u32 beside_count = beside_queues + (vr_copy_family != ~0u ? 1u : 0u);
    g_buffer_families = {};
    if (beside_queues != 0) { // the draws' queue and these use any buffer
        g_buffer_families = {.index = {queue_family_index, beside}, .count = 2};
    }
    std::array queue_infos = {
        vk::DeviceQueueCreateInfo{
            .queueFamilyIndex = queue_family_index,
            .queueCount = num_queues + vr_queues,
            .pQueuePriorities = queue_priorities.data(),
        },
        vk::DeviceQueueCreateInfo{
            .queueFamilyIndex = beside,
            .queueCount = beside_count,
            .pQueuePriorities = queue_priorities.data(),
        },
    };

    // PERF-GT7-813: in the headset the game's work on the card runs below the default priority, so the headset's own
    // compositor gets its turn in time when the game keeps the card full. Rainy Suzuka, the compositor at work: 670 of 900
    // refreshes used and 34 pictures/s seen before, 879 and 55 with it. SHADGT_VR_CARD_PRIORITY=default: as before.
    vk::DeviceQueueGlobalPriorityCreateInfoKHR card_priority{.globalPriority = vk::QueueGlobalPriorityKHR::eLow};
    vk::DeviceQueueGlobalPriorityCreateInfoKHR compute_priority{.globalPriority = vk::QueueGlobalPriorityKHR::eMedium};
    if (const char* const own = std::getenv("SHADGT_VR_COMPUTE_PRIORITY"); own && own[0] == 'h') compute_priority.globalPriority = vk::QueueGlobalPriorityKHR::eHigh;
    const char* const in_headset = std::getenv("SHADGT_VR");
    const char* const wanted_priority = std::getenv("SHADGT_VR_CARD_PRIORITY");
    if (in_headset && in_headset[0] == '1' && !(wanted_priority && std::string_view{wanted_priority} == "default")) {
        const bool added = add_extension(VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);
        std::fprintf(stderr, "[vr] the game's work on the card: %s\n", added ? "low priority" : "no such priority here");
        if (added) {
            for (auto& info : queue_infos) {
                info.pNext = &card_priority;
            }
            // PERF-GT7-851 (SHADGT_VR_COMPUTE_PRIORITY=default, high): the compute queues' own.
            if (const char* const own = std::getenv("SHADGT_VR_COMPUTE_PRIORITY"); own && (own[0] == 'd' || own[0] == 'h')) {
                queue_infos[1].pNext = &compute_priority;
                std::fprintf(stderr, "[vr] its compute queues: %s priority\n", own[0] == 'h' ? "high" : "default");
            }
        }
    }

    const auto vk11_features = feature_chain.get<vk::PhysicalDeviceVulkan11Features>();
    vk12_features = feature_chain.get<vk::PhysicalDeviceVulkan12Features>();
    vk13_features = feature_chain.get<vk::PhysicalDeviceVulkan13Features>();
    if (Common::BindlessOn()) { // PERF-GTS-533: a game's default now, so any GPU may get here
        if (const char* const lacks =
                BindlessHeap::Lacks(features, vk12_features, properties.limits, vk12_props)) {
            LOG_WARNING(Render_Vulkan,
                        "FEAT-SGT-082: bindless is off, this GPU lacks {}: descriptor sets are used",
                        lacks);
            Common::RefuseBindless();
        }
    }
    vk::StructureChain device_chain = {
        vk::DeviceCreateInfo{
            .queueCreateInfoCount = beside_count != 0 ? 2u : 1u,
            .pQueueCreateInfos = queue_infos.data(),
            .enabledExtensionCount = static_cast<u32>(enabled_extensions.size()),
            .ppEnabledExtensionNames = enabled_extensions.data(),
        },
        vk::PhysicalDeviceFeatures2{
            .features{
                .robustBufferAccess = features.robustBufferAccess,
                .imageCubeArray = features.imageCubeArray,
                .independentBlend = features.independentBlend,
                .geometryShader = features.geometryShader,
                .tessellationShader = features.tessellationShader,
                .sampleRateShading = features.sampleRateShading,
                .dualSrcBlend = features.dualSrcBlend,
                .logicOp = features.logicOp,
                .multiDrawIndirect = features.multiDrawIndirect,
                // NAT-161: GT7's indirect draws (their arguments written by compute shaders)
                // may start at an instance other than 0, which the shaders read as BaseInstance.
                .drawIndirectFirstInstance = features.drawIndirectFirstInstance,
                .depthClamp = features.depthClamp,
                .depthBiasClamp = features.depthBiasClamp,
                .fillModeNonSolid = features.fillModeNonSolid,
                .depthBounds = features.depthBounds,
                .wideLines = features.wideLines,
                .multiViewport = features.multiViewport,
                .samplerAnisotropy = features.samplerAnisotropy,
#ifdef RYGT_VR_DEV
                .pipelineStatisticsQuery = features.pipelineStatisticsQuery, // "passstats"
#endif
                .vertexPipelineStoresAndAtomics = features.vertexPipelineStoresAndAtomics,
                .fragmentStoresAndAtomics = features.fragmentStoresAndAtomics,
                .shaderImageGatherExtended = features.shaderImageGatherExtended,
                .shaderStorageImageExtendedFormats = features.shaderStorageImageExtendedFormats,
                .shaderStorageImageMultisample = features.shaderStorageImageMultisample,
                .shaderStorageImageWriteWithoutFormat =
                    xess && features.shaderStorageImageWriteWithoutFormat,
                // FEAT-SGT-082: the bindless heap's arrays are indexed by a value read from memory.
                .shaderUniformBufferArrayDynamicIndexing =
                    Common::BindlessOn() && features.shaderUniformBufferArrayDynamicIndexing,
                .shaderSampledImageArrayDynamicIndexing =
                    Common::BindlessOn() && features.shaderSampledImageArrayDynamicIndexing,
                .shaderStorageBufferArrayDynamicIndexing =
                    Common::BindlessOn() && features.shaderStorageBufferArrayDynamicIndexing,
                .shaderStorageImageArrayDynamicIndexing =
                    Common::BindlessOn() && features.shaderStorageImageArrayDynamicIndexing,
                .shaderClipDistance = features.shaderClipDistance,
                .shaderFloat64 = features.shaderFloat64,
                .shaderInt64 = features.shaderInt64,
                .shaderInt16 = features.shaderInt16,
                .sparseBinding = features.sparseBinding,
                .sparseResidencyBuffer = features.sparseResidencyBuffer,
            },
        },
        vk::PhysicalDeviceVulkan11Features{
            .storageBuffer16BitAccess = vk11_features.storageBuffer16BitAccess,
            .uniformAndStorageBuffer16BitAccess = vk11_features.uniformAndStorageBuffer16BitAccess,
            .shaderDrawParameters = vk11_features.shaderDrawParameters,
        },
        vk::PhysicalDeviceVulkan12Features{
            .samplerMirrorClampToEdge = vk12_features.samplerMirrorClampToEdge,
            .drawIndirectCount = vk12_features.drawIndirectCount,
            .storageBuffer8BitAccess = vk12_features.storageBuffer8BitAccess,
            .uniformAndStorageBuffer8BitAccess = vk12_features.uniformAndStorageBuffer8BitAccess,
            .shaderBufferInt64Atomics = vk12_features.shaderBufferInt64Atomics,
            .shaderSharedInt64Atomics = vk12_features.shaderSharedInt64Atomics,
            .shaderFloat16 = vk12_features.shaderFloat16,
            .shaderInt8 = vk12_features.shaderInt8,
            // FEAT-SGT-082: the bindless heap (descriptors written while lists that bind the heap run).
            .descriptorIndexing = Common::BindlessOn() && vk12_features.descriptorIndexing,
            .descriptorBindingUniformBufferUpdateAfterBind =
                Common::BindlessOn() && vk12_features.descriptorBindingUniformBufferUpdateAfterBind,
            .descriptorBindingSampledImageUpdateAfterBind =
                Common::BindlessOn() && vk12_features.descriptorBindingSampledImageUpdateAfterBind,
            .descriptorBindingStorageImageUpdateAfterBind =
                Common::BindlessOn() && vk12_features.descriptorBindingStorageImageUpdateAfterBind,
            .descriptorBindingStorageBufferUpdateAfterBind =
                Common::BindlessOn() && vk12_features.descriptorBindingStorageBufferUpdateAfterBind,
            .descriptorBindingUpdateUnusedWhilePending =
                Common::BindlessOn() && vk12_features.descriptorBindingUpdateUnusedWhilePending,
            .descriptorBindingPartiallyBound =
                Common::BindlessOn() && vk12_features.descriptorBindingPartiallyBound,
            .runtimeDescriptorArray = Common::BindlessOn() && vk12_features.runtimeDescriptorArray,
            .scalarBlockLayout = vk12_features.scalarBlockLayout,
            .uniformBufferStandardLayout = vk12_features.uniformBufferStandardLayout,
            .separateDepthStencilLayouts = vk12_features.separateDepthStencilLayouts,
            .hostQueryReset = vk12_features.hostQueryReset,
            .timelineSemaphore = vk12_features.timelineSemaphore,
            .bufferDeviceAddress = vk12_features.bufferDeviceAddress,
            .shaderOutputLayer = vk12_features.shaderOutputLayer,
        },
        vk::PhysicalDeviceVulkan13Features{
            .robustImageAccess = vk13_features.robustImageAccess,
            // FIX-188: Intel Arc (#65).
            .pipelineCreationCacheControl = IsIntel() && vk13_features.pipelineCreationCacheControl,
            .shaderDemoteToHelperInvocation = vk13_features.shaderDemoteToHelperInvocation,
            .subgroupSizeControl = vk13_features.subgroupSizeControl,
            .computeFullSubgroups = IsIntel() && vk13_features.computeFullSubgroups,
            .synchronization2 = vk13_features.synchronization2,
            .dynamicRendering = vk13_features.dynamicRendering,
            .shaderIntegerDotProduct = xess && vk13_features.shaderIntegerDotProduct, // XESS-200
            .maintenance4 = vk13_features.maintenance4,
        },
        // Extensions
        vk::PhysicalDeviceCustomBorderColorFeaturesEXT{
            .customBorderColors = true,
            .customBorderColorWithoutFormat = true,
        },
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT{
            .extendedDynamicState3DepthClampEnable = shader_object,
            .extendedDynamicState3PolygonMode = shader_object,
            .extendedDynamicState3RasterizationSamples = shader_object,
            .extendedDynamicState3SampleMask = shader_object,
            .extendedDynamicState3AlphaToCoverageEnable = shader_object,
            .extendedDynamicState3LogicOpEnable = shader_object,
            .extendedDynamicState3ColorBlendEnable = shader_object,
            .extendedDynamicState3ColorBlendEquation = shader_object,
            .extendedDynamicState3ColorWriteMask =
                dynamic_state_3_features.extendedDynamicState3ColorWriteMask,
            .extendedDynamicState3DepthClipEnable = shader_object,
            .extendedDynamicState3ProvokingVertexMode = shader_object,
            .extendedDynamicState3DepthClipNegativeOneToOne = shader_object,
        },
        vk::PhysicalDeviceShaderObjectFeaturesEXT{
            .shaderObject = true, // SO-001
        },
        vk::PhysicalDeviceDepthClipControlFeaturesEXT{
            .depthClipControl = true,
        },
        vk::PhysicalDeviceConditionalRenderingFeaturesEXT{
            .conditionalRendering = true, // FIX-SGT-314
        },
        vk::PhysicalDeviceDepthClipEnableFeaturesEXT{
            .depthClipEnable = true,
        },
        vk::PhysicalDeviceRobustness2FeaturesEXT{
            .robustBufferAccess2 = true,
            .robustImageAccess2 = true,
            .nullDescriptor = true,
        },
        vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT{
            .vertexInputDynamicState = true,
        },
        vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT{
            .primitiveTopologyListRestart = list_restart_features.primitiveTopologyListRestart,
            .primitiveTopologyPatchListRestart =
                list_restart_features.primitiveTopologyPatchListRestart,
        },
        vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR{
            .fragmentShaderBarycentric = true,
        },
        vk::PhysicalDeviceProvokingVertexFeaturesEXT{
            .provokingVertexLast = true,
        },
        vk::PhysicalDeviceVertexAttributeDivisorFeatures{
            .vertexAttributeInstanceRateDivisor = true,
        },
        vk::PhysicalDeviceMaintenance5FeaturesKHR{
            .maintenance5 = true,
        },
        vk::PhysicalDeviceMaintenance8FeaturesKHR{
            .maintenance8 = true,
        },
        vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT{
            .attachmentFeedbackLoopLayout = true,
        },
        vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT{
            .attachmentFeedbackLoopDynamicState = true,
        },
        vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT{
            .shaderBufferFloat32AtomicMinMax =
                shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax,
            .shaderImageFloat32AtomicMinMax =
                shader_atomic_float2_features.shaderImageFloat32AtomicMinMax,
        },
        vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR{
            .workgroupMemoryExplicitLayout =
                workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout,
            .workgroupMemoryExplicitLayoutScalarBlockLayout =
                workgroup_memory_explicit_layout_features
                    .workgroupMemoryExplicitLayoutScalarBlockLayout,
            .workgroupMemoryExplicitLayout16BitAccess =
                workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess,
        },
        vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT{
            .image2DViewOf3D = image_2d_view_of_3d_features.image2DViewOf3D,
            .sampler2DViewOf3D = image_2d_view_of_3d_features.sampler2DViewOf3D,
        },
        vk::PhysicalDeviceImageViewMinLodFeaturesEXT{
            .minLod = true,
        },
        vk::PhysicalDeviceShaderClockFeaturesKHR{
            .shaderSubgroupClock = shader_clock_features.shaderSubgroupClock,
        },
        vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT{
            .graphicsPipelineLibrary = true,
        },
        vk::PhysicalDeviceMemoryPriorityFeaturesEXT{
            .memoryPriority = pageable_memory,
        },
        vk::PhysicalDevicePageableDeviceLocalMemoryFeaturesEXT{
            .pageableDeviceLocalMemory = pageable_memory,
        },
        vk::PhysicalDeviceMutableDescriptorTypeFeaturesEXT{
            .mutableDescriptorType = true, // XESS-200
        },
        vk::PhysicalDeviceFaultFeaturesEXT{
            .deviceFault = true, // DIAG-206
        },
        vk::PhysicalDeviceAntiLagFeaturesAMD{
            .antiLag = true, // PERF-210
        },
        vk::PhysicalDevicePipelineBinaryFeaturesKHR{
            .pipelineBinaries = true, // BIN-001
        },
        vk::DevicePipelineBinaryInternalCacheControlKHR{
            .disableInternalCache = true, // FIX-SGT-192
        },
        vk::PhysicalDeviceShaderMaximalReconvergenceFeaturesKHR{
            .shaderMaximalReconvergence = true, // AMD-306
        },
        vk::PhysicalDeviceShaderQuadControlFeaturesKHR{
            .shaderQuadControl = true, // AMD-306
        },
        vk::PhysicalDeviceFragmentShadingRateFeaturesKHR{
            .pipelineFragmentShadingRate = true, // FEAT-GT7-300
            .attachmentFragmentShadingRate = true,
        },
        vk::DeviceMemoryOverallocationCreateInfoAMD{
            .overallocationBehavior = vk::MemoryOverallocationBehaviorAMD::eAllowed, // AMD-VRAM-002
        },
    };
    if (!shading_rate_attachment) {
        device_chain.unlink<vk::PhysicalDeviceFragmentShadingRateFeaturesKHR>();
    }
    if (!amd_overallocation) {
        device_chain.unlink<vk::DeviceMemoryOverallocationCreateInfoAMD>();
    }
    if (!quad_control) {
        device_chain.unlink<vk::PhysicalDeviceShaderMaximalReconvergenceFeaturesKHR>();
        device_chain.unlink<vk::PhysicalDeviceShaderQuadControlFeaturesKHR>();
    }
    if (!device_fault) {
        device_chain.unlink<vk::PhysicalDeviceFaultFeaturesEXT>();
    }
    if (!anti_lag) {
        device_chain.unlink<vk::PhysicalDeviceAntiLagFeaturesAMD>();
    }
    if (!pipeline_binary && !driver_cache_off) {
        device_chain.unlink<vk::PhysicalDevicePipelineBinaryFeaturesKHR>();
    }
    if (!driver_cache_off && (!pipeline_binary || !pipeline_binary_internal_cache_off)) {
        device_chain.unlink<vk::DevicePipelineBinaryInternalCacheControlKHR>();
    }
    if (!xess_mutable_descriptor) {
        device_chain.unlink<vk::PhysicalDeviceMutableDescriptorTypeFeaturesEXT>();
    }
    if (!pageable_memory) {
        device_chain.unlink<vk::PhysicalDeviceMemoryPriorityFeaturesEXT>();
        device_chain.unlink<vk::PhysicalDevicePageableDeviceLocalMemoryFeaturesEXT>();
    }
    if (!graphics_pipeline_library) {
        device_chain.unlink<vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT>();
    }

    if (!custom_border_color) {
        device_chain.unlink<vk::PhysicalDeviceCustomBorderColorFeaturesEXT>();
    }
    if (!shader_object) {
        device_chain.unlink<vk::PhysicalDeviceShaderObjectFeaturesEXT>();
    }
    if (!dynamic_state_3) {
        device_chain.unlink<vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT>();
    }
    if (!depth_clip_control) {
        device_chain.unlink<vk::PhysicalDeviceDepthClipControlFeaturesEXT>();
    }
    if (!conditional_rendering) {
        device_chain.unlink<vk::PhysicalDeviceConditionalRenderingFeaturesEXT>();
    }
    if (!depth_clip_enable) {
        device_chain.unlink<vk::PhysicalDeviceDepthClipEnableFeaturesEXT>();
    }
    if (!vertex_input_dynamic_state) {
        device_chain.unlink<vk::PhysicalDeviceVertexInputDynamicStateFeaturesEXT>();
    }
    if (!list_restart) {
        device_chain.unlink<vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>();
    }
    if (!fragment_shader_barycentric) {
        device_chain.unlink<vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR>();
    }
    if (!provoking_vertex) {
        device_chain.unlink<vk::PhysicalDeviceProvokingVertexFeaturesEXT>();
    }
    if (!maintenance_5) {
        device_chain.unlink<vk::PhysicalDeviceMaintenance5FeaturesKHR>();
    }
    if (!maintenance_8) {
        device_chain.unlink<vk::PhysicalDeviceMaintenance8FeaturesKHR>();
    }
    if (!attachment_feedback_loop) {
        device_chain.unlink<vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT>();
        device_chain.unlink<vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT>();
    }
    if (!shader_atomic_float2) {
        device_chain.unlink<vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT>();
    }
    if (!workgroup_memory_explicit_layout) {
        device_chain.unlink<vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>();
    }
    if (!image_2d_view_of_3d) {
        device_chain.unlink<vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT>();
    }
    if (!image_view_min_lod) {
        device_chain.unlink<vk::PhysicalDeviceImageViewMinLodFeaturesEXT>();
    }
    if (!shader_clock) {
        device_chain.unlink<vk::PhysicalDeviceShaderClockFeaturesKHR>();
    }

    if (shader_independent_sets) {
        auto& create_info = device_chain.get<vk::DeviceCreateInfo>();
        maintenance11_features.pNext = const_cast<void*>(create_info.pNext);
        create_info.pNext = &maintenance11_features;
    }
    // NEO-GT7-016: the coverage reduction feature joins the chain when its extension is on.
    vk::PhysicalDeviceCoverageReductionModeFeaturesNV coverage_reduction_features{
        .coverageReductionMode = true,
    };
    if (nv_coverage_reduction) {
        auto& create_info = device_chain.get<vk::DeviceCreateInfo>();
        coverage_reduction_features.pNext = const_cast<void*>(create_info.pNext);
        create_info.pNext = &coverage_reduction_features;
    }
    // DIAG-SGT-473: the GPU markers' memory, written past the GPU's caches (AMD).
    vk::PhysicalDeviceCoherentMemoryFeaturesAMD coherent_memory_features{
        .deviceCoherentMemory = true,
    };
    if (gpu_markers_coherent) {
        auto& create_info = device_chain.get<vk::DeviceCreateInfo>();
        coherent_memory_features.pNext = const_cast<void*>(create_info.pNext);
        create_info.pNext = &coherent_memory_features;
    }
    vk::PhysicalDeviceAddressBindingReportFeaturesEXT address_report_features{
        .reportAddressBinding = true, // DIAG-GT7-300
    };
    if (address_reports) {
        auto& create_info = device_chain.get<vk::DeviceCreateInfo>();
        address_report_features.pNext = const_cast<void*>(create_info.pNext);
        create_info.pNext = &address_report_features;
    }
    auto [device_result, dev] = physical_device.createDeviceUnique(device_chain.get());
    if (device_result != vk::Result::eSuccess) {
        // ryGT: on some NVIDIA driver and setup combinations the driver rejects the device once
        // VK_NVX_binary_import (DLSS) is enabled. The game then runs without DLSS, on FSR.
        const auto is_nvx = [](const char* name) {
            return std::string_view{name} == VK_NVX_BINARY_IMPORT_EXTENSION_NAME ||
                   std::string_view{name} == VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME;
        };
        const auto nvx = std::remove_if(enabled_extensions.begin(), enabled_extensions.end(), is_nvx);
        if (nvx != enabled_extensions.end()) {
            LOG_WARNING(Render_Vulkan,
                        "Device creation failed ({}) with the DLSS extensions; retrying without them",
                        vk::to_string(device_result));
            enabled_extensions.erase(nvx, enabled_extensions.end());
            auto& create_info = device_chain.get<vk::DeviceCreateInfo>();
            create_info.enabledExtensionCount = static_cast<u32>(enabled_extensions.size());
            create_info.ppEnabledExtensionNames = enabled_extensions.data();
            auto retry = physical_device.createDeviceUnique(device_chain.get());
            device_result = retry.result;
            dev = std::move(retry.value);
        }
    }
    if (device_result != vk::Result::eSuccess) {
        LOG_CRITICAL(Render_Vulkan, "Failed to create device: {}", vk::to_string(device_result));
        return false;
    }
    device = std::move(dev);
    // AMD-300: with "driver" skipped, the driver keeps both extensions on while the renderer
    // takes the paths a card without them takes (renderer path or driver mode?).
    if (GetSimulatedGpu() == SimulatedGpu::Gcn && !Simulates("driver")) {
        graphics_pipeline_library = graphics_pipeline_library && !Simulates(
                                        VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
        vertex_input_dynamic_state = vertex_input_dynamic_state && !Simulates(
                                         VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    }

    VULKAN_HPP_DEFAULT_DISPATCHER.init(*device);
    if (gpu_markers) {
        GpuMarkers::Setup(*this, gpu_markers_coherent); // DIAG-SGT-473
    }

    // NEO-GT7-016: the sample counts the driver takes TRUNCATE for. A pipeline whose counts are
    // not listed keeps MERGE (vk_graphics_pipeline.cpp logs it).
    if (nv_coverage_reduction &&
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceSupportedFramebufferMixedSamplesCombinationsNV) {
        const auto [combinations_result, combinations] =
            physical_device.getSupportedFramebufferMixedSamplesCombinationsNV();
        if (combinations_result == vk::Result::eSuccess) {
            for (const auto& combination : combinations) {
                if (combination.coverageReductionMode == vk::CoverageReductionModeNV::eTruncate) {
                    truncate_combinations.push_back({
                        .raster = static_cast<u32>(combination.rasterizationSamples),
                        .depth = static_cast<u32>(combination.depthStencilSamples),
                        .color = static_cast<u32>(combination.colorSamples),
                    });
                }
            }
        }
        std::string listed;
        for (const auto& combination : truncate_combinations) {
            listed += fmt::format(" {}/{}/{}", combination.raster, combination.depth,
                                  combination.color);
        }
        LOG_INFO(Render_Vulkan,
                 "NEO-GT7-016: {} TRUNCATE combinations (raster/depth/colour sample masks):{}",
                 truncate_combinations.size(), listed);
    }

    graphics_queue = device->getQueue(queue_family_index, 0);
    present_queue = device->getQueue(queue_family_index, 0);
    async_compute_queue = async_compute_family != ~0u ? device->getQueue(async_compute_family, 0) : vk::Queue{};
    second_queue = second && beside_queues != 0 ? device->getQueue(beside, beside_queues - 1) : vk::Queue{};
    framegen_queues.clear();
    for (u32 i = 1; i < num_queues; ++i) {
        framegen_queues.push_back(device->getQueue(queue_family_index, i));
    }

    if (calibrated_timestamps) {
        const auto [time_domains_result, time_domains] =
            physical_device.getCalibrateableTimeDomainsEXT();
        if (time_domains_result == vk::Result::eSuccess) {
#if _WIN64
            const bool has_host_time_domain =
                std::find(time_domains.cbegin(), time_domains.cend(),
                          vk::TimeDomainEXT::eQueryPerformanceCounter) != time_domains.cend();
#elif __linux__
            const bool has_host_time_domain =
                std::find(time_domains.cbegin(), time_domains.cend(),
                          vk::TimeDomainEXT::eClockMonotonicRaw) != time_domains.cend();
#else
            // Tracy limitation means only Windows and Linux can use host time domain.
            // https://github.com/shadps4-emu/tracy/blob/c6d779d78508514102fbe1b8eb28bda10d95bb2a/public/tracy/TracyVulkan.hpp#L384-L389
            const bool has_host_time_domain = false;
#endif
            if (has_host_time_domain) {
                static constexpr std::string_view context_name{"vk_rasterizer"};
                profiler_context = TracyVkContextHostCalibrated(
                    *instance, physical_device, *device,
                    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
                    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr);
                TracyVkContextName(profiler_context, context_name.data(), context_name.size());
            }
        } else {
            LOG_WARNING(Render_Vulkan, "Could not query calibrated time domains for profiling: {}",
                        vk::to_string(time_domains_result));
        }
    }

    CreateAllocator();
#ifdef RYTY_GPU
    if (vr_queues != 0) {
        const bool own = vr_copy_family != ~0u;
        RytyVr::Start(*this, queue_family_index, num_queues, own ? vr_copy_family : queue_family_index,
                      own ? vr_copy_index : num_queues); // FEAT-GT7-300
    }
#endif
    return true;
}

void Instance::CreateAllocator() {
    const VmaVulkanFunctions functions = {
        .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
        .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr,
    };

    // AMD-VRAM-003: VK_EXT_memory_priority was enabled, but VMA was never told, so every
    // allocation had the same priority and AMD's driver could page a render target out as
    // readily as an old texture. On AMD, VMA now passes each allocation's priority (render
    // targets and depth high, see UniqueImage::Create). SHADGT_AMD_MEMORY_PRIORITY=0 turns it off.
    const char* priority_setting = std::getenv("SHADGT_AMD_MEMORY_PRIORITY");
    const bool use_priority = memory_priority && properties.vendorID == 0x1002 &&
                              !(priority_setting && priority_setting[0] == '0');
    LOG_INFO(Render_Vulkan, "AMD-VRAM-003: memory priorities passed to the driver: {}",
             use_priority);
    const VmaAllocatorCreateInfo allocator_info = {
        .flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT |
                 (use_priority ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT : 0u),
        .physicalDevice = physical_device,
        .device = *device,
        // Small persistent images must not pin mostly empty 256 MiB scene blocks.
        // VMA still creates dedicated allocations for resources too large to pool.
        .preferredLargeHeapBlockSize = 32_MB,
        .pVulkanFunctions = &functions,
        .instance = *instance,
        .vulkanApiVersion = TargetVulkanApiVersion,
    };

    const VkResult result = vmaCreateAllocator(&allocator_info, &allocator);
    if (result != VK_SUCCESS) {
        UNREACHABLE_MSG("Failed to initialize VMA with error {}",
                        vk::to_string(vk::Result{result}));
    }
}

void Instance::CollectDeviceParameters() {
    const vk::StructureChain property_chain =
        physical_device
            .getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceDriverProperties>();
    const vk::PhysicalDeviceDriverProperties driver =
        property_chain.get<vk::PhysicalDeviceDriverProperties>();

    driver_id = driver.driverID;
    vendor_name = driver.driverName.data();
    driver_info = driver.driverInfo.data(); // AMD-306/307

    const std::string model_name{GetModelName()};
    const std::string driver_version = GetDriverVersionName();
    const std::string driver_name = fmt::format("{} {}", vendor_name, driver_version);
    const std::string api_version = GetReadableVersion(properties.apiVersion);
    const std::string extensions = fmt::format("{}", fmt::join(available_extensions, ", "));

    LOG_INFO(Render_Vulkan, "GPU_Vendor: {}", vendor_name);
    LOG_INFO(Render_Vulkan, "GPU_Model: {}", model_name);
    // AMD-312: Radeon RX 9000 cards (RDNA4) and RX 7000 cards (RDNA3) get shader stores of
    // their own versions; RX 7000 cards also leave FIX-215/216 out (AMD-313).
    if (driver_id == vk::DriverId::eAmdProprietary) {
        if (model_name.find("Radeon RX 9") != std::string::npos) {
            g_store_gpu_family = StoreGpuFamily::AmdRdna4;
        } else if (model_name.find("Radeon RX 7") != std::string::npos) {
            g_store_gpu_family = StoreGpuFamily::AmdRdna3;
        } else if (IsAmdLegacyShaderCompiler()) {
            // AMD's older shader compiler (RX 6000, RX 5000, RX 400/500): AMD-306/307/308 change
            // its translations, so these cards keep a store of their own.
            g_store_gpu_family = StoreGpuFamily::AmdLegacy;
        }
    } else if (driver_id == vk::DriverId::eMesaRadv) {
        // FIX-SGT-410: Mesa's RADV (Linux, Proton) names the chip after "RADV ": NAVI3x and
        // GFX11xx are RDNA3/3.5, NAVI4x and GFX12xx RDNA4 ("AMD Radeon RX 7900 XTX (RADV NAVI31)",
        // "AMD Radeon 780M (RADV GFX1103_R1)").
        if (const auto pos = model_name.find("(RADV "); pos != std::string::npos) {
            const std::string_view chip = std::string_view{model_name}.substr(pos + 6);
            g_radv_rdna3_or_newer = chip.starts_with("NAVI3") || chip.starts_with("NAVI4") ||
                                    chip.starts_with("GFX11") || chip.starts_with("GFX12");
        }
        LOG_INFO(Render_Vulkan, "FIX-SGT-410: RADV on {}: RDNA3 or newer {}", model_name,
                 g_radv_rdna3_or_newer);
    }
    LOG_INFO(Render_Vulkan, "GPU_Integrated: {}", IsIntegrated() ? "Yes" : "No");
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Driver: {}", driver_name);
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Version: {}", api_version);
    LOG_INFO(Render_Vulkan, "GPU_Vulkan_Extensions: {}", extensions);
}

namespace {
// FIX-SGT-291 (VRAM-SHARED-001): decided once from the heaps below, read by every allocation.
std::atomic<bool> g_gpu_memory_is_shared{false};
} // Anonymous namespace

bool GpuMemoryIsShared() {
    return g_gpu_memory_is_shared.load(std::memory_order_relaxed);
}

void Instance::CollectPhysicalMemoryInfo() {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = supports_memory_budget ? &budget : nullptr,
    };
    physical_device.getMemoryProperties2(&props);
    const auto& memory_props = props.memoryProperties;
    const size_t num_props = memory_props.memoryHeapCount;
    total_memory_budget = 0;
    u64 device_initial_usage = 0;
    u64 local_memory = 0;
    for (size_t i = 0; i < num_props; ++i) {
        const bool is_device_local =
            (memory_props.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) !=
            vk::MemoryHeapFlags{};
        if (!IsIntegrated() && !is_device_local) {
            // Ignore non-device local memory on discrete GPUs.
            continue;
        }
        valid_heaps.push_back(i);
        if (is_device_local) {
            local_memory += memory_props.memoryHeaps[i].size;
        }
        if (supports_memory_budget) {
            device_initial_usage += budget.heapUsage[i];
            total_memory_budget += budget.heapBudget[i];
            continue;
        }
        // If memory budget is not supported, use the size of the heap as the budget.
        total_memory_budget += memory_props.memoryHeaps[i].size;
    }
    // FIX-SGT-291 (VRAM-SHARED-001): where GPU resources go, decided from the heaps themselves
    // and before the 8 GB the system keeps comes off the budget. On an integrated GPU whose
    // device-local heaps are a small part of what the driver allows the process, they are a
    // carve-out: the shared heap is where the GPU's memory really is, and filling the carve-out
    // is what made the driver refuse 60 KB allocations with 13 GB of that heap unused.
    bool shared_heaps = UsesSharedMemoryHeaps(IsIntegrated(), local_memory, total_memory_budget);
    if (const char* env = std::getenv("SHADGT_GPU_SHARED_MEMORY"); env && *env) {
        shared_heaps = env[0] == '1';
    }
    g_gpu_memory_is_shared.store(shared_heaps, std::memory_order_relaxed);
    if (shared_heaps) {
        LOG_WARNING(Render_Vulkan,
                    "VRAM-SHARED-001: {} MB of video memory of {} MB in total: GPU resources are "
                    "allocated from the shared memory heap",
                    local_memory >> 20, total_memory_budget >> 20);
    }
    if (!IsIntegrated()) {
        // We reserve some memory for the system.
        const u64 system_memory = std::min<u64>(total_memory_budget / 8, 1_GB);
        total_memory_budget -= system_memory;
        return;
    }
    // Leave at least 8 GB for the system on integrated GPUs.
    const s64 available_memory = static_cast<s64>(total_memory_budget - device_initial_usage);
    total_memory_budget =
        static_cast<u64>(std::max<s64>(available_memory - 8_GB, static_cast<s64>(2_GB)));
}

// NAT-VRAM-001: the launcher's video memory setting (GPU.vram_budget_mb, 0 = Auto) or
// SHADGT_VRAM_BUDGET_MB caps the budget the texture cache's garbage collector plans with, so it
// frees cached images the game hasn't used lately once the process uses more than the setting.
// Auto keeps the driver-reported budget (VK_EXT_memory_budget) unchanged.
u64 Instance::VideoMemorySettingBytes() {
    static const u64 bytes = [] {
        if (const char* env = std::getenv("SHADGT_VRAM_BUDGET_MB"); env && *env) {
            return u64{std::strtoull(env, nullptr, 10)} << 20;
        }
        if (const auto value = Common::RytyGameConfigValue("vram_budget_mb")) {
            return u64{std::strtoull(value->c_str(), nullptr, 10)} << 20;
        }
        return u64{0};
    }();
    return bytes;
}

void Instance::ApplyVideoMemorySetting() {
    const u64 driver_budget = total_memory_budget;
    const u64 setting = VideoMemorySettingBytes();
    if (setting != 0) {
        // Not below 1 GB: the renderer's own targets and buffers need about that much.
        total_memory_budget = std::min(driver_budget, std::max<u64>(setting, 1_GB));
    }
    LOG_WARNING(Render_Vulkan,
                "NAT-VRAM-001: video memory budget {} MB ({}; driver budget {} MB, memory budget "
                "extension {})",
                total_memory_budget >> 20,
                setting != 0 ? fmt::format("setting {} MB", setting >> 20) : std::string{"Auto"},
                driver_budget >> 20, supports_memory_budget ? "on" : "off");
}

void Instance::CollectImageFormatInfo() {
    // Check for block texel view support using basic image format info.
    const vk::PhysicalDeviceImageFormatInfo2 block_texel_view_info{
        .format = vk::Format::eBc1RgbaUnormBlock,
        .type = vk::ImageType::e2D,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled,
        .flags = vk::ImageCreateFlagBits::eBlockTexelViewCompatible,
    };
    const auto block_texel_view_props =
        physical_device.getImageFormatProperties2(block_texel_view_info);
    supports_block_texel_view = block_texel_view_props.result == vk::Result::eSuccess;
    LOG_INFO(Render_Vulkan, "Block Texel View support: {}",
             supports_block_texel_view ? "Yes" : "No");

    // Check and log format support details.
    for (const auto& format : LiverpoolToVK::SurfaceFormats()) {
        if (!IsFormatSupported(format.vk_format, format.flags)) {
            LOG_WARNING(Render_Vulkan,
                        "Surface format data_format={}, number_format={} is not fully supported "
                        "(vk_format={}, missing features={})",
                        static_cast<u32>(format.data_format),
                        static_cast<u32>(format.number_format), vk::to_string(format.vk_format),
                        vk::to_string(format.flags & ~GetFormatFeatureFlags(format.vk_format)));
        }
    }
    for (const auto& format : LiverpoolToVK::DepthFormats()) {
        if (!IsFormatSupported(format.vk_format, format.flags)) {
            LOG_WARNING(Render_Vulkan,
                        "Depth format z_format={}, stencil_format={} is not fully supported "
                        "(vk_format={}, missing features={})",
                        static_cast<u32>(format.z_format), static_cast<u32>(format.stencil_format),
                        vk::to_string(format.vk_format),
                        vk::to_string(format.flags & ~GetFormatFeatureFlags(format.vk_format)));
        }
    }
}

void Instance::CollectToolingInfo() const {
    if (driver_id == vk::DriverId::eAmdProprietary ||
        driver_id == vk::DriverId::eIntelProprietaryWindows) {
        // AMD: Causes issues with Reshade.
        // Intel: Causes crash on start.
        return;
    }
    // FIX-SGT-016: Nsight Systems' Vulkan layer (ToolsInjection64.dll) wraps
    // vkGetPhysicalDeviceToolProperties without a next layer to call: the call jumped to address 0
    // inside the layer and nsys profile --trace=vulkan crashed GT7 before the title screen. The
    // list only goes to the log, so it is skipped while that layer is loaded.
#ifdef _WIN32
    if (GetModuleHandleW(L"ToolsInjection64.dll") != nullptr) {
        LOG_INFO(Render_Vulkan, "Attached debugging tool: Nsight Systems (tool list not queried)");
        return;
    }
#endif
    const auto [tools_result, tools] = physical_device.getToolProperties();
    if (tools_result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "Could not get Vulkan tool properties: {}",
                  vk::to_string(tools_result));
        return;
    }
    for (const vk::PhysicalDeviceToolProperties& tool : tools) {
        const std::string_view name = tool.name;
        LOG_INFO(Render_Vulkan, "Attached debugging tool: {}", name);
    }
}

u64 Instance::GetDeviceMemoryUsage() const {
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT memory_budget_props{};
    vk::PhysicalDeviceMemoryProperties2 props = {
        .pNext = &memory_budget_props,
    };
    physical_device.getMemoryProperties2(&props);

    u64 total_usage = 0;
    for (const size_t heap : valid_heaps) {
        total_usage += memory_budget_props.heapUsage[heap];
    }
    return total_usage;
}

vk::FormatFeatureFlags2 Instance::GetFormatFeatureFlags(vk::Format format) const {
    const auto it = format_properties.find(format);
    if (it == format_properties.end()) {
        UNIMPLEMENTED_MSG("Properties of format {} have not been queried.", vk::to_string(format));
    }

    return it->second.optimalTilingFeatures | it->second.bufferFeatures;
}

vk::ImageCreateFlags Instance::SampleLocationsDepthFlag(vk::Format format, vk::ImageType type,
                                                        vk::ImageUsageFlags usage,
                                                        vk::ImageCreateFlags flags) const {
    // NEO-GTS-508: a depth attachment of a pipeline with custom sample locations must have it
    // (VUID-vkCmdDraw-sampleLocationsEnable-02689). Depth formats only.
    if (!sample_locations) {
        return {};
    }
    switch (format) {
    case vk::Format::eD16Unorm:
    case vk::Format::eX8D24UnormPack32:
    case vk::Format::eD32Sfloat:
    case vk::Format::eD16UnormS8Uint:
    case vk::Format::eD24UnormS8Uint:
    case vk::Format::eD32SfloatS8Uint:
        break;
    default:
        return {};
    }
    constexpr auto flag = vk::ImageCreateFlagBits::eSampleLocationsCompatibleDepthEXT;
    // The device's answer for each format, type, usage and flags, asked once.
    const u64 key = (u64(format) << 40) ^ (u64(type) << 36) ^
                    (u64(VkImageUsageFlags(usage)) << 16) ^ u64(VkImageCreateFlags(flags));
    {
        std::scoped_lock lock{depth_flag_mutex};
        if (const auto it = depth_flag_answers.find(key); it != depth_flag_answers.end()) {
            return it->second ? vk::ImageCreateFlags{flag} : vk::ImageCreateFlags{};
        }
    }
    const auto result = physical_device
                            .getImageFormatProperties2(vk::PhysicalDeviceImageFormatInfo2{
                                .format = format,
                                .type = type,
                                .tiling = vk::ImageTiling::eOptimal,
                                .usage = usage,
                                .flags = flags | flag,
                            })
                            .result;
    const bool takes = result == vk::Result::eSuccess;
    if (!takes) {
        // Not expected: CreateDevice checked these formats with the usage and flags the
        // renderer makes depth images with (depth_flag_usage).
        LOG_ERROR(Render_Vulkan,
                  "NEO-GTS-508: {} depth images made without the sample-locations flag (usage {}, "
                  "checked {}; flags {}): {}",
                  vk::to_string(format), vk::to_string(usage), vk::to_string(depth_flag_usage),
                  vk::to_string(flags), vk::to_string(result));
    }
    std::scoped_lock lock{depth_flag_mutex};
    depth_flag_answers.emplace(key, takes);
    return takes ? vk::ImageCreateFlags{flag} : vk::ImageCreateFlags{};
}

bool Instance::IsFormatSupported(const vk::Format format,
                                 const vk::FormatFeatureFlags2 flags) const {
    if (format == vk::Format::eUndefined) [[unlikely]] {
        return true;
    }
    return (GetFormatFeatureFlags(format) & flags) == flags;
}

vk::Format Instance::GetSupportedFormat(const vk::Format format,
                                        const vk::FormatFeatureFlags2 flags) const {
    if (!IsFormatSupported(format, flags)) [[unlikely]] {
        switch (format) {
        case vk::Format::eD16UnormS8Uint:
            if (IsFormatSupported(vk::Format::eD24UnormS8Uint, flags)) {
                return vk::Format::eD24UnormS8Uint;
            }
            if (IsFormatSupported(vk::Format::eD32SfloatS8Uint, flags)) {
                return vk::Format::eD32SfloatS8Uint;
            }
            break;
        case vk::Format::eR8Srgb:
            if (IsFormatSupported(vk::Format::eR8Unorm, flags)) {
                return vk::Format::eR8Unorm;
            }
            break;
        case vk::Format::eR8G8Srgb:
            if (IsFormatSupported(vk::Format::eR8G8Unorm, flags)) {
                return vk::Format::eR8G8Unorm;
            }
            break;
        default:
            break;
        }
    }
    return format;
}

bool Instance::IsAmdRdna2() const {
    if (driver_id != vk::DriverId::eAmdProprietary) {
        return false;
    }
    const u32 id = properties.deviceID;
    return (id >= 0x73A0 && id <= 0x73FF) || // Navi 21/22/23: RX 6950 XT ... RX 6600
           (id >= 0x7420 && id <= 0x743F) || // Navi 24: RX 6500 XT, RX 6400
           id == 0x164E ||                   // Raphael / Dragon Range: Radeon 610M (Ryzen 7000)
           id == 0x1506 ||                   // Mendocino: Radeon 610M (Ryzen 7020)
           id == 0x1681 ||                   // Rembrandt: Radeon 660M/680M
           id == 0x163F || id == 0x1435;     // Van Gogh, Sephiroth: Steam Deck
}

bool Instance::IsAmdGcn() const {
    if (driver_id != vk::DriverId::eAmdProprietary) {
        return false;
    }
    const std::string_view model = GetModelName();
    if (model.find("Vega") != std::string_view::npos ||
        model.find("Radeon VII") != std::string_view::npos ||
        model.find("R9 ") != std::string_view::npos ||
        model.find("R7 ") != std::string_view::npos) {
        return true;
    }
    // RX 460 ... RX 590, RX 640: three digits ("Radeon (TM) RX 480 Graphics"). RX 5300 and newer:
    // four digits (RDNA).
    const auto rx = model.find("RX ");
    if (rx == std::string_view::npos) {
        return false;
    }
    std::size_t digits = 0;
    for (std::size_t i = rx + 3; i < model.size() && model[i] >= '0' && model[i] <= '9'; ++i) {
        ++digits;
    }
    return digits == 3;
}

namespace {
// DIAG-243: a ring of the last draws recorded (pipeline key hash, info word).
struct FaultDraw {
    std::atomic<u64> hash{};
    std::atomic<u32> info{};
    std::atomic<u64> serial{};
};
constexpr u32 FaultRingSize = 64;
std::array<FaultDraw, FaultRingSize> g_fault_draws;
std::atomic<u64> g_fault_serial{};
} // namespace

void NoteDrawForFault(u64 pipeline_hash, u32 info) {
    const u64 serial = g_fault_serial.fetch_add(1, std::memory_order_relaxed);
    auto& entry = g_fault_draws[serial % FaultRingSize];
    entry.hash.store(pipeline_hash, std::memory_order_relaxed);
    entry.info.store(info, std::memory_order_relaxed);
    entry.serial.store(serial + 1, std::memory_order_release);
}

#ifdef RYTY_GPU
void RytyPrepareGpuCrash(const char* what); // FEAT-SGT-332, ryty_game_patch.cpp
#endif

void Instance::LogDeviceFault() const {
    // DIAG-206 / DIAG-243: once, after the device was lost.
    static std::atomic_flag logged = ATOMIC_FLAG_INIT;
    if (logged.test_and_set()) {
        return;
    }
    LOG_CRITICAL(Render_Vulkan, "DIAG-243: the GPU device was lost");
#ifdef RYTY_GPU
    RytyPrepareGpuCrash("the GPU device was lost"); // FEAT-SGT-332
#endif
    if (shader_object) {
        // SO-012: the next start uses pipelines once.
        std::error_code ec;
        const auto folder = Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / "shader_objects";
        std::filesystem::create_directories(folder, ec);
        if (std::FILE* file = std::fopen((folder / "device_lost.txt").string().c_str(), "w")) {
            std::fputs("GPU device lost with shader objects on; next start uses pipelines\n", file);
            std::fclose(file);
        }
    }
#ifdef RYTY_GPU
    Native::GpuCheckpoints::Log(static_cast<VkQueue>(graphics_queue));
    CardTrail::Report("the device was lost"); // DIAG-GT7-737
#endif
    GpuMarkers::Report(true); // DIAG-SGT-473: before the driver is asked anything
    const auto get_fault =
        device_fault ? reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(
                           VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(
                               static_cast<VkDevice>(*device), "vkGetDeviceFaultInfoEXT"))
                     : nullptr;
    if (get_fault) {
        VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        if (get_fault(static_cast<VkDevice>(*device), &counts, nullptr) != VK_SUCCESS &&
            counts.addressInfoCount == 0 && counts.vendorInfoCount == 0) {
            LOG_CRITICAL(Render_Vulkan, "DIAG-206: the driver has no fault report");
        } else {
            std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
            VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
            info.pAddressInfos = addresses.data();
            info.pVendorInfos = vendor.data();
            counts.vendorBinarySize = 0; // no vendor binary dump
            const VkResult result = get_fault(static_cast<VkDevice>(*device), &counts, &info);
            LOG_CRITICAL(Render_Vulkan,
                         "DIAG-206: device fault ({}): {}; {} addresses, {} vendor infos",
                         static_cast<int>(result), info.description, counts.addressInfoCount,
                         counts.vendorInfoCount);
            // VkDeviceFaultAddressTypeEXT.
            static constexpr const char* types[] = {"none", "read invalid", "write invalid",
                                                    "execute invalid",
                                                    "instruction pointer (a running wave)",
                                                    "instruction pointer invalid",
                                                    "instruction pointer fault"};
            for (u32 i = 0; i < counts.addressInfoCount && i < addresses.size(); ++i) {
                const auto& address = addresses[i];
                const u32 type = static_cast<u32>(address.addressType);
                LOG_CRITICAL(Render_Vulkan, "DIAG-206: address {:#x} (precision {:#x}): {}",
                             address.reportedAddress, address.addressPrecision,
                             type < std::size(types) ? types[type] : "?");
                if (GpuMarkers::On()) {
                    GpuMarkers::ReportAddress(address.reportedAddress); // DIAG-GT7-300
                }
            }
            for (u32 i = 0; i < counts.vendorInfoCount && i < vendor.size(); ++i) {
                const auto& entry = vendor[i];
                LOG_CRITICAL(Render_Vulkan, "DIAG-206: vendor fault {:#x} data {:#x}: {}",
                             entry.vendorFaultCode, entry.vendorFaultData, entry.description);
            }
        }
    }
    // DIAG-GT7-458: a draw whose arguments the GPU wrote runs for ever when they were overwritten.
    // Read while the recorder may still write: a torn line is possible, and good enough here.
    LOG_CRITICAL(Render_Vulkan,
                 "DIAG-GT7-458: {} pages of guest memory copied in around {} words the GPU wrote (last in frame {}); "
                 "{} without a copy of the page before the CPU's write, put over what the GPU wrote; draws with "
                 "arguments in memory: {}",
                 CardWrites::g_pages_kept, CardWrites::g_words_kept, CardWrites::g_last_kept, CardWrites::g_unknown,
                 CardWrites::g_draw_count);
    LOG_CRITICAL(Render_Vulkan,
                 "DIAG-GT7-459: the per-frame copy, while the GPU was still at their frame: {} pages due again, {} ranges "
                 "the GPU wrote due to go, {} more changed by the game, the last in frame {}; {} read a frame later, {} "
                 "kept or waited for when their page was copied again; {} changed by the game in the frame that reads them",
                 CardWrites::g_early_pages, CardWrites::g_early_owned, CardWrites::g_early_changed,
                 CardWrites::g_last_early, CardWrites::g_next_reads, CardWrites::g_saved_count,
                 CardWrites::g_changed_now);
    const u32 read = CardWrites::TellLargest(
        [](void* to, const void* from, size_t bytes) { return Core::RytyMemory::GuardedCopy(to, from, bytes); },
        [](const CardWrites::IndirectDraw& draw, const std::array<u32, 5>& words) {
            LOG_CRITICAL(Render_Vulkan,
                         "DIAG-GT7-460:   frame {}, vs {:#x}, arguments {:#x}: {} indices, {} instances, first {} {} {}",
                         draw.frame, draw.vertex_program, draw.arguments, words[0], words[1], words[2], words[3], words[4]);
        });
    LOG_CRITICAL(Render_Vulkan, "DIAG-GT7-460: the largest draws the card was not done with, above; {} could be read, {} not (all 0 or "
                                "0xffffffff: the reset cleared them)", read, CardWrites::g_not_read);
    for (u64 back = 0; back < 24 && back < CardWrites::g_draw_count; ++back) {
        const auto& draw = CardWrites::g_draws[(CardWrites::g_draw_count - 1 - back) % CardWrites::g_draws.size()];
        LOG_CRITICAL(Render_Vulkan, "DIAG-GT7-458:   draw -{}: frame {}, vs {:#x}, arguments {:#x}", back, draw.frame,
                     draw.vertex_program, draw.arguments);
    }
    // DIAG-243: the draws recorded last, newest first (the GPU was somewhere among them or
    // before).
    const u64 newest = g_fault_serial.load(std::memory_order_acquire);
    for (u32 back = 0; back < FaultRingSize && back < newest; ++back) {
        const u64 serial = newest - 1 - back;
        const auto& entry = g_fault_draws[serial % FaultRingSize];
        if (entry.serial.load(std::memory_order_acquire) != serial + 1) {
            continue;
        }
        const u32 info = entry.info.load(std::memory_order_relaxed);
        LOG_CRITICAL(Render_Vulkan,
                     "DIAG-243:   draw -{}: pipeline {:#018x}, tessellated {}, LDS emulation {}",
                     back, entry.hash.load(std::memory_order_relaxed), (info >> 8) & 1,
                     info & 0xff);
    }
}

// DIAG-243 (shadgt7's name): the same report as LogDeviceFault, once.
void Instance::ReportDeviceLost() const {
    LogDeviceFault();
}

static void SendAntiLagStage(vk::Device device, vk::AntiLagStageAMD stage, u64 frame) {
    const vk::AntiLagPresentationInfoAMD info{
        .stage = stage,
        .frameIndex = frame,
    };
    device.antiLagUpdateAMD(vk::AntiLagDataAMD{
        .mode = vk::AntiLagModeAMD::eOn,
        .maxFPS = 0,
        .pPresentationInfo = &info,
    });
}

// PERF-210: the input stage runs on the game thread that submits the flip, so the driver can hold
// the game there and start its next frame later. The flip carries the frame's index to its
// present, which closes that frame; repeats of a frame and flips at end of pipe carry 0.
u64 Instance::AntiLagInput() const {
    if (!anti_lag) {
        return 0;
    }
    std::scoped_lock lock{anti_lag_mutex};
    ++anti_lag_frame;
    SendAntiLagStage(*device, vk::AntiLagStageAMD::eInput, anti_lag_frame);
    return anti_lag_frame;
}

void Instance::AntiLagPresent(u64 frame) const {
    if (!anti_lag || frame == 0) {
        return;
    }
    std::scoped_lock lock{anti_lag_mutex};
    SendAntiLagStage(*device, vk::AntiLagStageAMD::ePresent, frame);
}

} // namespace Vulkan
