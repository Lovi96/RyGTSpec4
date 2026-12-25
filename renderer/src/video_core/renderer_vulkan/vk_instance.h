// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bit>
#include <cstdlib>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "video_core/renderer_vulkan/coverage_reduction.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/shared_build_map.h"

#define TRACY_VK_USE_SYMBOL_TABLE
#include <tracy/TracyVulkan.hpp>

namespace Frontend {
class WindowSDL;
}

VK_DEFINE_HANDLE(VmaAllocator)

namespace Vulkan {

struct SharedShaderObjects {
    SharedShaderObjects() = default;
    SharedShaderObjects(const SharedShaderObjects&) = delete;
    SharedShaderObjects& operator=(const SharedShaderObjects&) = delete;
    vk::Device device{};
    std::array<vk::ShaderEXT, 4> objects{};
    ~SharedShaderObjects() {
        for (const auto shader : objects)
            if (shader) VULKAN_HPP_DEFAULT_DISPATCHER.vkDestroyShaderEXT(device, shader, nullptr);
    }
};
/// DIAG-243 (SHADGT_DEVICE_FAULT=1): the renderer's recent draws, logged when the device is lost.
void NoteDrawForFault(u64 pipeline_hash, u32 info);

/// FIX-SGT-291 (VRAM-SHARED-001): whether GPU resources go to the shared memory heap because the
/// GPU is an integrated one with a small device-local carve-out (see gpu_memory_placement.h).
/// Set once from the memory heaps when the device is created; SHADGT_GPU_SHARED_MEMORY overrides it.
bool GpuMemoryIsShared();

class Instance {
public:
    explicit Instance(bool validation = false, bool crash_diagnostic = false);
    explicit Instance(Frontend::WindowSDL& window, s32 physical_device_index,
                      bool enable_validation = false, bool enable_crash_diagnostic = false,
                      const std::string& device_uuid = {});
    ~Instance();

    SharedBuildMap<std::shared_ptr<SharedShaderObjects>>& ShaderObjectBuilds() const {
        return shader_object_builds;
    }
    const vk::PhysicalDeviceShaderObjectPropertiesEXT& ShaderObjectProperties() const {
        return shader_object_properties;
    }
    /// DIAG-243: once, after a lost device: VK_EXT_device_fault's report (with
    /// SHADGT_DEVICE_FAULT=1) and the last draws the renderer recorded.
    void ReportDeviceLost() const;

    /// Returns a formatted string for the driver version
    std::string GetDriverVersionName();

    /// Gets a compatibility format if the format is not supported.
    [[nodiscard]] vk::Format GetSupportedFormat(vk::Format format,
                                                vk::FormatFeatureFlags2 flags) const;

    /// DIAG-206: logs the driver's report of what faulted, once, after the device was lost.
    void LogDeviceFault() const;

    /// Returns the Vulkan instance
    vk::Instance GetInstance() const {
        return *instance;
    }

    /// Returns the current physical device
    vk::PhysicalDevice GetPhysicalDevice() const {
        return physical_device;
    }

    /// Returns the Vulkan device
    /// P1: VK_EXT_external_memory_host is enabled.
    bool IsExternalMemoryHostSupported() const {
        return external_memory_host;
    }
    bool IsExternalMemoryDmaBufSupported() const {
        return external_memory_dma_buf;
    }

    vk::Device GetDevice() const {
        return *device;
    }

    /// Returns the VMA allocator handle
    VmaAllocator GetAllocator() const {
        return allocator;
    }

    /// Returns a list of the available physical devices
    std::span<const vk::PhysicalDevice> GetPhysicalDevices() const {
        return physical_devices;
    }

    /// Retrieve queue information
    u32 GetGraphicsQueueFamilyIndex() const {
        return queue_family_index;
    }

    u32 GetPresentQueueFamilyIndex() const {
        return queue_family_index;
    }

    vk::Queue GetGraphicsQueue() const {
        return graphics_queue;
    }

    /// FEAT-GT7-300: a queue of a family that only computes, for guest compute beside the graphics
    /// work; null when there is none or nothing wants it.
    vk::Queue GetAsyncComputeQueue() const {
        return async_compute_queue;
    }
    u32 GetAsyncComputeFamily() const {
        return async_compute_family;
    }
    /// PERF-SGT-496: a queue of the same family for GT7's depth grid, or none.
    vk::Queue GetSecondQueue() const {
        return second_queue;
    }

    vk::Queue GetPresentQueue() const {
        return present_queue;
    }

    /// ryGT: extra queues of the graphics family for FSR 3.1 frame generation's swapchain
    /// (async compute, present, image acquire); null when the family has too few queues.
    vk::Queue GetFrameGenQueue(u32 index) const {
        return index < framegen_queues.size() ? framegen_queues[index] : vk::Queue{};
    }

