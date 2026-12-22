#include "ryty_gpu/native/rhi/completed_owner_release.h"
#include "ryty_gpu/native/pending_image_work.h"
#include "ryty_gpu/native/descriptor_dead_handles.h"
#include "ryty_gpu/native/descriptor_update_batch.h"
#include "ryty_gpu/native/rhi/descriptor_batch_test_spv.h"
#include "ryty_gpu/native/rhi/gpu_timing_lease.h"
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <array>
#include <string_view>
#include <chrono>
#include <cstdlib>
#include <bit>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/allocation_pressure_retry.h"
#include "common/assert.h"
#include "common/bindless_switch.h"
#include "common/thread.h"
#include "common/logging/log.h"
#include "ryty_gpu/native/rhi/rhi_vulkan.h"
#include "ryty_gpu/native/rhi/completed_resource_worker.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/image_allocation.h"

#include <vk_mem_alloc.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef near
#undef far
#endif

namespace Native::Rhi {
namespace {

#ifndef NDEBUG
std::atomic<u64> diagnostic_command_lists_created{};

// Pair large/slow allocation and destruction events by native handle. This is
// diagnostic only: ownership, retirement ticks and allocation policy are unchanged.
void
#ifndef NDEBUG
 TraceResourceChurn(const char* operation, const char* kind, u64 handle, u64 bytes,
                        std::chrono::steady_clock::time_point start,
                        std::string_view name = {}) {
    const auto end = std::chrono::steady_clock::now();
#endif
    const double ms = std::chrono::duration<double, std::milli>(end - start).count();
    if (bytes < (64ull << 20) && ms < 2.0) return;
    LOG_WARNING(Render_Vulkan,
                "RESOURCE-CHURN: {} {} handle={:#x} bytes={} name='{}' took {:.3f} ms "
                "start_ns={} end_ns={}", operation, kind, handle, bytes, name, ms,
                std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count(),
                std::chrono::duration_cast<std::chrono::nanoseconds>(end.time_since_epoch()).count());
}


#endif
vk::Format ToVk(Format format) {
    return static_cast<vk::Format>(static_cast<u32>(format));
}

bool IsDepthFormat(vk::Format format) {
    switch (format) {
    case vk::Format::eD16Unorm:
    case vk::Format::eD32Sfloat:
    case vk::Format::eX8D24UnormPack32:
    case vk::Format::eD16UnormS8Uint:
    case vk::Format::eD24UnormS8Uint:
    case vk::Format::eD32SfloatS8Uint:
        return true;
    default:
        return false;
    }
}
bool HasStencil(vk::Format format) {
    return format == vk::Format::eD16UnormS8Uint || format == vk::Format::eD24UnormS8Uint ||
           format == vk::Format::eD32SfloatS8Uint || format == vk::Format::eS8Uint;
}

vk::ImageAspectFlags AspectOf(vk::Format format) {
    if (!IsDepthFormat(format)) {
        return format == vk::Format::eS8Uint ? vk::ImageAspectFlagBits::eStencil
                                             : vk::ImageAspectFlagBits::eColor;
    }
    vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eDepth;
    if (HasStencil(format)) {
        aspect |= vk::ImageAspectFlagBits::eStencil;
    }
    return aspect;
}

vk::ImageAspectFlags ToVkAspect(u8 aspect) {
    vk::ImageAspectFlags out{};
    if (aspect & AspectColor) out |= vk::ImageAspectFlagBits::eColor;
    if (aspect & AspectDepth) out |= vk::ImageAspectFlagBits::eDepth;
    if (aspect & AspectStencil) out |= vk::ImageAspectFlagBits::eStencil;
    return out;
}

vk::ShaderStageFlags ToVkStages(u32 mask) {
    vk::ShaderStageFlags out{};
    if (mask & StageVertex) out |= vk::ShaderStageFlagBits::eVertex;
    if (mask & StageHull) out |= vk::ShaderStageFlagBits::eTessellationControl;
    if (mask & StageDomain) out |= vk::ShaderStageFlagBits::eTessellationEvaluation;
    if (mask & StageGeometry) out |= vk::ShaderStageFlagBits::eGeometry;
    if (mask & StagePixel) out |= vk::ShaderStageFlagBits::eFragment;
    if (mask & StageCompute) out |= vk::ShaderStageFlagBits::eCompute;
    return out;
}

vk::ShaderStageFlagBits ToVkStage(ShaderStage stage) {
    switch (stage) {
    case ShaderStage::Vertex: return vk::ShaderStageFlagBits::eVertex;
    case ShaderStage::Hull: return vk::ShaderStageFlagBits::eTessellationControl;
    case ShaderStage::Domain: return vk::ShaderStageFlagBits::eTessellationEvaluation;
    case ShaderStage::Geometry: return vk::ShaderStageFlagBits::eGeometry;
    case ShaderStage::Pixel: return vk::ShaderStageFlagBits::eFragment;
    case ShaderStage::Compute: return vk::ShaderStageFlagBits::eCompute;
    }
    return vk::ShaderStageFlagBits::eVertex;
}

vk::DescriptorType ToVk(BindingType type) {
    switch (type) {
    case BindingType::UniformBuffer: return vk::DescriptorType::eUniformBuffer;
    case BindingType::StorageBuffer: return vk::DescriptorType::eStorageBuffer;
    case BindingType::SampledImage: return vk::DescriptorType::eSampledImage;
    case BindingType::StorageImage: return vk::DescriptorType::eStorageImage;
    case BindingType::Sampler: return vk::DescriptorType::eSampler;
    case BindingType::UniformTexelBuffer: return vk::DescriptorType::eUniformTexelBuffer;
    case BindingType::StorageTexelBuffer: return vk::DescriptorType::eStorageTexelBuffer;
    }
    return vk::DescriptorType::eUniformBuffer;
}

vk::Filter ToVk(Filter filter) {
    return filter == Filter::Linear ? vk::Filter::eLinear : vk::Filter::eNearest;
}
vk::SamplerMipmapMode ToVkMip(Filter filter) {
    return filter == Filter::Linear ? vk::SamplerMipmapMode::eLinear : vk::SamplerMipmapMode::eNearest;
}
vk::SamplerAddressMode ToVk(AddressMode mode) {
    switch (mode) {
    case AddressMode::Repeat: return vk::SamplerAddressMode::eRepeat;
    case AddressMode::MirroredRepeat: return vk::SamplerAddressMode::eMirroredRepeat;
    case AddressMode::ClampToEdge: return vk::SamplerAddressMode::eClampToEdge;
    case AddressMode::ClampToBorder: return vk::SamplerAddressMode::eClampToBorder;
    case AddressMode::MirrorClampToEdge: return vk::SamplerAddressMode::eMirrorClampToEdge;
    }
    return vk::SamplerAddressMode::eRepeat;
}
vk::CompareOp ToVk(CompareOp op) {
    return static_cast<vk::CompareOp>(static_cast<u32>(op)); // same order as VkCompareOp
}
vk::StencilOp ToVk(StencilOp op) {
    return static_cast<vk::StencilOp>(static_cast<u32>(op)); // same order as VkStencilOp
}
vk::BlendFactor ToVk(BlendFactor factor) {
    return static_cast<vk::BlendFactor>(static_cast<u32>(factor)); // same order as VkBlendFactor
}
vk::BlendOp ToVk(BlendOp op) {
    return static_cast<vk::BlendOp>(static_cast<u32>(op)); // same order as VkBlendOp
}
vk::PrimitiveTopology ToVk(Topology topology) {
    switch (topology) {
    case Topology::PointList: return vk::PrimitiveTopology::ePointList;
    case Topology::LineList: return vk::PrimitiveTopology::eLineList;
    case Topology::LineStrip: return vk::PrimitiveTopology::eLineStrip;
    case Topology::TriangleList: return vk::PrimitiveTopology::eTriangleList;
    case Topology::TriangleStrip: return vk::PrimitiveTopology::eTriangleStrip;
    case Topology::TriangleFan: return vk::PrimitiveTopology::eTriangleFan;
    case Topology::PatchList: return vk::PrimitiveTopology::ePatchList;
    }
    return vk::PrimitiveTopology::eTriangleList;
}
vk::ComponentSwizzle ToVk(Swizzle swizzle) {
    switch (swizzle) {
    case Swizzle::Identity: return vk::ComponentSwizzle::eIdentity;
    case Swizzle::Zero: return vk::ComponentSwizzle::eZero;
    case Swizzle::One: return vk::ComponentSwizzle::eOne;
    case Swizzle::R: return vk::ComponentSwizzle::eR;
    case Swizzle::G: return vk::ComponentSwizzle::eG;
    case Swizzle::B: return vk::ComponentSwizzle::eB;
    case Swizzle::A: return vk::ComponentSwizzle::eA;
    }
    return vk::ComponentSwizzle::eIdentity;
}
vk::ImageViewType ToVk(ViewDim dim) {
    switch (dim) {
    case ViewDim::D1: return vk::ImageViewType::e1D;
    case ViewDim::D1Array: return vk::ImageViewType::e1DArray;
    case ViewDim::D2: return vk::ImageViewType::e2D;
    case ViewDim::D2Array: return vk::ImageViewType::e2DArray;
    case ViewDim::D3: return vk::ImageViewType::e3D;
    case ViewDim::Cube: return vk::ImageViewType::eCube;
    case ViewDim::CubeArray: return vk::ImageViewType::eCubeArray;
    }
    return vk::ImageViewType::e2D;
}

// Pipeline stages and memory accesses of a barrier scope.
void ScopeToVk(u32 scope, bool source, vk::PipelineStageFlags2& stages, vk::AccessFlags2& access) {
    using S = vk::PipelineStageFlagBits2;
    using A = vk::AccessFlagBits2;
    if (scope & ScopeDraw) {
        stages |= S::eAllGraphics;
        access |= source ? (A::eShaderWrite | A::eColorAttachmentWrite | A::eDepthStencilAttachmentWrite)
                         : (A::eMemoryRead | A::eMemoryWrite);
    }
    if (scope & ScopeCompute) {
        stages |= S::eComputeShader;
        access |= source ? A::eShaderWrite : (A::eMemoryRead | A::eMemoryWrite);
    }
    if (scope & ScopeTransfer) {
        stages |= S::eAllTransfer;
        access |= source ? A::eTransferWrite : (A::eTransferRead | A::eTransferWrite);
    }
    if (scope & ScopeHost) {
        stages |= S::eHost;
        access |= source ? A::eHostWrite : (A::eHostRead | A::eHostWrite);
    }
    if (!stages) {
        stages = source ? S::eTopOfPipe : S::eBottomOfPipe;
    }
}

class VulkanDevice;

// Objects the GPU may still use are destroyed once the submissions before them have finished.
struct Retired {
    u64 tick;
    std::function<void()> destroy;
};

class VulkanBuffer final : public Buffer {
public:
    VulkanBuffer(VulkanDevice& device, vk::Buffer buffer, VmaAllocation allocation,
                 vk::DeviceMemory memory, u64 size, u64 address, u8* mapped)
        : device{device}, buffer{buffer}, allocation{allocation}, memory{memory}, size{size},
          address{address}, mapped{mapped} {}
    ~VulkanBuffer() override;
    void ReleaseCompleted();
    u64 Size() const override {
        return size;
    }
    u64 GpuAddress() const override {
        return address;
    }
    u8* Mapped() const override {
        return mapped;
    }
    void Invalidate(u64 offset = 0, u64 size = ~0ULL) override;
    u64 NativeHandle() const override {
        return reinterpret_cast<u64>(static_cast<VkBuffer>(buffer));
    }

    VulkanDevice& device;
    vk::Buffer buffer;
    VmaAllocation allocation;
    vk::DeviceMemory memory; // imported memory, when not from VMA
    bool owned = true;       // NAT-107: false for WrapBuffer
    u64 size;
    u64 address;
    u8* mapped;
    // PERF-GTS-362: for a recycled buffer, the allocated size and what it was made for.
    u64 recycle_bytes = 0;
    u32 recycle_usage = 0;
    MemoryKind recycle_memory = MemoryKind::DeviceLocal;
    bool recycle_reserved = false; // PERF-GTS-367: allocated in the upload copy reserve
};

class VulkanImage final : public Image {
public:
    VulkanImage(VulkanDevice& device, const ImageDesc& desc, vk::Image image,
                VmaAllocation allocation)
        : device{device}, desc{desc}, image{image}, allocation{allocation} {
        this->desc.name = {};
    }
    ~VulkanImage() override;
    const ImageDesc& Desc() const override {
        return desc;
    }
    u64 NativeHandle() const override {
        return reinterpret_cast<u64>(static_cast<VkImage>(image));
    }

    VulkanDevice& device;
    ImageDesc desc;
    vk::Image image;
    VmaAllocation allocation;
};

class VulkanImageView final : public ImageView {
public:
    VulkanImageView(VulkanDevice& device, vk::ImageView view) : device{device}, view{view} {}
    ~VulkanImageView() override;
    u64 NativeHandle() const override {
        return reinterpret_cast<u64>(static_cast<VkImageView>(view));
    }
    VulkanDevice& device;
    vk::ImageView view;
};

class VulkanSampler final : public Sampler {
public:
    VulkanSampler(VulkanDevice& device, vk::Sampler sampler) : device{device}, sampler{sampler} {}
    ~VulkanSampler() override;
    u64 NativeHandle() const override {
        return reinterpret_cast<u64>(static_cast<VkSampler>(sampler));
    }
    VulkanDevice& device;
    vk::Sampler sampler;
};

class VulkanPipelineLayout final : public PipelineLayout {
public:
    VulkanPipelineLayout(VulkanDevice& device, vk::DescriptorSetLayout set_layout,
                         vk::PipelineLayout layout, vk::ShaderStageFlags push_stages,
                         bool push_bindings)
        : device{device}, set_layout{set_layout}, layout{layout}, push_stages{push_stages},
          push_bindings{push_bindings} {}
    ~VulkanPipelineLayout() override;
    VulkanDevice& device;
    vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout layout;
    vk::ShaderStageFlags push_stages;
    bool push_bindings; // push descriptors; otherwise a descriptor set per draw
};

class VulkanPipeline final : public Pipeline {
public:
    VulkanPipeline(VulkanDevice& device, vk::Pipeline pipeline, const VulkanPipelineLayout* layout,
                   vk::PipelineBindPoint bind_point)
        : device{device}, pipeline{pipeline}, layout{layout}, bind_point{bind_point} {}
    ~VulkanPipeline() override;
    VulkanDevice& device;
    vk::Pipeline pipeline;
    const VulkanPipelineLayout* layout;
    vk::PipelineBindPoint bind_point;
};

class VulkanFence final : public Fence {
public:
    VulkanFence(vk::Device device, vk::Semaphore semaphore, bool owned = true)
        : device{device}, semaphore{semaphore}, owned{owned} {}
    ~VulkanFence() override {
        if (owned) {
            device.destroySemaphore(semaphore);
        }
    }
    u64 Completed() const override {
        const auto [result, value] = device.getSemaphoreCounterValue(semaphore);
        return result == vk::Result::eSuccess ? value : 0;
    }
    bool Wait(u64 value, u64 timeout_ns) const override {
        const vk::SemaphoreWaitInfo info{
            .semaphoreCount = 1,
            .pSemaphores = &semaphore,
            .pValues = &value,
        };
        return device.waitSemaphores(info, timeout_ns) == vk::Result::eSuccess;
    }
    vk::Device device;
    vk::Semaphore semaphore;
    bool owned;
};

#ifndef NDEBUG
struct GpuListTiming {
    GpuTimingLease lease;
    vk::QueryPool queries;
    vk::Semaphore completion;
    u64 tick{}, sequence{}, command{}, cpu_started_ns{}, cpu_ended_ns{};
    u64 buffer_bytes{}, largest_image{}, largest_source_capacity{}, dispatch_groups{};
    u32 buffer_copies{}, image_uploads{}, image_readbacks{}, dispatches{}, width{}, height{};
};

#endif
struct ThreadPool;

class VulkanCommandList final : public CommandList {
public:
    VulkanCommandList(VulkanDevice& device, ThreadPool* pool, vk::CommandBuffer cmd,
                      CommandListLevel level)
        : device{device}, pool{pool}, cmd{cmd}, level{level} {}

    void Begin() override;
    void End() override;
    void BeginRendering(const RenderingDesc& desc) override;
    void EndRendering() override;
    void SetViewports(std::span<const Viewport> viewports) override;
    void SetScissors(std::span<const Rect> scissors) override;
    void SetBlendConstants(const std::array<float, 4>& constants) override;
    void SetStencilReference(u8 front, u8 back) override;
    void SetStencilMasks(u8 compare_front, u8 compare_back, u8 write_front, u8 write_back) override;
    void SetDepthBias(float constant, float clamp, float slope) override;
    void SetDepthBounds(float min, float max) override;
    void SetLineWidth(float width) override;
    void SetRasterState(const DynamicRasterState& state) override;
    void SetDepthStencilState(const DynamicDepthStencilState& state) override;
    void BindPipeline(const Pipeline* pipeline) override;
    void PushBindings(std::span<const Binding> bindings) override;
    void PushConstants(u32 offset, std::span<const u8> data) override;
    void BindVertexBuffers(u32 first, std::span<const Buffer* const> buffers,
                           std::span<const u64> offsets) override;
    void BindIndexBuffer(const Buffer* buffer, u64 offset, IndexType type) override;
    void Draw(u32 vertices, u32 instances, u32 first_vertex, u32 first_instance) override;
    void DrawIndexed(u32 indices, u32 instances, u32 first_index, s32 vertex_offset,
                     u32 first_instance) override;
    void Dispatch(u32 x, u32 y, u32 z) override;
    void Barrier(u32 wait_for, u32 hold_back, std::source_location where) override;
    void CopyBuffer(const Buffer* src, u64 src_offset, const Buffer* dst, u64 dst_offset,
                    u64 size) override;
    void CopyBufferToImage(const Buffer* src, const Image* dst,
                           std::span<const BufferImageCopy> regions) override;
    void CopyImageToBuffer(const Image* src, const Buffer* dst,
                           std::span<const BufferImageCopy> regions) override;
    void CopyBufferToNativeImage(const Buffer* src, u64 image,
                                 std::span<const BufferImageCopy> regions) override;
    void FillBuffer(const Buffer* dst, u64 offset, u64 size, u32 value) override;
    void ClearColorImage(const Image* image, const std::array<float, 4>& color) override;
    void BeginMarker(std::string_view name) override;
    void EndMarker() override;
    void ExecuteSecondary(std::span<CommandList* const> lists) override;
    u64 NativeHandle() const override {
        if (ring) return 0; // The slot is resolved only on the replay thread.
        return reinterpret_cast<u64>(static_cast<VkCommandBuffer>(cmd));
    }
    const u64* NativeHandleSlot() const override {
        static_assert(sizeof(vk::CommandBuffer) == sizeof(u64));
        return ring ? reinterpret_cast<const u64*>(&cmd) : nullptr;
    }
    Vulkan::CmdBuf C() const { return ring ? Vulkan::CmdBuf{ring, &cmd} : Vulkan::CmdBuf{cmd}; }
    void BeginHere();

