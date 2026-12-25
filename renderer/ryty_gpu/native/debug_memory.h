// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef RYGT_VR_DEV
#include <mutex>
#include <unordered_map>
#include <vk_mem_alloc.h>

/// DIAG-GT7-883 (test builds): which memory a buffer lies in, asked by its handle.
namespace Native::DebugMemory {
struct Known {
    VkMemoryPropertyFlags flags = 0;
    VkDeviceSize size = 0;
};
inline std::mutex g_mutex;
inline std::unordered_map<VkBuffer, Known> g_known;
inline void Note(VmaAllocator allocator, VkBuffer buffer, const VmaAllocationInfo& info) {
    Known known{.size = info.size};
    vmaGetMemoryTypeProperties(allocator, info.memoryType, &known.flags);
    std::scoped_lock lock{g_mutex};
    g_known[buffer] = known;
}
/// "card", "card, seen by the processor", "PC" (read over the bus) or "?" (made elsewhere).
inline const char* Where(VkBuffer buffer) {
    std::scoped_lock lock{g_mutex};
    const auto it = g_known.find(buffer);
    if (it == g_known.end()) return "?";
    if (!(it->second.flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return "PC";
    return it->second.flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "card, seen by the processor" : "card";
}
} // namespace Native::DebugMemory
#endif
