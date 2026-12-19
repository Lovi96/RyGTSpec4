// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(_WIN32) && defined(RYTY_GPU)

// FEAT-GT7-263
class HybridDlssGBackend {
public:
    explicit HybridDlssGBackend(const Instance& instance)
        : device{instance.GetDevice()}, queue{instance.GetGraphicsQueue()},
          physical{instance.GetPhysicalDevice()}, family{instance.GetGraphicsQueueFamilyIndex()} {}

    // FIX-SGT-472
    bool ReleaseOutput() {
        bool ok = true;
        if (swap && submitted) {
            const auto drained = submitted + 2;
            ok = Dx(d3d_queue->Signal(fence.Get(), drained), "drain D3D12 queue") &&
                 WaitForReturn(drained);
            submitted = drained;
        }
        swap.Reset();
        last_sequence = 0;
        previous_input = InputSource::None;
        rejected_size = vk::Extent2D{};
        color.Clear();
        depth.Clear();
        motion.Clear();
        hudless.Clear();
        flat_depth.Reset();
        flat_motion.Reset();
        return ok;
    }

    bool Suspend() {
        return SetMode(false);
    }

    ~HybridDlssGBackend() {
        Suspend();
        ReleaseOutput();
        if (initialized) {
            sl_shutdown();
        }
        if (pool) {
            device.destroyCommandPool(pool);
        }
        if (timeline) {
            device.destroySemaphore(timeline);
        }
        return_list.Reset();
        commands.Reset();
        allocator.Reset();
        d3d_queue.Reset();
        fence.Reset();
        d3d.Reset();
        if (event) {
            CloseHandle(event);
        }
        if (module) {
            FreeLibrary(module);
        }
    }