    vk::Queue GetHybridFrameGenQueue() const {
        return GetFrameGenQueue(0);
    }

    TracyVkCtx GetProfilerContext() const {
        return profiler_context;
    }

    /// Returns true if anisotropic filtering is supported
    bool IsAnisotropicFilteringSupported() const {
        return features.samplerAnisotropy;
    }

    bool IsImageCubeArraySupported() const {
        return features.imageCubeArray;
    }

    /// Returns true if depth bounds testing is supported
    bool IsDepthBoundsSupported() const {
        return features.depthBounds;
    }

    /// Returns true if 16-bit floats are supported in shaders
    bool IsShaderFloat16Supported() const {
        return vk12_features.shaderFloat16;
    }

    /// Returns true if 64-bit floats are supported in shaders
    bool IsShaderFloat64Supported() const {
        return features.shaderFloat64;
    }

    /// Returns true if 64-bit ints are supported in shaders
    bool IsShaderInt64Supported() const {
        return features.shaderInt64;
    }

    /// Returns true if 16-bit ints are supported in shaders
    bool IsShaderInt16Supported() const {
        return features.shaderInt16;
    }

    /// Returns true if 8-bit ints are supported in shaders
    bool IsShaderInt8Supported() const {
        return vk12_features.shaderInt8;
    }

    /// PERF-210: the frame index of a new frame's input stage, 0 without Anti-Lag.
    u64 AntiLagInput() const;
    /// PERF-210: closes the frame of that index; 0 sends nothing.
    void AntiLagPresent(u64 frame) const;


    /// BIN-001: VK_KHR_pipeline_binary is enabled.
    bool IsPipelineBinarySupported() const {
        return pipeline_binary;
    }

    /// PERF-GTS-482: only whole pipelines go through the binary store (AMD,
    /// SHADGT_AMD_WHOLE_BINARIES; PERF-GTS-486: by default on RDNA2).
    bool IsPipelineBinaryWholeOnly() const {
        return whole_pipeline_binaries_only;
    }

    /// FIX-SGT-192: a driver cache file per pipeline where binaries are not used.
    bool IsPipelineCacheFiles() const {
        return pipeline_cache_files;
    }

    /// FIX-SGT-192: on AMD the files are chosen by the single cache file's size, which the
    /// pipeline cache reads at its start, before any pipeline is built.
    bool IsPipelineCacheFilesBySize() const {
        return pipeline_cache_files_by_size;
    }
    void ChoosePipelineCacheFilesBySize(bool on) const {
        pipeline_cache_files = on;
        pipeline_cache_files_by_size = false;
    }

    /// Returns true if VK_KHR_maintenance8 is supported
    bool IsMaintenance8Supported() const {
        return maintenance_8;
    }

    /// Returns true if VK_EXT_attachment_feedback_loop_layout is supported
    bool IsAttachmentFeedbackLoopLayoutSupported() const {
        return attachment_feedback_loop;
    }

    /// Returns true when VK_EXT_custom_border_color is supported
    bool IsCustomBorderColorSupported() const {
        return custom_border_color;
    }

    /// Returns true when VK_EXT_shader_stencil_export is supported
    bool IsShaderStencilExportSupported() const {
        return shader_stencil_export;
    }

    /// Returns true when VK_EXT_depth_clip_control is supported
    bool IsDepthClipControlSupported() const {
        return depth_clip_control;
    }
    /// FIX-SGT-314: VK_EXT_conditional_rendering (the guest's occlusion predication).
    bool IsConditionalRenderingSupported() const {
        return conditional_rendering;
    }
    /// FIX-SGT-314: query pools may be reset from the CPU (Vulkan 1.2's hostQueryReset).
    bool IsHostQueryResetSupported() const {
        return vk12_features.hostQueryReset;
    }
    /// FIX-GTS-443: true when draws use the extension's -1..1 depth; false when the vertex shader
    /// converts the depth itself (no extension, or SHADGT_DEPTH_CLIP_CONTROL unset). A pipeline gets
    /// the extension's state baked in, a shader object sets it dynamically, and the two gave
    /// slightly different depth for the same position on NVIDIA (garage floor and grass z-fought).
    bool UsesDepthClipControl() const {
        return depth_clip_control && !depth_clip_in_shader;
    }

    /// Returns true when VK_EXT_depth_clip_enable is supported
    bool IsDepthClipEnableSupported() const {
        return depth_clip_enable;
    }

    /// Returns true when VK_EXT_depth_range_unrestricted is supported
    bool IsDepthRangeUnrestrictedSupported() const {
        return depth_range_unrestricted;
    }

    /// SO-001: exact SHADGT_SHADER_OBJECT=1 opts into shader objects on non-AMD GPUs.
    bool IsShaderObjectEnabled() const {
        return shader_object;
    }
    /// SO-006: shader objects can be made for independent-sets layouts (VK_KHR_maintenance11).
    bool IsShaderIndependentSetsSupported() const {
        return shader_independent_sets;
    }
    /// SO-003: tessellated pipelines are drawn with shader objects too.
    bool IsShaderObjectTessellationEnabled() const {
        return shader_object_tessellation;
    }