    /// Whether the GPU is done with the list (its retire fence reached the value).
    bool Retired() const;

#ifndef NDEBUG
    GpuListTiming* timing = nullptr;
#endif
    VulkanDevice& device;
    ThreadPool* pool;
    vk::CommandBuffer cmd;
    CommandListLevel level;
    // The fence and value that free the list: the device timeline after Queue::Submit, another
    // timeline after MarkExecuted, or nothing (value 0) after ReleaseUnsubmitted.
    std::atomic<const Fence*> retire_fence{nullptr};
    std::atomic<u64> retire_value{~0ULL};
    vk::DescriptorPool descriptor_pool{}; // descriptor sets of layouts too big to push
    /// PERF-GT7-018: the ring a deferred list's commands go into (AcquireDeferredCommandList).
    Vulkan::CommandRing* ring = nullptr;
    const VulkanPipeline* graphics = nullptr;
    const VulkanPipeline* compute = nullptr;
    vk::PipelineBindPoint last_bind = vk::PipelineBindPoint::eGraphics;
};

// Command lists are recorded by one thread at a time, so each thread has its own pool; lists the
// GPU has finished with are reset by that thread when it next asks for one.
struct ThreadPool {
    vk::CommandPool pool;
    std::vector<VulkanCommandList*> free;
    std::vector<VulkanCommandList*> free_secondary;
    std::deque<VulkanCommandList*> used;
    std::vector<std::unique_ptr<VulkanCommandList>> all;
};

class VulkanQueue final : public Queue {
public:
    explicit VulkanQueue(VulkanDevice& device) : device{device} {}
    void Submit(std::span<CommandList* const> lists, std::span<const FenceValue> waits,
                FenceValue signal) override;
    VulkanDevice& device;
};

// The Vulkan objects a device runs on: the renderer's own (shared with the presenter), or ones
// created for tests and tools (owned).
struct VulkanContext {
    vk::Instance instance;
    vk::PhysicalDevice physical_device;
    vk::Device device;
    VmaAllocator allocator = nullptr;
    u32 queue_family = 0;
    vk::Queue queue;
    std::mutex* submit_mutex = nullptr;
    bool external_memory_host = false;
    bool geometry = false;
    bool tessellation = false;
    bool depth_bounds = false;
    bool depth_clip_control = false;
    u32 max_push_descriptors = 32;
    std::function<void()> destroy; // owned objects
};

#ifndef NDEBUG
static bool GpuTimingRequested(const char* value) noexcept {
    return value && value[0] == '1' && value[1] == '\0';
}

#endif
class VulkanDevice final : public Device {
public:
    explicit VulkanDevice(VulkanContext context, bool gpu_timing_enabled);
    ~VulkanDevice() override;

    const DeviceCaps& Caps() const override {
        return caps;
    }
    std::unique_ptr<Buffer> CreateBuffer(const BufferDesc& desc) override;
    void DestroyCompletedBuffer(std::unique_ptr<Buffer> buffer) override;
    std::unique_ptr<Buffer> WrapBuffer(u64 native_handle, u64 size) override {
        auto buffer = std::make_unique<VulkanBuffer>(
            *this, vk::Buffer{reinterpret_cast<VkBuffer>(native_handle)}, VmaAllocation{},
            vk::DeviceMemory{}, size, 0, nullptr);
        buffer->owned = false;
        return buffer;
    }
    std::unique_ptr<Buffer> ImportHostMemory(void* memory, u64 size, u32 usage,
                                             std::string_view name) override;
    std::unique_ptr<Image> CreateImage(const ImageDesc& desc) override;
    std::unique_ptr<ImageView> CreateImageView(const Image* image,
                                               const ImageViewDesc& desc) override;
    std::unique_ptr<Sampler> CreateSampler(const SamplerDesc& desc) override;
    std::unique_ptr<PipelineLayout> CreatePipelineLayout(const PipelineLayoutDesc& desc) override;
    std::unique_ptr<Pipeline> CreateGraphicsPipeline(const GraphicsPipelineDesc& desc) override;
    std::unique_ptr<Pipeline> CreateComputePipeline(const ComputePipelineDesc& desc) override;
    std::unique_ptr<Fence> CreateFence(u64 initial) override;
    std::unique_ptr<Fence> ImportFence(u64 native_handle) override;
    CommandList* AcquireCommandList(CommandListLevel level) override;
    CommandList* AcquireDeferredCommandList(void* command_ring) override;
    std::unique_ptr<CommandList> WrapCommandBuffer(u64 native_cmdbuf) override;
    void ReleaseUnsubmitted(CommandList* list) override;
    void MarkExecuted(CommandList* list, FenceValue retire) override;
    Queue& GraphicsQueue() override {
        return queue;
    }
    void Collect() override;
    void UseExternalTimeline(Fence* fence, std::function<u64()> current) override;
    void RecordPendingImageInit(CommandList& list, std::vector<u64>* inited = nullptr) override;
    bool PendingImageInit() override {
        return init_work.Any(init_mutex, pending_init);
    }
    void RecordPendingImageInitNative(u64 native_cmdbuf, std::vector<std::pair<u64, u64>>* inited) override;
    void KeepInitShadow() override { // FEAT-SGT-079 (S6)
        std::scoped_lock lock{init_mutex};
        init_shadow_on = true;
        pending_numbers.resize(pending_init.size(), 0); // inits queued before: no number
    }
    u64 ImagesMade() override {
        return images_made.load(std::memory_order_acquire);
    }
    bool InitShadowPending() override {
        return init_shadow_any.load(std::memory_order_acquire);
    }
    void TakeInitShadow(std::vector<std::pair<u64, u64>>& out) override {
        std::scoped_lock lock{init_mutex};
        out.swap(init_shadow);
        init_shadow.clear();
        init_shadow_any.store(false, std::memory_order_release);
    }
    std::pair<u64, u64> TakeInitDropCounts() override {
        std::scoped_lock lock{init_mutex};
        return {std::exchange(init_dropped, 0), std::exchange(init_never, 0)};
    }
    /// FEAT-SGT-079: a destroyed image leaves the init queue (its destroy runs once the GPU ran
    /// every list recorded before it was given up, so no list of those still needs its init).
    /// Not at the give-up: with S6 a list's init point may be replayed after it (a resolve
    /// scratch is given up right after its commands are recorded).
    void ForgetPendingInit(vk::Image image);

    /// Destroys GPU objects once the GPU has run the lists recorded so far. Those are submitted
    /// with the next submission at the latest (render jobs record during a frame and the frame is
    /// submitted once), so one more submission is a safe margin.
    /// PERF-GTS-362: recycled buffers the GPU is done with, kept for CreateBuffer.
    struct RecycledBuffer {
        vk::Buffer buffer;
        VmaAllocation allocation;
        u8* mapped;
        u64 address;
        u64 bytes;
        u32 usage;
        MemoryKind memory;
        bool reserved = false; ///< PERF-GTS-367: its memory is in the upload copy reserve
    };
    /// PERF-GTS-367: takes a kept buffer whose memory is in the reserve, to free it for another.
    bool TakeReservedRecycled(RecycledBuffer& out);
    /// Most bytes kept at once: SHADGT_UPLOAD_COPY_POOL_MB, default 512; 0 keeps none. At 256 MB
    /// the pool filled in the first 40 s of Autopolis and copies of new sizes were freed again.
    static u64 RecycleLimit() {
        static const u64 limit = [] {
            const char* env = std::getenv("SHADGT_UPLOAD_COPY_POOL_MB");
            char* end = nullptr;
            const unsigned long long mb = env && *env ? std::strtoull(env, &end, 10) : 512;
            return (end && *end ? 512ULL : std::min<u64>(mb, 4096)) << 20;
        }();
        return limit;
    }
    static constexpr u64 RecycleLargest = 64ULL << 20;   ///< larger buffers are freed as before
    static constexpr u64 RecycleSmallest = 256ULL << 10; ///< smaller ones VMA suballocates cheaply
    /// The size a recycled buffer of `size` bytes is allocated with: rounded up to a quarter of
    /// its power of two (at most a quarter more), so similar sizes share buffers.
    static u64 RecycleBytes(u64 size) {
        const u64 step = (u64{1} << (std::bit_width(size - 1) - 1)) / 4;
        return (size + step - 1) / step * step;
    }
    /// PERF-GTS-364: a VMA pool for recycled upload buffers whose memory is allocated once, up
    /// front (SHADGT_UPLOAD_COPY_RESERVE_MB, default 256, in 128 MB blocks; 0 = none). A copy the
    /// PERF-GTS-362 pool cannot serve yet (a texture seen for the first time) is then placed in
    /// memory that exists, instead of VMA allocating a new 32 MB block on the recorder (6 to 7 ms
    /// each, several in a row when large buildings come into view). It never grows: when full,
    /// buffers are allocated as before. Null when there is none.
    VmaPool UploadReserve(const VkBufferCreateInfo& buffer_ci, const VmaAllocationCreateInfo& alloc_ci);
    std::once_flag upload_reserve_once;
    VmaPool upload_reserve = VK_NULL_HANDLE;
    bool TakeRecycled(u64 bytes, u32 usage, MemoryKind memory, RecycledBuffer& out);
    /// Keeps a buffer the GPU is done with, or destroys it when the pool is full.
    void Recycle(const RecycledBuffer& buffer);
    /// Destroys every kept buffer (memory pressure, shutdown).
    void DropRecycled();
    std::mutex recycle_mutex;
    std::vector<RecycledBuffer> recycled;
    u64 recycled_bytes = 0;
    u64 recycle_reused = 0, recycle_allocated = 0, recycle_allocated_reserved = 0,
        recycle_dropped = 0, recycle_evicted = 0;
    std::chrono::steady_clock::time_point recycle_report{};

