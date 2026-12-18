#ifdef _WIN32

// FEAT-SGT-465, FIX-SGT-472
class HybridHdrBackend {
public:
    using DevicePtr = Microsoft::WRL::ComPtr<ID3D11Device>;
    using ContextPtr = Microsoft::WRL::ComPtr<ID3D11DeviceContext>;

    explicit HybridHdrBackend(const Instance& inst)
        : instance(inst) {}

    ~HybridHdrBackend() {
        Destroy();
    }

    bool Create(HWND hwnd, uint32_t width, uint32_t height, bool keyed_mutex,
                HybridDlssGBackend* session,
                vk::PresentModeKHR mode) {
        frame_width = width;
        frame_height = height;
#ifdef RYTY_GPU
        if (session) {
            hybrid_dlssg = session;
            return true;
        }
#else
        (void)session;
#endif
        if (!keyed_mutex) {
            return false;
        }
        const VkDevice device =
            static_cast<VkDevice>(instance.GetDevice());

        const VkPhysicalDevice gpu =
            static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice());

        auto& vk = VULKAN_HPP_DEFAULT_DISPATCHER;

        VkPhysicalDeviceIDProperties id{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};

        VkPhysicalDeviceProperties2 properties{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};

        vk.vkGetPhysicalDeviceProperties2(gpu, &properties);

        if (!id.deviceLUIDValid) {
            return false;
        }

        dxgi_module = LoadLibraryExW(
            L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);

        d3d_module = LoadLibraryExW(
            L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);

        if (!dxgi_module || !d3d_module) {
            return false;
        }

        auto create_factory =
            reinterpret_cast<decltype(&CreateDXGIFactory1)>(
                GetProcAddress(dxgi_module, "CreateDXGIFactory1"));

        auto create_device =
            reinterpret_cast<decltype(&D3D11CreateDevice)>(
                GetProcAddress(d3d_module, "D3D11CreateDevice"));

        if (!create_factory || !create_device) {
            return false;
        }

        Microsoft::WRL::ComPtr<IDXGIFactory2> factory;

        if (FAILED(create_factory(
                IID_PPV_ARGS(factory.GetAddressOf())))) {
            return false;
        }

        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;

        for (UINT i = 0;; ++i) {
            adapter.Reset();

            if (factory->EnumAdapters1(
                    i, adapter.GetAddressOf()) != S_OK) {
                return false;
            }

            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);