    /// Returns true when VK_EXT_extended_dynamic_state3 is supported
    bool IsExtendedDynamicState3Supported() const {
        return dynamic_state_3;
    }

    /// Returns true when the extendedDynamicState3ColorWriteMask feature of
    /// VK_EXT_extended_dynamic_state3 is supported.
    bool IsDynamicColorWriteMaskSupported() const {
        return dynamic_state_3 && dynamic_state_3_features.extendedDynamicState3ColorWriteMask;
    }

    /// PERF-017: VK_EXT_graphics_pipeline_library is enabled.
    bool IsGraphicsPipelineLibrarySupported() const {
        return graphics_pipeline_library;
    }

    /// Returns true when VK_EXT_vertex_input_dynamic_state is supported.
    bool IsVertexInputDynamicState() const {
        return vertex_input_dynamic_state;
    }

    /// Returns true when VK_KHR_fragment_shader_barycentric is supported.
    bool IsFragmentShaderBarycentricSupported() const {
        return fragment_shader_barycentric;
    }

    /// Returns true when VK_AMD_shader_explicit_vertex_parameter is supported.
    bool IsAmdShaderExplicitVertexParameterSupported() const {
        return amd_shader_explicit_vertex_parameter;
    }

    /// AMD-311: the vertex order per-vertex reads use with AMD's explicit vertex parameter.
    u32 GetAmdVertexOrder() const {
        return amd_vertex_order;
    }

    /// Returns true when VK_EXT_primitive_topology_list_restart is supported for regular lists.
    bool IsListRestartSupported() const {
        return list_restart && list_restart_features.primitiveTopologyListRestart;
    }

    /// Returns true when VK_EXT_primitive_topology_list_restart is supported for patch lists.
    bool IsPatchListRestartSupported() const {
        return list_restart && list_restart_features.primitiveTopologyPatchListRestart;
    }

    /// Returns true when VK_EXT_provoking_vertex is supported.
    bool IsProvokingVertexSupported() const {
        return provoking_vertex;
    }

    /// Returns true when VK_AMD_shader_image_load_store_lod is supported.
    bool IsImageLoadStoreLodSupported() const {
        return image_load_store_lod;
    }

    /// Returns true when VK_AMD_gcn_shader is supported.
    bool IsAmdGcnShaderSupported() const {
        return amd_gcn_shader;
    }

    /// Returns true when VK_AMD_shader_trinary_minmax is supported.
    bool IsAmdShaderTrinaryMinMaxSupported() const {
        return amd_shader_trinary_minmax;
    }

    /// Returns true when the shaderBufferFloat32AtomicMinMax feature of
    /// VK_EXT_shader_atomic_float2 is supported.
    bool IsShaderAtomicFloatBuffer32MinMaxSupported() const {
        return shader_atomic_float2 &&
               shader_atomic_float2_features.shaderBufferFloat32AtomicMinMax;
    }

    /// Returns true when the shaderImageFloat32AtomicMinMax feature of
    /// VK_EXT_shader_atomic_float2 is supported.
    bool IsShaderAtomicFloatImage32MinMaxSupported() const {
        return shader_atomic_float2 && shader_atomic_float2_features.shaderImageFloat32AtomicMinMax;
    }

    /// Returns true if 64-bit integer atomic operations can be used on buffers
    bool IsBufferInt64AtomicsSupported() const {
        return vk12_features.shaderBufferInt64Atomics;
    }

    /// Returns true if 64-bit integer atomic operations can be used on shared memory
    bool IsSharedInt64AtomicsSupported() const {
        return vk12_features.shaderSharedInt64Atomics;
    }

    /// Returns true if subgroup size control is supported
    bool IsSubgroupSizeControlSupported() const {
        return vk13_features.subgroupSizeControl;
    }

    /// Returns true if compute full subgroups is supported
    bool IsComputeFullSubgroupsSupported() const {
        return vk13_features.computeFullSubgroups;
    }

    /// Returns the stages supporting required subgroup size
    vk::ShaderStageFlags RequiredSubgroupSizeStages() const {
        return vk13_props.requiredSubgroupSizeStages;
    }

    /// Returns true if the subgroup size can be set to match guest subgroup size
    bool IsSubgroupSize64Supported() const {
        return vk13_features.subgroupSizeControl && vk13_props.maxSubgroupSize >= 64;
    }

    /// Returns true when VK_KHR_workgroup_memory_explicit_layout is supported.
    bool IsWorkgroupMemoryExplicitLayoutSupported() const {
        return workgroup_memory_explicit_layout &&
               workgroup_memory_explicit_layout_features.workgroupMemoryExplicitLayout16BitAccess;
    }