    void Retire(std::function<void()>&& destroy) {
        const u64 now = external_current ? external_current()
                                         : submitted.load(std::memory_order_relaxed);
        std::scoped_lock lock{retire_mutex};
        if (hold_retires && retire_mark) { // FEAT-SGT-079 (S3): named by its lists; in mark order
            marked.push_back({retire_mark(), now + 2, std::move(destroy)});
            return;
        }
        if (hold_retires) { // FEAT-SGT-079
            held_new.push_back(std::move(destroy));
            return;
        }
        retired.push_back({now + 2, std::move(destroy)});
    }
    void SetRetireMarks(std::function<u64()> mark) override { // FEAT-SGT-079 (S3)
        std::scoped_lock lock{retire_mutex};
        retire_mark = std::move(mark);
    }
    void ResolveRetireMark(u64 mark, u64 tick) override { // FEAT-SGT-079 (S3)
        std::scoped_lock lock{retire_mutex};
        while (!marked.empty() && marked.front().mark <= mark) {
            retired.push_back({std::max(marked.front().floor, tick), std::move(marked.front().destroy)});
            marked.pop_front();
            ++marked_resolved;
        }
    }
    std::pair<u64, u64> RetireMarkCounts() override { // FEAT-SGT-079 (S3)
        std::scoped_lock lock{retire_mutex};
        return {u64(marked.size()), std::exchange(marked_resolved, 0)};
    }
    void HoldRetires(bool on) override { // FEAT-SGT-079
        {
            std::scoped_lock lock{retire_mutex};
            hold_retires = on;
        }
        if (!on) {
            RotateRetires();
            RotateRetires();
        }
    }
    void RotateRetires() override { // FEAT-SGT-079
        const u64 now = external_current ? external_current()
                                         : submitted.load(std::memory_order_relaxed);
        std::scoped_lock lock{retire_mutex};
        for (auto& destroy : held_old) {
            retired.push_back({now + 2, std::move(destroy)});
        }
        held_old.clear();
        held_old.swap(held_new);
    }
    u64 CompletedTick() const {
        if (external_fence) {
            return external_fence->Completed();
        }
        const auto [result, value] = device.getSemaphoreCounterValue(timeline);
        return result == vk::Result::eSuccess ? value : 0;
    }
    /// Queues the first layout change of a new image (UNDEFINED to GENERAL).
    void InitImageLayout(vk::Image image, vk::ImageAspectFlags aspect);
    /// FEAT-SGT-079 (free25d, HoldInitedImages): the tick each image's first layout change was taken for
    /// (the next handed out, +2 as Retire), under init_mutex; erased where the image is destroyed.
    std::atomic<bool> hold_inited{false};
    std::unordered_map<VkImage, u64> init_taken;
    std::atomic<u64> init_held{0}; ///< destroys put off for it
    void HoldInitedImages(bool on) override {
        hold_inited.store(on, std::memory_order_release);
    }
    u64 TakeInitHeld() override {
        return init_held.exchange(0, std::memory_order_relaxed);
    }
    void NoteInitsTakenLocked(const std::vector<std::pair<vk::Image, vk::ImageAspectFlags>>& images) {
        if (images.empty() || !hold_inited.load(std::memory_order_relaxed)) return;
        const u64 at = (external_current ? external_current() : submitted.load(std::memory_order_relaxed)) + 2;
        for (const auto& [image, aspect] : images) init_taken[static_cast<VkImage>(image)] = at;
    }
    /// The destroy: the tick to wait for still (0: none, or done).
    u64 InitTakenAfter(vk::Image image) {
        if (!hold_inited.load(std::memory_order_acquire)) return 0; // off (and at teardown): no lock taken
        u64 at = 0;
        {
            std::scoped_lock lock{init_mutex};
            const auto it = init_taken.find(static_cast<VkImage>(image));
            if (it == init_taken.end()) return 0;
            at = it->second;
            init_taken.erase(it);
        }
        if (at <= CompletedTick()) return 0;
        init_held.fetch_add(1, std::memory_order_relaxed);
        return at;
    }
    void RetireAt(u64 tick, std::function<void()>&& destroy) {
        std::scoped_lock lock{retire_mutex};
        retired.push_back({tick, std::move(destroy)});
    }
    std::unique_ptr<Image> CreateImageFrom(const VkImageCreateInfo& image_ci, const ImageDesc& desc);
    void RecordImageInit(Vulkan::CmdBuf cmd, std::vector<std::pair<vk::Image, vk::ImageAspectFlags>>& images);

#ifndef NDEBUG
    GpuListTiming* BeginGpuTiming(vk::CommandBuffer cmd);
    void EndGpuTiming(GpuListTiming* timing, vk::CommandBuffer cmd);
    void PublishGpuTiming(GpuListTiming* timing, vk::Semaphore completion, u64 tick);
    void ReadGpuTimings();
    const bool gpu_timing_enabled;
    std::array<GpuListTiming, 64> gpu_timings;
    u32 gpu_timing_count = 0, timestamp_bits = 0;
    float timestamp_period = 0;
    std::atomic<u64> gpu_timing_sequence{}, gpu_timing_completed{}, gpu_timing_skipped{};
    std::atomic<bool> stop_gpu_timings{};
    std::thread gpu_timing_reader;

#endif
    VulkanContext ctx;
    vk::Device device;
    VmaAllocator allocator;
    DeviceCaps caps{};
    VulkanQueue queue{*this};
    vk::Semaphore timeline;           // one tick per submission
    std::unique_ptr<VulkanFence> timeline_fence;
    std::atomic<u64> submitted{0};    // ticks handed out
    std::mutex retire_mutex;
    std::deque<Retired> retired;
    bool hold_retires = false; // FEAT-SGT-079; guarded by retire_mutex, as the two below
    std::vector<std::function<void()>> held_old, held_new;
    /// FEAT-SGT-079 (S3): objects waiting for their list mark (guarded by retire_mutex). Marks
    /// only go up, so the oldest is first; `floor` is the tick the plain rule would give.
    struct Marked {
        u64 mark;
        u64 floor;
        std::function<void()> destroy;
    };
    std::function<u64()> retire_mark;
    std::deque<Marked> marked;
    u64 marked_resolved = 0;
    CompletedResourceWorker completed_resources;
    std::mutex pools_mutex;
    std::unordered_map<std::thread::id, std::unique_ptr<ThreadPool>> pools;
    /// FEAT-SGT-079: deferred lists of command rings other than the first one asked for (a
    /// second record context's ring), one pool each: a ring has one producer, who keeps its
    /// pool's books, and the one command thread replaying every ring makes their command buffers.
    std::unordered_map<const void*, std::unique_ptr<ThreadPool>> deferred_pools;
    const void* first_deferred_ring = nullptr;
    // New images go from UNDEFINED to GENERAL in a command buffer submitted before the next list.
    PendingImageWork init_work;
    std::mutex init_mutex;
    vk::CommandPool init_pool;
    std::deque<std::pair<u64, vk::CommandBuffer>> init_used; // (tick, buffer)
    std::vector<std::pair<vk::Image, vk::ImageAspectFlags>> pending_init;
    /// FEAT-SGT-079 (S6, under init_mutex): each queued init's number (beside pending_init), and
    /// the shadow: (handle, number) of the inits a recorder would have recorded at its next point.
    bool init_shadow_on = false;
    u64 init_number = 0, init_dropped = 0, init_never = 0;
    std::vector<u64> pending_numbers;
    std::vector<std::pair<u64, u64>> init_shadow;
    std::atomic<bool> init_shadow_any{false};
    std::atomic<u64> images_made{0}; ///< FEAT-SGT-079 (S6): InitImageLayout calls
    // Retain a non-owning wrapper for the scheduler's semaphore until this
    // device finishes its timing thread and deferred-resource collection.
    std::unique_ptr<VulkanFence> external_fence_owner;
    Fence* external_fence = nullptr;
    std::function<u64()> external_current;
};

void VulkanBuffer::Invalidate(u64 offset, u64 size) {
    if (allocation) {
        vmaInvalidateAllocation(device.allocator, allocation, offset,
                                size == ~0ULL ? VK_WHOLE_SIZE : size);
    }
}

void VulkanBuffer::ReleaseCompleted() {
    if (!owned) {
        return;
    }
    if (recycle_bytes) {
        device.Recycle({buffer, allocation, mapped, address, recycle_bytes, recycle_usage,
                        recycle_memory, recycle_reserved}); // PERF-GTS-362
    } else if (allocation) {
        Native::DeadHandles::Site site{"rhi ReleaseCompleted (its GPU work done)"}; // FEAT-SGT-079 (free14)
        Native::DeadHandles::Note(static_cast<VkBuffer>(buffer)); // PERF-GTS-375
        vmaDestroyBuffer(device.allocator, static_cast<VkBuffer>(buffer), allocation);
    } else {
        Native::DeadHandles::Site site{"rhi ReleaseCompleted (its GPU work done)"}; // FEAT-SGT-079 (free14)
        Native::DeadHandles::Note(static_cast<VkBuffer>(buffer)); // PERF-GTS-375
        device.device.destroyBuffer(buffer);
        device.device.freeMemory(memory);
    }
    owned = false;
}

void VulkanDevice::DestroyCompletedBuffer(std::unique_ptr<Buffer> buffer) {
    if (buffer) {
        static_cast<VulkanBuffer&>(*buffer).ReleaseCompleted();
    }
}

VulkanBuffer::~VulkanBuffer() {
    if (!owned) {
        return; // NAT-107: wrapped
    }
    if (recycle_bytes) {
        // PERF-GTS-362: kept for the next upload copy once the GPU is done with it.
        device.Retire([owner = &device, kept = VulkanDevice::RecycledBuffer{
                           buffer, allocation, mapped, address, recycle_bytes, recycle_usage,
                           recycle_memory, recycle_reserved}] { owner->Recycle(kept); });
        return;
    }
    device.Retire([dev = device.device, alloc = device.allocator, buffer = buffer,
                   allocation = allocation, memory = memory] {
#ifndef NDEBUG
        const auto destroy_start = std::chrono::steady_clock::now();
#endif
#ifndef NDEBUG
        VmaAllocationInfo allocation_info{};
#endif
        Native::DeadHandles::Site site{"rhi buffer retired (deferred to the GPU tick of its release)"}; // FEAT-SGT-079 (free14)
        if (allocation) {
#ifndef NDEBUG
            vmaGetAllocationInfo(alloc, allocation, &allocation_info);
#endif
            Native::DeadHandles::Note(static_cast<VkBuffer>(buffer)); // PERF-GTS-375
            vmaDestroyBuffer(alloc, static_cast<VkBuffer>(buffer), allocation);
        } else {
            Native::DeadHandles::Note(static_cast<VkBuffer>(buffer)); // PERF-GTS-375
            dev.destroyBuffer(buffer);
            dev.freeMemory(memory);
        }
#ifndef NDEBUG

        TraceResourceChurn("destroy", "buffer", reinterpret_cast<u64>(static_cast<VkBuffer>(buffer)),
                           allocation_info.size, destroy_start);
#endif
    });
}
VulkanImage::~VulkanImage() {
    auto destroy_now = [dev = &device, alloc = device.allocator, image = image, allocation = allocation] {
        // FEAT-SGT-079: an image never inited is not left queued for a dead (or reused) handle.
        dev->ForgetPendingInit(image);
        Native::DeadHandles::Note(static_cast<VkImage>(image)); // FEAT-SGT-079 (free25d): the handle check's dead set
#ifndef NDEBUG
        const auto destroy_start = std::chrono::steady_clock::now();
#endif
#ifndef NDEBUG
        VmaAllocationInfo allocation_info{};
        vmaGetAllocationInfo(alloc, allocation, &allocation_info);
#endif
        vmaDestroyImage(alloc, static_cast<VkImage>(image), allocation);
#ifndef NDEBUG

        TraceResourceChurn("destroy", "image", reinterpret_cast<u64>(static_cast<VkImage>(image)),
                           allocation_info.size, destroy_start);
#endif
    };
    // FEAT-SGT-079 (free25d): a list replayed after the give-up may have taken its first layout change (S6:
    // an init point takes every init queued); it goes once that list's submit can be done.
    device.Retire([dev = &device, image = image, destroy_now]() mutable {
        if (const u64 at = dev->InitTakenAfter(image); at != 0) {
            dev->RetireAt(at, std::move(destroy_now));
            return;
        }
        destroy_now();
    });
}
VulkanImageView::~VulkanImageView() {
    device.Retire([dev = device.device, view = view] {
        Native::DeadHandles::Note(static_cast<VkImageView>(view)); // PERF-GTS-375
        dev.destroyImageView(view);
    });
}
VulkanSampler::~VulkanSampler() {
    device.Retire([dev = device.device, sampler = sampler] {
        Native::DeadHandles::Note(static_cast<VkSampler>(sampler)); // PERF-GTS-375
        dev.destroySampler(sampler);
    });
}
VulkanPipelineLayout::~VulkanPipelineLayout() {
    device.Retire([dev = device.device, set_layout = set_layout, layout = layout] {
        dev.destroyPipelineLayout(layout);
        dev.destroyDescriptorSetLayout(set_layout);
    });
}
VulkanPipeline::~VulkanPipeline() {
    device.Retire([dev = device.device, pipeline = pipeline] { dev.destroyPipeline(pipeline); });
}

VulkanDevice::VulkanDevice(VulkanContext context, bool timing_enabled)
    :
#ifndef NDEBUG
      gpu_timing_enabled{timing_enabled},
#endif
      ctx{std::move(context)}, device{ctx.device}, allocator{ctx.allocator},
      completed_resources{[] {
          Common::SetCurrentThreadName("shadGT:ResourceCleanup");
          Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
#ifdef _WIN32
          SetThreadPriorityBoost(GetCurrentThread(), TRUE);
#endif
      }} {
    caps.backend = BackendKind::Vulkan;
    caps.import_host_memory = ctx.external_memory_host;
    caps.geometry_shaders = ctx.geometry;
    caps.tessellation = ctx.tessellation;
    caps.depth_bounds = ctx.depth_bounds;
    caps.depth_clip_control = ctx.depth_clip_control;
    const auto properties = ctx.physical_device.getProperties2<
        vk::PhysicalDeviceProperties2, vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>();
    caps.max_push_constant_bytes =
        properties.get<vk::PhysicalDeviceProperties2>().properties.limits.maxPushConstantsSize;
    caps.host_import_alignment =
        properties.get<vk::PhysicalDeviceExternalMemoryHostPropertiesEXT>()
            .minImportedHostPointerAlignment;
    caps.max_push_bindings = ctx.max_push_descriptors;
    caps.dynamic_raster_depth_stencil = true; // Vulkan 1.3 core dynamic state
    caps.secondary_lists = true;

    const vk::SemaphoreTypeCreateInfo timeline_info{
        .semaphoreType = vk::SemaphoreType::eTimeline,
        .initialValue = 0,
    };
    const auto [result, semaphore] =
        device.createSemaphore(vk::SemaphoreCreateInfo{.pNext = &timeline_info});
    ASSERT_MSG(result == vk::Result::eSuccess, "NAT-011: timeline semaphore failed");
    timeline = semaphore;
    timeline_fence = std::make_unique<VulkanFence>(device, semaphore, false);

    const auto [pool_result, pool] = device.createCommandPool(vk::CommandPoolCreateInfo{
        .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
        .queueFamilyIndex = ctx.queue_family,
    });
    ASSERT_MSG(pool_result == vk::Result::eSuccess, "NAT-011: command pool failed");
    init_pool = pool;
#ifndef NDEBUG
    if (gpu_timing_enabled) {
        const auto queues = ctx.physical_device.getQueueFamilyProperties();
        timestamp_bits = ctx.queue_family < queues.size() ? queues[ctx.queue_family].timestampValidBits : 0;
        timestamp_period = properties.get<vk::PhysicalDeviceProperties2>().properties.limits.timestampPeriod;
    }
    if (gpu_timing_enabled && timestamp_bits != 0 && timestamp_period > 0) {
        for (auto& sample : gpu_timings) {
            const auto [query_result, queries] = device.createQueryPool(
                vk::QueryPoolCreateInfo{.queryType = vk::QueryType::eTimestamp, .queryCount = 2});
            if (query_result != vk::Result::eSuccess) break;
            sample.queries = queries;
            ++gpu_timing_count;
        }
    }
    if (gpu_timing_count != 0) {
        gpu_timing_reader = std::thread([this] { ReadGpuTimings(); });
    }
#endif

}

VulkanDevice::~VulkanDevice() {
#ifndef NDEBUG
    if (gpu_timing_reader.joinable()) {
        stop_gpu_timings.store(true, std::memory_order_release);
        gpu_timing_reader.join();
    }
#endif
    std::ignore = device.waitIdle();
    hold_inited.store(false, std::memory_order_release); // FEAT-SGT-079 (free25d): idle; no destroy is put off now
    Collect();
    completed_resources.DrainAndStop();
    for (auto& retired_object : retired) {
        retired_object.destroy();
    }
    for (auto* held : {&held_old, &held_new}) { // FEAT-SGT-079
        for (auto& destroy : *held) destroy();
    }
    for (auto& object : marked) object.destroy(); // FEAT-SGT-079 (S3): the GPU is idle
    DropRecycled(); // PERF-GTS-362: after the retired buffers above returned to the pool
    if (upload_reserve) { // PERF-GTS-364: only once nothing is left in it
        VmaStatistics stats{};
        vmaGetPoolStatistics(allocator, upload_reserve, &stats);
        if (stats.allocationCount == 0) vmaDestroyPool(allocator, upload_reserve);
    }
    for (auto& [id, pool] : pools) {
        for (auto& list : pool->all) {
            if (list->descriptor_pool) {
                device.destroyDescriptorPool(list->descriptor_pool);
            }
        }
        device.destroyCommandPool(pool->pool);
    }
    for (auto& [ring, pool] : deferred_pools) { // FEAT-SGT-079
        for (auto& list : pool->all) {
            if (list->descriptor_pool) {
                device.destroyDescriptorPool(list->descriptor_pool);
            }
        }
        device.destroyCommandPool(pool->pool);
    }
#ifndef NDEBUG
    for (u32 i = 0; i < gpu_timing_count; ++i) device.destroyQueryPool(gpu_timings[i].queries);
#endif
    device.destroyCommandPool(init_pool);
    device.destroySemaphore(timeline);
    if (ctx.destroy) {
        ctx.destroy();
    }
}

#ifndef NDEBUG
namespace {
u64 GpuTimingCpuNow() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}
GpuListTiming* VulkanDevice::BeginGpuTiming(vk::CommandBuffer cmd) {
    for (u32 i = 0; i < gpu_timing_count; ++i) {
        auto& sample = gpu_timings[i];
        if (!sample.lease.TryBegin()) continue;
        sample.sequence = gpu_timing_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
        sample.command = reinterpret_cast<u64>(static_cast<VkCommandBuffer>(cmd));
        sample.cpu_started_ns = GpuTimingCpuNow();
        sample.buffer_bytes = sample.largest_image = sample.largest_source_capacity = 0;
        sample.dispatch_groups = 0;
        sample.buffer_copies = sample.image_uploads = sample.image_readbacks = sample.dispatches = 0;
        sample.width = sample.height = 0;
        cmd.resetQueryPool(sample.queries, 0, 2);
        cmd.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, sample.queries, 0);
        return &sample;
    }
    gpu_timing_skipped.fetch_add(1, std::memory_order_relaxed);
    return nullptr; // Exhausted diagnostics must never delay recording.
}
void VulkanDevice::EndGpuTiming(GpuListTiming* sample, vk::CommandBuffer cmd) {
    if (!sample) return;
    cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, sample->queries, 1);
    sample->cpu_ended_ns = GpuTimingCpuNow();
    sample->lease.End();
}
void VulkanDevice::PublishGpuTiming(GpuListTiming* sample, vk::Semaphore completion, u64 tick) {
    if (!sample) return;
    sample->completion = completion;
    sample->tick = tick;
    sample->lease.Publish(); // Only after submission/MarkExecuted supplies its real fence.
}
void VulkanDevice::ReadGpuTimings() {
    Common::SetCurrentThreadName("shadGT:GpuTimingReader");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    auto next_report = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!stop_gpu_timings.load(std::memory_order_acquire)) {
        std::array<vk::Semaphore, 64> seen{};
        std::array<u64, 64> counters{};
        u32 seen_count = 0;
        for (u32 i = 0; i < gpu_timing_count; ++i) {
            auto& sample = gpu_timings[i];
            if (!sample.lease.IsPending()) continue;
            u32 index = 0;
            while (index < seen_count && seen[index] != sample.completion) ++index;
            if (index == seen_count) {
                const auto [counter_result, value] = device.getSemaphoreCounterValue(sample.completion);
                if (counter_result != vk::Result::eSuccess) continue;
                seen[index] = sample.completion; counters[index] = value; ++seen_count;
            }
            if (!sample.lease.Readable(counters[index], sample.tick)) continue;
            // Availability from an old generation can remain set until the GPU
            // executes resetQueryPool. The real completion fence above is mandatory.
            std::array<u64, 4> result{};
            const VkResult query_result = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetQueryPoolResults(
                static_cast<VkDevice>(device), static_cast<VkQueryPool>(sample.queries), 0, 2,
                sizeof(result), result.data(), 2 * sizeof(u64),
                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            if (query_result != VK_SUCCESS || result[1] == 0 || result[3] == 0) continue;
            const double gpu_ms = double(GpuTimestampDelta(result[0], result[2], timestamp_bits)) *
                                  timestamp_period / 1e6;
            const double cpu_ms = double(sample.cpu_ended_ns - sample.cpu_started_ns) / 1e6;
            const double age_ms = double(GpuTimingCpuNow() - sample.cpu_ended_ns) / 1e6;
            if (gpu_ms >= 2.0) {
                LOG_WARNING(Render_Vulkan,
                    "GPU-LIST: id={} cmd={:#x} tick={} gpu-span={:.3f}ms cpu-record={:.3f}ms read-age={:.3f}ms "
                    "rhi-buffer-copies={} bytes={} image-uploads={} readbacks={} dispatches={} groups={} "
                    "largest-image={:#x} {}x{} source-capacity={}",
                    sample.sequence, sample.command, sample.tick, gpu_ms, cpu_ms, age_ms,
                    sample.buffer_copies, sample.buffer_bytes, sample.image_uploads, sample.image_readbacks,
                    sample.dispatches, sample.dispatch_groups, sample.largest_image,
                    sample.width, sample.height, sample.largest_source_capacity);
            }
            gpu_timing_completed.fetch_add(1, std::memory_order_relaxed);
            sample.lease.Release(); // No reset/reuse until the old results have been read.
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_report) {
            LOG_INFO(Render_Vulkan, "GPU-LIST: coverage {} started, {} completed, {} skipped; {} bounded query pairs",
                gpu_timing_sequence.load(), gpu_timing_completed.load(), gpu_timing_skipped.load(), gpu_timing_count);
            next_report = now + std::chrono::seconds(10);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
}

#endif

// FIX-SGT-140 (RyGT #103): which heap ran out. The failure lines named no heap: a 4 GB video
// memory setting did not stop it, and upload memory prefers video memory the CPU can write,
// which without Resizable BAR is a heap of about 256 MB of its own. Each heap's size and kind,
// what this renderer's allocator holds there, and the driver's use and budget for the process
// (VK_EXT_memory_budget, when the GPU has it), the first 8 failures.
static void LogHeapsOnFailure(VmaAllocator allocator, const char* what, u64 size, const char* unit) {
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) >= 8) return;
    const VkPhysicalDeviceMemoryProperties* props = nullptr;
    vmaGetMemoryProperties(allocator, &props);
    if (!props) return;
    std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> ours{};
    vmaGetHeapBudgets(allocator, ours.data());
    VmaAllocatorInfo info{};
    vmaGetAllocatorInfo(allocator, &info);
    const vk::PhysicalDevice physical{info.physicalDevice};
    bool has_budget = false;
    if (auto [result, extensions] = physical.enumerateDeviceExtensionProperties();
        result == vk::Result::eSuccess) {
        for (const auto& extension : extensions) {
            has_budget |= std::string_view{extension.extensionName.data()} ==
                          VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
        }
    }
    vk::PhysicalDeviceMemoryBudgetPropertiesEXT driver{};
    vk::PhysicalDeviceMemoryProperties2 props2{.pNext = has_budget ? &driver : nullptr};
    if (has_budget) physical.getMemoryProperties2(&props2);
    std::string heaps;
    for (u32 i = 0; i < props->memoryHeapCount; ++i) {
        bool host_visible = false;
        for (u32 t = 0; t < props->memoryTypeCount; ++t) {
            host_visible |= props->memoryTypes[t].heapIndex == i &&
                            (props->memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        }
        heaps += fmt::format("{}heap {}: {} MB{}{}, renderer holds {} MB", i ? "; " : "", i,
                             props->memoryHeaps[i].size >> 20,
                             (props->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? " video" : " system",
                             host_visible ? " CPU-visible" : "", ours[i].statistics.blockBytes >> 20);
        if (has_budget) {
            heaps += fmt::format(", process uses {} MB of a {} MB budget", driver.heapUsage[i] >> 20,
                                 driver.heapBudget[i] >> 20);
        }
    }
    LOG_WARNING(Render_Vulkan, "FIX-SGT-140: {} of {} {} failed; {}", what, size, unit, heaps);
}

std::unique_ptr<Buffer> VulkanDevice::CreateBuffer(const BufferDesc& asked) {
    // FEAT-SGT-082 (bindless): a shader reads any storage or uniform buffer by its address.
    BufferDesc desc = asked;
    if (Common::BindlessOn() && (desc.usage & (BufferUsageStorage | BufferUsageUniform))) {
        desc.usage |= BufferUsageDeviceAddress;
    }
#ifndef NDEBUG
    const auto allocation_start = std::chrono::steady_clock::now();
#endif
    vk::BufferUsageFlags usage{};
    if (desc.usage & BufferUsageVertex) usage |= vk::BufferUsageFlagBits::eVertexBuffer;
    if (desc.usage & BufferUsageIndex) usage |= vk::BufferUsageFlagBits::eIndexBuffer;
    if (desc.usage & BufferUsageUniform) usage |= vk::BufferUsageFlagBits::eUniformBuffer;
    if (desc.usage & BufferUsageStorage) usage |= vk::BufferUsageFlagBits::eStorageBuffer;
    if (desc.usage & BufferUsageTexel) {
        usage |= vk::BufferUsageFlagBits::eUniformTexelBuffer |
                 vk::BufferUsageFlagBits::eStorageTexelBuffer;
    }
    if (desc.usage & BufferUsageIndirect) usage |= vk::BufferUsageFlagBits::eIndirectBuffer;
    if (desc.usage & BufferUsageTransferSrc) usage |= vk::BufferUsageFlagBits::eTransferSrc;
    if (desc.usage & BufferUsageTransferDst) usage |= vk::BufferUsageFlagBits::eTransferDst;
    if (desc.usage & BufferUsageDeviceAddress) {
        usage |= vk::BufferUsageFlagBits::eShaderDeviceAddress;
    }
    if (desc.usage & BufferUsageConditionalRendering) {
        usage |= vk::BufferUsageFlagBits::eConditionalRenderingEXT; // FIX-SGT-314
    }
    // PERF-GTS-362: a recycled buffer reuses a kept one of its size class, or is allocated at
    // that size so the next one can.
    const u64 recycle_bytes = desc.recycle && RecycleLimit() != 0 && desc.size >= RecycleSmallest &&
                                      desc.size <= RecycleLargest
                                  ? RecycleBytes(desc.size)
                                  : 0;
    if (recycle_bytes) {
        if (RecycledBuffer kept{}; TakeRecycled(recycle_bytes, desc.usage, desc.memory, kept)) {
            auto reused = std::make_unique<VulkanBuffer>(*this, kept.buffer, kept.allocation,
                                                         vk::DeviceMemory{}, desc.size,
                                                         kept.address, kept.mapped);
            reused->recycle_bytes = kept.bytes;
            reused->recycle_usage = kept.usage;
            reused->recycle_memory = kept.memory;
            reused->recycle_reserved = kept.reserved;
            return reused;
        }
    }
    const VkBufferCreateInfo buffer_ci = static_cast<VkBufferCreateInfo>(vk::BufferCreateInfo{
        .size = recycle_bytes ? recycle_bytes : desc.size,
        .usage = usage,
    });
    VmaAllocationCreateInfo alloc_ci{};
    switch (desc.memory) {
    case MemoryKind::DeviceLocal:
        // FIX-SGT-291 (VRAM-SHARED-001): on a unified-memory GPU the device-local heaps are a
        // small carve-out, so GPU-only buffers come from the shared heap like everything else.
        alloc_ci.usage = Vulkan::GpuMemoryIsShared() ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST
                                                     : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        break;
    case MemoryKind::Upload: {
        // PERF-GTS-457 (SHADGT_NATIVE_UPLOAD_VRAM=1): upload memory in video memory the CPU can
        // write (Resizable BAR), falling back to system memory when there is none left. Shaders
        // read snapshots from upload memory: GT Sport's tessellated car bodies read their hull
        // shader data there every draw, and over PCIe each read waited (~16 us a draw). A shared
        // memory heap is system memory the GPU reads directly (FIX-SGT-291), so there is no PCIe
        // to save and uploads stay there.
        static const bool vram = [] {
            const char* env = std::getenv("SHADGT_NATIVE_UPLOAD_VRAM");
            return !env || !*env || env[0] == '1'; // PERF-GTS-407: on unless set to something else
        }();
        alloc_ci.usage = vram && !Vulkan::GpuMemoryIsShared() ? VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE
                                                             : VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        alloc_ci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                         VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        break;
    }
    case MemoryKind::Readback:
        alloc_ci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        alloc_ci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
        break;
    }
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    struct AllocationResult {
      VkResult result;
    };
    // PERF-GTS-364: recycled upload buffers go into the reserved memory first.
    const VmaPool reserve =
        recycle_bytes && desc.memory == MemoryKind::Upload ? UploadReserve(buffer_ci, alloc_ci) : VK_NULL_HANDLE;
    bool from_reserve = false;
    const auto result = Common::AllocateWithPressureRetry(
        [&] {
          buffer = VK_NULL_HANDLE;
          allocation = nullptr;
          if (reserve) {
              VmaAllocationCreateInfo reserved_ci = alloc_ci;
              reserved_ci.pool = reserve;
              // PERF-GTS-367: the reserve filled with idle kept copies of other sizes (the pool
              // keeps up to 512 MB, the reserve is 256), so a copy of a new size was allocated
              // on the recorder after all: 59 and 63 ms at the start of an Autopolis race, 7 to
              // 8 ms later. When it is full, idle kept copies in it are freed (inside the reserve:
              // no vkFreeMemory) until the new one fits.
              for (u32 evicted = 0;; ++evicted) {
                  if (vmaCreateBuffer(allocator, &buffer_ci, &reserved_ci, &buffer, &allocation,
                                      &info) == VK_SUCCESS) {
                      from_reserve = true;
                      return AllocationResult{VK_SUCCESS};
                  }
                  buffer = VK_NULL_HANDLE;
                  allocation = nullptr;
                  RecycledBuffer idle{};
                  if (evicted == 16 || !TakeReservedRecycled(idle)) break;
                  Native::DeadHandles::Site site{"rhi reserve trim (an idle kept copy)"}; // FEAT-SGT-079 (free14)
                  Native::DeadHandles::Note(static_cast<VkBuffer>(idle.buffer)); // PERF-GTS-375
                  vmaDestroyBuffer(allocator, static_cast<VkBuffer>(idle.buffer), idle.allocation);
              }
              // Still no room (or unsuitable): allocate as before.
          }
          return AllocationResult{vmaCreateBuffer(
              allocator, &buffer_ci, &alloc_ci, &buffer, &allocation, &info)};
        },
        [&] {
          Collect();
          DropRecycled(); // PERF-GTS-362
          const auto reclaimed = Vulkan::TrimEmptyVmaBlocks(allocator);
          g_device_memory_pressure.store(true, std::memory_order_relaxed); // VRAM-PRESSURE-001
          LOG_WARNING(Render_Vulkan,
                      "Native buffer allocation pressure: {} bytes, {} "
                      "empty-block bytes reclaimed; retrying once",
                      desc.size, reclaimed);
        },
        VK_ERROR_OUT_OF_DEVICE_MEMORY);
    if (result.result != VK_SUCCESS) {
      LOG_ERROR(Render_Vulkan, "Native buffer allocation failed: {} bytes, {}",
                desc.size, vk::to_string(vk::Result{result.result}));
      LogHeapsOnFailure(allocator, desc.memory == MemoryKind::Upload ? "upload buffer"
                                   : desc.memory == MemoryKind::Readback ? "readback buffer"
                                                                         : "video memory buffer",
                        desc.size, "bytes");
      return nullptr;
    }
#ifndef NDEBUG

    TraceResourceChurn("allocate", "buffer", reinterpret_cast<u64>(buffer), info.size,
                       allocation_start, desc.name);
#endif
    Native::DeadHandles::Born(buffer); // FEAT-SGT-079 (free13): the handle check's dead set
    u64 address = 0;
    if (desc.usage & BufferUsageDeviceAddress) {
        address = device.getBufferAddress(vk::BufferDeviceAddressInfo{.buffer = buffer});
    }
    auto made = std::make_unique<VulkanBuffer>(*this, buffer, allocation, vk::DeviceMemory{},
                                               desc.size, address,
                                               static_cast<u8*>(info.pMappedData));
    if (recycle_bytes) {
        made->recycle_bytes = recycle_bytes;
        made->recycle_usage = desc.usage;
        made->recycle_memory = desc.memory;
        made->recycle_reserved = from_reserve;
        std::scoped_lock lock{recycle_mutex};
        ++recycle_allocated;
        recycle_allocated_reserved += from_reserve;
    }
    return made;
}

VmaPool VulkanDevice::UploadReserve(const VkBufferCreateInfo& buffer_ci,
                                    const VmaAllocationCreateInfo& alloc_ci) {
    std::call_once(upload_reserve_once, [&] {
        constexpr u64 BlockBytes = 128ULL << 20;
        const char* env = std::getenv("SHADGT_UPLOAD_COPY_RESERVE_MB");
        char* end = nullptr;
        u64 mb = env && *env ? std::strtoull(env, &end, 10) : 256;
        if (end && *end) mb = 256;
        mb = std::min<u64>(mb, 4096);
        if (mb == 0) return;
        const u64 blocks = ((mb << 20) + BlockBytes - 1) / BlockBytes;
        u32 type = 0;
        if (vmaFindMemoryTypeIndexForBufferInfo(allocator, &buffer_ci, &alloc_ci, &type) != VK_SUCCESS) {
            LOG_WARNING(Render_Vulkan, "PERF-GTS-364: no memory type for the upload copy reserve");
            return;
        }
        VmaPoolCreateInfo pool_ci{};
        pool_ci.memoryTypeIndex = type;
        pool_ci.blockSize = BlockBytes;
        pool_ci.minBlockCount = static_cast<size_t>(blocks);
        pool_ci.maxBlockCount = static_cast<size_t>(blocks);
        const auto start = std::chrono::steady_clock::now();
        if (vmaCreatePool(allocator, &pool_ci, &upload_reserve) != VK_SUCCESS) {
            upload_reserve = VK_NULL_HANDLE;
            LOG_WARNING(Render_Vulkan, "PERF-GTS-364: could not reserve {} MB for upload copies", mb);
            return;
        }
        LOG_INFO(Render_Vulkan, "PERF-GTS-364: reserved {} MB for upload copies in memory type {} ({} ms)",
                 blocks * (BlockBytes >> 20), type,
                 std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    });
    return upload_reserve;
}

bool VulkanDevice::TakeReservedRecycled(RecycledBuffer& out) {
    std::scoped_lock lock{recycle_mutex};
    for (auto it = recycled.begin(); it != recycled.end(); ++it) {
        if (it->reserved) {
            out = *it;
            recycled_bytes -= it->bytes;
            recycled.erase(it); // keeps the rest in the order they came back: oldest first
            ++recycle_evicted;
            return true;
        }
    }
    return false;
}

bool VulkanDevice::TakeRecycled(u64 bytes, u32 usage, MemoryKind memory, RecycledBuffer& out) {
    std::scoped_lock lock{recycle_mutex};
    for (auto it = recycled.begin(); it != recycled.end(); ++it) {
        if (it->bytes == bytes && it->usage == usage && it->memory == memory) {
            out = *it;
            recycled_bytes -= it->bytes;
            *it = recycled.back();
            recycled.pop_back();
            ++recycle_reused;
            return true;
        }
    }
    return false;
}

void VulkanDevice::Recycle(const RecycledBuffer& buffer) {
    bool keep = false;
    {
        std::scoped_lock lock{recycle_mutex};
        if (recycled_bytes + buffer.bytes <= RecycleLimit()) {
            recycled.push_back(buffer);
            recycled_bytes += buffer.bytes;
            keep = true;
        } else {
            ++recycle_dropped;
        }
        if (const auto now = std::chrono::steady_clock::now(); now >= recycle_report) {
            if (recycle_report != std::chrono::steady_clock::time_point{} &&
                recycle_reused + recycle_allocated != 0) {
                LOG_INFO(Render_Vulkan,
                         "PERF-GTS-362 (10 s): upload copies {} reused, {} allocated ({} in the "
                         "reserve), {} freed (pool full), {} freed for room in the reserve "
                         "(PERF-GTS-367); {} kept ({} MB)",
                         recycle_reused, recycle_allocated, recycle_allocated_reserved,
                         recycle_dropped, recycle_evicted, recycled.size(), recycled_bytes >> 20);
            }
            recycle_reused = recycle_allocated = recycle_allocated_reserved = recycle_dropped =
                recycle_evicted = 0;
            recycle_report = now + std::chrono::seconds{10};
        }
    }
    if (!keep) {
        Native::DeadHandles::Site site{"rhi Recycle (upload copy pool full)"}; // FEAT-SGT-079 (free14)
        Native::DeadHandles::Note(static_cast<VkBuffer>(buffer.buffer)); // PERF-GTS-375
        vmaDestroyBuffer(allocator, static_cast<VkBuffer>(buffer.buffer), buffer.allocation);
    }
}

void VulkanDevice::DropRecycled() {
    std::vector<RecycledBuffer> dropped;
    {
        std::scoped_lock lock{recycle_mutex};
        dropped.swap(recycled);
        recycled_bytes = 0;
    }
    for (const auto& buffer : dropped) {
        Native::DeadHandles::Site site{"rhi DropRecycled"}; // FEAT-SGT-079 (free14)
        Native::DeadHandles::Note(static_cast<VkBuffer>(buffer.buffer)); // PERF-GTS-375
        vmaDestroyBuffer(allocator, static_cast<VkBuffer>(buffer.buffer), buffer.allocation);
    }
}

std::unique_ptr<Buffer> VulkanDevice::ImportHostMemory(void* memory, u64 size, u32 usage,
                                                       std::string_view name) {
    if (!caps.import_host_memory) {
        return nullptr;
    }
    const auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    VkMemoryHostPointerPropertiesEXT pointer_properties{
        VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (d.vkGetMemoryHostPointerPropertiesEXT(device,
                                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                              memory, &pointer_properties) != VK_SUCCESS ||
        pointer_properties.memoryTypeBits == 0) {
        return nullptr;
    }
    VkMemoryAllocateFlagsInfo flags_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr,
                                         VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkImportMemoryHostPointerInfoEXT import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            &flags_info,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            memory};
    u32 memory_type_index = static_cast<u32>(std::countr_zero(pointer_properties.memoryTypeBits));
    // FIX-188: Intel Arc (#65) imports into cached host memory.
    const bool intel = ctx.physical_device.getProperties().vendorID == 0x8086;
    const auto mem_props = ctx.physical_device.getMemoryProperties();
    for (u32 i = 0; intel && i < mem_props.memoryTypeCount; ++i) {
        if ((pointer_properties.memoryTypeBits & (1u << i)) &&
            (mem_props.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eHostCached)) {
            memory_type_index = i;
            break;
        }
    }
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import, size,
                                  memory_type_index};
    VkDeviceMemory device_memory{};
    if (d.vkAllocateMemory(device, &allocate, nullptr, &device_memory) != VK_SUCCESS) {
        return nullptr;
    }
    VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                              nullptr,
                                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &external};
    buffer_info.size = size;
    buffer_info.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                        VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                        VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    if (usage & BufferUsageTexel) {
        buffer_info.usage |= VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                             VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    }
    VkBuffer buffer{};
    if (d.vkCreateBuffer(device, &buffer_info, nullptr, &buffer) != VK_SUCCESS ||
        d.vkBindBufferMemory(device, buffer, device_memory, 0) != VK_SUCCESS) {
        if (buffer) {
            d.vkDestroyBuffer(device, buffer, nullptr);
        }
        d.vkFreeMemory(device, device_memory, nullptr);
        return nullptr;
    }
    Native::DeadHandles::Born(buffer); // FEAT-SGT-079 (free13)
    const u64 address = device.getBufferAddress(vk::BufferDeviceAddressInfo{.buffer = buffer});
    return std::make_unique<VulkanBuffer>(*this, buffer, VmaAllocation{}, device_memory, size,
                                          address, static_cast<u8*>(memory));
}

void VulkanDevice::InitImageLayout(vk::Image image, vk::ImageAspectFlags aspect) {
    std::scoped_lock lock{init_mutex};
    pending_init.emplace_back(image, aspect);
    images_made.fetch_add(1, std::memory_order_release); // FEAT-SGT-079 (S6)
    if (init_shadow_on) { // FEAT-SGT-079 (S6)
        pending_numbers.push_back(++init_number);
        init_shadow.emplace_back(reinterpret_cast<u64>(static_cast<VkImage>(image)), init_number);
        init_shadow_any.store(true, std::memory_order_release);
    }
    init_work.Publish(true);
}

void VulkanDevice::ForgetPendingInit(vk::Image image) {
    std::scoped_lock lock{init_mutex};
    for (size_t i = 0; i < pending_init.size(); ++i) {
        if (pending_init[i].first != image) {
            continue;
        }
        pending_init.erase(pending_init.begin() + i);
        ++init_dropped;
        if (i < pending_numbers.size()) {
            const u64 number = pending_numbers[i];
            pending_numbers.erase(pending_numbers.begin() + i);
            if (std::ranges::none_of(init_shadow, [&](const auto& e) { return e.second == number; })) {
                ++init_never; // S6: a recorder would have recorded it, and no list did
            }
        }
        break;
    }
    const u64 handle = reinterpret_cast<u64>(static_cast<VkImage>(image));
    std::erase_if(init_shadow, [&](const auto& e) { return e.first == handle; });
    if (pending_init.empty()) init_work.Publish(false);
}

void VulkanDevice::RecordImageInit(Vulkan::CmdBuf cmd,
                                   std::vector<std::pair<vk::Image, vk::ImageAspectFlags>>& images) {
    std::vector<vk::ImageMemoryBarrier2> barriers;
    barriers.reserve(images.size());
    for (const auto& [image, aspect] : images) {
        barriers.push_back({
            .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = aspect,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        });
    }
    if (!barriers.empty()) {
        cmd.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = static_cast<u32>(barriers.size()),
            .pImageMemoryBarriers = barriers.data(),
        });
    }
    images.clear();
}

