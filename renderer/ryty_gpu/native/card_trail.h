// DIAG-GT7-737: what the card was at when it got lost. SHADGT_VR_TRAIL=1: the card notes the start and the end of each pass and
// compute job, the start of each draw and the end of every eighth (VK_AMD_buffer_marker). Unlike SHADGT_GPU_MARKERS the game's
// draws keep their ways of being recorded. After a loss Report names what had begun and not ended.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan::CardTrail {
inline constexpr u32 kKept = 1u << 17;
struct Work {
    u32 id;
    char kind; ///< P a pass, S the sharp view's, C compute, I compute with a count from memory, D a draw, M some of S's commands
    bool ends; ///< the card notes the end too
    VkPipeline pipeline;
    std::array<u32, 3> size;
};
inline std::atomic<bool> g_on{false};
inline std::atomic<u32> g_next{1};
inline std::unique_ptr<Work[]> g_works;
inline u32* g_seen{}; ///< two words each: started, ended
inline VkBuffer g_buffer{};
inline PFN_vkCmdWriteBufferMarkerAMD g_write{};
inline std::mutex g_names_mutex;
inline std::unordered_map<VkPipeline, std::string> g_names;

inline bool Wanted() {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_TRAIL");
        return env && env[0] == '1';
    }();
    return wanted;
}
inline bool On() {
    return g_on.load(std::memory_order_relaxed);
}
inline void Name(VkPipeline pipeline, const std::string& name) {
    if (!Wanted()) return;
    std::scoped_lock lock{g_names_mutex};
    g_names[pipeline] = name;
}
/// After the device was made with VK_AMD_buffer_marker.
inline void Start(VmaAllocator allocator, VkDevice device) {
    if (!Wanted() || On()) return;
    g_write = reinterpret_cast<PFN_vkCmdWriteBufferMarkerAMD>(
        VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(device, "vkCmdWriteBufferMarkerAMD"));
    const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                  .size = u64{kKept} * 8,
                                  .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo host{
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
    VmaAllocation memory{};
    VmaAllocationInfo made{};
    if (!g_write || vmaCreateBuffer(allocator, &info, &host, &g_buffer, &memory, &made) != VK_SUCCESS) {
        std::fprintf(stderr, "[trail] not to be had: the driver has no markers\n");
        return;
    }
    g_seen = static_cast<u32*>(made.pMappedData);
    std::fill_n(g_seen, kKept * 2, 0u);
    g_works = std::make_unique<Work[]>(kKept);
    g_on = true;
    std::fprintf(stderr, "[trail] the card notes each pass, job and draw\n");
}
inline void Write(VkCommandBuffer cmd, u32 id, bool end) {
    g_write(cmd, end ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_buffer,
            u64{id % kKept} * 8 + (end ? 4 : 0), id);
}
inline u32 Begin(VkCommandBuffer cmd, char kind, VkPipeline pipeline, u32 x, u32 y, u32 z, bool ends = true) {
    if (!On()) return 0;
    const u32 id = g_next.fetch_add(1, std::memory_order_relaxed);
    g_works[id % kKept] = {id, kind, ends, pipeline, {x, y, z}};
    Write(cmd, id, false);
    return id;
}
inline void End(VkCommandBuffer cmd, u32 id) {
    if (id != 0) Write(cmd, id, true);
}
inline std::string Tell(const Work& w) {
    char text[96];
    std::snprintf(text, sizeof(text), "%u %c %u %u %u ", w.id, w.kind, w.size[0], w.size[1], w.size[2]);
    const auto name = g_names.find(w.pipeline);
    return text + (name == g_names.end() ? std::string{w.pipeline ? "host" : ""} : name->second);
}
/// Once the device is lost, and when a frame takes too long.
inline void Report(const char* why) {
    if (!On()) return;
    std::scoped_lock lock{g_names_mutex};
    const u32 next = g_next.load();
    const u32 first = next > kKept ? next - kKept + 256 : 1;
    u32 open = 0, begun = 0, last_draw_end = 0;
    for (u32 id = first; id < next; ++id) {
        const Work w = g_works[id % kKept];
        const u32 at = id % kKept;
        if (w.id != id || g_seen[at * 2] != id) continue;
        begun = id;
        if (w.ends && g_seen[at * 2 + 1] == id && (w.kind == 'D' || w.kind == 'M')) last_draw_end = id;
    }
    std::fprintf(stderr, "[trail] %s: recorded up to %u, begun up to %u, last draw known to be done %u\n", why, next - 1, begun, last_draw_end);
    for (u32 id = first; id < next && open < 400; ++id) {
        const Work w = g_works[id % kKept];
        const u32 at = id % kKept;
        if (w.id != id || g_seen[at * 2] != id) continue;
        const bool done = w.ends && g_seen[at * 2 + 1] == id;
        if (done || ((w.kind == 'D' || w.kind == 'M') && !w.ends && id < last_draw_end)) continue;
        std::fprintf(stderr, "[trail]   begun, not ended: %s\n", Tell(w).c_str());
        ++open;
    }
    std::fflush(stderr);
}
} // namespace Vulkan::CardTrail