    /// Returns true if VK_NV_framebuffer_mixed_samples or
    /// VK_AMD_mixed_attachment_samples is supported
    /// FEAT-GT7-300: game pipelines take a shading rate attachment (VR's foveated rendering).
    bool IsShadingRateAttachmentOn() const {
        return shading_rate_attachment;
    }

    bool IsMixedDepthSamplesSupported() const {
        return nv_framebuffer_mixed_samples || amd_mixed_attachment_samples;
    }

    /// Returns true if VK_NV_framebuffer_mixed_samples is enabled (FIX-GTS-425: shader-object
    /// draws must then set the coverage modulation mode themselves).
    bool IsNvFramebufferMixedSamples() const {
        return nv_framebuffer_mixed_samples;
    }

    /// Returns true if VK_AMD_mixed_attachment_samples is supported
    bool IsMixedAnySamplesSupported() const {
        return amd_mixed_attachment_samples;
    }

    /// NEO-GT7-016: VK_NV_coverage_reduction_mode is on (PS4 Pro mode, NVIDIA's mixed samples).
    bool IsCoverageTruncateOn() const {
        return nv_coverage_reduction;
    }

    /// NEO-GT7-016: the combinations the driver lists for VK_COVERAGE_REDUCTION_MODE_TRUNCATE_NV.
    std::span<const CoverageReduction::Combination> GetTruncateCombinations() const {
        return truncate_combinations;
    }

    /// NEO-GTS-508: native PS4 Pro draws can use the game's sample positions on this device
    /// when SHADGT_SAMPLE_LOCATIONS is enabled.
    bool IsSampleLocationsOn() const {
        return sample_locations;
    }

    /// NEO-GTS-508: the device's VK_EXT_sample_locations properties (zeros when it is off).
    const vk::PhysicalDeviceSampleLocationsPropertiesEXT& GetSampleLocationsProperties() const {
        return sample_locations_properties;
    }

    /// NEO-GTS-508: the largest sample-location grid for a sample count (1, 2, 4, 8 or 16;
    /// 0x0 when the count takes no custom positions or the feature is off).
    vk::Extent2D GetSampleLocationGrid(u32 samples) const {
        const u32 index = static_cast<u32>(std::countr_zero(samples));
        return sample_locations && std::has_single_bit(samples) && index < sample_location_grids.size()
                   ? sample_location_grids[index]
                   : vk::Extent2D{};
    }

    /// NEO-GTS-508: the device takes one pattern for each pixel of a 2x2 quad at this count.
    bool HasSampleLocationQuadGrid(u32 samples) const {
        const vk::Extent2D grid = GetSampleLocationGrid(samples);
        return grid.width >= 2 && grid.height >= 2 && grid.width % 2 == 0 && grid.height % 2 == 0;
    }

    /// NEO-GTS-508: pipelines with this sample count take the game's positions. 2 samples only
    /// on a GPU with a 2x2 grid for them (NEO-GTS-511: then every 2-sample draw takes them) and
    /// with SHADGT_SAMPLE_LOCATIONS_2X not 0. On a 1x1 grid the checkerboard's pattern (rows
    /// swapped in the quad) can't be given, and other 2-sample draws with the game's positions
    /// on its depth would test it at other positions than it was written with (undefined).
    bool TakesSampleLocations(u32 samples) const {
        return samples > 1 && GetSampleLocationGrid(samples).width != 0 &&
               (samples != 2 || (two_sample_locations && HasSampleLocationQuadGrid(samples)));
    }

    /// NEO-GTS-511: InterpolateAtOffset reaches every offset the positions table can hold
    /// (-0.5..0.4375 pixel in 1/16).
    bool TakesSampleTable() const {
        return properties.limits.minInterpolationOffset <= -0.5f &&
               properties.limits.maxInterpolationOffset >= 0.4375f &&
               properties.limits.subPixelInterpolationOffsetBits >= 4;
    }

    /// NEO-GTS-508: VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT for a depth image
    /// when the feature is on and the device takes it with this format, usage and flags; else none.
    vk::ImageCreateFlags SampleLocationsDepthFlag(vk::Format format, vk::ImageType type,
                                                  vk::ImageUsageFlags usage,
                                                  vk::ImageCreateFlags flags) const;

    /// Returns true when geometry shaders are supported by the device
    bool IsGeometryStageSupported() const {
        return features.geometryShader;
    }

    /// Returns true when tessellation is supported by the device
    bool IsTessellationSupported() const {
        return features.tessellationShader;
    }

    /// NAT-161: indirect draws may take their count from a buffer.
    bool IsDrawIndirectCountSupported() const {
        return vk12_features.drawIndirectCount;
    }

    /// NAT-161: indirect draws may start at an instance other than 0.
    bool IsDrawIndirectFirstInstanceSupported() const {
        return features.drawIndirectFirstInstance;
    }

