// FIX-GT7-905: does the graphics card's import of host memory lose bytes the game writes meanwhile, and does ImportHold stop that?
// A program of its own (no game, no renderer): clang++ -std=c++23 -O2 -I renderer/src -I <Vulkan-Headers>/include renderer/tests/import_hold_test.cpp
// Argument: seconds for each part (3). Exit code 1 when a byte was lost with the hold on.
#define NOMINMAX
#define VK_NO_PROTOTYPES
#include <algorithm>
#include <cstring>
#include <thread>
#include <vulkan/vulkan.h>

#include "video_core/buffer_cache/import_hold.h"

using VideoCore::ImportHold::Scope;

static LONG CALLBACK OnFault(EXCEPTION_POINTERS* info) {
    const auto* const record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->ExceptionInformation[0] != 1) return EXCEPTION_CONTINUE_SEARCH;
    if (VideoCore::ImportHold::Awaited(record->ExceptionInformation[1])) return EXCEPTION_CONTINUE_EXECUTION;
    MEMORY_BASIC_INFORMATION at{}; // the import ended between the write and this handler
    VirtualQuery(reinterpret_cast<void*>(record->ExceptionInformation[1]), &at, sizeof(at));
    return at.Protect == PAGE_READWRITE ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char** argv) {
    const double seconds = argc > 1 ? std::atof(argv[1]) : 3.0;
    constexpr size_t Size = 2 << 20, Page = 4096;
    const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, Size, nullptr);
    auto* const game = static_cast<volatile u8*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, Size));
    void* const alias = MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, Size);
    std::memset(const_cast<u8*>(game), 1, Size);
    AddVectoredExceptionHandler(1, OnFault);

    const HMODULE lib = LoadLibraryW(L"vulkan-1.dll");
    const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(lib, "vkGetInstanceProcAddr"));
    VkInstance instance{};