    bool Initialize() {
        const auto id = physical.getProperties2<vk::PhysicalDeviceProperties2,
                                               vk::PhysicalDeviceIDProperties>()
                            .get<vk::PhysicalDeviceIDProperties>();
        if (!id.deviceLUIDValid ||
            physical.getProperties().vendorID != 0x10de ||
            !physical.getFeatures2<vk::PhysicalDeviceFeatures2,
                                   vk::PhysicalDeviceTimelineSemaphoreFeatures>()
                 .get<vk::PhysicalDeviceTimelineSemaphoreFeatures>().timelineSemaphore ||
            !OpenStreamline()) {
            return false;
        }
        DxPtr<IDXGIFactory4> factory;
        DxPtr<IDXGIAdapter1> adapter;
        LUID luid{};
        std::memcpy(&luid, id.deviceLUID.data(), sizeof(luid));
        if (!Dx(create_factory(IID_PPV_ARGS(&factory)), "create DXGI factory") ||
            !Dx(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)), "match adapter LUID") ||
            !Dx(create_device(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d3d)),
                "create D3D12 device") ||
            !Sl(sl_set_device(d3d.Get()), "register D3D12 device")) {
            return false;
        }
        sl::AdapterInfo info{};
        info.deviceLUID = reinterpret_cast<u8*>(&luid);
        info.deviceLUIDSizeInBytes = sizeof(luid);
        if (!Sl(sl_supported(sl::kFeatureDLSS_G, info), "query DLSS-G support") ||
            !Feature(set_options, sl::kFeatureDLSS_G, "slDLSSGSetOptions") ||
            !Feature(get_state, sl::kFeatureDLSS_G, "slDLSSGGetState") ||
            !Feature(reflex_options, sl::kFeatureReflex, "slReflexSetOptions") ||
            !Feature(reflex_sleep, sl::kFeatureReflex, "slReflexSleep") ||
            !Feature(marker, sl::kFeaturePCL, "slPCLSetMarker")) {
            return false;
        }
        sl::ReflexOptions reflex{};
        reflex.mode = sl::ReflexMode::eLowLatency;
        if (!Sl(reflex_options(reflex), "set Reflex options") || !CreateCommandResources()) {
            return false;
        }
        return true;
    }

    bool CreateOutput(HWND hwnd, vk::Extent2D extent) {
        DxPtr<IDXGIFactory4> factory;
        if (!Dx(create_factory(IID_PPV_ARGS(&factory)), "refresh DXGI factory") ||
            !MakeShared(color, extent, hdr_vk, hdr_dxgi) ||
            !MakeShared(hudless, extent, hdr_vk, hdr_dxgi)) {
            return false;
        }
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = extent.width;
        desc.Height = extent.height;
        desc.Format = hdr_dxgi;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        DxPtr<IDXGISwapChain1> chain;
        if (!Dx(factory->CreateSwapChainForHwnd(d3d_queue.Get(), hwnd, &desc, nullptr, nullptr,
                                                &chain), "create HDR10 swapchain") ||
            !Dx(chain.As(&swap), "get IDXGISwapChain4")) {
            return false;
        }
        constexpr GUID proxy_guid{0xadec44e2, 0x61f0, 0x45c3,
                                  {0xad, 0x9f, 0x1b, 0x37, 0x37, 0x92, 0x84, 0xff}};
        DxPtr<IUnknown> native;
        UINT support{};
        constexpr auto pq = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        if (!Dx(swap->QueryInterface(proxy_guid, reinterpret_cast<void**>(native.GetAddressOf())),
                "verify Streamline DXGI proxy") ||
            !Dx(swap->CheckColorSpaceSupport(pq, &support), "query HDR10 support") ||
            !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) ||
            !Dx(swap->SetColorSpace1(pq), "set BT.2020 PQ")) {
            return false;
        }
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        // FEAT-GT7-265
        const u32 requested = RytyDlssG::RequestedGeneratedFrames();
        if (requested > 1) {
            sl::DLSSGState state{};
            const auto result = get_state(viewport, state, nullptr);
            if (result == sl::Result::eOk) {
                generated_frames = std::min(requested, std::max(1u, state.numFramesToGenerateMax));
            }
            if (generated_frames != requested) {
                LOG_WARNING(Render_Vulkan,
                            "HYBRID-DLSSG: requested {}x, using {}x (capability result {})",
                            requested + 1, generated_frames + 1, static_cast<int>(result));
            }
        }
        LOG_INFO(Render_Vulkan, "HYBRID-DLSSG: active D3D12 HDR10 Streamline proxy, {}x{}, {}x",
                 extent.width, extent.height, generated_frames + 1);
        return true;
    }

    bool WaitForFrame() const {
        return WaitForReturn(submitted);
    }

    bool Present(vk::Image source, const RytyFrameGen::SceneInputs* scene) {
        if (!Dx(allocator->Reset(), "reset D3D12 allocator")) {
            return false;
        }
        // FIX-GT7-266
        const bool allow_generation = !Libraries::SystemService::IsSplashVisible();
        const bool valid = allow_generation && scene && scene->valid && scene->depth &&
                           scene->motion && scene->hudless && scene->size.width &&
                           scene->size.height && scene->hudless_size == color.size &&
                           scene->hudless_format == hdr_vk && RytyDlssG::HybridGameplayReady();
        const bool stable = valid && last_sequence != 0 && scene->sequence == last_sequence + 1 &&
                            scene->size == last_scene_size;
        last_sequence = valid ? scene->sequence : 0;
        if (valid) {
            last_scene_size = scene->size;
        }
        const auto* shared_scene = stable && EnsureScene(scene->size) ? scene : nullptr;
        if (!SetMode(allow_generation)) {
            return false;
        }
        DxPtr<ID3D12Resource> back;
        if (!Dx(swap->GetBuffer(swap->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)),
                "get HDR10 back buffer") ||
            !Dx(commands->Reset(allocator.Get(), nullptr), "reset D3D12 copy list")) {
            return false;
        }
        CopyBackBuffer(back.Get());
        sl::FrameToken* token{};
        auto input = InputSource::None;
        if (enabled) {
            if (!shared_scene && !flat_depth && !CreateFlatInputs()) {
                return false;
            }
            const auto next_input = shared_scene ? InputSource::Scene : InputSource::Flat;
            if (Tag(shared_scene, token, previous_input != next_input)) {
                input = next_input;
            } else if (!SetMode(false)) {
                return false;
            }
        }
        const bool tagged = input != InputSource::None;
        const bool tagged_scene = input == InputSource::Scene;
        if (!Dx(commands->Close(), "close D3D12 copy list") ||
            !SubmitVulkan(source, tagged_scene ? shared_scene : nullptr)) {
            return false;
        }

        const u64 ready = submitted + 1;
        submitted = ready + 1;
        if (!Dx(d3d_queue->Wait(fence.Get(), ready), "wait for Vulkan HDR images")) {
            return false;
        }
        ID3D12CommandList* batch[]{commands.Get()};
        d3d_queue->ExecuteCommandLists(1, batch);
        if (tagged) {
            marker(sl::PCLMarker::eRenderSubmitEnd, *token);
            marker(sl::PCLMarker::ePresentStart, *token);
        }
        const HRESULT result = swap->Present(tagged ? 0 : 1, 0);
        if (tagged) {
            marker(sl::PCLMarker::ePresentEnd, *token);
        }
        sl::DLSSGState state{};
        const bool reported = Sl(get_state(viewport, state, nullptr), "query frame generation state");
        if (tagged_scene && !ReturnScene(state)) {
            return false;
        }
        if (!Dx(d3d_queue->Signal(fence.Get(), submitted), "return shared images to Vulkan")) {
            return false;
        }
        previous_input = input;
        Report(valid, tagged, reported, state);
        return Dx(result, "present HDR10 back buffer");
    }