    /// NAT-161: the most draws one indirect draw command makes (1 without multiDrawIndirect).
    u32 MaxDrawIndirectCount() const {
        return features.multiDrawIndirect ? properties.limits.maxDrawIndirectCount : 1u;
    }

    /// Returns true when the shaderSubgroupClock feature of
    /// VK_KHR_shader_clock is supported.
    bool IsShaderSubgroupClockSupported() const {
        return shader_clock && shader_clock_features.shaderSubgroupClock;
    }

    /// FIX-GTS-364 (shadgt7 FIX-GT7-151): a GCN Radeon (R7/R9, three-digit RX 400/500/600 models,
    /// Vega, Radeon VII) on AMD's driver. Four-digit RX models (RX 5300 and up) are RDNA.
    bool IsAmdGcn() const;

    /// AMD-306/307: AMD's driver compiling with its older proprietary shader compiler
    /// (RX 6000 and older); RX 7000 and newer name LLPC in driverInfo.
    bool IsAmdLegacyShaderCompiler() const {
        return driver_id == vk::DriverId::eAmdProprietary &&
               driver_info.find("LLPC") == std::string::npos;
    }

    /// DIAG-243: SHADGT_DEVICE_FAULT=1: the device fault extension is asked for and the renderer
    /// notes its last draws.
    bool NotesDrawsForFault() const {
        return note_fault_draws;
    }

    /// AMD-313: a Radeon RX 7000 on AMD's driver.
    bool IsAmdRx7000() const {
        return driver_id == vk::DriverId::eAmdProprietary &&
               GetModelName().find("Radeon RX 7") != std::string_view::npos;
    }

    /// PERF-GTS-486: an RDNA2 Radeon on AMD's driver (RX 6000, Radeon 610M/660M/680M, Steam
    /// Deck), by PCI device ID: integrated ones are named only "AMD Radeon(TM) Graphics".
    bool IsAmdRdna2() const;

    /// PERF-GTS-486: preloading builds whole pipelines instead of libraries
    /// (SHADGT_PREWARM_WHOLE_PIPELINES; by default on RDNA2 when whole pipelines are stored as
    /// pipeline binaries).
    bool IsWholePrewarm() const {
        return whole_prewarm;
    }

    /// FEAT-GTS-483: a Radeon RX 90XX (RX 9060, RX 9070; RDNA4), on any driver.
    bool IsAmdRx90() const {
        return properties.vendorID == 0x1002 &&
               GetModelName().find("Radeon RX 90") != std::string_view::npos;
    }

    /// AMD-306: pixel shaders can ask for whole quads and maximal reconvergence
    /// (VK_KHR_shader_quad_control with VK_KHR_shader_maximal_reconvergence).
    bool IsQuadDerivativesSupported() const {
        return quad_control;
    }

    /// AMD-307: per-vertex fragment inputs find their vertex order per triangle.
    bool IsVertexOrderCheckEnabled() const {
        return vertex_order_check;
    }

    /// Returns the vendor ID of the physical device
    u32 GetVendorID() const {
        return properties.vendorID;
    }

    /// Returns true if the GPU vendor is Intel (FIX-188: #65's Intel Arc changes apply)
    bool IsIntel() const {
        return properties.vendorID == 0x8086;
    }

    /// Returns the device ID of the physical device
    u32 GetDeviceID() const {
        return properties.deviceID;
    }

    /// Returns the driver ID.
    vk::DriverId GetDriverID() const {
        return driver_id;
    }

    /// Returns the current driver version provided in Vulkan-formatted version numbers.
    u32 GetDriverVersion() const {
        return properties.driverVersion;
    }

    /// Returns the current Vulkan API version provided in Vulkan-formatted version numbers.
    u32 ApiVersion() const {
        return properties.apiVersion;
    }

    /// Returns the vendor name reported from Vulkan.
    std::string_view GetVendorName() const {
        return vendor_name;
    }

    /// Returns the list of available extensions.
    std::span<const std::string> GetAvailableExtensions() const {
        return available_extensions;
    }

    /// Returns the device name.
    std::string_view GetModelName() const {
        return properties.deviceName;
    }

    /// Returns if the device is an integrated GPU.
    bool IsIntegrated() const {
        return properties.deviceType == vk::PhysicalDeviceType::eIntegratedGpu;
    }

    /// Returns the pipeline cache unique identifier
    const auto GetPipelineCacheUUID() const {
        return properties.pipelineCacheUUID;
    }

    /// Returns the minimum required alignment for uniforms
    vk::DeviceSize UniformMinAlignment() const {
        return properties.limits.minUniformBufferOffsetAlignment;
    }

    /// Returns the minimum required alignment for storage buffers
    vk::DeviceSize StorageMinAlignment() const {
        return properties.limits.minStorageBufferOffsetAlignment;
    }