            if (!std::memcmp(id.deviceLUID,
                    &desc.AdapterLuid, sizeof(LUID))) {
                break;
            }
        }

        if (FAILED(create_device(
                adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN,
                nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION,
                d3d.GetAddressOf(), nullptr,
                context.GetAddressOf()))) {
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = width;
        sd.Height = height;
        sd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

        sync_interval = mode == vk::PresentModeKHR::eFifo ? 1u : 0u;
        if (mode == vk::PresentModeKHR::eImmediate) {
            Microsoft::WRL::ComPtr<IDXGIFactory5> factory5;
            BOOL tearing{};
            if (SUCCEEDED(factory.As(&factory5)) &&
                SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                        &tearing, sizeof(tearing))) && tearing) {
                sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                present_flags = DXGI_PRESENT_ALLOW_TEARING;
            }
        }

        Microsoft::WRL::ComPtr<IDXGISwapChain1> chain;

        if (FAILED(factory->CreateSwapChainForHwnd(
                d3d.Get(), hwnd, &sd, nullptr,
                nullptr, chain.GetAddressOf()))) {
            return false;
        }

        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

        if (FAILED(chain.As(&swapchain))) {
            return false;
        }

        constexpr auto color =
            DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;

        UINT support = 0;

        if (FAILED(swapchain->CheckColorSpaceSupport(
                color, &support)) ||
            !(support &
                DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) {
            return false;
        }

        if (FAILED(swapchain->SetColorSpace1(color))) {
            return false;
        }

        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = sd.Format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET |
                       D3D11_BIND_SHADER_RESOURCE;

        td.MiscFlags =
            D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
            D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

        for (auto& slot : slots) {
        if (FAILED(d3d->CreateTexture2D(
                &td, nullptr, slot.texture.GetAddressOf()))) {
            return false;
        }

        Microsoft::WRL::ComPtr<IDXGIResource1> resource;

        if (FAILED(slot.texture.As(&resource)) ||
            FAILED(slot.texture.As(&slot.mutex))) {
            return false;
        }

        HANDLE handle = nullptr;

        if (FAILED(resource->CreateSharedHandle(
                nullptr,
                DXGI_SHARED_RESOURCE_READ |
                DXGI_SHARED_RESOURCE_WRITE,
                nullptr, &handle))) {
            return false;
        }

        const bool imported =
            ImportTexture(slot, device, gpu, handle, width, height);

        CloseHandle(handle);

        if (!imported) {
            return false;
        }

        }

        VkCommandPoolCreateInfo pool_info{
            VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};

        pool_info.flags =
            VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

        pool_info.queueFamilyIndex =
            instance.GetGraphicsQueueFamilyIndex();

        if (vk.vkCreateCommandPool(
                device, &pool_info, nullptr, &pool) != VK_SUCCESS) {
            return false;
        }

        for (auto& slot : slots) {
        VkCommandBufferAllocateInfo cmd_info{
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};

        cmd_info.commandPool = pool;
        cmd_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmd_info.commandBufferCount = 1;

        if (vk.vkAllocateCommandBuffers(
                device, &cmd_info, &slot.command) != VK_SUCCESS) {
            return false;
        }

        VkFenceCreateInfo fence_info{
            VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};

        if (vk.vkCreateFence(
                device, &fence_info, nullptr, &slot.fence) != VK_SUCCESS) {
            return false;
        }

        }

        worker = std::thread([this] { PresenterLoop(); });
        LOG_INFO(Render_Vulkan,
            "HYBRID-HDR3: DXGI HDR10 backend created {}x{}, {} slots",
            width, height, slot_count);

        return true;
    }

#ifdef RYTY_GPU
    bool UsesDlssG() const {
        return hybrid_dlssg != nullptr;
    }

    bool PresentDlssG(vk::Image source, const RytyFrameGen::SceneInputs* scene) {
        return hybrid_dlssg->Present(source, scene);
    }
#endif

    bool CreateRenderImages(std::vector<vk::Image>& images) {
        auto& vk = VULKAN_HPP_DEFAULT_DISPATCHER;

        const auto device =
            static_cast<VkDevice>(instance.GetDevice());

        VkPhysicalDeviceMemoryProperties properties{};

        vk.vkGetPhysicalDeviceMemoryProperties(
            static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice()),
            &properties);

        for (uint32_t i = 0; i < 2; ++i) {
            VkImageCreateInfo ci{
                VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};

            ci.imageType = VK_IMAGE_TYPE_2D;
            ci.format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            ci.extent = {frame_width, frame_height, 1};
            ci.mipLevels = 1;
            ci.arrayLayers = 1;
            ci.samples = VK_SAMPLE_COUNT_1_BIT;
            ci.tiling = VK_IMAGE_TILING_OPTIMAL;
            ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       VK_IMAGE_USAGE_SAMPLED_BIT;
            ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

            VkImage image{};

            if (vk.vkCreateImage(
                    device, &ci, nullptr, &image) != VK_SUCCESS) {
                return false;
            }

            render_images.push_back(image);

            VkMemoryRequirements req{};
            vk.vkGetImageMemoryRequirements(device, image, &req);

            uint32_t type = 0;

            for (; type < properties.memoryTypeCount; ++type) {
                if ((req.memoryTypeBits & (1u << type)) &&
                    (properties.memoryTypes[type].propertyFlags &
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                    break;
                }
            }

            if (type == properties.memoryTypeCount) {
                return false;
            }

            VkMemoryAllocateInfo ai{
                VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};

            ai.allocationSize = req.size;
            ai.memoryTypeIndex = type;

            VkDeviceMemory memory{};

            if (vk.vkAllocateMemory(
                    device, &ai, nullptr, &memory) != VK_SUCCESS) {
                return false;
            }

            render_memory.push_back(memory);

            if (vk.vkBindImageMemory(
                    device, image, memory, 0) != VK_SUCCESS) {
                return false;
            }
        }

        images.clear();

        for (auto image : render_images) {
            images.emplace_back(image);
        }

        return true;
    }

    bool WaitForSpace(uint32_t count) {
#ifdef RYTY_GPU
        if (hybrid_dlssg) {
            return hybrid_dlssg->WaitForFrame();
        }
#endif
        std::unique_lock lock(queue_mutex);
        if (!queue_cv.wait_for(lock, std::chrono::seconds(10), [this, count] {
                return pending + count <= slot_count || worker_failed || stopping;
            })) {
            LOG_ERROR(Render_Vulkan, "HYBRID-ASYNC: free slot timeout");
            return false;
        }
        return !worker_failed && !stopping;
    }

    bool Present(VkImage source) {
        auto& slot = slots[next_slot];
        {
            std::lock_guard lock(queue_mutex);
            if (pending >= slot_count || worker_failed || stopping) {
                return false;
            }
        }

        if (!SubmitCopy(slot, source)) {
            return false;
        }

        {
            std::lock_guard lock(queue_mutex);

            if (worker_failed || stopping) {
                return false;
            }

            ++pending;
            next_slot = (next_slot + 1) % slot_count;
        }

        queue_cv.notify_all();
        return true;
    }

