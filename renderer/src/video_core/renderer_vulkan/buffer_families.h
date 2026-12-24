// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

/// PERF-SGT-496: the queue families that buffers are made for. Two while the card's second queue is in use, so that both
/// queues use any buffer without handing it over. Set as the device is made, before its first buffer. (Pictures stay with the
/// graphics family: the second queue's jobs use none.)
struct BufferFamilies {
    std::array<u32, 2> index{};
    u32 count = 0;
};
inline BufferFamilies g_buffer_families;

inline void ShareBuffer(VkBufferCreateInfo& info) {
    if (g_buffer_families.count == 2) {
        info.sharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = g_buffer_families.count;
        info.pQueueFamilyIndices = g_buffer_families.index.data();
    }
}

inline void ShareBuffer(vk::BufferCreateInfo& info) {
    if (g_buffer_families.count == 2) {
        info.sharingMode = vk::SharingMode::eConcurrent;
        info.queueFamilyIndexCount = g_buffer_families.count;
        info.pQueueFamilyIndices = g_buffer_families.index.data();
    }
}

} // namespace Vulkan