    /// Returns the minimum alignment required for accessing host-mapped device memory
    vk::DeviceSize NonCoherentAtomSize() const {
        return properties.limits.nonCoherentAtomSize;
    }

    /// Returns the subgroup size of the selected physical device.
    u32 SubgroupSize() const {
        return vk11_props.subgroupSize;
    }

    /// Returns the maximum size of compute shared memory.
    u32 MaxComputeSharedMemorySize() const {
        return properties.limits.maxComputeSharedMemorySize;
    }

    /// Returns the maximum sampler LOD bias.
    float MaxSamplerLodBias() const {
        return properties.limits.maxSamplerLodBias;
    }

    /// Returns the maximum sampler anisotropy.
    float MaxSamplerAnisotropy() const {
        return properties.limits.maxSamplerAnisotropy;
    }

    /// Returns the cached physical device limits for image descriptor validation.
    const vk::PhysicalDeviceLimits& GetImageLimits() const {
        return properties.limits;
    }

    /// Returns the maximum number of push descriptors.
    u32 MaxPushDescriptors() const {
        return push_descriptor_props.maxPushDescriptors;
    }

    /// Returns the maximum size of a single VkDeviceMemory
    vk::DeviceSize MaxMemoryAllocationSize() const {
        return vk11_props.maxMemoryAllocationSize;
    }

    /// Returns the vulkan 1.2 physical device properties.
    const vk::PhysicalDeviceVulkan12Properties& GetVk12Properties() const noexcept {
        return vk12_props;
    }

    /// Returns the memory properties of the physical device.
    const vk::PhysicalDeviceMemoryProperties& GetMemoryProperties() const noexcept {
        return memory_properties;
    }

    /// Returns true if shaders can declare the ClipDistance attribute
    bool IsShaderClipDistanceSupported() const {
        return features.shaderClipDistance;
    }

    /// Returns the maximim viewport width.
    u32 GetMaxViewportWidth() const {
        return properties.limits.maxViewportDimensions[0];
    }

    /// Returns the maximum viewport height.
    u32 GetMaxViewportHeight() const {
        return properties.limits.maxViewportDimensions[1];
    }

    /// Returns the maximum render area width.
    u32 GetMaxFramebufferWidth() const {
        return properties.limits.maxFramebufferWidth;
    }

    /// Returns the maximum render area height.
    u32 GetMaxFramebufferHeight() const {
        return properties.limits.maxFramebufferHeight;
    }

    /// Returns the maximum number of samplers that can be allocated at once.
    u32 GetMaxSamplerAllocationCount() const {
        if (driver_id == vk::DriverId::eMesaKosmickrisp) {
            // FIXME: KosmicKrisp has an internal 1024 unique sampler limit before
            // vkCreateSampler starts returning VK_ERROR_OUT_OF_HOST_MEMORY. Work
            // around this for now by reducing the value to 1024.
            return 1024;
        }
        return properties.limits.maxSamplerAllocationCount;
    }

    /// Returns the sample count flags supported by color buffers.
    vk::SampleCountFlags GetColorSampleCounts() const {
        return properties.limits.framebufferColorSampleCounts;
    }

    /// Returns the sample count flags supported by depth buffer.
    vk::SampleCountFlags GetDepthSampleCounts() const {
        return properties.limits.framebufferDepthSampleCounts &
               properties.limits.framebufferStencilSampleCounts;
    }

    /// Returns true if logic ops are supported by the device.
    bool IsLogicOpSupported() const {
        return features.logicOp;
    }

    /// SO-001: stages a shader object bind must name (null when unused).
    bool IsGeometryShaderEnabled() const {
        return features.geometryShader;
    }
    bool IsTessellationShaderEnabled() const {
        return features.tessellationShader;
    }

    bool IsDualSourceBlendSupported() const {
        return features.dualSrcBlend;
    }

    /// Returns whether VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT is supported on compressed
    /// images.
    bool IsBlockTexelViewSupported() const {
        return supports_block_texel_view;
    }


    bool Is2dViewOf3dSupported() const {
        return image_2d_view_of_3d && image_2d_view_of_3d_features.image2DViewOf3D &&
               image_2d_view_of_3d_features.sampler2DViewOf3D;
    }

    /// Returns whether VK_EXT_image_view_min_lod is supported.
    bool IsImageViewMinLodSupported() const {
        return image_view_min_lod;
    }

    /// Returns whether shaderStorageImageMultisample is supported.
    bool IsMultisampleStorageImageSupported() const {
        return features.shaderStorageImageMultisample;
    }

    /// Returns whether the device can report memory usage.
    bool CanReportMemoryUsage() const {
        return supports_memory_budget;
    }

    /// Returns the amount of memory used.
    [[nodiscard]] u64 GetDeviceMemoryUsage() const;

    /// Returns the total memory budget available to the device.
    [[nodiscard]] u64 GetTotalMemoryBudget() const {
        return total_memory_budget;
    }