void VulkanDevice::RecordPendingImageInit(CommandList& list, std::vector<u64>* inited) {
    std::vector<std::pair<vk::Image, vk::ImageAspectFlags>> images;
    {
        std::scoped_lock lock{init_mutex};
        images.swap(pending_init);
        pending_numbers.clear(); // FEAT-SGT-079 (S6)
        init_work.Publish(false);
        NoteInitsTakenLocked(images); // FEAT-SGT-079 (free25d)
    }
    if (inited) { // FEAT-SGT-079 (S5)
        for (const auto& [image, aspect] : images) inited->push_back(reinterpret_cast<u64>(static_cast<VkImage>(image)));
    }
    RecordImageInit(static_cast<VulkanCommandList&>(list).C(), images);
}

void VulkanDevice::RecordPendingImageInitNative(u64 native_cmdbuf, std::vector<std::pair<u64, u64>>* inited) {
    std::vector<std::pair<vk::Image, vk::ImageAspectFlags>> images;
    std::vector<u64> numbers;
    {
        std::scoped_lock lock{init_mutex};
        images.swap(pending_init);
        numbers.swap(pending_numbers);
        init_work.Publish(false);
        NoteInitsTakenLocked(images); // FEAT-SGT-079 (free25d)
    }
    if (inited) { // FEAT-SGT-079 (S6)
        for (size_t i = 0; i < images.size(); ++i) {
            inited->emplace_back(reinterpret_cast<u64>(static_cast<VkImage>(images[i].first)),
                                 i < numbers.size() ? numbers[i] : 0);
        }
    }
    RecordImageInit(Vulkan::CmdBuf{vk::CommandBuffer{reinterpret_cast<VkCommandBuffer>(native_cmdbuf)}}, images);
}

void VulkanDevice::UseExternalTimeline(Fence* fence, std::function<u64()> current) {
    // The caller's wrapper may die before this device. The scheduler owns the
    // underlying semaphore and outlives the renderer/device.
    auto* vulkan_fence = static_cast<VulkanFence*>(fence);
    external_fence_owner = vulkan_fence
        ? std::make_unique<VulkanFence>(device, vulkan_fence->semaphore, false)
        : nullptr;
    external_fence = external_fence_owner.get();
    external_current = std::move(current);
}

std::unique_ptr<Image> VulkanDevice::CreateImage(const ImageDesc& desc) {
    const vk::Format format = ToVk(desc.format);
    vk::ImageUsageFlags usage{};
    if (desc.usage & ImageUsageSampled) usage |= vk::ImageUsageFlagBits::eSampled;
    if (desc.usage & ImageUsageStorage) usage |= vk::ImageUsageFlagBits::eStorage;
    if (desc.usage & ImageUsageColorTarget) usage |= vk::ImageUsageFlagBits::eColorAttachment;
    if (desc.usage & ImageUsageDepthTarget) usage |= vk::ImageUsageFlagBits::eDepthStencilAttachment;
    if (desc.usage & ImageUsageTransferSrc) usage |= vk::ImageUsageFlagBits::eTransferSrc;
    if (desc.usage & ImageUsageTransferDst) usage |= vk::ImageUsageFlagBits::eTransferDst;
    vk::ImageCreateFlags flags{};
    if (desc.usage & ImageUsageCube) flags |= vk::ImageCreateFlagBits::eCubeCompatible;
    if (desc.usage & ImageUsageMutableFormat) {
        flags |= vk::ImageCreateFlagBits::eMutableFormat | vk::ImageCreateFlagBits::eExtendedUsage;
    }
    if (desc.dim == ImageDim::D3) flags |= vk::ImageCreateFlagBits::e2DArrayCompatible;
    const VkImageCreateInfo image_ci = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
        .flags = flags,
        .imageType = desc.dim == ImageDim::D1   ? vk::ImageType::e1D
                     : desc.dim == ImageDim::D3 ? vk::ImageType::e3D
                                                : vk::ImageType::e2D,
        .format = format,
        .extent{desc.width, desc.height, desc.dim == ImageDim::D3 ? desc.depth : 1},
        .mipLevels = desc.mips,
        .arrayLayers = desc.dim == ImageDim::D3 ? 1 : desc.layers,
        .samples = static_cast<vk::SampleCountFlagBits>(desc.samples),
        .tiling = vk::ImageTiling::eOptimal,
        .usage = usage,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    // An image the device can't make with this format and usage is refused here, so the caller
    // can ask again with less usage (the driver may not reject it itself).
    VkImageFormatProperties limits{};
    if (VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceImageFormatProperties(
            ctx.physical_device, image_ci.format, image_ci.imageType, image_ci.tiling,
            image_ci.usage, image_ci.flags, &limits) != VK_SUCCESS ||
        limits.maxMipLevels < desc.mips || limits.maxArrayLayers < image_ci.arrayLayers ||
        !(limits.sampleCounts & image_ci.samples)) {
        return nullptr;
    }
    return CreateImageFrom(image_ci, desc);
}

