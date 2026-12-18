#ifdef _WIN32
#include "prx/libkernel/DirectMemory/DmabufBacking.hpp"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>

namespace DmabufBacking {
namespace {

struct Gpu {
    bool ok = false;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t memoryType = 0;
    PFN_vkAllocateMemory allocate = nullptr;
    PFN_vkFreeMemory free = nullptr;
    PFN_vkGetMemoryFdKHR getFd = nullptr;
    std::uint8_t uuid[VK_UUID_SIZE]{};
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE]{};
    using FdToHandle = LONG(CDECL*)(int, unsigned int, unsigned int, HANDLE*);
    FdToHandle fdToHandle = nullptr;
    std::atomic<std::uint64_t> nextId{1};
    std::atomic<std::uint64_t> liveBytes{0};
    std::atomic<std::uint64_t> count{0};
};

void Log(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::fprintf(stderr, "[FEAT-RT-087] ");
    std::vfprintf(stderr, format, args);
    std::fputc('\n', stderr);
    std::fflush(stderr);
    va_end(args);
}

// FEAT-RT-161: SHARED_DMABUF=1 forces dma-bufs on, any other set value turns them off, and unset
// leaves the default: on under Wine/Proton when the GPU is AMD (vendor 0x1002), off elsewhere.
enum class Mode { Off, Forced, Default };

Mode Requested() {
    const char* env = std::getenv("SHARED_DMABUF");
    if (!env || !env[0]) return Mode::Default;
    return env[0] == '1' ? Mode::Forced : Mode::Off;
}

Gpu& Init() {
    static Gpu gpu;
    static std::once_flag once;
    std::call_once(once, [] {
        const Mode mode = Requested();
        const auto fail = [mode](const char* why) {
            Log("off (%s): %s; direct memory stays in pagefile sections",
                mode == Mode::Forced ? "SHARED_DMABUF=1" : "default", why);
        };
        const HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        gpu.fdToHandle = ntdll ? reinterpret_cast<Gpu::FdToHandle>(GetProcAddress(ntdll, "wine_server_fd_to_handle")) : nullptr;
        if (!gpu.fdToHandle) return fail("not running under Wine");
        const HMODULE vulkan = LoadLibraryA("vulkan-1.dll");
        if (!vulkan) return fail("no vulkan-1.dll");
        const auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vulkan, "vkGetInstanceProcAddr"));
        const auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "RyGT direct memory", 1, nullptr, 0, VK_API_VERSION_1_2};
        VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
        if (!createInstance || createInstance(&instanceInfo, nullptr, &gpu.instance) != VK_SUCCESS) return fail("vkCreateInstance failed");
        const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(gpu.instance, "vkEnumeratePhysicalDevices"));
        const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(gpu.instance, "vkGetPhysicalDeviceProperties"));
        const auto memoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa(gpu.instance, "vkGetPhysicalDeviceMemoryProperties"));
        const auto extensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(gipa(gpu.instance, "vkEnumerateDeviceExtensionProperties"));
        const auto createDevice = reinterpret_cast<PFN_vkCreateDevice>(gipa(gpu.instance, "vkCreateDevice"));
        const auto deviceProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(gpu.instance, "vkGetDeviceProcAddr"));
        uint32_t n = 8;
        VkPhysicalDevice devices[8]{};
        if (enumerate(gpu.instance, &n, devices) < 0 || n == 0) return fail("no Vulkan device");
        VkPhysicalDevice physical = devices[0];
        for (uint32_t i = 0; i < n; ++i) {
            VkPhysicalDeviceProperties p{};
            properties(devices[i], &p);
            if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { physical = devices[i]; break; }
        }
        VkPhysicalDeviceProperties chosen{};
        properties(physical, &chosen);
        if (mode == Mode::Default) {
            // The renderer picks its device later, from its own settings (device UUID, gpu_id), which
            // this module cannot read. Only with one GPU (CPU renderers such as lavapipe aside) is it
            // certain both use the same one; the renderer also checks the UUID before importing.
            uint32_t gpus = 0;
            for (uint32_t i = 0; i < n; ++i) {
                VkPhysicalDeviceProperties p{};
                properties(devices[i], &p);
                if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) { ++gpus; physical = devices[i]; chosen = p; }
            }
            const char* why = gpus > 1 ? "on by default only with a single GPU, and this machine has several"
                              : gpus == 0 ? "on by default only with a GPU, and Vulkan lists only CPU renderers"
                              : chosen.vendorID != 0x1002 ? "on by default only under Wine with an AMD GPU"
                                                          : nullptr;
            if (why) {
                if (const auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(gipa(gpu.instance, "vkDestroyInstance"))) destroy(gpu.instance, nullptr);
                gpu.instance = VK_NULL_HANDLE;
                Log("off (default): %s (%s); SHARED_DMABUF=1 forces it", why, gpus == 1 ? chosen.deviceName : "-");
                return;
            }
        }
        std::memcpy(gpu.name, chosen.deviceName, sizeof(gpu.name));
        if (const auto properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gipa(gpu.instance, "vkGetPhysicalDeviceProperties2"))) {
            VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceProperties2 both{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
            properties2(physical, &both);
            std::memcpy(gpu.uuid, id.deviceUUID, sizeof(gpu.uuid));
        }
        uint32_t extensionCount = 0;
        extensions(physical, nullptr, &extensionCount, nullptr);
        auto* list = new VkExtensionProperties[extensionCount];
        extensions(physical, nullptr, &extensionCount, list);
        bool fd = false, dmabuf = false;
        for (uint32_t i = 0; i < extensionCount; ++i) {
            fd |= std::strcmp(list[i].extensionName, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) == 0;
            dmabuf |= std::strcmp(list[i].extensionName, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) == 0;
        }
        delete[] list;
        if (!fd || !dmabuf) return fail("this Wine hides VK_KHR_external_memory_fd / VK_EXT_external_memory_dma_buf");
        VkPhysicalDeviceMemoryProperties memory{};
        memoryProperties(physical, &memory);
        constexpr VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        int type = -1;
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            const auto flags = memory.memoryTypes[i].propertyFlags;
            if ((flags & want) == want && !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = static_cast<int>(i); break; }
        }
        if (type < 0) return fail("no cached host memory type");
        gpu.memoryType = static_cast<uint32_t>(type);
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
        const char* enabled[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME};
        VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &queue, 0, nullptr, 2, enabled, nullptr};
        if (createDevice(physical, &deviceInfo, nullptr, &gpu.device) != VK_SUCCESS) return fail("vkCreateDevice failed");
        gpu.allocate = reinterpret_cast<PFN_vkAllocateMemory>(deviceProc(gpu.device, "vkAllocateMemory"));
        gpu.free = reinterpret_cast<PFN_vkFreeMemory>(deviceProc(gpu.device, "vkFreeMemory"));
        gpu.getFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(deviceProc(gpu.device, "vkGetMemoryFdKHR"));
        if (!gpu.allocate || !gpu.free || !gpu.getFd) return fail("missing device functions");
        gpu.ok = true;
        Log("on (%s): guest direct memory is GPU-shared (dma-buf) on %s, memory type %u",
            mode == Mode::Forced ? "SHARED_DMABUF=1" : "default under Wine with an AMD GPU", chosen.deviceName, gpu.memoryType);
    });
    return gpu;
}

}

