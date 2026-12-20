#pragma once
#ifdef _WIN32
#include <cstddef>
#include <cstdint>
#include <windows.h>

namespace DmabufBacking {

struct Allocation {
    HANDLE section = nullptr;
    HANDLE file = nullptr;
    std::uint64_t size = 0;
    std::uint64_t id = 0;
    void* memory = nullptr;
    std::uint64_t poolOffset = 0;
    bool pooled = false;
};

bool Enabled();
bool Allocate(std::size_t bytes, Allocation& out);
bool AllocateAt(std::uint64_t phys, std::size_t bytes, Allocation& out);
void Free(Allocation& allocation);
int ExportFd(const Allocation& allocation);
bool Device(std::uint8_t (&uuid)[16], const char*& name);

}
#endif