std::unique_ptr<Image> VulkanDevice::CreateImageFrom(const VkImageCreateInfo& image_ci,
                                                    const ImageDesc& desc) {
#ifndef NDEBUG
    const auto allocation_start = std::chrono::steady_clock::now();
#endif
    // FIX-SGT-291 (VRAM-SHARED-001): on a unified-memory GPU the device-local heaps are a small
    // carve-out; textures come from the shared heap instead of filling it. Depth buffers and pure
    // colour targets stay in the carve-out, the GPU's fast path on an APU.
    const bool depth_target =
        (image_ci.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
    const bool pure_target = (image_ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0 &&
                             (image_ci.usage & VK_IMAGE_USAGE_SAMPLED_BIT) == 0;
    VmaAllocationCreateInfo alloc_ci{
        .usage = Vulkan::GpuMemoryIsShared() && !depth_target && !pure_target
                     ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST
                     : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    alloc_ci.pool = Vulkan::SmallImageAllocationPool(allocator, image_ci, alloc_ci);
    VkImage image{};
    VmaAllocation allocation{};
    struct AllocationResult {
      VkResult result;
    };
    const auto result = Common::AllocateWithPressureRetry(
        [&] {
          image = VK_NULL_HANDLE;
          allocation = nullptr;
          VkResult status = vmaCreateImage(
              allocator, &image_ci, &alloc_ci, &image, &allocation, nullptr);
          if (status != VK_SUCCESS && alloc_ci.pool) {
            alloc_ci.pool = VK_NULL_HANDLE;
            status = vmaCreateImage(
                allocator, &image_ci, &alloc_ci, &image, &allocation, nullptr);
          }
          return AllocationResult{status};
        },
        [&] {
          Collect();
          DropRecycled(); // PERF-GTS-362
          const auto reclaimed = Vulkan::TrimEmptyVmaBlocks(allocator);
          g_device_memory_pressure.store(true, std::memory_order_relaxed); // VRAM-PRESSURE-001
          LOG_WARNING(Render_Vulkan,
                      "Native image allocation pressure: {}x{}, {} empty-block "
                      "bytes reclaimed; retrying once",
                      desc.width, desc.height, reclaimed);
        },
        VK_ERROR_OUT_OF_DEVICE_MEMORY);
    if (result.result != VK_SUCCESS) {
      LOG_ERROR(Render_Vulkan, "Native image allocation failed: {}x{}, {}",
                desc.width, desc.height,
                vk::to_string(vk::Result{result.result}));
      LogHeapsOnFailure(allocator, "image", u64(desc.width) * desc.height, "pixels");
      return nullptr;
    }
    Native::DeadHandles::Born(image); // FEAT-SGT-079 (free25d): an image handle may be one destroyed before
#ifndef NDEBUG
    VmaAllocationInfo allocation_info{};
    vmaGetAllocationInfo(allocator, allocation, &allocation_info);
#endif
#ifndef NDEBUG

    TraceResourceChurn("allocate", "image", reinterpret_cast<u64>(image), allocation_info.size,
                       allocation_start, desc.name);
#endif
    InitImageLayout(image, AspectOf(static_cast<vk::Format>(image_ci.format)));
    return std::make_unique<VulkanImage>(*this, desc, image, allocation);
}

std::unique_ptr<ImageView> VulkanDevice::CreateImageView(const Image* image,
                                                         const ImageViewDesc& desc) {
    const auto* vulkan_image = static_cast<const VulkanImage*>(image);
    const Format format = desc.format == Format::Undefined ? vulkan_image->desc.format : desc.format;
    const vk::ImageViewUsageCreateInfo usage_info{
        .usage = desc.storage ? vk::ImageUsageFlagBits::eStorage : vk::ImageUsageFlagBits::eSampled,
    };
    const bool limit_usage = (vulkan_image->desc.usage & ImageUsageMutableFormat) != 0;
    const auto [result, view] = device.createImageView(vk::ImageViewCreateInfo{
        .pNext = limit_usage ? &usage_info : nullptr,
        .image = vulkan_image->image,
        .viewType = ToVk(desc.dim),
        .format = ToVk(format),
        .components{ToVk(desc.swizzle[0]), ToVk(desc.swizzle[1]), ToVk(desc.swizzle[2]),
                    ToVk(desc.swizzle[3])},
        .subresourceRange{
            .aspectMask = ToVkAspect(desc.aspect),
            .baseMipLevel = desc.base_mip,
            .levelCount = desc.mips,
            .baseArrayLayer = desc.base_layer,
            .layerCount = desc.layers,
        },
    });
    if (result != vk::Result::eSuccess) {
        return nullptr;
    }
    Native::DeadHandles::Born(static_cast<VkImageView>(view)); // FEAT-SGT-079 (free13)
    return std::make_unique<VulkanImageView>(*this, view);
}

std::unique_ptr<Sampler> VulkanDevice::CreateSampler(const SamplerDesc& desc) {
    const vk::BorderColor border = desc.border == BorderColor::OpaqueBlack
                                       ? vk::BorderColor::eFloatOpaqueBlack
                                   : desc.border == BorderColor::OpaqueWhite
                                       ? vk::BorderColor::eFloatOpaqueWhite
                                       : vk::BorderColor::eFloatTransparentBlack;
    const auto [result, sampler] = device.createSampler(vk::SamplerCreateInfo{
        .magFilter = ToVk(desc.mag_filter),
        .minFilter = ToVk(desc.min_filter),
        .mipmapMode = ToVkMip(desc.mip_filter),
        .addressModeU = ToVk(desc.address[0]),
        .addressModeV = ToVk(desc.address[1]),
        .addressModeW = ToVk(desc.address[2]),
        .mipLodBias = desc.mip_lod_bias,
        .anisotropyEnable = desc.max_anisotropy > 1.0f,
        .maxAnisotropy = desc.max_anisotropy,
        .compareEnable = desc.compare,
        .compareOp = ToVk(desc.compare_op),
        .minLod = desc.min_lod,
        .maxLod = desc.max_lod,
        .borderColor = border,
    });
    if (result != vk::Result::eSuccess) {
        return nullptr;
    }
    return std::make_unique<VulkanSampler>(*this, sampler);
}

std::unique_ptr<PipelineLayout> VulkanDevice::CreatePipelineLayout(const PipelineLayoutDesc& desc) {
    std::vector<vk::DescriptorSetLayoutBinding> bindings;
    bindings.reserve(desc.bindings.size());
    for (const BindingSlot& slot : desc.bindings) {
        bindings.push_back({
            .binding = slot.slot,
            .descriptorType = ToVk(slot.type),
            .descriptorCount = 1,
            .stageFlags = ToVkStages(slot.stages),
        });
    }
    const bool push_bindings = bindings.size() <= caps.max_push_bindings;
    const auto [set_result, set_layout] =
        device.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .flags = push_bindings ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                                   : vk::DescriptorSetLayoutCreateFlagBits{},
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
    if (set_result != vk::Result::eSuccess) {
        return nullptr;
    }
    const vk::ShaderStageFlags push_stages = ToVkStages(desc.push_constant_stages);
    const vk::PushConstantRange push_range{
        .stageFlags = push_stages,
        .offset = 0,
        .size = desc.push_constant_bytes,
    };
    const auto [layout_result, layout] = device.createPipelineLayout(vk::PipelineLayoutCreateInfo{
        .setLayoutCount = 1,
        .pSetLayouts = &set_layout,
        .pushConstantRangeCount = desc.push_constant_bytes ? 1u : 0u,
        .pPushConstantRanges = &push_range,
    });
    if (layout_result != vk::Result::eSuccess) {
        device.destroyDescriptorSetLayout(set_layout);
        return nullptr;
    }
    return std::make_unique<VulkanPipelineLayout>(*this, set_layout, layout, push_stages,
                                                  push_bindings);
}

std::unique_ptr<Pipeline> VulkanDevice::CreateGraphicsPipeline(const GraphicsPipelineDesc& desc) {
    const auto* layout = static_cast<const VulkanPipelineLayout*>(desc.layout);
    std::vector<vk::ShaderModule> modules;
    std::vector<vk::PipelineShaderStageCreateInfo> stages;
    std::vector<std::string> entries;
    entries.reserve(desc.shaders.size());
    std::vector<std::vector<vk::SpecializationMapEntry>> spec_entries(desc.shaders.size());
    std::vector<vk::SpecializationInfo> spec_infos(desc.shaders.size());
    const auto destroy_modules = [&] {
        for (const vk::ShaderModule module : modules) {
            device.destroyShaderModule(module);
        }
    };
    for (const ShaderCode& code : desc.shaders) {
        const auto [result, module] = device.createShaderModule(vk::ShaderModuleCreateInfo{
            .codeSize = code.spirv.size_bytes(),
            .pCode = code.spirv.data(),
        });
        if (result != vk::Result::eSuccess) {
            destroy_modules();
            return nullptr;
        }
        modules.push_back(module);
        entries.emplace_back(code.entry);
        const size_t index = stages.size();
        for (u32 i = 0; i < code.constants.size(); ++i) {
            spec_entries[index].push_back({
                .constantID = code.constants[i].id,
                .offset = static_cast<u32>(i * sizeof(SpecConstant) + offsetof(SpecConstant, value)),
                .size = sizeof(u32),
            });
        }
        spec_infos[index] = {
            .mapEntryCount = static_cast<u32>(spec_entries[index].size()),
            .pMapEntries = spec_entries[index].data(),
            .dataSize = code.constants.size_bytes(),
            .pData = code.constants.data(),
        };
        stages.push_back({
            .stage = ToVkStage(code.stage),
            .module = module,
            .pName = entries.back().c_str(),
            .pSpecializationInfo = code.constants.empty() ? nullptr : &spec_infos[index],
        });
    }
    std::vector<vk::VertexInputBindingDescription> vertex_bindings;
    std::vector<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    for (const VertexBinding& binding : desc.vertex_bindings) {
        vertex_bindings.push_back({
            .binding = binding.binding,
            .stride = binding.stride,
            .inputRate = binding.per_instance ? vk::VertexInputRate::eInstance
                                              : vk::VertexInputRate::eVertex,
        });
        if (binding.per_instance && binding.divisor != 1) {
            divisors.push_back({.binding = binding.binding, .divisor = binding.divisor});
        }
    }
    std::vector<vk::VertexInputAttributeDescription> attributes;
    for (const VertexAttribute& attribute : desc.vertex_attributes) {
        attributes.push_back({
            .location = attribute.location,
            .binding = attribute.binding,
            .format = ToVk(attribute.format),
            .offset = attribute.offset,
        });
    }
    const vk::PipelineVertexInputDivisorStateCreateInfoEXT divisor_info{
        .vertexBindingDivisorCount = static_cast<u32>(divisors.size()),
        .pVertexBindingDivisors = divisors.data(),
    };
    const vk::PipelineVertexInputStateCreateInfo vertex_input{
        .pNext = divisors.empty() ? nullptr : &divisor_info,
        .vertexBindingDescriptionCount = static_cast<u32>(vertex_bindings.size()),
        .pVertexBindingDescriptions = vertex_bindings.data(),
        .vertexAttributeDescriptionCount = static_cast<u32>(attributes.size()),
        .pVertexAttributeDescriptions = attributes.data(),
    };
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = ToVk(desc.topology),
        .primitiveRestartEnable = desc.primitive_restart,
    };
    const vk::PipelineTessellationStateCreateInfo tessellation{
        .patchControlPoints = desc.patch_control_points,
    };
    const vk::PipelineViewportStateCreateInfo viewport{
        .viewportCount = 1,
        .scissorCount = 1,
    };
    const vk::PipelineRasterizationDepthClipStateCreateInfoEXT depth_clip{
        .depthClipEnable = desc.depth_clip,
    };
    const vk::PipelineRasterizationStateCreateInfo raster{
        .pNext = &depth_clip,
        .depthClampEnable = desc.depth_clamp,
        .rasterizerDiscardEnable = desc.rasterizer_discard,
        .polygonMode = desc.fill == FillMode::Wireframe ? vk::PolygonMode::eLine
                       : desc.fill == FillMode::Point   ? vk::PolygonMode::ePoint
                                                        : vk::PolygonMode::eFill,
        .cullMode = static_cast<vk::CullModeFlagBits>(static_cast<u32>(desc.cull)),
        .frontFace = desc.front_counter_clockwise ? vk::FrontFace::eCounterClockwise
                                                  : vk::FrontFace::eClockwise,
        .depthBiasEnable = desc.depth_bias,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo multisample{
        .rasterizationSamples = static_cast<vk::SampleCountFlagBits>(desc.samples),
        .alphaToCoverageEnable = desc.alpha_to_coverage,
    };
    const auto stencil = [](const StencilFace& face) {
        return vk::StencilOpState{
            .failOp = ToVk(face.fail),
            .passOp = ToVk(face.pass),
            .depthFailOp = ToVk(face.depth_fail),
            .compareOp = ToVk(face.compare),
        };
    };
    const vk::PipelineDepthStencilStateCreateInfo depth_stencil{
        .depthTestEnable = desc.depth_test,
        .depthWriteEnable = desc.depth_write,
        .depthCompareOp = ToVk(desc.depth_compare),
        .depthBoundsTestEnable = desc.depth_bounds_test,
        .stencilTestEnable = desc.stencil_test,
        .front = stencil(desc.stencil_front),
        .back = stencil(desc.stencil_back),
    };
    std::array<vk::PipelineColorBlendAttachmentState, kMaxColorTargets> blend{};
    std::array<vk::Format, kMaxColorTargets> color_formats{};
    for (u32 i = 0; i < desc.color_count; ++i) {
        const BlendTarget& target = desc.blend[i];
        blend[i] = {
            .blendEnable = target.enable,
            .srcColorBlendFactor = ToVk(target.src_color),
            .dstColorBlendFactor = ToVk(target.dst_color),
            .colorBlendOp = ToVk(target.color_op),
            .srcAlphaBlendFactor = ToVk(target.src_alpha),
            .dstAlphaBlendFactor = ToVk(target.dst_alpha),
            .alphaBlendOp = ToVk(target.alpha_op),
            .colorWriteMask = static_cast<vk::ColorComponentFlagBits>(target.write_mask),
        };
        color_formats[i] = ToVk(desc.color_formats[i]);
    }
    const vk::PipelineColorBlendStateCreateInfo color_blend{
        .logicOpEnable = desc.logic_op_enable,
        .logicOp = static_cast<vk::LogicOp>(desc.logic_op),
        .attachmentCount = desc.color_count,
        .pAttachments = blend.data(),
    };
    std::vector<vk::DynamicState> dynamic_states{
        vk::DynamicState::eViewport,          vk::DynamicState::eScissor,
        vk::DynamicState::eBlendConstants,    vk::DynamicState::eStencilReference,
        vk::DynamicState::eStencilCompareMask, vk::DynamicState::eStencilWriteMask,
        vk::DynamicState::eDepthBias,         vk::DynamicState::eDepthBounds,
        vk::DynamicState::eLineWidth,
    };
    if (desc.dynamic_raster_depth_stencil) {
        dynamic_states.insert(dynamic_states.end(), {
            vk::DynamicState::eCullMode,           vk::DynamicState::eFrontFace,
            vk::DynamicState::eDepthBiasEnable,    vk::DynamicState::ePrimitiveRestartEnable,
            vk::DynamicState::eRasterizerDiscardEnable, vk::DynamicState::eDepthTestEnable,
            vk::DynamicState::eDepthWriteEnable,   vk::DynamicState::eDepthCompareOp,
            vk::DynamicState::eDepthBoundsTestEnable, vk::DynamicState::eStencilTestEnable,
            vk::DynamicState::eStencilOp,
        });
    }
    const vk::PipelineDynamicStateCreateInfo dynamic{
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };
    const vk::PipelineRenderingCreateInfo rendering{
        .colorAttachmentCount = desc.color_count,
        .pColorAttachmentFormats = color_formats.data(),
        .depthAttachmentFormat = ToVk(desc.depth_format),
        .stencilAttachmentFormat = ToVk(desc.stencil_format),
    };
    const auto [result, pipeline] = device.createGraphicsPipeline(
        {}, vk::GraphicsPipelineCreateInfo{
                .pNext = &rendering,
                .stageCount = static_cast<u32>(stages.size()),
                .pStages = stages.data(),
                .pVertexInputState = &vertex_input,
                .pInputAssemblyState = &input_assembly,
                .pTessellationState = desc.patch_control_points ? &tessellation : nullptr,
                .pViewportState = &viewport,
                .pRasterizationState = &raster,
                .pMultisampleState = &multisample,
                .pDepthStencilState = &depth_stencil,
                .pColorBlendState = &color_blend,
                .pDynamicState = &dynamic,
                .layout = layout->layout,
            });
    destroy_modules();
    if (result != vk::Result::eSuccess) {
        return nullptr;
    }
    return std::make_unique<VulkanPipeline>(*this, pipeline, layout,
                                            vk::PipelineBindPoint::eGraphics);
}

std::unique_ptr<Pipeline> VulkanDevice::CreateComputePipeline(const ComputePipelineDesc& desc) {
    const auto* layout = static_cast<const VulkanPipelineLayout*>(desc.layout);
    const auto [module_result, module] = device.createShaderModule(vk::ShaderModuleCreateInfo{
        .codeSize = desc.shader.spirv.size_bytes(),
        .pCode = desc.shader.spirv.data(),
    });
    if (module_result != vk::Result::eSuccess) {
        return nullptr;
    }
    const std::string entry{desc.shader.entry};
    std::vector<vk::SpecializationMapEntry> spec_entries;
    for (u32 i = 0; i < desc.shader.constants.size(); ++i) {
        spec_entries.push_back({
            .constantID = desc.shader.constants[i].id,
            .offset = static_cast<u32>(i * sizeof(SpecConstant) + offsetof(SpecConstant, value)),
            .size = sizeof(u32),
        });
    }
    const vk::SpecializationInfo spec_info{
        .mapEntryCount = static_cast<u32>(spec_entries.size()),
        .pMapEntries = spec_entries.data(),
        .dataSize = desc.shader.constants.size_bytes(),
        .pData = desc.shader.constants.data(),
    };
    const auto [result, pipeline] = device.createComputePipeline(
        {}, vk::ComputePipelineCreateInfo{
                .stage{
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = module,
                    .pName = entry.c_str(),
                    .pSpecializationInfo = spec_entries.empty() ? nullptr : &spec_info,
                },
                .layout = layout->layout,
            });
    device.destroyShaderModule(module);
    if (result != vk::Result::eSuccess) {
        return nullptr;
    }
    return std::make_unique<VulkanPipeline>(*this, pipeline, layout,
                                            vk::PipelineBindPoint::eCompute);
}

std::unique_ptr<Fence> VulkanDevice::CreateFence(u64 initial) {
    const vk::SemaphoreTypeCreateInfo timeline_info{
        .semaphoreType = vk::SemaphoreType::eTimeline,
        .initialValue = initial,
    };
    const auto [result, semaphore] =
        device.createSemaphore(vk::SemaphoreCreateInfo{.pNext = &timeline_info});
    if (result != vk::Result::eSuccess) {
        return nullptr;
    }
    return std::make_unique<VulkanFence>(device, semaphore);
}

std::unique_ptr<Fence> VulkanDevice::ImportFence(u64 native_handle) {
    return std::make_unique<VulkanFence>(
        device, vk::Semaphore{reinterpret_cast<VkSemaphore>(native_handle)}, false);
}

bool VulkanCommandList::Retired() const {
    const u64 value = retire_value.load(std::memory_order_acquire);
    if (value == 0) {
        return true; // released without being submitted
    }
    const Fence* fence = retire_fence.load(std::memory_order_acquire);
    return fence && fence->Completed() >= value;
}

CommandList* VulkanDevice::AcquireCommandList(CommandListLevel level) {
    ThreadPool* pool;
    {
        std::scoped_lock lock{pools_mutex};
        auto& slot = pools[std::this_thread::get_id()];
        if (!slot) {
            slot = std::make_unique<ThreadPool>();
            const auto [result, command_pool] = device.createCommandPool(vk::CommandPoolCreateInfo{
                .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
                .queueFamilyIndex = ctx.queue_family,
            });
            ASSERT_MSG(result == vk::Result::eSuccess, "NAT-011: command pool failed");
            slot->pool = command_pool;
        }
        pool = slot.get();
    }
    auto& free = level == CommandListLevel::Secondary ? pool->free_secondary : pool->free;
    // Reclaim only on demand. Draining up to 64 lists here queried the driver and
    // reset buffers/pools in a burst even when a reusable list already existed.
    // Keep FIFO completion checks and the scan cap for mixed primary/secondary pools.
    for (size_t scanned = 0; free.empty() && !pool->used.empty() && scanned < 64; ++scanned) {
        VulkanCommandList* list = pool->used.front();
        if (!list->Retired()) {
            break;
        }
        pool->used.pop_front();
        std::ignore = list->cmd.reset();
        if (list->descriptor_pool) {
            std::ignore = device.resetDescriptorPool(list->descriptor_pool);
        }
        (list->level == CommandListLevel::Secondary ? pool->free_secondary : pool->free)
            .push_back(list);
    }
    VulkanCommandList* list;
    if (!free.empty()) {
        list = free.back();
        free.pop_back();
    } else {
        const auto [result, buffers] = device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
            .commandPool = pool->pool,
            .level = level == CommandListLevel::Secondary ? vk::CommandBufferLevel::eSecondary
                                                          : vk::CommandBufferLevel::ePrimary,
            .commandBufferCount = 1,
        });
        ASSERT_MSG(result == vk::Result::eSuccess, "NAT-011: command buffer failed");
        pool->all.push_back(std::make_unique<VulkanCommandList>(*this, pool, buffers[0], level));
#ifndef NDEBUG
        diagnostic_command_lists_created.fetch_add(1, std::memory_order_relaxed);
#endif
        list = pool->all.back().get();
    }
    list->retire_fence.store(nullptr, std::memory_order_relaxed);
    list->retire_value.store(~0ULL, std::memory_order_relaxed);
    pool->used.push_back(list);
    return list;
}

CommandList* VulkanDevice::AcquireDeferredCommandList(void* command_ring) {
#ifndef NDEBUG
    // The existing timing collector owns recorder-thread counters and raw command buffers.
    // Retain that diagnostic path until it can be synchronized across ring replay.
    if (gpu_timing_enabled) return nullptr;
#endif
    // PERF-GT7-018: these lists' pool (under no thread's id) is used only by the thread that
    // replays the ring, which makes, resets, records and ends its command buffers; the caller
    // keeps the books (which lists are free) and resets their descriptor pools, which it uses.
    ThreadPool* pool;
    {
        std::scoped_lock lock{pools_mutex};
        // FEAT-SGT-079: the first ring keeps the pool it always had; another ring gets its own.
        if (!first_deferred_ring) first_deferred_ring = command_ring;
        auto& slot = command_ring == first_deferred_ring ? pools[std::thread::id{}]
                                                         : deferred_pools[command_ring];
        if (!slot) {
            slot = std::make_unique<ThreadPool>();
            const auto [result, command_pool] = device.createCommandPool(vk::CommandPoolCreateInfo{
                .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
                .queueFamilyIndex = ctx.queue_family,
            });
            ASSERT_MSG(result == vk::Result::eSuccess, "NAT-011: command pool failed");
            slot->pool = command_pool;
        }
        pool = slot.get();
    }
    for (size_t scanned = 0; !pool->used.empty() && scanned < 64; ++scanned) {
        VulkanCommandList* list = pool->used.front();
        if (!list->Retired()) {
            break;
        }
        pool->used.pop_front();
        if (list->descriptor_pool) {
            std::ignore = device.resetDescriptorPool(list->descriptor_pool);
        }
        pool->free_secondary.push_back(list);
    }
    VulkanCommandList* list;
    if (!pool->free_secondary.empty()) {
        list = pool->free_secondary.back();
        pool->free_secondary.pop_back();
    } else {
        // Its command buffer is made by its first Begin, where the ring is replayed.
        pool->all.push_back(std::make_unique<VulkanCommandList>(*this, pool, vk::CommandBuffer{},
                                                                CommandListLevel::Secondary));
        list = pool->all.back().get();
    }
    list->ring = static_cast<Vulkan::CommandRing*>(command_ring);
    list->retire_fence.store(nullptr, std::memory_order_relaxed);
    list->retire_value.store(~0ULL, std::memory_order_relaxed);
    pool->used.push_back(list);
    return list;
}

std::unique_ptr<CommandList> VulkanDevice::WrapCommandBuffer(u64 native_cmdbuf) {
    vk::CommandBuffer cmdbuf{reinterpret_cast<VkCommandBuffer>(native_cmdbuf)};
    return std::make_unique<VulkanCommandList>(*this, nullptr, cmdbuf, CommandListLevel::Primary);
}

void VulkanDevice::ReleaseUnsubmitted(CommandList* list) {
    if (!list) return;
    auto* vk_list = static_cast<VulkanCommandList*>(list);
    if (vk_list->ring) {
        // Do not recycle the slot until every already-recorded operation consumed it.
        vk_list->ring->Record<Vulkan::CmdTarget::Slot>(0, [vk_list](Vulkan::CommandRing::Extra&) {
            return [vk_list](vk::CommandBuffer) {
                vk_list->retire_value.store(0, std::memory_order_release);
            };
        });
        return;
    }
#ifndef NDEBUG
    if (vk_list->timing) vk_list->timing->lease.Cancel();
    vk_list->timing = nullptr;
#endif
    vk_list->retire_value.store(0, std::memory_order_release);
}

void VulkanDevice::MarkExecuted(CommandList* list, FenceValue retire) {
    if (!list) return;
    auto* vulkan_list = static_cast<VulkanCommandList*>(list);
    vulkan_list->retire_fence.store(retire.fence, std::memory_order_relaxed);
#ifndef NDEBUG
    PublishGpuTiming(vulkan_list->timing, static_cast<const VulkanFence*>(retire.fence)->semaphore, retire.value);
    vulkan_list->timing = nullptr;
#endif
    // Publish retirement only after every coordinator access to this list ends.
    vulkan_list->retire_value.store(retire.value, std::memory_order_release);
}

void VulkanDevice::Collect() {
#ifndef NDEBUG
    // Sample ownership independently of whether deferred destruction is pending.
    // VMA allocation bytes exclude the driver's own descriptor/command storage.
    static std::atomic<s64> next_report_ms{};
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    auto next = next_report_ms.load(std::memory_order_relaxed);
    if (now_ms >= next && next_report_ms.compare_exchange_strong(
            next, now_ms + 10000, std::memory_order_relaxed)) {
        size_t pending;
        u64 oldest;
        {
            std::scoped_lock lock{retire_mutex};
            pending = retired.size();
            oldest = retired.empty() ? 0 : retired.front().tick;
        }
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        const auto budget_query_start = std::chrono::steady_clock::now();
        vmaGetHeapBudgets(allocator, budgets);
        const auto properties = ctx.physical_device.getMemoryProperties();
        const auto budget_query_end = std::chrono::steady_clock::now();
        if (budget_query_end - budget_query_start >= std::chrono::milliseconds{1}) {
            LOG_WARNING(Render_Vulkan, "BUDGET-QUERY: Native ownership {:.3f} ms",
                        std::chrono::duration<double, std::milli>(
                            budget_query_end - budget_query_start).count());
        }
        for (u32 heap = 0; heap < properties.memoryHeapCount; ++heap) {
            const auto& budget = budgets[heap];
            LOG_INFO(Render_Vulkan,
                     "VRAM-OWNERS: heap={} device_local={} allocations={} allocation_bytes={} "
                     "blocks={} block_bytes={} usage={} budget={} retired={} oldest_tick={} "
                     "completed_tick={} command_lists_created={}",
                     heap, bool(properties.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal),
                     budget.statistics.allocationCount, budget.statistics.allocationBytes,
                     budget.statistics.blockCount, budget.statistics.blockBytes,
                     budget.usage, budget.budget, pending, oldest, CompletedTick(),
                     diagnostic_command_lists_created.load(std::memory_order_relaxed));
        }
    }
#endif
    {
        std::scoped_lock lock{retire_mutex};
        if (retired.empty()) {
            return;
        }
    }
#ifndef NDEBUG
    const auto start = std::chrono::steady_clock::now();
#endif
    const u64 completed = CompletedTick();
    size_t count = 0;
    {
        std::scoped_lock lock{retire_mutex};
        while (count < 64 && !retired.empty() && retired.front().tick <= completed) {
            if (!completed_resources.TryEnqueue(retired.front().destroy)) {
                break; // Bounded backlog: retain ownership and retry at the next splice.
            }
            retired.pop_front();
            ++count;
        }
    }
#ifndef NDEBUG
    const double elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    if (elapsed >= 4.0) {
        LOG_WARNING(Render_Vulkan,
                    "NAT: slow resource handoff {:.2f} ms; {} completed objects queued, no inline destruction",
                    elapsed, count);
    }
#endif

}

void VulkanQueue::Submit(std::span<CommandList* const> lists, std::span<const FenceValue> waits,
                         FenceValue signal) {
    std::vector<vk::CommandBuffer> buffers;
    buffers.reserve(lists.size() + 1);
    std::unique_lock init_lock{device.init_mutex};
    vk::CommandBuffer init_cmd{};
    if (!device.pending_init.empty()) {
        const u64 completed = device.CompletedTick();
        if (!device.init_used.empty() && device.init_used.front().first <= completed) {
            init_cmd = device.init_used.front().second;
            device.init_used.pop_front();
            std::ignore = init_cmd.reset();
        } else {
            const auto [result, allocated] =
                device.device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
                    .commandPool = device.init_pool,
                    .level = vk::CommandBufferLevel::ePrimary,
                    .commandBufferCount = 1,
                });
            ASSERT(result == vk::Result::eSuccess);
            init_cmd = allocated[0];
        }
        std::ignore = init_cmd.begin(vk::CommandBufferBeginInfo{
            .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
        });
        device.NoteInitsTakenLocked(device.pending_init); // FEAT-SGT-079 (free25d)
        device.RecordImageInit(Vulkan::CmdBuf{init_cmd}, device.pending_init);
        device.pending_numbers.clear(); // FEAT-SGT-079 (S6)
        std::ignore = init_cmd.end();
        buffers.push_back(init_cmd);
    }
    for (CommandList* list : lists) {
        buffers.push_back(static_cast<VulkanCommandList*>(list)->cmd);
    }
    std::vector<vk::Semaphore> wait_semaphores;
    std::vector<u64> wait_values;
    std::vector<vk::PipelineStageFlags> wait_stages;
    for (const FenceValue& wait : waits) {
        wait_semaphores.push_back(static_cast<VulkanFence*>(wait.fence)->semaphore);
        wait_values.push_back(wait.value);
        wait_stages.push_back(vk::PipelineStageFlagBits::eAllCommands);
    }
    std::scoped_lock submit_lock{*device.ctx.submit_mutex};
    const u64 tick = device.submitted.fetch_add(1, std::memory_order_relaxed) + 1;
    if (init_cmd) {
        device.init_used.emplace_back(tick, init_cmd);
        device.init_work.Publish(false);
    }
    init_lock.unlock();
    std::array<vk::Semaphore, 2> signal_semaphores{device.timeline};
    std::array<u64, 2> signal_values{tick};
    u32 signal_count = 1;
    if (signal.fence) {
        signal_semaphores[1] = static_cast<VulkanFence*>(signal.fence)->semaphore;
        signal_values[1] = signal.value;
        signal_count = 2;
    }
    const vk::TimelineSemaphoreSubmitInfo timeline_info{
        .waitSemaphoreValueCount = static_cast<u32>(wait_values.size()),
        .pWaitSemaphoreValues = wait_values.data(),
        .signalSemaphoreValueCount = signal_count,
        .pSignalSemaphoreValues = signal_values.data(),
    };
    const vk::SubmitInfo submit{
        .pNext = &timeline_info,
        .waitSemaphoreCount = static_cast<u32>(wait_semaphores.size()),
        .pWaitSemaphores = wait_semaphores.data(),
        .pWaitDstStageMask = wait_stages.data(),
        .commandBufferCount = static_cast<u32>(buffers.size()),
        .pCommandBuffers = buffers.data(),
        .signalSemaphoreCount = signal_count,
        .pSignalSemaphores = signal_semaphores.data(),
    };
    const vk::Result result = device.ctx.queue.submit(submit);
    ASSERT_MSG(result == vk::Result::eSuccess, "NAT-011: queue submit failed: {}",
               vk::to_string(result));
    for (CommandList* list : lists) {
        auto* vulkan_list = static_cast<VulkanCommandList*>(list);
        vulkan_list->retire_fence.store(device.timeline_fence.get(), std::memory_order_relaxed);
#ifndef NDEBUG
        device.PublishGpuTiming(vulkan_list->timing, device.timeline, tick);
        vulkan_list->timing = nullptr;
#endif
        // The owning worker may recycle immediately after this release.
        vulkan_list->retire_value.store(tick, std::memory_order_release);
    }
}