bool Enabled() {
    static const bool enabled = [] {
        if (Requested() == Mode::Off) {
            Log("off (SHARED_DMABUF set, not 1): direct memory stays in pagefile sections");
            return false;
        }
        return Init().ok;
    }();
    return enabled;
}

static void ConsumeFd(Gpu& gpu, int fd, std::uint64_t size) {
    VkImportMemoryFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd};
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import, size, gpu.memoryType};
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (const VkResult r = gpu.allocate(gpu.device, &info, nullptr, &memory); r == VK_SUCCESS) {
        gpu.free(gpu.device, memory, nullptr);
    } else {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 4) Log("could not close a dma-buf fd (import %d); its buffer stays alive", r);
    }
}

bool Allocate(std::size_t bytes, Allocation& out) {
    if (!Enabled()) return false;
    Gpu& gpu = Init();
    constexpr std::uint64_t Granularity = 64 * 1024;
    const std::uint64_t size = (static_cast<std::uint64_t>(bytes) + Granularity - 1) & ~(Granularity - 1);
    VkExportMemoryAllocateInfo exportInfo{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exportInfo, size, gpu.memoryType};
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (const VkResult r = gpu.allocate(gpu.device, &info, nullptr, &memory); r != VK_SUCCESS) {
        Log("allocation of 0x%llx bytes failed (%d); this block uses a pagefile section", static_cast<unsigned long long>(size), r);
        return false;
    }
    VkMemoryGetFdInfoKHR fdInfo{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, memory, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    int fd = -1;
    const VkResult exported = gpu.getFd(gpu.device, &fdInfo, &fd);
    if (exported != VK_SUCCESS || fd < 0) {
        Log("export failed (%d)", exported);
        gpu.free(gpu.device, memory, nullptr);
        return false;
    }
    HANDLE file = nullptr;
    const LONG wrapped = gpu.fdToHandle(fd, GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | SYNCHRONIZE, 0, &file);
    ConsumeFd(gpu, fd, size);
    if (const LONG status = wrapped; status != 0 || !file) {
        Log("wine_server_fd_to_handle failed (0x%lx)", static_cast<unsigned long>(status));
        gpu.free(gpu.device, memory, nullptr);
        return false;
    }
    HANDLE section = CreateFileMappingW(file, nullptr, PAGE_EXECUTE_READWRITE, static_cast<DWORD>(size >> 32), static_cast<DWORD>(size), nullptr);
    if (!section) {
        Log("CreateFileMapping over the dma-buf failed (%lu)", GetLastError());
        CloseHandle(file);
        gpu.free(gpu.device, memory, nullptr);
        return false;
    }
    out.section = section;
    out.file = file;
    out.size = size;
    out.id = gpu.nextId.fetch_add(1);
    out.memory = memory;
    const auto live = gpu.liveBytes.fetch_add(size) + size;
    const auto count = gpu.count.fetch_add(1) + 1;
    if (count <= 8 || (count & (count - 1)) == 0) {
        Log("allocation %llu: 0x%llx bytes (%llu MiB live)", static_cast<unsigned long long>(count),
            static_cast<unsigned long long>(size), static_cast<unsigned long long>(live >> 20));
    }
    return true;
}

namespace {
struct Pool {
    Allocation whole;
    std::uint8_t* zeroView = nullptr;
};
std::mutex g_poolLock;
std::map<std::uint64_t, Pool> g_pools;
constexpr std::uint64_t PoolBytes = 1ull << 30;
}

bool AllocateAt(std::uint64_t phys, std::size_t bytes, Allocation& out) {
    if (!Enabled() || bytes == 0) return false;
    constexpr std::uint64_t Granularity = 64 * 1024;
    const std::uint64_t window = phys / PoolBytes;
    if ((phys % Granularity) != 0 || (phys + bytes - 1) / PoolBytes != window) return false;
    std::lock_guard lock(g_poolLock);
    auto it = g_pools.find(window);
    if (it == g_pools.end()) {
        Pool pool;
        if (!Allocate(PoolBytes, pool.whole)) return false;
        pool.zeroView = static_cast<std::uint8_t*>(MapViewOfFile(pool.whole.section, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(PoolBytes)));
        Log("pool for guest physical 0x%llx-0x%llx (backing %llu), zeroing view %p", static_cast<unsigned long long>(window * PoolBytes),
            static_cast<unsigned long long>((window + 1) * PoolBytes), static_cast<unsigned long long>(pool.whole.id), static_cast<void*>(pool.zeroView));
        it = g_pools.emplace(window, pool).first;
    }
    out = it->second.whole;
    out.poolOffset = phys - window * PoolBytes;
    out.pooled = true;
    if (it->second.zeroView) std::memset(it->second.zeroView + out.poolOffset, 0, bytes);
    return true;
}

bool Device(std::uint8_t (&uuid)[16], const char*& name) {
    if (!Enabled()) return false;
    const Gpu& gpu = Init();
    std::memcpy(uuid, gpu.uuid, sizeof(uuid));
    name = gpu.name;
    return true;
}

int ExportFd(const Allocation& allocation) {
    if (!allocation.memory) return -1;
    Gpu& gpu = Init();
    VkMemoryGetFdInfoKHR fdInfo{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr,
                                static_cast<VkDeviceMemory>(allocation.memory), VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    int fd = -1;
    return gpu.getFd(gpu.device, &fdInfo, &fd) == VK_SUCCESS ? fd : -1;
}

void Free(Allocation& allocation) {
    if (allocation.pooled) { allocation = {}; return; }
    if (allocation.section) CloseHandle(allocation.section);
    if (allocation.file) CloseHandle(allocation.file);
    if (allocation.memory) Init().free(Init().device, static_cast<VkDeviceMemory>(allocation.memory), nullptr);
    if (allocation.size) Init().liveBytes.fetch_sub(allocation.size);
    allocation = {};
}

}
#endif