private:
    template <class T>
    using DxPtr = Microsoft::WRL::ComPtr<T>;

    enum class InputSource { None, Flat, Scene };

    struct SharedImage {
        vk::Extent2D size{};
        DxPtr<ID3D12Resource> resource;
        vk::UniqueDeviceMemory memory;
        vk::UniqueImage image;
        bool released{};

        void Clear() {
            image.reset();
            memory.reset();
            resource.Reset();
            size = vk::Extent2D{};
            released = false;
        }
    };

    static constexpr vk::Format hdr_vk = vk::Format::eA2B10G10R10UnormPack32;
    static constexpr DXGI_FORMAT hdr_dxgi = DXGI_FORMAT_R10G10B10A2_UNORM;
    static constexpr auto sampled = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    static constexpr vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    static constexpr vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};

    static bool Dx(HRESULT result, const char* operation) {
        if (FAILED(result)) {
            LOG_ERROR(Render_Vulkan, "HYBRID-DLSSG: {} failed ({:#010x})", operation,
                      static_cast<u32>(result));
        }
        return SUCCEEDED(result);
    }

    static bool Sl(sl::Result result, const char* operation) {
        if (result != sl::Result::eOk) {
            LOG_ERROR(Render_Vulkan, "HYBRID-DLSSG: {} failed ({})", operation,
                      static_cast<int>(result));
        }
        return result == sl::Result::eOk;
    }

    static bool Vk(vk::Result result, const char* operation) {
        if (result != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "HYBRID-DLSSG: {} failed ({})", operation, vk::to_string(result));
        }
        return result == vk::Result::eSuccess;
    }

    template <typename T>
    bool Export(T*& function, const char* name) const {
        function = reinterpret_cast<T*>(GetProcAddress(module, name));
        if (!function) {
            LOG_ERROR(Render_Vulkan, "HYBRID-DLSSG: missing Streamline export {}", name);
        }
        return function != nullptr;
    }

    template <typename T>
    bool Feature(T*& function, sl::Feature feature, const char* name) const {
        void* address{};
        if (!Sl(sl_feature(feature, name, address), name)) {
            return false;
        }
        function = reinterpret_cast<T*>(address);
        return function != nullptr;
    }

    bool OpenStreamline() {
        const auto plugins = RytyDlssG::DlssDir();
        if (plugins.empty()) {
            return false;
        }
        const auto library = plugins + L"\\sl.interposer.dll";
        module = LoadLibraryExW(library.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!module) {
            LOG_ERROR(Render_Vulkan, "HYBRID-DLSSG: could not load Streamline ({})", GetLastError());
            return false;
        }
        PFun_slInit* init{};
        if (!Export(init, "slInit") || !Export(sl_shutdown, "slShutdown") ||
            !Export(create_factory, "CreateDXGIFactory1") ||
            !Export(create_device, "D3D12CreateDevice") ||
            !Export(sl_set_device, "slSetD3DDevice") ||
            !Export(sl_supported, "slIsFeatureSupported") ||
            !Export(sl_feature, "slGetFeatureFunction") ||
            !Export(new_frame, "slGetNewFrameToken") ||
            !Export(set_constants, "slSetConstants") ||
            !Export(set_tags, "slSetTagForFrame")) {
            return false;
        }
        const wchar_t* plugin_dirs[]{plugins.c_str()};
        const sl::Feature features[]{sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
        sl::Preferences options{};
        options.renderAPI = sl::RenderAPI::eD3D12;
        options.engine = sl::EngineType::eCustom;
        options.engineVersion = "ryGT";
        options.projectId = "5f1a2b3c-4d5e-4f60-8a7b-9c0d1e2f3a4b";
        options.flags = sl::PreferenceFlags::eDisableCLStateTracking |
                        sl::PreferenceFlags::eUseDXGIFactoryProxy |
                        sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        options.pathsToPlugins = plugin_dirs;
        options.numPathsToPlugins = std::size(plugin_dirs);
        options.featuresToLoad = features;
        options.numFeaturesToLoad = std::size(features);
        options.logMessageCallback = [](sl::LogType type, const char* message) {
            if (type == sl::LogType::eError) {
                LOG_ERROR(Render_Vulkan, "HYBRID-DLSSG Streamline: {}", message);
            } else if (type == sl::LogType::eWarn) {
                LOG_WARNING(Render_Vulkan, "HYBRID-DLSSG Streamline: {}", message);
            }
        };
        initialized = Sl(init(options, sl::kSDKVersion), "initialize D3D12 Streamline");
        return initialized;
    }

    bool CreateCommandResources() {
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (!Dx(d3d->CreateCommandQueue(&desc, IID_PPV_ARGS(&d3d_queue)), "create D3D12 queue") ||
            !Dx(d3d->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&allocator)),
                "create D3D12 allocator") ||
            !Dx(d3d->CreateCommandList(0, desc.Type, allocator.Get(), nullptr,
                                       IID_PPV_ARGS(&commands)), "create D3D12 copy list") ||
            !Dx(commands->Close(), "close initial D3D12 copy list") ||
            !Dx(d3d->CreateCommandList(0, desc.Type, allocator.Get(), nullptr,
                                       IID_PPV_ARGS(&return_list)), "create D3D12 return list") ||
            !Dx(return_list->Close(), "close initial D3D12 return list") ||
            !Dx(d3d->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)),
                "create shared fence")) {
            return false;
        }
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const auto import = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(
            device.getProcAddr("vkImportSemaphoreWin32HandleKHR"));
        const vk::SemaphoreTypeCreateInfo type{.semaphoreType = vk::SemaphoreType::eTimeline};
        const auto [sr, sem] = device.createSemaphore({.pNext = &type});
        if (!Vk(sr, "create shared timeline")) {
            return false;
        }
        timeline = sem;
        HANDLE shared{};
        if (!event || !import ||
            !Dx(d3d->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &shared),
                "export shared fence")) {
            return false;
        }
        const VkImportSemaphoreWin32HandleInfoKHR importing{
            .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR,
            .semaphore = static_cast<VkSemaphore>(timeline),
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT,
            .handle = shared};
        const auto result = import(static_cast<VkDevice>(device), &importing);
        CloseHandle(shared);
        if (!Vk(static_cast<vk::Result>(result), "import shared fence")) {
            return false;
        }
        const auto [pr, command_pool] = device.createCommandPool({
            .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
            .queueFamilyIndex = family});
        if (!Vk(pr, "create Vulkan copy pool")) {
            return false;
        }
        pool = command_pool;
        const auto [cr, buffers] = device.allocateCommandBuffers({
            .commandPool = pool, .commandBufferCount = 1});
        if (!Vk(cr, "allocate Vulkan copy command buffer")) {
            return false;
        }
        command = buffers.front();
        return true;
    }

    bool MakeShared(SharedImage& out, vk::Extent2D extent, vk::Format format, DXGI_FORMAT dx_format) {
        constexpr auto handle_type = vk::ExternalMemoryHandleTypeFlagBits::eD3D12Resource;
        const auto get_handle = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
            device.getProcAddr("vkGetMemoryWin32HandlePropertiesKHR"));
        if (!get_handle) {
            return false;
        }
        const vk::ExternalMemoryImageCreateInfo external{.handleTypes = handle_type};
        auto [ir, image] = device.createImageUnique({
            .pNext = &external,
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {extent.width, extent.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc |
                     vk::ImageUsageFlagBits::eSampled});
        if (!Vk(ir, "create imported Vulkan image")) {
            return false;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = extent.width;
        desc.Height = extent.height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = dx_format;
        desc.SampleDesc.Count = 1;
        DxPtr<ID3D12Resource> resource;
        HANDLE shared{};
        if (!Dx(d3d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
                                             D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             IID_PPV_ARGS(&resource)), "create shared texture") ||
            !Dx(d3d->CreateSharedHandle(resource.Get(), nullptr, GENERIC_ALL, nullptr, &shared),
                "export shared texture")) {
            return false;
        }
        VkMemoryWin32HandlePropertiesKHR props{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        const auto r = get_handle(static_cast<VkDevice>(device),
                                  VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, shared, &props);
        const auto requirements = device.getImageMemoryRequirements(*image);
        const u32 types = requirements.memoryTypeBits & props.memoryTypeBits;
        if (!Vk(static_cast<vk::Result>(r), "query shared texture memory") || !types) {
            CloseHandle(shared);
            return false;
        }
        const VkImportMemoryWin32HandleInfoKHR import{
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, .handle = shared};
        const vk::MemoryDedicatedAllocateInfo dedicated{.pNext = &import, .image = *image};
        auto [mr, memory] = device.allocateMemoryUnique({.pNext = &dedicated,
            .allocationSize = requirements.size,
            .memoryTypeIndex = static_cast<u32>(std::countr_zero(types))});
        CloseHandle(shared);
        if (!Vk(mr, "import D3D12 texture memory") ||
            !Vk(device.bindImageMemory(*image, *memory, 0), "bind imported texture")) {
            return false;
        }
        out.Clear();
        out.size = extent;
        out.resource = std::move(resource);
        out.memory = std::move(memory);
        out.image = std::move(image);
        return true;
    }

    bool EnsureScene(vk::Extent2D size) {
        if (depth.size == size && motion.size == size) {
            return true;
        }
        if (rejected_size == size) {
            return false;
        }
        if (!MakeShared(depth, size, vk::Format::eR32Sfloat, DXGI_FORMAT_R32_FLOAT) ||
            !MakeShared(motion, size, vk::Format::eR16G16Sfloat, DXGI_FORMAT_R16G16_FLOAT)) {
            rejected_size = size;
            return false;
        }
        return true;
    }

    bool WaitForReturn(u64 value) const {
        if (fence->GetCompletedValue() < value &&
            (!Dx(fence->SetEventOnCompletion(value, event), "arm shared fence") ||
             WaitForSingleObject(event, 5000) != WAIT_OBJECT_0)) {
            LOG_ERROR(Render_Vulkan, "HYBRID-DLSSG: D3D12 return fence timeout at {}", value);
            return false;
        }
        return Dx(d3d->GetDeviceRemovedReason(), "check D3D12 device");
    }

    void CopyImage(vk::Image src, vk::ImageLayout initial, SharedImage& dst) {
        const bool move_source = initial != vk::ImageLayout::eTransferSrcOptimal;
        const vk::ImageMemoryBarrier2 take{
            .srcStageMask = vk::PipelineStageFlagBits2::eNone,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .oldLayout = dst.released ? vk::ImageLayout::eGeneral : vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = dst.released ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = dst.released ? family : VK_QUEUE_FAMILY_IGNORED,
            .image = *dst.image, .subresourceRange = range};
        vk::ImageMemoryBarrier2 source{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            .oldLayout = initial, .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src, .subresourceRange = range};
        const std::array before{take, source};
        command.pipelineBarrier2({.imageMemoryBarrierCount = move_source ? 2u : 1u,
                                  .pImageMemoryBarriers = before.data()});
        const vk::ImageCopy region{.srcSubresource = layers, .dstSubresource = layers,
                                   .extent = {dst.size.width, dst.size.height, 1}};
        command.copyImage(src, vk::ImageLayout::eTransferSrcOptimal, *dst.image,
                          vk::ImageLayout::eTransferDstOptimal, region);
        auto release = take;
        release.srcStageMask = vk::PipelineStageFlagBits2::eCopy;
        release.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
        release.dstStageMask = vk::PipelineStageFlagBits2::eNone;
        release.dstAccessMask = {};
        release.oldLayout = vk::ImageLayout::eTransferDstOptimal;
        release.newLayout = vk::ImageLayout::eGeneral;
        release.srcQueueFamilyIndex = family;
        release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        source.srcStageMask = vk::PipelineStageFlagBits2::eCopy;
        source.srcAccessMask = vk::AccessFlagBits2::eTransferRead;
        source.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands;
        source.dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
        std::swap(source.oldLayout, source.newLayout);
        const std::array after{release, source};
        command.pipelineBarrier2({.imageMemoryBarrierCount = move_source ? 2u : 1u,
                                  .pImageMemoryBarriers = after.data()});
        dst.released = true;
    }

    bool SubmitVulkan(vk::Image source, const RytyFrameGen::SceneInputs* scene) {
        if (!Vk(command.reset(), "reset Vulkan copy command") ||
            !Vk(command.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}),
                "begin Vulkan copy command")) {
            return false;
        }
        CopyImage(source, vk::ImageLayout::eTransferSrcOptimal, color);
        if (scene) {
            constexpr auto layout = vk::ImageLayout::eShaderReadOnlyOptimal;
            CopyImage(scene->depth, layout, depth);
            CopyImage(scene->motion, layout, motion);
            CopyImage(scene->hudless, layout, hudless);
        }
        if (!Vk(command.end(), "end Vulkan copy command")) {
            return false;
        }
        const vk::SemaphoreSubmitInfo wait{.semaphore = timeline, .value = submitted,
                                            .stageMask = vk::PipelineStageFlagBits2::eCopy};
        const vk::SemaphoreSubmitInfo signal{.semaphore = timeline, .value = submitted + 1,
                                              .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
        const vk::CommandBufferSubmitInfo copy{.commandBuffer = command};
        const vk::SubmitInfo2 submit{
            .waitSemaphoreInfoCount = submitted ? 1u : 0u, .pWaitSemaphoreInfos = &wait,
            .commandBufferInfoCount = 1, .pCommandBufferInfos = &copy,
            .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal};
        return Vk(queue.submit2(submit), "submit Vulkan HDR and scene copies");
    }

    static void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                           D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list->ResourceBarrier(1, &barrier);
    }

    void CopyBackBuffer(ID3D12Resource* back) {
        Transition(commands.Get(), color.resource.Get(),
                   D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(commands.Get(), back,
                   D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        commands->CopyResource(back, color.resource.Get());
        Transition(commands.Get(), back,
                   D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        Transition(commands.Get(), color.resource.Get(),
                   D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    }

    bool CreateFlatInputs() {
        D3D12_DESCRIPTOR_HEAP_DESC descriptors{};
        descriptors.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        descriptors.NumDescriptors = 1;
        DxPtr<ID3D12DescriptorHeap> views;
        if (!Dx(d3d->CreateDescriptorHeap(&descriptors, IID_PPV_ARGS(&views)),
                "create flat input descriptors")) {
            return false;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = color.size.width;
        desc.Height = color.size.height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        const auto view = views->GetCPUDescriptorHandleForHeapStart();
        const auto create = [&](DxPtr<ID3D12Resource>& resource, DXGI_FORMAT format) {
            desc.Format = format;
            const D3D12_CLEAR_VALUE zero{desc.Format, {0, 0, 0, 0}};
            if (!Dx(d3d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                 D3D12_RESOURCE_STATE_RENDER_TARGET, &zero,
                                                 IID_PPV_ARGS(resource.GetAddressOf())),
                    "create flat input texture")) {
                return false;
            }
            d3d->CreateRenderTargetView(resource.Get(), nullptr, view);
            commands->ClearRenderTargetView(view, zero.Color, 0, nullptr);
            Transition(commands.Get(), resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, sampled);
            return true;
        };
        return create(flat_depth, DXGI_FORMAT_R32_FLOAT) &&
               create(flat_motion, DXGI_FORMAT_R16G16_FLOAT);
    }

    bool ReturnScene(const sl::DLSSGState& state) {
        if (state.inputsProcessingCompletionFence && state.lastPresentInputsProcessingCompletionFenceValue &&
            !Dx(d3d_queue->Wait(static_cast<ID3D12Fence*>(state.inputsProcessingCompletionFence),
                                state.lastPresentInputsProcessingCompletionFenceValue),
                "wait for Streamline input reads")) {
            return false;
        }
        if (!Dx(return_list->Reset(allocator.Get(), nullptr), "reset D3D12 return list")) {
            return false;
        }
        for (auto* image : {&depth, &motion, &hudless}) {
            Transition(return_list.Get(), image->resource.Get(), sampled, D3D12_RESOURCE_STATE_COMMON);
        }
        if (!Dx(return_list->Close(), "close D3D12 return list")) {
            return false;
        }
        ID3D12CommandList* batch[]{return_list.Get()};
        d3d_queue->ExecuteCommandLists(1, batch);
        return true;
    }

    bool Tag(const RytyFrameGen::SceneInputs* scene, sl::FrameToken*& token, bool reset) {
        ++frame_index;
        if (!Sl(new_frame(token, &frame_index), "new frame token") || !token ||
            !Sl(reflex_sleep(*token), "Reflex sleep")) {
            return false;
        }
        marker(sl::PCLMarker::eSimulationStart, *token);
        sl::Constants c{};
        const sl::float4x4 identity{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};
        c.cameraViewToClip = c.clipToCameraView = c.clipToLensClip =
            c.clipToPrevClip = c.prevClipToClip = identity;
        c.jitterOffset = scene ? sl::float2{scene->jitter_x, scene->jitter_y} : sl::float2{0, 0};
        c.mvecScale = scene ? sl::float2{scene->motion_scale_x / scene->size.width,
                                        scene->motion_scale_y / scene->size.height}
                            : sl::float2{1, 1};
        c.cameraPinholeOffset = {0, 0};
        c.cameraPos = {0, 0, 0};
        c.cameraUp = {0, 1, 0};
        c.cameraRight = {1, 0, 0};
        c.cameraFwd = {0, 0, 1};
        c.cameraNear = 0.1f;
        c.cameraFar = 10000.0f;
        c.cameraFOV = 1.0f;
        c.cameraAspectRatio = float(color.size.width) / color.size.height;
        c.depthInverted = scene ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        c.cameraMotionIncluded = sl::Boolean::eTrue;
        c.motionVectors3D = sl::Boolean::eFalse;
        c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        if (!Sl(set_constants(c, *token, viewport), "set GT7 frame constants")) {
            return false;
        }
        marker(sl::PCLMarker::eSimulationEnd, *token);
        marker(sl::PCLMarker::eRenderSubmitStart, *token);
        const sl::Extent output{0, 0, color.size.width, color.size.height};
        const auto size = scene ? scene->size : color.size;
        const sl::Extent render{0, 0, size.width, size.height};
        sl::Resource back{sl::ResourceType::eTex2d, nullptr, D3D12_RESOURCE_STATE_PRESENT};
        sl::Resource hdr{sl::ResourceType::eTex2d, hudless.resource.Get(), sampled};
        sl::Resource dep{sl::ResourceType::eTex2d,
                         scene ? depth.resource.Get() : flat_depth.Get(), sampled};
        sl::Resource mvec{sl::ResourceType::eTex2d,
                          scene ? motion.resource.Get() : flat_motion.Get(), sampled};
        constexpr auto lifetime = sl::ResourceLifecycle::eValidUntilPresent;
        const sl::ResourceTag tags[]{
            {&back, sl::kBufferTypeBackbuffer, lifetime, &output},
            {scene ? &hdr : nullptr, sl::kBufferTypeHUDLessColor, lifetime, &output},
            {&dep, sl::kBufferTypeDepth, lifetime, &render},
            {&mvec, sl::kBufferTypeMotionVectors, lifetime, &render}};
        if (!Sl(set_tags(*token, viewport, tags, std::size(tags), commands.Get()),
                "tag GT7 HDR10, depth and motion")) {
            return false;
        }
        if (scene) {
            for (auto* image : {&depth, &motion, &hudless}) {
                Transition(commands.Get(), image->resource.Get(), D3D12_RESOURCE_STATE_COMMON, sampled);
            }
        }
        return true;
    }

    bool SetMode(bool on) {
        if (enabled == on) {
            return true;
        }
        sl::DLSSGOptions options{};
        options.mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
        options.numFramesToGenerate = generated_frames;
        // FIX-GT7-266
        options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
        auto result = set_options(viewport, options);
        if (on && generated_frames > 1 && !RytyDlssG::OptionsAccepted(result)) {
            LOG_WARNING(Render_Vulkan, "HYBRID-DLSSG: Streamline refused {}x ({}), retrying 2x",
                        generated_frames + 1, static_cast<int>(result));
            options.numFramesToGenerate = 1;
            result = set_options(viewport, options);
        }
        if (!RytyDlssG::OptionsAccepted(result)) {
            return Sl(result, "set frame generation mode");
        }
        if (result == sl::Result::eWarnOutOfVRAM) {
            LOG_WARNING(Render_Vulkan, "HYBRID-DLSSG: Streamline reported an out-of-VRAM warning");
        }
        generated_frames = options.numFramesToGenerate;
        enabled = on;
        previous_input = InputSource::None;
        return true;
    }

    void Report(bool valid, bool tagged, bool reported, const sl::DLSSGState& state) {
        const bool working = tagged && reported && state.status == sl::DLSSGStatus::eOk &&
                             state.numFramesActuallyPresented > 1;
        RytyFrameGen::ReportWorking(working);
        RytyFrameGen::g_shown_frames.fetch_add(
            reported ? std::max(1u, state.numFramesActuallyPresented) : 1u,
            std::memory_order_relaxed);
#ifdef SHADGT_DIAGNOSTICS
        if (++frames == 1 || valid != last_valid || tagged != last_tagged ||
            state.status != last_status || frames % 240 == 0) {
            LOG_INFO(Render_Vulkan,
                     "HYBRID-DLSSG: frame={} valid={} tagged={} status={:#x} presents={}",
                     frames, valid, tagged, static_cast<u32>(state.status), state.numFramesActuallyPresented);
            last_valid = valid;
            last_tagged = tagged;
            last_status = state.status;
        }
#else
        (void)valid;
#endif
    }

    vk::Device device;
    vk::Queue queue;
    vk::PhysicalDevice physical;
    u32 family;
    vk::CommandPool pool;
    vk::CommandBuffer command;
    vk::Semaphore timeline;
    SharedImage color, depth, motion, hudless;
    vk::Extent2D rejected_size{}, last_scene_size{};
    u64 submitted{};
    u64 last_sequence{};
    HANDLE event{};
    HMODULE module{};
    DxPtr<ID3D12Device> d3d;
    DxPtr<ID3D12CommandQueue> d3d_queue;
    DxPtr<ID3D12CommandAllocator> allocator;
    DxPtr<ID3D12GraphicsCommandList> commands, return_list;
    DxPtr<ID3D12Fence> fence;
    DxPtr<ID3D12Resource> flat_depth, flat_motion;
    DxPtr<IDXGISwapChain4> swap;
    decltype(&CreateDXGIFactory1) create_factory{};
    decltype(&D3D12CreateDevice) create_device{};
    PFun_slSetD3DDevice* sl_set_device{};
    PFun_slShutdown* sl_shutdown{};
    PFun_slIsFeatureSupported* sl_supported{};
    PFun_slGetFeatureFunction* sl_feature{};
    PFun_slGetNewFrameToken* new_frame{};
    PFun_slSetConstants* set_constants{};
    PFun_slSetTagForFrame* set_tags{};
    PFun_slDLSSGSetOptions* set_options{};
    PFun_slDLSSGGetState* get_state{};
    PFun_slReflexSetOptions* reflex_options{};
    PFun_slReflexSleep* reflex_sleep{};
    PFun_slPCLSetMarker* marker{};
    const sl::ViewportHandle viewport{0};
    u32 frame_index{};
    u32 generated_frames{1};
    bool initialized{}, enabled{};
    InputSource previous_input{InputSource::None};
#ifdef SHADGT_DIAGNOSTICS
    u64 frames{};
    bool last_valid{}, last_tagged{};
    sl::DLSSGStatus last_status{};
#endif
};

#endif