// ---- command list ----

void VulkanCommandList::Begin() {
    graphics = nullptr;
    compute = nullptr;
#ifndef NDEBUG
    timing = nullptr;
#endif
    if (!pool) {
        return; // Externally begun
    }
    if (ring) {
        // PERF-GT7-018: made or reset and begun where the ring is replayed.
        ring->Record<Vulkan::CmdTarget::Slot>(0, [this](Vulkan::CommandRing::Extra&) {
            return [list = this](vk::CommandBuffer) { list->BeginHere(); };
        });
        return;
    }
    BeginHere();
}

void VulkanCommandList::BeginHere() {
    if (ring) {
        if (!cmd) {
            const auto [result, buffers] =
                device.device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
                    .commandPool = pool->pool,
                    .level = vk::CommandBufferLevel::eSecondary,
                    .commandBufferCount = 1,
                });
            ASSERT_MSG(result == vk::Result::eSuccess, "NAT-011: command buffer failed");
            cmd = buffers[0];
        } else {
            std::ignore = cmd.reset();
        }
    }
    // Secondary lists run outside render passes of the command buffer that executes them; they
    // begin and end their own rendering.
    const vk::CommandBufferInheritanceInfo inheritance{};
    std::ignore = cmd.begin(vk::CommandBufferBeginInfo{
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
        .pInheritanceInfo = level == CommandListLevel::Secondary ? &inheritance : nullptr,
    });
    // FEAT-SGT-079 (free56, SHADGT_STALL_BOOK): a list's new generation; begun again while its last run is pending
    // is counted (vk_lost_book.h ListBegun).
    if (level == CommandListLevel::Secondary) Vulkan::LostBook::ListBegun(static_cast<VkCommandBuffer>(cmd));
#ifndef NDEBUG
    // Deferred replay owns only the Vulkan command buffer. Recorder-side
    // pipeline and timing bookkeeping is never written on this thread.
    if (!ring && device.gpu_timing_enabled) timing = device.BeginGpuTiming(cmd);
#endif
}

void VulkanCommandList::End() {
    if (!pool) {
        return; // Externally ended
    }
#ifndef NDEBUG
    if (!ring)
    device.EndGpuTiming(timing, cmd);
#endif
    C().end();
}

void VulkanCommandList::BeginRendering(const RenderingDesc& desc) {
    const auto load = [](LoadOp op) {
        return op == LoadOp::Clear     ? vk::AttachmentLoadOp::eClear
               : op == LoadOp::Load    ? vk::AttachmentLoadOp::eLoad
                                       : vk::AttachmentLoadOp::eDontCare;
    };
    const auto store = [](StoreOp op) {
        return op == StoreOp::Store ? vk::AttachmentStoreOp::eStore : vk::AttachmentStoreOp::eDontCare;
    };
    std::array<vk::RenderingAttachmentInfo, kMaxColorTargets> colors{};
    for (u32 i = 0; i < desc.color_count; ++i) {
        const ColorAttachment& color = desc.colors[i];
        colors[i] = {
            .imageView = color.view ? static_cast<const VulkanImageView*>(color.view)->view
                                    : vk::ImageView{},
            .imageLayout = vk::ImageLayout::eGeneral,
            .loadOp = load(color.load),
            .storeOp = store(color.store),
            .clearValue{.color{.float32 = color.clear}},
        };
    }
    const DepthAttachment& depth = desc.depth;
    const vk::ImageView depth_view =
        depth.view ? static_cast<const VulkanImageView*>(depth.view)->view : vk::ImageView{};
    const vk::RenderingAttachmentInfo depth_info{
        .imageView = depth_view,
        .imageLayout = vk::ImageLayout::eGeneral,
        .loadOp = load(depth.depth_load),
        .storeOp = store(depth.depth_store),
        .clearValue{.depthStencil{.depth = depth.clear_depth, .stencil = depth.clear_stencil}},
    };
    const vk::RenderingAttachmentInfo stencil_info{
        .imageView = depth_view,
        .imageLayout = vk::ImageLayout::eGeneral,
        .loadOp = load(depth.stencil_load),
        .storeOp = store(depth.stencil_store),
        .clearValue{.depthStencil{.depth = depth.clear_depth, .stencil = depth.clear_stencil}},
    };
    C().beginRendering(vk::RenderingInfo{
        .renderArea{.offset{0, 0}, .extent{desc.width, desc.height}},
        .layerCount = desc.layers,
        .colorAttachmentCount = desc.color_count,
        .pColorAttachments = colors.data(),
        .pDepthAttachment = depth.view ? &depth_info : nullptr,
        .pStencilAttachment = depth.view ? &stencil_info : nullptr,
    });
}