private:
    struct PresentSlot;

    bool SubmitCopy(PresentSlot& slot, VkImage source) {
        auto& vk = VULKAN_HPP_DEFAULT_DISPATCHER;

        const auto device =
            static_cast<VkDevice>(instance.GetDevice());

        const auto queue =
            static_cast<VkQueue>(instance.GetGraphicsQueue());

        const uint32_t family =
            instance.GetGraphicsQueueFamilyIndex();

        if (vk.vkResetCommandBuffer(slot.command, 0) != VK_SUCCESS ||
            vk.vkResetFences(device, 1, &slot.fence) != VK_SUCCESS) {
            return false;
        }

        VkCommandBufferBeginInfo begin{
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

        if (vk.vkBeginCommandBuffer(slot.command, &begin) != VK_SUCCESS) {
            return false;
        }

        VkImageMemoryBarrier barrier{
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};

        barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        barrier.dstQueueFamilyIndex = family;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.image = slot.shared_image;
        barrier.subresourceRange = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        vk.vkCmdPipelineBarrier(slot.command,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &barrier);

        VkImageCopy copy{};
        copy.srcSubresource = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.dstSubresource = copy.srcSubresource;
        copy.extent = {frame_width, frame_height, 1};

        vk.vkCmdCopyImage(slot.command,
            source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            slot.shared_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1, &copy);

        VkMemoryBarrier source_done{
            VK_STRUCTURE_TYPE_MEMORY_BARRIER};

        source_done.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        source_done.dstAccessMask =
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

        vk.vkCmdPipelineBarrier(slot.command,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0, 1, &source_done, 0, nullptr, 0, nullptr);

        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = family;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = 0;

        vk.vkCmdPipelineBarrier(slot.command,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0, 0, nullptr, 0, nullptr, 1, &barrier);

        if (vk.vkEndCommandBuffer(slot.command) != VK_SUCCESS) {
            return false;
        }

        uint64_t acquire_key = 0;
        uint64_t release_key = 1;
        uint32_t timeout = 5000;

        VkWin32KeyedMutexAcquireReleaseInfoKHR keys{
            VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR};

        keys.acquireCount = 1;
        keys.pAcquireSyncs = &slot.shared_memory;
        keys.pAcquireKeys = &acquire_key;
        keys.pAcquireTimeouts = &timeout;
        keys.releaseCount = 1;
        keys.pReleaseSyncs = &slot.shared_memory;
        keys.pReleaseKeys = &release_key;

        VkSubmitInfo submit{
            VK_STRUCTURE_TYPE_SUBMIT_INFO, &keys};

        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &slot.command;

        if (vk.vkQueueSubmit(
                queue, 1, &submit, slot.fence) != VK_SUCCESS) {
            return false;
        }

        return true;
    }

    bool PresentSlotImage(PresentSlot& slot) {
        auto& vk = VULKAN_HPP_DEFAULT_DISPATCHER;

        const auto device =
            static_cast<VkDevice>(instance.GetDevice());

        if (vk.vkWaitForFences(
                device, 1, &slot.fence, VK_TRUE,
                10000000000ULL) != VK_SUCCESS) {
            return false;
        }

        if (slot.mutex->AcquireSync(1, 5000) != S_OK) {
            return false;
        }

        Microsoft::WRL::ComPtr<ID3D11Texture2D> back;

        const HRESULT result = swapchain->GetBuffer(
            0, IID_PPV_ARGS(back.GetAddressOf()));

        if (SUCCEEDED(result)) {
            context->CopyResource(back.Get(), slot.texture.Get());
            context->Flush();
        }

        const HRESULT released = slot.mutex->ReleaseSync(0);

        if (FAILED(result) || released != S_OK) {
            return false;
        }

        const HRESULT presented = swapchain->Present(sync_interval, present_flags);

        if (FAILED(presented)) {
            LOG_ERROR(Render_Vulkan,
                "HYBRID-HDR3: DXGI Present failed {:08x}",
                static_cast<uint32_t>(presented));
            return false;
        }

        return true;
    }

    void PresenterLoop() {
        SetThreadDescription(
            GetCurrentThread(), L"shadGT:HybridPresenter");

        for (;;) {
            {
                std::unique_lock lock(queue_mutex);

                queue_cv.wait(lock, [this] {
                    return pending != 0 || stopping;
                });

                if (pending == 0 && stopping) {
                    break;
                }
            }

            const bool result =
                PresentSlotImage(slots[read_slot]);

            {
                std::lock_guard lock(queue_mutex);

                if (!result) {
                    worker_failed = true;
                } else {
                    read_slot = (read_slot + 1) % slot_count;
                    --pending;
                }
            }

            queue_cv.notify_all();

            if (!result) {
                LOG_ERROR(Render_Vulkan,
                    "HYBRID-ASYNC: presentation failed");
                break;
            }
        }
    }

    bool ImportTexture(PresentSlot& slot,
                       VkDevice device, VkPhysicalDevice gpu,
                       HANDLE handle, uint32_t width,
                       uint32_t height) {
        auto& vk = VULKAN_HPP_DEFAULT_DISPATCHER;

        constexpr auto type =
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;

        auto get_handle_properties =
            reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
                vk.vkGetDeviceProcAddr(device,
                    "vkGetMemoryWin32HandlePropertiesKHR"));

        if (!get_handle_properties) {
            return false;
        }

        VkPhysicalDeviceExternalImageFormatInfo ext{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};

        ext.handleType = type;

        VkPhysicalDeviceImageFormatInfo2 fi{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &ext};

        fi.format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        fi.type = VK_IMAGE_TYPE_2D;
        fi.tiling = VK_IMAGE_TILING_OPTIMAL;
        fi.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

        VkExternalImageFormatProperties ep{
            VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};

        VkImageFormatProperties2 fp{
            VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &ep};

        if (vk.vkGetPhysicalDeviceImageFormatProperties2(
                gpu, &fi, &fp) != VK_SUCCESS ||
            !(ep.externalMemoryProperties.externalMemoryFeatures &
              VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
            return false;
        }

        VkExternalMemoryImageCreateInfo external{
            VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};

        external.handleTypes = type;

        VkImageCreateInfo info{
            VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};

        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = fi.format;
        info.extent = {width, height, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = fi.usage;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (vk.vkCreateImage(
                device, &info, nullptr, &slot.shared_image) != VK_SUCCESS) {
            return false;
        }

        VkMemoryRequirements req{};
        vk.vkGetImageMemoryRequirements(device, slot.shared_image, &req);

        VkMemoryWin32HandlePropertiesKHR hp{
            VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};

        if (get_handle_properties(
                device, type, handle, &hp) != VK_SUCCESS) {
            return false;
        }

        uint32_t bits = req.memoryTypeBits & hp.memoryTypeBits;

        if (!bits) {
            return false;
        }

        uint32_t index = 0;

        while (!(bits & (1u << index))) {
            ++index;
        }

        VkMemoryDedicatedAllocateInfo dedicated{
            VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};

        dedicated.image = slot.shared_image;

        VkImportMemoryWin32HandleInfoKHR import{
            VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
            &dedicated};

        import.handleType = type;
        import.handle = handle;

        VkMemoryAllocateInfo allocation{
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import};

        allocation.allocationSize = req.size;
        allocation.memoryTypeIndex = index;

        if (vk.vkAllocateMemory(device, &allocation,
                nullptr, &slot.shared_memory) != VK_SUCCESS) {
            return false;
        }

        return vk.vkBindImageMemory(
            device, slot.shared_image, slot.shared_memory, 0) == VK_SUCCESS;
    }

    void Destroy() {
        {
            std::lock_guard lock(queue_mutex);
            stopping = true;
        }

        queue_cv.notify_all();

        if (worker.joinable()) {
            worker.join();
        }

        auto& vk = VULKAN_HPP_DEFAULT_DISPATCHER;

        const auto device =
            static_cast<VkDevice>(instance.GetDevice());

        for (auto& slot : slots) {
            if (slot.fence) {
                vk.vkDestroyFence(device, slot.fence, nullptr);
            }

        }

        if (pool) {
            vk.vkDestroyCommandPool(device, pool, nullptr);
        }

        for (auto image : render_images) {
            vk.vkDestroyImage(device, image, nullptr);
        }

        for (auto memory : render_memory) {
            vk.vkFreeMemory(device, memory, nullptr);
        }

        for (auto& slot : slots) {
            if (slot.shared_image) {
                vk.vkDestroyImage(device, slot.shared_image, nullptr);
            }

            if (slot.shared_memory) {
                vk.vkFreeMemory(device, slot.shared_memory, nullptr);
            }
        }

        if (context) {
            context->ClearState();
            context->Flush();
        }

        for (auto& slot : slots) {
            slot.mutex.Reset();
            slot.texture.Reset();
        }

        swapchain.Reset();

        if (context) {
            context->ClearState();
            context->Flush();
        }
        context.Reset();
        d3d.Reset();

        if (d3d_module) FreeLibrary(d3d_module);
        if (dxgi_module) FreeLibrary(dxgi_module);
    }

    struct PresentSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<IDXGIKeyedMutex> mutex;

        VkImage shared_image{};
        VkDeviceMemory shared_memory{};
        VkCommandBuffer command{};
        VkFence fence{};
    };

    static constexpr uint32_t slot_count = 3;
    std::array<PresentSlot, slot_count> slots{};
    uint32_t next_slot{};
    uint32_t read_slot{};
    uint32_t pending{};
    UINT sync_interval{1};
    UINT present_flags{};

    bool worker_failed{};
    bool stopping{};

    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::thread worker;

    const Instance& instance;
#ifdef RYTY_GPU
    HybridDlssGBackend* hybrid_dlssg{};
#endif

    HMODULE dxgi_module{};
    HMODULE d3d_module{};

    DevicePtr d3d;
    ContextPtr context;

    Microsoft::WRL::ComPtr<IDXGISwapChain3> swapchain;

    std::vector<VkImage> render_images;
    std::vector<VkDeviceMemory> render_memory;

    VkCommandPool pool{};

    uint32_t frame_width{};
    uint32_t frame_height{};
};

#endif