#define LOAD(name) const auto name = reinterpret_cast<PFN_##name>(get(instance, #name))
    LOAD(vkCreateInstance);
    const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "import_hold_test", 0, "", 0, VK_API_VERSION_1_3};
    const VkInstanceCreateInfo made{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app};
    if (vkCreateInstance(&made, nullptr, &instance) != VK_SUCCESS) return 2;
    LOAD(vkEnumeratePhysicalDevices); LOAD(vkGetPhysicalDeviceProperties); LOAD(vkCreateDevice); LOAD(vkAllocateMemory); LOAD(vkFreeMemory);
    LOAD(vkGetMemoryHostPointerPropertiesEXT);
    u32 count = 8;
    VkPhysicalDevice cards[8]{}, card{};
    vkEnumeratePhysicalDevices(instance, &count, cards);
    VkPhysicalDeviceProperties about{};
    for (u32 i = 0; i < count; ++i) { // a discrete card, as the game takes
        vkGetPhysicalDeviceProperties(cards[i], &about);
        if (card = cards[i]; about.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) break;
    }
    std::printf("card: %s\n", about.deviceName);
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
    const char* const extension = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    VkPhysicalDeviceBufferDeviceAddressFeatures address{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, nullptr, VK_TRUE};
    const VkDeviceCreateInfo wanted{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &address, 0, 1, &queue, 0, nullptr, 1, &extension};
    VkDevice device{};
    if (vkCreateDevice(card, &wanted, nullptr, &device) != VK_SUCCESS) return 2;
    VkMemoryHostPointerPropertiesEXT types{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    vkGetMemoryHostPointerPropertiesEXT(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, alias, &types);
    const VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    const VkImportMemoryHostPointerInfoEXT import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, &flags, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, alias};
    u32 type = 0;
    while (!(types.memoryTypeBits >> type & 1)) ++type;
    const VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import, Size, type};

    const auto part = [&](const char* name, bool imports, bool hold) {
        std::atomic<bool> stop{false};
        u64 rounds = 0, first = 0, other = 0, calls = 0;
        std::thread writer([&] {
            u8 value = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                ++value, ++rounds;
                for (size_t at = 0; at < Size; at += Page) game[at] = value, game[at + 64] = value;
                for (size_t at = 0; at < Size; at += Page) first += game[at] != value, other += game[at + 64] != value;
            }
        });
        // Two that change protections and share a lock: one takes it inside, one outside. They must not stop the import for good.
        std::mutex map;
        std::vector<std::thread> watchers;
        for (int k = 0; hold && k < 2; ++k) watchers.emplace_back([&, k] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (k) {
                    std::scoped_lock lock{map};
                    std::this_thread::yield();
                    const VideoCore::ImportHold::Watching watching{VAddr(game) + k * 0x4000, VAddr(game) + k * 0x4000 + 0x4000};
                } else {
                    const VideoCore::ImportHold::Watching watching{VAddr(game) + k * 0x4000, VAddr(game) + k * 0x4000 + 0x4000};
                    std::this_thread::yield();
                    std::scoped_lock lock{map};
                }
                for (int n = 0; n < 2000; ++n) YieldProcessor(); // as in the game, not all the time
            }
        });
        const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < end) {
            VkDeviceMemory memory{};
            if (!imports) {
                Sleep(1);
                continue;
            }
            if (hold) {
                const Scope scope{reinterpret_cast<VAddr>(game), reinterpret_cast<VAddr>(game) + Size};
                if (vkAllocateMemory(device, &info, nullptr, &memory) != VK_SUCCESS) std::exit(2);
            } else if (vkAllocateMemory(device, &info, nullptr, &memory) != VK_SUCCESS) {
                std::exit(2);
            }
            vkFreeMemory(device, memory, nullptr);
            ++calls;
        }
        stop = true;
        writer.join();
        for (auto& watcher : watchers) watcher.join();
        std::printf("%-22s %7llu imports, %8llu rounds of writes, lost: %llu at page starts, %llu elsewhere\n", name, calls, rounds, first, other);
        return first;
    };
    part("no import", false, false);
    const u64 without = part("import", true, false), with = part("import with the hold", true, true);
    // Windows' own writes: they fail while a piece is held, and Retried has them done.
    const auto reads = [&](const char* name, bool again) {
        wchar_t folder[MAX_PATH], path[MAX_PATH];
        GetTempPathW(MAX_PATH, folder), GetTempFileNameW(folder, L"ih", 0, path);
        const HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        std::vector<u8> bytes(65536, 7);
        DWORD done = 0;
        WriteFile(file, bytes.data(), DWORD(bytes.size()), &done, nullptr);
        std::atomic<bool> stop{false};
        u64 calls = 0, failed = 0;
        DWORD error = 0;
        std::thread reader([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                BOOL result = FALSE;
                const auto call = [&] {
                    SetFilePointer(file, 0, nullptr, FILE_BEGIN);
                    result = ReadFile(file, const_cast<u8*>(game) + 0x10000, 65536, &done, nullptr);
                    return !result && (GetLastError() == ERROR_NOACCESS || GetLastError() == ERROR_INVALID_USER_BUFFER);
                };
                if (again) VideoCore::ImportHold::Retried(const_cast<u8*>(game) + 0x10000, 65536, call);
                else call();
                if (!result && !failed) error = GetLastError();
                ++calls, failed += !result;
            }
        });
        const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < end) {
            VkDeviceMemory memory{};
            {
                const Scope scope{reinterpret_cast<VAddr>(game), reinterpret_cast<VAddr>(game) + Size};
                if (vkAllocateMemory(device, &info, nullptr, &memory) != VK_SUCCESS) std::exit(2);
            }
            vkFreeMemory(device, memory, nullptr);
            for (int n = 0; n < 20000; ++n) YieldProcessor();
        }
        stop = true;
        reader.join();
        CloseHandle(file);
        std::printf("%-22s %7llu reads, %llu failed (error %lu)\n", name, calls, failed, error);
        return failed;
    };
    reads("reads as they were", false);
    const u64 failed = reads("reads with Retried", true);
    std::printf("imports that went ahead without the hold: %llu\n", VideoCore::ImportHold::g_unheld.load());
    std::printf("%s\n", with || failed ? "FAIL" : without ? "PASS: the hold keeps every byte" : "nothing was lost without it either: says nothing on this PC");
    return with || failed ? 1 : 0;
}