void VulkanCommandList::EndRendering() {
    C().endRendering();
}

void VulkanCommandList::SetViewports(std::span<const Viewport> viewports) {
    std::array<vk::Viewport, 16> out{};
    const u32 count = std::min<u32>(static_cast<u32>(viewports.size()), 16);
    for (u32 i = 0; i < count; ++i) {
        out[i] = {viewports[i].x, viewports[i].y, viewports[i].width, viewports[i].height,
                  viewports[i].min_depth, viewports[i].max_depth};
    }
    C().setViewport(0, vk::ArrayProxy<const vk::Viewport>(count, out.data()));
}

void VulkanCommandList::SetScissors(std::span<const Rect> scissors) {
    std::array<vk::Rect2D, 16> out{};
    const u32 count = std::min<u32>(static_cast<u32>(scissors.size()), 16);
    for (u32 i = 0; i < count; ++i) {
        out[i] = {{scissors[i].x, scissors[i].y}, {scissors[i].width, scissors[i].height}};
    }
    C().setScissor(0, vk::ArrayProxy<const vk::Rect2D>(count, out.data()));
}

void VulkanCommandList::SetBlendConstants(const std::array<float, 4>& constants) {
    C().setBlendConstants(constants.data());
}
void VulkanCommandList::SetStencilReference(u8 front, u8 back) {
    C().setStencilReference(vk::StencilFaceFlagBits::eFront, front);
    C().setStencilReference(vk::StencilFaceFlagBits::eBack, back);
}
void VulkanCommandList::SetStencilMasks(u8 compare_front, u8 compare_back, u8 write_front,
                                        u8 write_back) {
    C().setStencilCompareMask(vk::StencilFaceFlagBits::eFront, compare_front);
    C().setStencilCompareMask(vk::StencilFaceFlagBits::eBack, compare_back);
    C().setStencilWriteMask(vk::StencilFaceFlagBits::eFront, write_front);
    C().setStencilWriteMask(vk::StencilFaceFlagBits::eBack, write_back);
}
void VulkanCommandList::SetDepthBias(float constant, float clamp, float slope) {
    C().setDepthBias(constant, clamp, slope);
}
void VulkanCommandList::SetDepthBounds(float min, float max) {
    C().setDepthBounds(min, max);
}
void VulkanCommandList::SetLineWidth(float width) {
    C().setLineWidth(width);
}

void VulkanCommandList::SetRasterState(const DynamicRasterState& state) {
    C().setCullMode(static_cast<vk::CullModeFlagBits>(static_cast<u32>(state.cull)));
    C().setFrontFace(state.front_counter_clockwise ? vk::FrontFace::eCounterClockwise
                                                   : vk::FrontFace::eClockwise);
    C().setDepthBiasEnable(state.depth_bias);
    C().setPrimitiveRestartEnable(state.primitive_restart);
    C().setRasterizerDiscardEnable(state.rasterizer_discard);
}

void VulkanCommandList::SetDepthStencilState(const DynamicDepthStencilState& state) {
    C().setDepthTestEnable(state.depth_test);
    C().setDepthWriteEnable(state.depth_write);
    C().setDepthCompareOp(ToVk(state.depth_compare));
    C().setDepthBoundsTestEnable(state.depth_bounds_test);
    C().setStencilTestEnable(state.stencil_test);
    const auto op = [&](vk::StencilFaceFlags face, const StencilFace& s) {
        C().setStencilOp(face, ToVk(s.fail), ToVk(s.pass), ToVk(s.depth_fail), ToVk(s.compare));
    };
    op(vk::StencilFaceFlagBits::eFront, state.stencil_front);
    op(vk::StencilFaceFlagBits::eBack, state.stencil_back);
}

void VulkanCommandList::BindPipeline(const Pipeline* pipeline) {
    const auto* vulkan_pipeline = static_cast<const VulkanPipeline*>(pipeline);
    C().bindPipeline(vulkan_pipeline->bind_point, vulkan_pipeline->pipeline);
    if (vulkan_pipeline->bind_point == vk::PipelineBindPoint::eCompute) {
        compute = vulkan_pipeline;
    } else {
        graphics = vulkan_pipeline;
    }
    last_bind = vulkan_pipeline->bind_point;
}

void VulkanCommandList::PushBindings(std::span<const Binding> bindings) {
    const VulkanPipeline* pipeline =
        last_bind == vk::PipelineBindPoint::eCompute ? compute : graphics;
    if (!pipeline || bindings.empty()) {
        return;
    }
    constexpr size_t kMax = 64;
    std::array<vk::WriteDescriptorSet, kMax> writes{};
    std::array<vk::DescriptorBufferInfo, kMax> buffer_infos{};
    std::array<vk::DescriptorImageInfo, kMax> image_infos{};
    std::array<vk::BufferView, kMax> texel_views{};
    const size_t count = std::min(bindings.size(), kMax);
    for (size_t i = 0; i < count; ++i) {
        const Binding& binding = bindings[i];
        vk::WriteDescriptorSet& write = writes[i];
        write.dstBinding = binding.slot;
        write.descriptorCount = 1;
        write.descriptorType = ToVk(binding.type);
        switch (binding.type) {
        case BindingType::UniformBuffer:
        case BindingType::StorageBuffer:
            buffer_infos[i] = {
                .buffer = binding.buffer ? static_cast<const VulkanBuffer*>(binding.buffer)->buffer
                                         : vk::Buffer{},
                .offset = binding.offset,
                .range = binding.size ? binding.size : VK_WHOLE_SIZE,
            };
            write.pBufferInfo = &buffer_infos[i];
            break;
        case BindingType::SampledImage:
        case BindingType::StorageImage:
            image_infos[i] = {
                .imageView = binding.view ? static_cast<const VulkanImageView*>(binding.view)->view
                                          : vk::ImageView{},
                .imageLayout = vk::ImageLayout::eGeneral,
            };
            write.pImageInfo = &image_infos[i];
            break;
        case BindingType::Sampler:
            image_infos[i] = {
                .sampler = binding.sampler ? static_cast<const VulkanSampler*>(binding.sampler)->sampler
                                           : vk::Sampler{},
            };
            write.pImageInfo = &image_infos[i];
            break;
        case BindingType::UniformTexelBuffer:
        case BindingType::StorageTexelBuffer:
            // Texel buffer views are created per draw; they are retired with the device's
            // deferred destruction once the submission has run.
            if (binding.buffer) {
                const auto [result, view] = device.device.createBufferView(vk::BufferViewCreateInfo{
                    .buffer = static_cast<const VulkanBuffer*>(binding.buffer)->buffer,
                    .format = ToVk(binding.texel_format),
                    .offset = binding.offset,
                    .range = binding.size ? binding.size : VK_WHOLE_SIZE,
                });
                if (result == vk::Result::eSuccess) {
                    texel_views[i] = view;
                    device.Retire([dev = device.device, view] { dev.destroyBufferView(view); });
                }
            }
            write.pTexelBufferView = &texel_views[i];
            break;
        }
    }
    if (pipeline->layout->push_bindings) {
        C().pushDescriptorSetKHR(
            pipeline->bind_point, pipeline->layout->layout, 0,
            vk::ArrayProxy<const vk::WriteDescriptorSet>(static_cast<u32>(count), writes.data()));
        return;
    }
    // More bindings than can be pushed: a descriptor set from this list's pool, freed with it.
    if (!descriptor_pool) {
        static constexpr std::array sizes{
            vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 1024},
            vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 4096},
            vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
            vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
            vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 4096},
            vk::DescriptorPoolSize{vk::DescriptorType::eUniformTexelBuffer, 1024},
            vk::DescriptorPoolSize{vk::DescriptorType::eStorageTexelBuffer, 1024},
        };
        const auto [result, created] = device.device.createDescriptorPool(vk::DescriptorPoolCreateInfo{
            .maxSets = 1024,
            .poolSizeCount = static_cast<u32>(sizes.size()),
            .pPoolSizes = sizes.data(),
        });
        if (result != vk::Result::eSuccess) {
            return;
        }
        descriptor_pool = created;
    }
    const auto [result, sets] = device.device.allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
        .descriptorPool = descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &pipeline->layout->set_layout,
    });
    if (result != vk::Result::eSuccess) {
        return; // pool exhausted: the draw goes without its resources
    }
    for (size_t i = 0; i < count; ++i) {
        writes[i].dstSet = sets[0];
    }
    device.device.updateDescriptorSets(static_cast<u32>(count), writes.data(), 0, nullptr);
    C().bindDescriptorSets(pipeline->bind_point, pipeline->layout->layout, 0, sets[0], {});
}

void VulkanCommandList::PushConstants(u32 offset, std::span<const u8> data) {
    const VulkanPipeline* pipeline =
        last_bind == vk::PipelineBindPoint::eCompute ? compute : graphics;
    if (!pipeline) {
        return;
    }
    C().pushConstants(pipeline->layout->layout, pipeline->layout->push_stages, offset,
                      static_cast<u32>(data.size()), data.data());
}

void VulkanCommandList::BindVertexBuffers(u32 first, std::span<const Buffer* const> buffers,
                                          std::span<const u64> offsets) {
    std::array<vk::Buffer, 32> out{};
    const u32 count = std::min<u32>(static_cast<u32>(buffers.size()), 32);
    for (u32 i = 0; i < count; ++i) {
        out[i] = buffers[i] ? static_cast<const VulkanBuffer*>(buffers[i])->buffer : vk::Buffer{};
    }
    C().bindVertexBuffers(first, count, out.data(), offsets.data());
}

void VulkanCommandList::BindIndexBuffer(const Buffer* buffer, u64 offset, IndexType type) {
    C().bindIndexBuffer(static_cast<const VulkanBuffer*>(buffer)->buffer, offset,
                        type == IndexType::U16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32);
}

void VulkanCommandList::Draw(u32 vertices, u32 instances, u32 first_vertex, u32 first_instance) {
    C().draw(vertices, instances, first_vertex, first_instance);
}

void VulkanCommandList::DrawIndexed(u32 indices, u32 instances, u32 first_index,
                                    s32 vertex_offset, u32 first_instance) {
    C().drawIndexed(indices, instances, first_index, vertex_offset, first_instance);
}

void VulkanCommandList::Dispatch(u32 x, u32 y, u32 z) {
#ifndef NDEBUG
    if (timing) { ++timing->dispatches; timing->dispatch_groups += u64{x} * y * z; }
#endif
    C().dispatch(x, y, z);
}

void VulkanCommandList::Barrier(u32 wait_for, u32 hold_back, std::source_location where) {
    vk::MemoryBarrier2 barrier{};
    ScopeToVk(wait_for, true, barrier.srcStageMask, barrier.srcAccessMask);
    ScopeToVk(hold_back, false, barrier.dstStageMask, barrier.dstAccessMask);
    C().pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier,
    }, where);
}

void VulkanCommandList::CopyBuffer(const Buffer* src, u64 src_offset, const Buffer* dst,
                                   u64 dst_offset, u64 size) {
#ifndef NDEBUG
    if (timing) { ++timing->buffer_copies; timing->buffer_bytes += size; }
#endif
    const vk::BufferCopy region{.srcOffset = src_offset, .dstOffset = dst_offset, .size = size};
    C().copyBuffer(static_cast<const VulkanBuffer*>(src)->buffer,
                   static_cast<const VulkanBuffer*>(dst)->buffer, region);
}

namespace {
std::vector<vk::BufferImageCopy> ToVkRegions(std::span<const BufferImageCopy> regions) {
    std::vector<vk::BufferImageCopy> out;
    out.reserve(regions.size());
    for (const BufferImageCopy& region : regions) {
        out.push_back({
            .bufferOffset = region.buffer_offset,
            .bufferRowLength = region.buffer_row_texels,
            .bufferImageHeight = region.buffer_image_rows,
            .imageSubresource{
                .aspectMask = ToVkAspect(region.aspect),
                .mipLevel = region.mip,
                .baseArrayLayer = region.base_layer,
                .layerCount = region.layers,
            },
            .imageOffset{region.offset[0], region.offset[1], region.offset[2]},
            .imageExtent{region.extent[0], region.extent[1], region.extent[2]},
        });
    }
    return out;
}
} // namespace

void VulkanCommandList::CopyBufferToImage(const Buffer* src, const Image* dst,
                                          std::span<const BufferImageCopy> regions) {
#ifndef NDEBUG
    if (timing) {
        ++timing->image_uploads;
        if (src->Size() >= timing->largest_source_capacity) {
            timing->largest_source_capacity = src->Size();
            timing->largest_image = dst->NativeHandle();
            timing->width = dst->Desc().width; timing->height = dst->Desc().height;
        }
    }
#endif
    const auto out = ToVkRegions(regions);
    C().copyBufferToImage(static_cast<const VulkanBuffer*>(src)->buffer,
                          static_cast<const VulkanImage*>(dst)->image, vk::ImageLayout::eGeneral,
                          vk::ArrayProxy<const vk::BufferImageCopy>(out));
}

void VulkanCommandList::CopyBufferToNativeImage(const Buffer* src, u64 image,
                                                std::span<const BufferImageCopy> regions) {
    const auto out = ToVkRegions(regions); // FEAT-SGT-079 (S7)
    C().copyBufferToImage(static_cast<const VulkanBuffer*>(src)->buffer,
                          vk::Image{reinterpret_cast<VkImage>(image)}, vk::ImageLayout::eGeneral,
                          vk::ArrayProxy<const vk::BufferImageCopy>(out));
}

void VulkanCommandList::CopyImageToBuffer(const Image* src, const Buffer* dst,
                                          std::span<const BufferImageCopy> regions) {
#ifndef NDEBUG
    if (timing) ++timing->image_readbacks;
#endif
    const auto out = ToVkRegions(regions);
    C().copyImageToBuffer(static_cast<const VulkanImage*>(src)->image, vk::ImageLayout::eGeneral,
                          static_cast<const VulkanBuffer*>(dst)->buffer,
                          vk::ArrayProxy<const vk::BufferImageCopy>(out));
}

void VulkanCommandList::FillBuffer(const Buffer* dst, u64 offset, u64 size, u32 value) {
    C().fillBuffer(static_cast<const VulkanBuffer*>(dst)->buffer, offset, size, value);
}

void VulkanCommandList::ClearColorImage(const Image* image, const std::array<float, 4>& color) {
    const vk::ClearColorValue value{.float32 = color};
    const vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = VK_REMAINING_MIP_LEVELS,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };
    C().clearColorImage(static_cast<const VulkanImage*>(image)->image, vk::ImageLayout::eGeneral,
                        value, range);
}

void VulkanCommandList::BeginMarker(std::string_view name) {
    if (!VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdBeginDebugUtilsLabelEXT) {
        return;
    }
    const std::string label{name};
    C().beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{.pLabelName = label.c_str()});
}

void VulkanCommandList::ExecuteSecondary(std::span<CommandList* const> lists) {
    ASSERT_MSG(!ring, "PERF-GT7-018: secondary lists run from a deferred list");
    std::array<vk::CommandBuffer, 64> buffers{};
    for (size_t first = 0; first < lists.size(); first += buffers.size()) {
        const size_t count = std::min(buffers.size(), lists.size() - first);
        for (size_t i = 0; i < count; ++i) {
            const auto* list = static_cast<VulkanCommandList*>(lists[first + i]);
            ASSERT_MSG(!list->ring, "PERF-GT7-018: a deferred list run as a secondary");
            buffers[i] = list->cmd;
        }
        cmd.executeCommands(static_cast<u32>(count), buffers.data());
    }
    // State bound by the secondary lists does not carry over.
    graphics = nullptr;
    compute = nullptr;
}

void VulkanCommandList::EndMarker() {
    if (VULKAN_HPP_DEFAULT_DISPATCHER.vkCmdEndDebugUtilsLabelEXT) {
        C().endDebugUtilsLabelEXT();
    }
}

} // namespace

#ifndef NDEBUG
bool FlushSelfTestUpload(Buffer& buffer) {
    auto& vulkan = static_cast<VulkanBuffer&>(buffer);
    return vulkan.allocation &&
           vmaFlushAllocation(vulkan.device.allocator, vulkan.allocation, 0, VK_WHOLE_SIZE) == VK_SUCCESS;
}
#endif

bool TryEnqueueCompleted(Device& device,std::function<void()>& release) noexcept {
    try {return static_cast<VulkanDevice&>(device).completed_resources.TryEnqueue(release);}
    catch (...) {return false;}
}

std::unique_ptr<Image> CreateVulkanImage(Device& device, const VkImageCreateInfo& image_ci,
                                         const ImageDesc& desc) {
    return static_cast<VulkanDevice&>(device).CreateImageFrom(image_ci, desc);
}

std::unique_ptr<Device> CreateVulkanDevice(const Vulkan::Instance& instance) {
    VulkanContext context{
        .instance = instance.GetInstance(),
        .physical_device = instance.GetPhysicalDevice(),
        .device = instance.GetDevice(),
        .allocator = instance.GetAllocator(),
        .queue_family = instance.GetGraphicsQueueFamilyIndex(),
        .queue = instance.GetGraphicsQueue(),
        .submit_mutex = &Vulkan::Scheduler::submit_mutex,
        .external_memory_host = instance.IsExternalMemoryHostSupported(),
        .geometry = instance.IsGeometryStageSupported(),
        .tessellation = instance.IsTessellationSupported(),
        .depth_bounds = instance.IsDepthBoundsSupported(),
        .depth_clip_control = instance.IsDepthClipControlSupported(),
        .max_push_descriptors = instance.MaxPushDescriptors(),
    };
    return std::make_unique<VulkanDevice>(std::move(context),
#ifndef NDEBUG
        GpuTimingRequested(std::getenv("SHADGT_GPU_TIMING"))
#else
        false
#endif
    );
}