    /// NAT-VRAM-001: the launcher's video memory setting in bytes, 0 for Auto.
    [[nodiscard]] static u64 VideoMemorySettingBytes();

    /// Determines if a format is supported for a set of feature flags.
    [[nodiscard]] bool IsFormatSupported(vk::Format format, vk::FormatFeatureFlags2 flags) const;

private:
    /// Creates the logical device opportunistically enabling extensions
    bool CreateDevice();

    /// Creates the VMA allocator handle
    void CreateAllocator();

    /// Collects various information from the device.
    void CollectDeviceParameters();
    void CollectPhysicalMemoryInfo();
    void ApplyVideoMemorySetting(); ///< NAT-VRAM-001
    void CollectImageFormatInfo();
    void CollectToolingInfo() const;

    /// Gets the supported feature flags for a format.
    [[nodiscard]] vk::FormatFeatureFlags2 GetFormatFeatureFlags(vk::Format format) const;

private:
    vk::UniqueInstance instance;
    vk::PhysicalDevice physical_device;
    vk::UniqueDevice device;
    mutable SharedBuildMap<std::shared_ptr<SharedShaderObjects>> shader_object_builds;
    vk::PhysicalDeviceShaderObjectPropertiesEXT shader_object_properties{};
    vk::PhysicalDeviceProperties properties;
    vk::PhysicalDeviceMemoryProperties memory_properties;
    vk::PhysicalDeviceVulkan11Properties vk11_props;
    vk::PhysicalDeviceVulkan12Properties vk12_props;
    vk::PhysicalDeviceVulkan13Properties vk13_props;
    vk::PhysicalDevicePushDescriptorPropertiesKHR push_descriptor_props;
    vk::PhysicalDeviceFeatures features;
    vk::PhysicalDeviceVulkan12Features vk12_features;
    vk::PhysicalDeviceVulkan13Features vk13_features;
    vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT dynamic_state_3_features;
    vk::PhysicalDeviceShaderAtomicFloat2FeaturesEXT shader_atomic_float2_features;
    vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR
        workgroup_memory_explicit_layout_features;
    vk::PhysicalDeviceImage2DViewOf3DFeaturesEXT image_2d_view_of_3d_features;
    vk::PhysicalDevicePrimitiveTopologyListRestartFeaturesEXT list_restart_features;
    vk::PhysicalDeviceShaderClockFeaturesKHR shader_clock_features;
    vk::DriverIdKHR driver_id;
    vk::UniqueDebugUtilsMessengerEXT debug_callback{};
    std::string vendor_name;
    std::string driver_info; ///< AMD-306: driverInfo, e.g. "26.8.1 (LLPC)"
    VmaAllocator allocator{};
    vk::Queue present_queue;
    vk::Queue graphics_queue;
    std::vector<vk::Queue> framegen_queues;
    std::vector<vk::PhysicalDevice> physical_devices;
    std::vector<std::string> available_extensions;
    std::unordered_map<vk::Format, vk::FormatProperties3> format_properties;
    TracyVkCtx profiler_context{};
    u32 queue_family_index{0};
    u32 vr_copy_family{~0u}, vr_copy_index{}; // PERF-GT7-369: the queue that copies pictures to the headset
    u32 async_compute_family{~0u};
    vk::Queue async_compute_queue{};
    vk::Queue second_queue{}; ///< PERF-SGT-496
    bool custom_border_color{};
    bool fragment_shader_barycentric{};
    bool amd_shader_explicit_vertex_parameter{};
    u32 amd_vertex_order{}; ///< AMD-311
    bool device_fault{}; // DIAG-206
    bool depth_clip_control{};
    bool depth_clip_in_shader{}; ///< FIX-GTS-443
    bool conditional_rendering{}; ///< FIX-SGT-314
    bool depth_clip_enable{};
    bool dynamic_state_3{};
    bool shading_rate_attachment{};
    bool shader_object{}; ///< SO-001
    bool shader_object_tessellation{}; ///< SO-003
    bool shader_independent_sets{};     ///< SO-006
    bool graphics_pipeline_library{};
    bool depth_range_unrestricted{};
    bool vertex_input_dynamic_state{};
    bool list_restart{};
    bool provoking_vertex{};
    bool shader_stencil_export{};
    bool image_load_store_lod{};
    bool amd_gcn_shader{};
    bool external_memory_host{}; // P1
    bool external_memory_dma_buf{};
    bool amd_shader_trinary_minmax{};
    bool nv_framebuffer_mixed_samples{};
    bool amd_mixed_attachment_samples{};
    bool nv_coverage_reduction{}; ///< NEO-GT7-016
    std::vector<CoverageReduction::Combination> truncate_combinations; ///< NEO-GT7-016
    bool sample_locations{}; ///< NEO-GTS-508
    bool two_sample_locations{}; ///< NEO-GTS-511: SHADGT_SAMPLE_LOCATIONS_2X not 0
    vk::PhysicalDeviceSampleLocationsPropertiesEXT sample_locations_properties{}; ///< NEO-GTS-508
    std::array<vk::Extent2D, 5> sample_location_grids{}; ///< NEO-GTS-508: 1, 2, 4, 8, 16 samples
    vk::ImageUsageFlags depth_flag_usage{}; ///< NEO-GTS-508: the depth usage CreateDevice checked
    mutable std::mutex depth_flag_mutex; ///< NEO-GTS-508
    mutable std::unordered_map<u64, bool> depth_flag_answers; ///< NEO-GTS-508
    bool shader_atomic_float{};
    bool shader_atomic_float2{};
    bool workgroup_memory_explicit_layout{};
    bool maintenance_5{};
    bool maintenance_8{};
    bool anti_lag{};
    bool pipeline_binary{}; // BIN-001
    bool driver_cache_off{}; // PERF-GT7-865
    bool whole_pipeline_binaries_only{}; // PERF-GTS-482
    bool pipeline_binary_internal_cache_off{}; // FIX-SGT-192
    mutable bool pipeline_cache_files{};         // FIX-SGT-192
    mutable bool pipeline_cache_files_by_size{}; // FIX-SGT-192
    bool whole_prewarm{};                // PERF-GTS-486
    bool amd_overallocation{}; // AMD-VRAM-002
    bool memory_priority{};    // AMD-VRAM-003
    mutable u64 anti_lag_frame{};
    mutable std::mutex anti_lag_mutex;
    bool attachment_feedback_loop{};
    bool image_2d_view_of_3d{};
    bool image_view_min_lod{};
    bool shader_clock{};
    bool note_fault_draws{}; ///< DIAG-243: SHADGT_DEVICE_FAULT=1
    bool quad_control{};       ///< AMD-306
    bool vertex_order_check{}; ///< AMD-307
    bool supports_memory_budget{};
    bool supports_block_texel_view{};
    u64 total_memory_budget{};
    std::vector<size_t> valid_heaps;
};

/// AMD-312: which shader store version the selected GPU uses (see cache_storage.cpp).
enum class StoreGpuFamily { Other, AmdRdna3, AmdRdna4, AmdLegacy };
StoreGpuFamily GetStoreGpuFamily();

/// FIX-SGT-139: shared memory barriers in 64-thread compute shaders are on by default for Radeon
/// RX 7000 and RX 9000 cards on AMD's driver (RyGT #92: sky and background flicker in GT7 without
/// them on an RX 9050). Their translations get a store of their own (cache_storage.cpp).
/// FIX-SGT-143 (RyGT #86): extra per-vertex attributes hull and domain shaders declare between
/// them. On AMD's driver a hull shader with 16 attributes per control point (GT7's lamp lenses)
/// had the end of the last patch of each 16-patch group overwritten: six tessellation-factor-like
/// values 60 bytes before the group's end, so cp3 of every 16th patch threw a corner across the
/// ground. One more attribute, kept in use, moves the layout and the lenses draw right.
/// SHADGT_TESS_ATTR_PAD=<n> overrides (0 = off); AMD families default to 1.
inline u32 TessAttrPad() {
    static const u32 pad = [] {
        if (const char* env = std::getenv("SHADGT_TESS_ATTR_PAD"); env && *env) {
            return u32(std::strtoul(env, nullptr, 10));
        }
        return GetStoreGpuFamily() != StoreGpuFamily::Other ? 1u : 0u;
    }();
    return pad;
}

/// FIX-SGT-410: RDNA3 and RDNA4 GPUs (RX 7000/9000, RDNA3 integrated) on Mesa's RADV driver, as on
/// Linux and under Proton. GetStoreGpuFamily() covers AMD's own driver only.
bool IsRadvRdna3OrNewer();

inline bool AmdLdsBarriersByDefault() {
    const StoreGpuFamily family = GetStoreGpuFamily();
    return family == StoreGpuFamily::AmdRdna3 || family == StoreGpuFamily::AmdRdna4 ||
           IsRadvRdna3OrNewer(); // FIX-SGT-410
}

/// FIX-SGT-145: hand-made pixel shader interpolation (AMD-315) is on by default for Radeon RX 7000
/// and RX 9000 cards too (RyGT #108: flat, single-colour triangles on GT Sport's grass, asphalt and
/// hills on an RX 7800 XT, gone with SHADGT_MANUAL_INTERP on). Their translations get a store of
/// their own (cache_storage.cpp).
inline bool AmdManualInterpByDefault() {
    const StoreGpuFamily family = GetStoreGpuFamily();
    return family == StoreGpuFamily::AmdRdna3 || family == StoreGpuFamily::AmdRdna4;
}

} // namespace Vulkan