static std::unique_ptr<Device> CreateStandaloneVulkanDeviceImpl(std::string* error, bool timing_enabled) {
    const auto fail = [error](std::string why) -> std::unique_ptr<Device> {
        if (error) {
            *error = std::move(why);
        }
        return nullptr;
    };
    static std::mutex standalone_submit_mutex;
    vk::UniqueInstance owned_instance =
        Vulkan::CreateInstance(Frontend::WindowSystemType::Headless, false, false);
    if (!owned_instance) {
        return fail("no Vulkan instance");
    }
    const vk::Instance instance = *owned_instance;
    const auto [enum_result, physical_devices] = instance.enumeratePhysicalDevices();
    if (enum_result != vk::Result::eSuccess || physical_devices.empty()) {
        return fail("no Vulkan devices");
    }
    // A discrete GPU with Vulkan 1.3 first.
    vk::PhysicalDevice physical{};
    for (const int pass : {0, 1}) {
        for (const vk::PhysicalDevice candidate : physical_devices) {
            const auto properties = candidate.getProperties();
            if (properties.apiVersion < VK_API_VERSION_1_3) {
                continue;
            }
            if (pass == 0 && properties.deviceType != vk::PhysicalDeviceType::eDiscreteGpu) {
                continue;
            }
            physical = candidate;
            break;
        }
        if (physical) {
            break;
        }
    }
    if (!physical) {
        return fail("no Vulkan 1.3 device");
    }
    u32 family = ~0u;
    const auto families = physical.getQueueFamilyProperties();
    for (u32 i = 0; i < families.size(); ++i) {
        if ((families[i].queueFlags & vk::QueueFlagBits::eGraphics) &&
            (families[i].queueFlags & vk::QueueFlagBits::eCompute)) {
            family = i;
            break;
        }
    }
    if (family == ~0u) {
        return fail("no graphics queue");
    }
    const auto [ext_result, extensions] = physical.enumerateDeviceExtensionProperties();
    const auto has_extension = [&](std::string_view name) {
        return std::ranges::any_of(extensions, [name](const vk::ExtensionProperties& e) {
            return std::string_view{e.extensionName.data()} == name;
        });
    };
    if (!has_extension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
        return fail("no VK_KHR_push_descriptor");
    }
    std::vector<const char*> enabled{VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    const bool host_import = has_extension(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    if (host_import) {
        enabled.push_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    }
    const bool clip_enable = has_extension(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
    if (clip_enable) {
        enabled.push_back(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
    }
    // The tiling shaders use 16-bit values in their uniform buffer, as on the shared device.
    vk::PhysicalDeviceVulkan11Features supported11{};
    vk::PhysicalDeviceFeatures2 supported{.pNext = &supported11};
    physical.getFeatures2(&supported);
    const auto& features = supported.features;
    vk::PhysicalDeviceDepthClipEnableFeaturesEXT clip_features{.depthClipEnable = clip_enable};
    vk::PhysicalDeviceVulkan13Features vk13{
        .pNext = clip_enable ? &clip_features : nullptr,
        .synchronization2 = true,
        .dynamicRendering = true,
        .maintenance4 = true,
    };
    vk::PhysicalDeviceVulkan12Features vk12{
        .pNext = &vk13,
        .scalarBlockLayout = true,
        .timelineSemaphore = true,
        .bufferDeviceAddress = true,
    };
    vk::PhysicalDeviceVulkan11Features vk11{
        .pNext = &vk12,
        .storageBuffer16BitAccess = supported11.storageBuffer16BitAccess,
        .uniformAndStorageBuffer16BitAccess = supported11.uniformAndStorageBuffer16BitAccess,
    };
    const vk::PhysicalDeviceFeatures2 features2{
        .pNext = &vk11,
        .features{
            .independentBlend = features.independentBlend,
            .geometryShader = features.geometryShader,
            .tessellationShader = features.tessellationShader,
            .depthClamp = features.depthClamp,
            .fillModeNonSolid = features.fillModeNonSolid,
            .depthBounds = features.depthBounds,
            .wideLines = features.wideLines,
            .samplerAnisotropy = features.samplerAnisotropy,
            .textureCompressionBC = features.textureCompressionBC,
            .shaderInt64 = features.shaderInt64,
            .shaderInt16 = features.shaderInt16,
        },
    };
    const float priority = 1.0f;
    const vk::DeviceQueueCreateInfo queue_info{
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    const auto [device_result, device] = physical.createDevice(vk::DeviceCreateInfo{
        .pNext = &features2,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = static_cast<u32>(enabled.size()),
        .ppEnabledExtensionNames = enabled.data(),
    });
    if (device_result != vk::Result::eSuccess) {
        return fail("device creation failed: " + vk::to_string(device_result));
    }
    VULKAN_HPP_DEFAULT_DISPATCHER.init(device);
    const VmaVulkanFunctions functions{
        .vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
        .vkGetDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr,
    };
    const VmaAllocatorCreateInfo allocator_info{
        .flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT,
        .physicalDevice = physical,
        .device = device,
        .preferredLargeHeapBlockSize = 32ULL << 20,
        .pVulkanFunctions = &functions,
        .instance = instance,
        .vulkanApiVersion = VK_API_VERSION_1_3,
    };
    VmaAllocator allocator{};
    if (vmaCreateAllocator(&allocator_info, &allocator) != VK_SUCCESS) {
        device.destroy();
        return fail("VMA failed");
    }
    const auto chain = physical.getProperties2<vk::PhysicalDeviceProperties2,
                                               vk::PhysicalDevicePushDescriptorPropertiesKHR>();
    const u32 max_push_descriptors =
        chain.get<vk::PhysicalDevicePushDescriptorPropertiesKHR>().maxPushDescriptors;
    auto* kept_instance = new vk::UniqueInstance(std::move(owned_instance));
    VulkanContext context{
        .instance = instance,
        .physical_device = physical,
        .device = device,
        .allocator = allocator,
        .queue_family = family,
        .queue = device.getQueue(family, 0),
        .submit_mutex = &standalone_submit_mutex,
        .external_memory_host = host_import,
        .geometry = features.geometryShader != 0,
        .tessellation = features.tessellationShader != 0,
        .depth_bounds = features.depthBounds != 0,
        .depth_clip_control = false,
        .max_push_descriptors = max_push_descriptors,
        .destroy =
            [device, allocator, kept_instance] {
                Vulkan::DestroySmallImageAllocationPools(allocator);
                vmaDestroyAllocator(allocator);
                device.destroy();
                delete kept_instance;
            },
    };
    return std::make_unique<VulkanDevice>(std::move(context), timing_enabled);
}

std::unique_ptr<Device> CreateStandaloneVulkanDevice(std::string* error) {
    return CreateStandaloneVulkanDeviceImpl(error,
#ifndef NDEBUG
        GpuTimingRequested(std::getenv("SHADGT_GPU_TIMING"))
#else
        false
#endif
    );
}

#ifndef NDEBUG
// Diagnostic harness uses the same backend, lease protocol and reader as gameplay.
extern "C" __declspec(dllexport) int RytyNativeGpuTimingSelfTest(char* report, int report_size) {
    std::string error;
    if (GpuTimingRequested(nullptr) || GpuTimingRequested("0") || !GpuTimingRequested("1") || GpuTimingRequested("11")) return 1;
    auto off = CreateStandaloneVulkanDeviceImpl(&error, GpuTimingRequested(nullptr));
    if (!off) return 1;
    auto& off_device = static_cast<VulkanDevice&>(*off);
    if (off_device.gpu_timing_enabled || off_device.gpu_timing_count || off_device.gpu_timing_reader.joinable()) return 1;
    auto* off_list = off_device.AcquireCommandList(CommandListLevel::Primary);
    off_list->Begin(); off_list->End(); off_device.ReleaseUnsubmitted(off_list);
    if (off_device.gpu_timing_sequence.load() || off_device.gpu_timing_skipped.load()) return 1;
    off.reset();
    // Check the normal factory as well as the forced-on test path; this verifies
    // the actual process environment without mutating it in a shared process.
    auto configured = CreateStandaloneVulkanDevice(&error);
    if (!configured) return 1;
    auto& configured_device = static_cast<VulkanDevice&>(*configured);
    const bool configured_enabled = GpuTimingRequested(std::getenv("SHADGT_GPU_TIMING"));
    const u32 configured_pools = configured_device.gpu_timing_count;
    const bool configured_reader = configured_device.gpu_timing_reader.joinable();
    if (configured_device.gpu_timing_enabled != configured_enabled ||
        (!configured_enabled && (configured_pools || configured_reader)) ||
        (configured_pools != 0) != configured_reader) return 1;
    if (configured_enabled && configured_device.timestamp_bits && configured_device.timestamp_period > 0 && !configured_pools) return 1;
    configured.reset();
    auto base = CreateStandaloneVulkanDeviceImpl(&error, GpuTimingRequested("1"));
    if (!base) return 1;
    auto& device = static_cast<VulkanDevice&>(*base);
    bool ok = device.gpu_timing_enabled && device.gpu_timing_count == 64 && device.gpu_timing_reader.joinable();
    // Exhaustion skips diagnostics, never recording or ownership. None of these
    // buffers execute: cancel must release their slots without reading stale queries.
    std::vector<CommandList*> unsubmitted;
    for (u32 i = 0; i < 96; ++i) {
        auto* list = device.AcquireCommandList(CommandListLevel::Primary); list->Begin(); list->End();
        unsubmitted.push_back(list);
    }
    ok = ok && device.gpu_timing_sequence.load() == 64 && device.gpu_timing_skipped.load() == 32;
    for (auto* list : unsubmitted) device.ReleaseUnsubmitted(list);
    auto source = device.CreateBuffer({.size = 65536, .usage = BufferUsageTransferSrc,
                                      .memory = MemoryKind::Upload});
    auto read = device.CreateBuffer({.size = 65536, .usage = BufferUsageTransferDst,
                                    .memory = MemoryKind::Readback});
    auto fence = device.CreateFence(0);
    if (!source || !read || !fence) return 2;
    for (u32 pass = 1; pass <= 160; ++pass) {
        std::memset(source->Mapped(), int(pass), 65536);
        const bool secondary = (pass & 1) == 0;
        auto* list = device.AcquireCommandList(secondary ? CommandListLevel::Secondary : CommandListLevel::Primary);
        list->Begin();
        list->Barrier(ScopeHost, ScopeTransfer);
        list->CopyBuffer(source.get(), 0, read.get(), 0, 65536);
        list->Barrier(ScopeTransfer, ScopeHost); list->End();
        auto* submit_list = list;
        if (secondary) {
            submit_list = device.AcquireCommandList(CommandListLevel::Primary);
            submit_list->Begin();
            CommandList* secondaries[] = {list};
            submit_list->ExecuteSecondary(secondaries);
            submit_list->End();
        }
        CommandList* lists[] = {submit_list};
        device.GraphicsQueue().Submit(lists, {}, {fence.get(), pass});
        if (secondary) device.MarkExecuted(list, {fence.get(), pass});
        if (!fence->Wait(pass, 5'000'000'000ULL)) return 3;
        read->Invalidate();
        if (std::memcmp(source->Mapped(), read->Mapped(), 65536) != 0) return 4;
        // Let each generation's completion-gated query read finish before the
        // next cycle. This wait is in the standalone test, never the recorder.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        const u64 expected = pass + pass / 2;
        while (device.gpu_timing_completed.load() < expected && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (device.gpu_timing_completed.load() != expected) {
            const auto detail = fmt::format("pass={} expected={} completed={} started={} skipped={} pools={} bits={}\n",
                pass, expected, device.gpu_timing_completed.load(), device.gpu_timing_sequence.load(),
                device.gpu_timing_skipped.load(), device.gpu_timing_count, device.timestamp_bits);
            if (report && report_size > 0) {
                const auto n = std::min<size_t>(detail.size(), size_t(report_size - 1));
                std::memcpy(report, detail.data(), n); report[n] = 0;
            }
            return 5;
        }
    }
    const auto text = fmt::format("GPU timing: factory enabled={} pools={} reader={}; default-off 0 pools/0 reader/0 skipped; opt-in 64 bounded query pairs, 96 unsubmitted lists, 32 nonblocking skips, "
        "cancellation, 240 reused query generations in primary/secondary lists and 10485760 GPU copy bytes verified: {}\n", configured_enabled, configured_pools, configured_reader, ok ? "passed" : "FAILED");
    if (report && report_size > 0) {
        const auto size = std::min<size_t>(text.size(), size_t(report_size - 1));
        std::memcpy(report, text.data(), size); report[size] = 0;
    }
    return ok ? 0 : 6;
}

#endif
#ifndef NDEBUG
extern "C" __declspec(dllexport) int RytyNativeDescriptorBatchSelfTest(char* report,int report_size) {
    std::string error;
    auto base=CreateStandaloneVulkanDevice(&error);if(!base)return 1;
    auto& owner=static_cast<VulkanDevice&>(*base);const auto device=owner.device;
    constexpr u64 stride=1024, blocks=64, passes=128;
    std::array<std::unique_ptr<Buffer>,3> inputs;
    for(u32 i=0;i<3;++i)inputs[i]=owner.CreateBuffer({.size=blocks*stride,
        .usage=BufferUsageStorage,.memory=MemoryKind::Upload});
    auto output=owner.CreateBuffer({.size=passes*stride,.usage=BufferUsageStorage,
        .memory=MemoryKind::Readback});
    if(!inputs[0]||!inputs[1]||!inputs[2]||!output)return 2;
    for(u32 block=0;block<blocks;++block)for(u32 i=0;i<8;++i){
        const std::array<u32,3> values{block*101+i,block*17+i*3,block*29+i*7};
        for(u32 n=0;n<3;++n)std::memcpy(inputs[n]->Mapped()+block*stride+i*4,&values[n],4);
    }
    const vk::DescriptorSetLayoutBinding binding{.binding=0,.descriptorType=vk::DescriptorType::eStorageBuffer,
        .descriptorCount=1,.stageFlags=vk::ShaderStageFlagBits::eCompute};
    std::array<vk::DescriptorSetLayout,4> layouts;
    for(u32 i=0;i<4;++i){
        const auto [result,layout]=device.createDescriptorSetLayout(vk::DescriptorSetLayoutCreateInfo{
            .flags=i==1?vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR:vk::DescriptorSetLayoutCreateFlags{},
            .bindingCount=1,.pBindings=&binding});
        if(result!=vk::Result::eSuccess)return 3;layouts[i]=layout;
    }
    const auto [lr,layout]=device.createPipelineLayout(vk::PipelineLayoutCreateInfo{
        .setLayoutCount=4,.pSetLayouts=layouts.data()});if(lr!=vk::Result::eSuccess)return 4;
    const auto [mr,module]=device.createShaderModule(vk::ShaderModuleCreateInfo{
        .codeSize=sizeof(kDescriptorBatchTestSpv),.pCode=kDescriptorBatchTestSpv});if(mr!=vk::Result::eSuccess)return 5;
    const auto [pr,pipeline]=device.createComputePipeline({},vk::ComputePipelineCreateInfo{
        .stage={.stage=vk::ShaderStageFlagBits::eCompute,.module=module,.pName="main"},.layout=layout});
    if(pr!=vk::Result::eSuccess)return 6;
    const vk::DescriptorPoolSize pool_size{vk::DescriptorType::eStorageBuffer,384};
    const auto [dr,pool]=device.createDescriptorPool(vk::DescriptorPoolCreateInfo{
        .maxSets=384,.poolSizeCount=1,.pPoolSizes=&pool_size});if(dr!=vk::Result::eSuccess)return 7;
    auto fence=owner.CreateFence(0);auto* list=owner.AcquireCommandList(CommandListLevel::Primary);list->Begin();
    const vk::CommandBuffer cmd{reinterpret_cast<VkCommandBuffer>(list->NativeHandle())};
    list->Barrier(ScopeHost,ScopeCompute);cmd.bindPipeline(vk::PipelineBindPoint::eCompute,pipeline);
    std::array<vk::DescriptorSet,2> cached_a{};u32 old_calls=0,batch_calls=0;
    for(u32 pass=0;pass<passes;++pass){
        const u32 block=pass/2,mode=pass%2;const bool hit=(block%2)!=0;
        std::array<vk::DescriptorBufferInfo,4> infos;
        for(u32 i=0;i<3;++i)infos[i]={vk::Buffer{reinterpret_cast<VkBuffer>(inputs[i]->NativeHandle())},block*stride,32};
        infos[3]={vk::Buffer{reinterpret_cast<VkBuffer>(output->NativeHandle())},pass*stride,32};
        std::array<std::vector<vk::WriteDescriptorSet>,4> groups;
        std::array<vk::DescriptorSet,4> sets{};
        for(u32 i=0;i<4;++i){
            groups[i].push_back(vk::WriteDescriptorSet{.dstBinding=0,.descriptorCount=1,
                .descriptorType=vk::DescriptorType::eStorageBuffer,.pBufferInfo=&infos[i]});
            if(i==1)continue;
            if(i==0&&hit){sets[i]=cached_a[mode];continue;}
            const auto [ar,allocated]=device.allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
                .descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&layouts[i]});
            if(ar!=vk::Result::eSuccess)return 8;sets[i]=allocated[0];
            if(i==0)cached_a[mode]=sets[i];
        }
        const auto push=[&](u32 i,const auto& writes){cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute,layout,i,writes);};
        const auto bind=[&](u32 i,vk::DescriptorSet set){cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute,layout,i,set,{});};
        std::vector<vk::WriteDescriptorSet> updates;
        if(mode==0){
            for(u32 i=0;i<4;++i){
                if(i==1){push(i,groups[i]);continue;}
                if(!(i==0&&hit)){
                    updates.clear();Native::AppendDescriptorUpdates(groups[i],sets[i],updates);
                    device.updateDescriptorSets(updates,{});++old_calls;
                }
                bind(i,sets[i]);
            }
        }else{
            for(u32 i=0;i<4;++i)if(i!=1&&!(i==0&&hit))Native::AppendDescriptorUpdates(groups[i],sets[i],updates);
            Native::CommitDescriptorBatch(updates,sets,1,groups,
                [&](const auto& writes){device.updateDescriptorSets(writes,{});++batch_calls;},push,bind);
        }
        // Original write destinations and info-array addresses must remain untouched.
        for(u32 i=0;i<4;++i)if(groups[i][0].dstSet||groups[i][0].pBufferInfo!=&infos[i])return 9;
        cmd.dispatch(1,1,1);
    }
    list->Barrier(ScopeCompute,ScopeHost);list->End();CommandList* lists[]={list};
    owner.GraphicsQueue().Submit(lists,{}, {fence.get(),1});if(!fence->Wait(1,5'000'000'000ULL))return 10;
    output->Invalidate();u32 checked=0,wrong=0;
    for(u32 pass=0;pass<passes;++pass)for(u32 i=0;i<8;++i){
        const u32 block=pass/2,a_block=(block%2)?block-1:block;
        const u32 expected=(a_block*101+i)^((block*17+i*3)*1664525u+(block*29+i*7));u32 actual;
        std::memcpy(&actual,output->Mapped()+pass*stride+i*4,4);wrong+=actual!=expected;++checked;
    }
    device.destroyDescriptorPool(pool);device.destroyPipeline(pipeline);device.destroyShaderModule(module);
    device.destroyPipelineLayout(layout);for(auto set_layout:layouts)device.destroyDescriptorSetLayout(set_layout);
    const auto text=fmt::format("descriptor update batching: {} NVIDIA values checked, {} wrong; {} baseline calls vs {} batched calls; cached sets and middle push set verified\n",checked,wrong,old_calls,batch_calls);
    if(report&&report_size>0){const auto n=std::min(text.size(),size_t(report_size-1));std::memcpy(report,text.data(),n);report[n]=0;}
    return wrong==0&&old_calls==160&&batch_calls==64?0:11;
}

#endif

} // namespace Native::Rhi
