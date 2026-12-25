// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-300 (SHADGT_VR_FOCUS=1): a second, sharp view of the part of the picture the eyes look at.
// Every Vulkan command goes through one table of functions. This takes the places of those a pass uses,
// keeps each eye-size, two-layer pass's commands with the state they began with, and runs them again
// after the pass with a part of the view enlarged, into pictures of their own ("twins"). Textures
// stay the wide view's: what reads the picture so far by its place in the view is right, only coarse.
// The three full-screen steps the picture goes through (fog, smoothing over time, final colour) read the
// twins instead, with a few of their constants changed ("steps"). That needs twins of the wide view's size.
// The interface looks the depth up by pixel: it gets the twin's.
// Test builds (RYGT_VR_DEV) with SHADGT_VR_FOCUS_TEST=1 only do what they are told: words in SHADGT_VR_TEST's file: "twin", "steps", "twincs" (image-size dispatches run twice too),
// "twinlog", "twinshot" (writes the pictures of one frame's large passes beside the file; with "steps"
// those of the steps and after).

#ifdef RYGT_OPENXR

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <span>
#include <bit>
#include <chrono>
#include <vector>

#include "ryty_vr_ab.h"
#include "ryty_vr_rain_patch.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_focus.h"
#include "ryty_gpu/native/card_trail.h"
#include "video_core/host_shaders/vr_spray_frag.h"
#include "video_core/host_shaders/vr_taa_frag.h"

namespace Vulkan::RytyVr {
namespace {

using Table = std::remove_cvref_t<decltype(VULKAN_HPP_DEFAULT_DISPATCHER)>;
/// PERF-GT7-385: a command kept for the second view: a function and what it needs, in the list's Room. (A
/// std::function behind a shared pointer with vectors of its own cost the command thread five to ten
/// allocations a draw, a fifth of its time.)
struct Command {
    void (*run)(const void*, VkCommandBuffer) = nullptr;
    const void* what = nullptr;
    void operator()(VkCommandBuffer to) const { run(what, to); }
};
template <typename T>
struct Span {
    const T* from = nullptr;
    u32 count = 0;
    const T* data() const { return from; }
    u32 size() const { return count; }
    bool empty() const { return count == 0; }
};
/// Memory that is given back as a whole, when its list is recorded anew.
class Room {
public:
    Room() = default;
    Room(const Room&) = delete;
    Room& operator=(const Room&) = delete;
    ~Room() { Clear(); }
    void* Take(size_t bytes) {
        bytes = (bytes + 15) & ~size_t{15};
        while (at == parts.size() || used + bytes > parts[at].size) {
            if (at < parts.size()) ++at, used = 0;
            if (at == parts.size()) {
                const size_t size = std::max<size_t>(bytes, std::min<size_t>(size_t{64} << (10 + std::min<size_t>(at, 4)), size_t{1} << 20));
                parts.push_back({std::unique_ptr<std::byte[]>(new std::byte[size]), size}); // aligned to 16
            }
        }
        void* const taken = parts[at].memory.get() + used;
        used += bytes;
        return taken;
    }
    template <typename T>
    T* Array(const T* from, u32 count) {
        static_assert(std::is_trivially_copyable_v<T> && alignof(T) <= 16);
        if (!from || count == 0) return nullptr;
        T* const to = static_cast<T*>(Take(sizeof(T) * count));
        std::memcpy(to, from, sizeof(T) * count);
        return to;
    }
    template <typename F>
    Command Keep(F&& function) {
        using Function = std::decay_t<F>;
        static_assert(alignof(Function) <= 16);
        auto* const kept = new (Take(sizeof(Function))) Function(std::forward<F>(function));
        if constexpr (!std::is_trivially_destructible_v<Function>) {
            leaving.emplace_back([](void* it) { static_cast<Function*>(it)->~Function(); }, kept);
        }
        return {[](const void* it, VkCommandBuffer to) { (*static_cast<const Function*>(it))(to); }, kept};
    }
    void Clear() {
        for (const auto& [destroy, it] : leaving) destroy(it);
        leaving.clear();
        at = used = 0;
    }

private:
    struct Part {
        std::unique_ptr<std::byte[]> memory;
        size_t size;
    };
    std::vector<Part> parts;
    std::vector<std::pair<void (*)(void*), void*>> leaving;
    size_t at = 0, used = 0;
};

bool (*g_word)(const char*){};
VmaAllocator g_allocator{};
VkDevice g_device{};
u32 g_side{};  // the wide view's
u32 g_sharp{}; // the twins'
bool g_apart = false; // SHADGT_VR_SHARP_PIXELS: the two may differ
/// Where the sharp view looks: its middle in the wide one (0 to 1) and how much it enlarges. Changes at flips.
struct Aim {
    float x = 0.5f, y = 0.5f, zoom_x = 1.0f, zoom_y = 1.0f;
    float jitter_x = 0.0f, jitter_y = 0.0f; ///< of the wide view, by its side (GFX-GT7-366)
    float dense = 1.0f;                     ///< FocusShown's
};
Aim g_aim;
bool g_fixed_zoom = false;
std::atomic<u64> g_flips{1}, g_since{1}; // frames, as the commands are replayed; when it was turned on
std::atomic<u64> g_presents{1};          // all frames, also those without a new eye picture
std::atomic<bool> g_on{}, g_compute{}, g_log{}, g_steps_on{};

/// Full-screen steps the finished picture goes through, each with its own way to read the twins.
/// The interface's shaders only look the depth up, by pixel.
/// Sky: the haze of courses with a sky that stands still (FIX-GT7-736); Fog's work, its constants elsewhere.
enum class Step : u8 { None, Fog, Smooth, Final, Sky, Depth };
// GFX-GT7-367: cfa125dd is the game's full TAA (SHADGT_VR_GAME_TAA=3), with 5ab75ff4's constants; unknown
// here, the sharp view read the wide view's TAA result, enlarged: no sharper than the rest.
// FIX-GT7-736: without 86833379 all of Road Atlanta was the wide view, enlarged, up to the letters.
constexpr std::array<std::pair<u32, Step>, 14> kSteps{{{0xfe46fd51, Step::Fog},
                                                       {0x86833379, Step::Sky},
                                                       {0x5ab75ff4, Step::Smooth},
                                                       {0xcfa125dd, Step::Smooth},
                                                       {0xdf75f23b, Step::Final},
                                                       {0x3d917449, Step::Depth},
                                                       {0xe636f112, Step::Depth},
                                                       {0xb4d8eead, Step::Depth},
                                                       {0x4b710c53, Step::Depth},
                                                       {0xf74903c8, Step::Depth},
                                                       {0x05ba82c6, Step::Depth},
                                                       {0xeaba226d, Step::Depth},
                                                       {0xdf9189f9, Step::Depth},   // GFX-GT7-787
                                                       {0xe21aace6, Step::Depth}}}; // GFX-GT7-735
/// A descriptor push with what it points to.
struct Kept {
    VkPipelineLayout layout{};
    std::vector<VkWriteDescriptorSet> writes;
    std::vector<std::vector<VkDescriptorImageInfo>> images;
    std::vector<std::vector<VkDescriptorBufferInfo>> buffers;
    std::vector<std::vector<VkBufferView>> texels;
};
/// The same in a list's Room.
struct Pushed {
    VkPipelineLayout layout{};
    Span<VkWriteDescriptorSet> writes;
};
struct VertexBinding {
    VkBuffer buffer{};
    VkDeviceSize offset = 0;
    u32 stride = 0;
};
/// What a draw takes its vertices from.
struct Vertices {
    std::array<VertexBinding, 2> bindings{};
    std::vector<VkVertexInputAttributeDescription2EXT> attributes;
    u32 base = 0, instances = 0, first_instance = 0; ///< no instances: not a draw that can be replaced
};
/// One draw of a step: what it was recorded with, and what its second run takes instead.
struct StepDraw {
    Step step{};
    std::shared_ptr<const Kept> wide;
    u32 constants_at = 0; ///< bytes into its first buffer
    std::vector<VkViewport> viewports;
    std::vector<VkRect2D> scissors;
    Vertices vertices;
    struct Told { ///< PERF-GT7-871: what lies in its first buffer, if that is known
        VkBuffer buffer{};
        VkDeviceSize offset = 0;
        u64 flip = 0;
        std::vector<u8> bytes;
    } told;
    std::shared_ptr<Kept> sharp; ///< null: not ready, drawn as any other
    VkDeviceSize triangle = 0;   ///< where its own three vertices are, if it has some
};

struct Pass {
    VkRenderingInfo info{};
    VkRenderingFragmentShadingRateAttachmentInfoKHR rates{};
    std::vector<VkRenderingAttachmentInfo> colors;
    VkRenderingAttachmentInfo depth{}, stencil{};
    std::vector<Command> commands;
    std::vector<std::shared_ptr<StepDraw>> steps;
    std::vector<std::pair<VkImage, VkImageLayout>> glass; ///< GFX-GT7-452: what its glass looks at
    u32 draws = 0;
    bool active = false;
};
struct List {
    bool tracked = false;
    u64 sequence = 0;
    Room room;
    struct Set {
        u64 part;
        u32 kind;
        u64 sequence;
        Command command;
    };
    std::vector<Set> state; ///< what is set now, a few dozen
    Pass pass;
    u32 measured = ~0u, measured_draws = 0; ///< "passstats"
    std::vector<VkViewport> viewports; ///< the wide view's, last set
    std::vector<VkRect2D> scissors;
    Step step{};
    bool window_places = false; ///< GFX-GT7-371: the bound program's vertices need the viewport's push constants
    VkPipelineLayout push_layout{}; ///< of the last push of them
    VkShaderStageFlags push_stages = 0;
    bool not_wide = false; ///< PERF-GT7-319: the bound program is left out of the wide view
    bool condition = false; ///< GFX-GT7-446: a kept condition is open
    VkImageView mirror{}; ///< "mirrorshot"
    Pushed pushed; ///< the last push to set 0
    struct Bound {
        VkDescriptorSet set{};
        std::vector<u32> offsets;
    };
    std::array<Bound, 8> bound; ///< the graphics sets
    std::shared_ptr<const GlassSet> glass; ///< the bound program's, if it is one of glass
    std::array<u8, 256> constants{};
    Vertices vertices;
};
std::shared_mutex g_lists_mutex;
std::unordered_map<VkCommandBuffer, std::unique_ptr<List>> g_lists;

List& ListOf(VkCommandBuffer cmd) {
    static thread_local VkCommandBuffer last{};
    static thread_local List* list{};
    if (last != cmd) {
        {
            std::shared_lock lock{g_lists_mutex};
            const auto found = g_lists.find(cmd);
            list = found == g_lists.end() ? nullptr : found->second.get();
        }
        if (!list) {
            std::unique_lock lock{g_lists_mutex};
            auto& made = g_lists[cmd];
            if (!made) made = std::make_unique<List>();
            list = made.get();
        }
        last = cmd;
    }
    return *list;
}

Command StepCommand(Room& room, std::shared_ptr<StepDraw> draw, Command command);
Command OwnPlaces(Room& room, const std::array<u8, 16>& own, VkPipelineLayout layout, VkShaderStageFlags stages, Command command);
std::shared_ptr<const Kept> KeptOf(const Pushed& pushed);
Command GlassCommand(List& list, VkImageView seen, VkImageLayout layout, Command command);

template <typename F>
void State(VkCommandBuffer cmd, u32 kind, u64 part, F&& function) {
    List& list = ListOf(cmd);
    if (!list.tracked) return;
    const Command command = list.room.Keep(std::forward<F>(function));
    if (list.pass.active) list.pass.commands.push_back(command);
    for (auto& set : list.state) {
        if (set.kind == kind && set.part == part) {
            set.sequence = ++list.sequence;
            set.command = command;
            return;
        }
    }
    list.state.push_back({part, kind, ++list.sequence, command});
}
template <typename T>
Span<T> Hold(VkCommandBuffer cmd, const T* from, u32 count) {
    return {ListOf(cmd).room.Array(from, count), from ? count : 0};
}
/// GFX-GT7-371: what a pixel of the sharp view is in the wide one: place * [2, 3] + [0, 1] (FocusPatch).
std::array<float, 4> PlacesOf(const Aim& aim) {
    const float side = static_cast<float>(g_side), grown = static_cast<float>(g_sharp) / side;
    return {side * (aim.x - 0.5f / aim.zoom_x), side * (aim.y - 0.5f / aim.zoom_y),
            1.0f / (aim.zoom_x * grown), 1.0f / (aim.zoom_y * grown)};
}
std::array<float, 4> WidePlaces() {
    return PlacesOf(g_aim);
}
bool PlacesMoved() {
#ifdef RYGT_VR_DEV
    if (g_word && g_word("rawplace")) return false;
#endif
    return true;
}
thread_local std::pair<VkImageView, VkImageLayout> t_next_glass; ///< of the next draw this thread replays
thread_local StepDraw::Told t_next_step; ///< PERF-GT7-871: the same for its constants
thread_local bool t_step_told = false;
template <typename F>
void Draw(VkCommandBuffer cmd, u32 base, u32 instances, u32 first_instance, F&& function) {
    const auto [seen, seen_layout] = std::exchange(t_next_glass, {});
    const bool told = std::exchange(t_step_told, false);
    List& list = ListOf(cmd);
    if (!list.pass.active) return;
    Command command = list.room.Keep(std::forward<F>(function));
    if (list.glass && seen) command = GlassCommand(list, seen, seen_layout, command);
    ++list.pass.draws;
    if ((list.window_places || list.step != Step::None) && list.push_layout) {
        // These read their own pixels, or their vertices need the viewport there: as the wide view pushed them.
        std::array<u8, 16> own;
        std::memcpy(own.data(), list.constants.data(), own.size());
        command = OwnPlaces(list.room, own, list.push_layout, list.push_stages, command);
    }
    if (list.step != Step::None && !list.pushed.writes.empty() && g_steps_on.load(std::memory_order_relaxed)) {
        auto draw = std::make_shared<StepDraw>();
        draw->step = list.step;
        draw->wide = KeptOf(list.pushed);
        draw->constants_at = list.constants[16];
        draw->viewports = list.viewports;
        draw->scissors = list.scissors;
        draw->vertices = list.vertices;
        draw->vertices.base = base;
        draw->vertices.instances = instances;
        draw->vertices.first_instance = first_instance;
        if (told) draw->told = std::move(t_next_step);
        list.pass.steps.push_back(draw);
        command = StepCommand(list.room, std::move(draw), command);
    }
    list.pass.commands.push_back(command);
}
bool Tracked(VkCommandBuffer cmd) {
    return g_on.load(std::memory_order_relaxed) && ListOf(cmd).tracked;
}

// --- The twins -------------------------------------------------------------------------------------
struct Twin {
    VkImage image{};
    VmaAllocation memory{};
    u64 bytes = 0;
    bool fresh = true;
    VkImageView whole{}; ///< both layers, for the copy to the headset
    Aim aim;             ///< of what was drawn into it last
    u64 flip = 0;        ///< when; 0: never
};
struct Source {
    VkImageCreateInfo info{};
    Twin twin;
};
struct View {
    VkImageViewCreateInfo info{};
    VkImageView twin{};
};
std::mutex g_images_mutex;
std::unordered_map<VkImage, Source> g_images;
std::unordered_map<VkImageView, View> g_views;
std::unordered_map<VkImageView, VkImage> g_wide_of; // by a twin's view: the wide picture
u64 g_twin_bytes{};
std::shared_mutex g_steps_mutex;
std::unordered_map<VkPipeline, Step> g_step_of;
std::unordered_map<VkPipeline, bool> g_not_wide; // PERF-GT7-319, under g_steps_mutex too
std::unordered_set<VkPipeline> g_window_places; ///< GFX-GT7-371
std::unordered_map<VkPipeline, std::shared_ptr<const GlassSet>> g_glass_of; ///< GFX-GT7-452
/// SHADGT_VR_WIDE_WITHOUT: fragment programs the wide view is drawn without.
const std::vector<u64>& NotWide() {
    static const std::vector<u64> programs = [] {
        std::vector<u64> list;
        const char* at = std::getenv("SHADGT_VR_WIDE_WITHOUT");
        while (at && *at) {
            char* end = nullptr;
            const u64 value = std::strtoull(at, &end, 16);
            if (end == at) break;
            list.push_back(value);
            at = *end == ',' ? end + 1 : end;
        }
        return list;
    }();
    return programs;
}

Table Real{};

bool ImageType(VkDescriptorType type) {
    return type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
           type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

#ifdef RYGT_VR_DEV
// --- A frame's trace ("twinlog"): each pass, dispatch and copy with the pictures it reads and writes -----
struct Known {
    u32 number, width, height, layers;
    VkFormat format;
};
std::mutex g_trace_mutex;
/// "twinlog" tells what each pass reads only with this in the environment (RYGT_VR_TWINLOG=1): every binding was noted, under a lock.
const bool g_trace_reads = std::getenv("RYGT_VR_TWINLOG") != nullptr;
std::unordered_map<VkImage, Known> g_known;
std::unordered_map<VkImageView, std::pair<VkImage, VkImageViewType>> g_known_views;
std::unordered_map<VkPipeline, std::string> g_names;
std::unordered_map<VkDescriptorSet, std::map<u32, std::pair<VkImageView, VkDescriptorType>>> g_set_views;
struct Reads {
    std::string pipeline;
    std::map<u64, std::pair<VkImageView, VkDescriptorType>> push;
    std::map<u32, VkDescriptorSet> sets;
};
struct Trace {
    std::array<Reads, 2> bound; // graphics, compute
    std::vector<std::string> lines;
    u32 repeats = 0;
};
std::unordered_map<VkCommandBuffer, Trace> g_traces;

std::string Describe(VkImage image) { // g_trace_mutex held
    const auto at = g_known.find(image);
    if (at == g_known.end()) return "?";
    const Known& k = at->second;
    char text[96];
    std::snprintf(text, sizeof(text), "#%u(%ux%ux%u f%d)", k.number, k.width, k.height, k.layers, k.format);
    return text;
}
std::string Describe(VkImageView view) {
    const auto at = g_known_views.find(view);
    return at == g_known_views.end() ? "?" : Describe(at->second.first);
}
std::string ReadsOf(const Reads& reads) {
    std::string out = reads.pipeline + " reads";
    const auto add = [&](u32 set, u32 binding, const std::pair<VkImageView, VkDescriptorType>& one) {
        if (!one.first) return;
        out += " [" + std::to_string(set) + "." + std::to_string(binding) + "]";
        out += one.second == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? " RW" : " ";
        out += Describe(one.first);
    };
    for (const auto& [at, one] : reads.push) add(u32(at >> 40), u32(at >> 16 & 0xffffff), one);
    for (const auto& [index, set] : reads.sets) {
        if (const auto found = g_set_views.find(set); found != g_set_views.end()) {
            for (const auto& [at, one] : found->second) add(index, at >> 8, one);
        }
    }
    return out;
}
void Line(VkCommandBuffer cmd, std::string line) { // g_trace_mutex held
    if (!g_log.load(std::memory_order_relaxed)) return;
    auto& lines = g_traces[cmd].lines;
    if (!lines.empty() && lines.back() == line) {
        ++g_traces[cmd].repeats;
        return;
    }
    if (const u32 n = std::exchange(g_traces[cmd].repeats, 0u)) lines.push_back("      ... and " + std::to_string(n) + " more");
    lines.push_back(std::move(line));
}
void TraceDraw(VkCommandBuffer cmd) {
    // SHADGT_VR_DEV_WATCH=<part of a pipeline's name>: what its draws read, the first few and then now and then.
    static const char* const watched = std::getenv("SHADGT_VR_DEV_WATCH");
    if (watched) {
        static u32 seen = 0;
        std::scoped_lock lock{g_trace_mutex};
        const Reads& reads = g_traces[cmd].bound[0];
        if (reads.pipeline.find(watched) != std::string::npos && (seen++ < 6 || seen % 2000 == 0)) {
            std::fprintf(stderr, "[watch] %u %s\n", seen, ReadsOf(reads).c_str());
        }
    }
    if (!g_log.load(std::memory_order_relaxed)) return;
    std::scoped_lock lock{g_trace_mutex};
    Line(cmd, "    draw " + ReadsOf(g_traces[cmd].bound[0]));
}
#endif

VkImageMemoryBarrier2 General(VkImage image, VkImageAspectFlags aspect, VkImageLayout from) {
    return {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
            .oldLayout = from,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
}
void Barrier(VkCommandBuffer cmd, const VkImageMemoryBarrier2* image) {
    const VkMemoryBarrier2 all{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    const VkDependencyInfo info{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                .memoryBarrierCount = 1,
                                .pMemoryBarriers = &all,
                                .imageMemoryBarrierCount = image ? 1u : 0u,
                                .pImageMemoryBarriers = image};
    Real.vkCmdPipelineBarrier2(cmd, &info);
}
VkImageAspectFlags AspectOf(VkFormat format) {
    switch (format) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_S8_UINT:
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    default:
        return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

/// PERF-GT7-734 (SHADGT_VR_PLAIN_TWINS): the sharp view's pictures without storage use; nothing writes them so.
bool PlainTwins() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_PLAIN_TWINS");
        return env && env[0] == '1';
    }();
    return on;
}

/// The twin of a target's view, made at its first use; null if the view is not one to copy.
VkImageView TwinOf(VkCommandBuffer cmd, VkImageView view, VkImage* image = nullptr) {
    if (!view) return {};
    std::scoped_lock lock{g_images_mutex};
    const auto found = g_views.find(view);
    if (found == g_views.end()) return {};
    const auto source = g_images.find(found->second.info.image);
    if (source == g_images.end()) return {};
    Source& from = source->second;
    if (!from.twin.image) {
        const VmaAllocationCreateInfo device{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VmaAllocationInfo made{};
        if (vmaCreateImage(g_allocator, &from.info, &device, &from.twin.image, &from.twin.memory, &made) !=
            VK_SUCCESS) {
            from.twin.image = {};
            return {};
        }
        from.twin.bytes = made.size;
        g_twin_bytes += made.size;
        std::fprintf(stderr, "[vr] twin of a %ux%u picture, format %d, %u samples; %llu MiB in all\n",
                     from.info.extent.width, from.info.extent.height, from.info.format, from.info.samples,
                     static_cast<unsigned long long>(g_twin_bytes >> 20));
    }
    if (from.twin.fresh) {
        from.twin.fresh = false;
        const auto barrier = General(from.twin.image, AspectOf(from.info.format), VK_IMAGE_LAYOUT_UNDEFINED);
        Barrier(cmd, &barrier);
    }
    if (image) *image = from.twin.image;
    if (!found->second.twin) {
        VkImageViewCreateInfo info = found->second.info;
        info.image = from.twin.image;
        if (Real.vkCreateImageView(g_device, &info, nullptr, &found->second.twin) != VK_SUCCESS) {
            static u32 failed = 0;
            if (PlainTwins() && failed++ < 8) std::fprintf(stderr, "[vr] SHADGT_VR_PLAIN_TWINS: no view of format %d\n", info.format);
            return {};
        }
        g_wide_of[found->second.twin] = found->second.info.image;
    }
    return found->second.twin;
}

#ifdef RYGT_VR_DEV
// --- Pictures for checking ---------------------------------------------------------------------------
struct Shot {
    VkBuffer buffer{};
    VmaAllocation memory{};
    void* data{};
    VkFormat format{};
    u32 side{};
    std::string name;
};
std::mutex g_shots_mutex;
std::vector<Shot> g_shots;
int g_shot_left = 0;      // pictures still to take
int g_shot_wait = 0;      // flips until they are written
u32 g_pass_number = 0;

void Take(VkCommandBuffer cmd, VkImage image, VkFormat format, const std::string& name, u32 side) {
    const u32 bytes = format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                  .size = u64{side} * side * bytes,
                                  .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo host{
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO};
    Shot shot{.format = format, .side = side, .name = name};
    VmaAllocationInfo mapped{};
    if (vmaCreateBuffer(g_allocator, &info, &host, &shot.buffer, &shot.memory, &mapped) != VK_SUCCESS) return;
    shot.data = mapped.pMappedData;
    Barrier(cmd, nullptr);
    const VkBufferImageCopy region{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   .imageExtent = {side, side, 1}};
    Real.vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, shot.buffer, 1, &region);
    g_shots.push_back(std::move(shot));
}
/// Word "mirrorshot": the car mirrors' picture (1024x256, a layer an eye) after each of its passes of one stretch.
std::atomic<int> g_mirror_shots{};
void TakeMirror(VkCommandBuffer cmd, VkImageView view) {
    VkImage image{};
    VkFormat format{};
    {
        std::scoped_lock trace{g_trace_mutex};
        const auto found = g_known_views.find(view);
        if (found == g_known_views.end()) return;
        image = found->second.first;
        const auto known = g_known.find(image);
        if (known == g_known.end() || known->second.layers < 2) return;
        format = known->second.format;
    }
    const int left = --g_mirror_shots;
    if (left < 0) return;
    const u32 bytes = format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = u64{mirror_width} * mirror_height * 2 * bytes,
                                  .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo host{.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                       .usage = VMA_MEMORY_USAGE_AUTO};
    Shot shot{.format = format, .side = mirror_width, .name = "mirror" + std::to_string(200 - left) + "-" + std::to_string(u64(image) & 0xffffff)};
    VmaAllocationInfo mapped{};
    if (vmaCreateBuffer(g_allocator, &info, &host, &shot.buffer, &shot.memory, &mapped) != VK_SUCCESS) return;
    shot.data = mapped.pMappedData;
    Barrier(cmd, nullptr);
    const VkBufferImageCopy region{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 2}, .imageExtent = {mirror_width, mirror_height, 1}};
    Real.vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, shot.buffer, 1, &region);
    std::scoped_lock lock{g_shots_mutex};
    g_shots.push_back(std::move(shot));
}
#endif

// --- The functions taken over --------------------------------------------------------------------------
template <auto Member>
struct Hook;
template <typename... Args, void(VKAPI_PTR* Table::*Member)(VkCommandBuffer, Args...)>
struct Hook<Member> {
    static inline u32 kind = 0;
    static inline bool by_first = false;
    static void VKAPI_CALL Call(VkCommandBuffer cmd, Args... args) {
        (Real.*Member)(cmd, args...);
        if (!Tracked(cmd)) return;
        const std::tuple<Args...> kept{args...};
        u64 part = 0;
        if constexpr (std::is_integral_v<std::tuple_element_t<0, std::tuple<Args...>>>) {
            if (by_first) part = static_cast<u64>(std::get<0>(kept));
        }
        State(cmd, kind, part, [kept](VkCommandBuffer to) {
            std::apply([&](Args... a) { (Real.*Member)(to, a...); }, kept);
        });
    }
};
u32 g_kinds = 100;
template <auto Member>
void Simple(bool by_first = false) {
    auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    if (!(d.*Member)) return;
    Hook<Member>::kind = g_kinds++;
    Hook<Member>::by_first = by_first;
    d.*Member = &Hook<Member>::Call;
}

float Moved(float at, float middle, float zoom) {
    return ((at / static_cast<float>(g_side) - middle) * zoom + 0.5f) * static_cast<float>(g_sharp);
}
/// GFX-GT7-370: a jittered viewport's place without the enlargement of its jitter. Enlarged with the view it
/// was up to 2.5 of the sharp view's pixels, further than the game's TAA looks: thin distant things were
/// taken for new every frame and never smoothed. `from`: 0, or the side for a flipped viewport.
/// GFX-GT7-705: nor with the sharp view's finer pixels: the jitter is a pixel of either view.
float JitterGrown() {
    return g_word && g_word("smalljit") ? 1.0f : static_cast<float>(g_sharp) / static_cast<float>(g_side);
}
float OwnJitter(float at, float jitter, float zoom) {
    if (jitter == 0.0f || zoom <= 0.0f) return at;
    const float side = static_cast<float>(g_side), pixels = jitter * side;
    const float from = std::round(at / side) * side;
    return std::abs(at - from - pixels) < 0.002f ? from + pixels / (zoom * JitterGrown()) : at;
}
VkViewport Moved(const VkViewport& wide) {
    const float grown = static_cast<float>(g_sharp) / static_cast<float>(g_side);
    VkViewport v = wide;
    v.x = OwnJitter(v.x, g_aim.jitter_x, g_aim.zoom_x);
    v.y = OwnJitter(v.y, g_aim.jitter_y, g_aim.zoom_y);
    return {Moved(v.x, g_aim.x, g_aim.zoom_x), Moved(v.y, g_aim.y, g_aim.zoom_y), v.width * g_aim.zoom_x * grown,
            v.height * g_aim.zoom_y * grown, v.minDepth, v.maxDepth};
}
VkRect2D Moved(const VkRect2D& r) {
    const auto edge = [](s64 at, float middle, float zoom) {
        return static_cast<s32>(
            std::clamp(Moved(static_cast<float>(at), middle, zoom), 0.0f, static_cast<float>(g_sharp)));
    };
    const Aim& a = g_aim;
    const s32 x0 = edge(r.offset.x, a.x, a.zoom_x), y0 = edge(r.offset.y, a.y, a.zoom_y);
    const s32 x1 = edge(s64{r.offset.x} + r.extent.width, a.x, a.zoom_x);
    const s32 y1 = edge(s64{r.offset.y} + r.extent.height, a.y, a.zoom_y);
    return {{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
}

// PERF-GT7-336
thread_local StarBox t_next_stars; // of the next draw this thread replays
std::atomic<u64> g_star_draws{}, g_stars_left_out{};
/// Whether the box can touch the twin's pixels; as it is looked at now, which is how the twin is drawn.
bool InSharpView(const StarBox& box, const std::vector<VkViewport>& viewports) {
    constexpr float kMargin = 2.0f; // pixels, for rounding
    const float side = static_cast<float>(g_sharp) + kMargin;
    for (const VkViewport& wide : viewports) {
        const VkViewport v = Moved(wide);
        const auto x = [&](float at) { return v.x + (at + 1.0f) * 0.5f * v.width; };
        const auto y = [&](float at) { return v.y + (at + 1.0f) * 0.5f * v.height; };
        const auto [x0, x1] = std::minmax({x(box.left), x(box.right)});
        const auto [y0, y1] = std::minmax({y(box.low), y(box.high)}); // the height may be negative
        if (!(x1 < -kMargin || x0 > side || y1 < -kMargin || y0 > side)) return true;
    }
    return viewports.empty();
}

template <typename T>
std::vector<T> Copy(const T* from, u32 count) {
    return from ? std::vector<T>(from, from + count) : std::vector<T>{};
}

VkResult VKAPI_CALL BeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* info) {
    List& list = ListOf(cmd);
    list.tracked = g_on.load();
    list.state.clear();
    list.viewports.clear();
    list.scissors.clear();
    list.pass.active = false;
    list.pass.commands.clear();
    list.pass.steps.clear();
    list.pass.glass.clear();
    for (auto& bound : list.bound) bound.set = {};
    list.glass = {};
    list.step = Step::None;
    list.pushed = {};
    list.condition = false;
    list.room.Clear();
    list.vertices = {};
    return Real.vkBeginCommandBuffer(cmd, info);
}
void VKAPI_CALL SetViewports(VkCommandBuffer cmd, u32 count, const VkViewport* v) {
    Real.vkCmdSetViewportWithCount(cmd, count, v);
    if (!Tracked(cmd)) return;
    ListOf(cmd).viewports.assign(v, v + count);
    const auto wide = Hold(cmd, v, count);
    State(cmd, 1, 0, [wide](VkCommandBuffer to) {
        std::array<VkViewport, 16> moved;
        const u32 many = std::min<u32>(wide.size(), 16);
        for (u32 i = 0; i < many; ++i) moved[i] = Moved(wide.data()[i]);
        Real.vkCmdSetViewportWithCount(to, many, moved.data());
    });
}
void VKAPI_CALL SetScissors(VkCommandBuffer cmd, u32 count, const VkRect2D* r) {
    Real.vkCmdSetScissorWithCount(cmd, count, r);
    if (!Tracked(cmd)) return;
    ListOf(cmd).scissors.assign(r, r + count);
    const auto wide = Hold(cmd, r, count);
    State(cmd, 2, 0, [wide](VkCommandBuffer to) {
        std::array<VkRect2D, 16> moved;
        const u32 many = std::min<u32>(wide.size(), 16);
        for (u32 i = 0; i < many; ++i) moved[i] = Moved(wide.data()[i]);
        Real.vkCmdSetScissorWithCount(to, many, moved.data());
    });
}
/// DIAG-GT7-737: this thread's last pipelines, for the trail's names.
struct BoundNow {
    VkCommandBuffer cmd;
    std::array<VkPipeline, 2> pipelines;
    u32 pass; ///< the open pass
};
thread_local BoundNow t_bound{};
BoundNow& BoundIn(VkCommandBuffer cmd) {
    if (t_bound.cmd != cmd) t_bound = {.cmd = cmd};
    return t_bound;
}
void VKAPI_CALL BindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint point, VkPipeline pipeline) {
    if (CardTrail::On()) BoundIn(cmd).pipelines[point == VK_PIPELINE_BIND_POINT_COMPUTE] = pipeline;
    Real.vkCmdBindPipeline(cmd, point, pipeline);
    if (Tracked(cmd)) {
#ifdef RYGT_VR_DEV
        if (g_trace_reads) {
            std::scoped_lock lock{g_trace_mutex};
            const auto name = g_names.find(pipeline);
            g_traces[cmd].bound[point == VK_PIPELINE_BIND_POINT_COMPUTE].pipeline =
                name == g_names.end() ? "host" : name->second;
        }
#endif
        if (point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
            std::shared_lock lock{g_steps_mutex};
            const auto step = g_step_of.find(pipeline);
            ListOf(cmd).step = step == g_step_of.end() ? Step::None : step->second;
            ListOf(cmd).window_places = g_window_places.contains(pipeline);
            const auto glass = g_glass_of.find(pipeline);
            if (glass != g_glass_of.end()) ListOf(cmd).glass = glass->second;
            else if (ListOf(cmd).glass) ListOf(cmd).glass = {};
            if (!NotWide().empty()) ListOf(cmd).not_wide = g_not_wide.contains(pipeline);
        }
    }
    if (point != VK_PIPELINE_BIND_POINT_GRAPHICS || !Tracked(cmd)) return;
    State(cmd, 3, 0, [=](VkCommandBuffer to) { Real.vkCmdBindPipeline(to, point, pipeline); });
}
void VKAPI_CALL BindSets(VkCommandBuffer cmd, VkPipelineBindPoint point, VkPipelineLayout layout, u32 first,
                         u32 count, const VkDescriptorSet* sets, u32 offsets, const u32* offset) {
    Real.vkCmdBindDescriptorSets(cmd, point, layout, first, count, sets, offsets, offset);
#ifdef RYGT_VR_DEV
    if (g_trace_reads && Tracked(cmd)) {
        std::scoped_lock lock{g_trace_mutex};
        for (u32 i = 0; i < count; ++i) {
            g_traces[cmd].bound[point == VK_PIPELINE_BIND_POINT_COMPUTE].sets[first + i] = sets[i];
        }
    }
#endif
    if (point != VK_PIPELINE_BIND_POINT_GRAPHICS || !Tracked(cmd)) return;
    for (u32 i = 0; i < count && first + i < 8; ++i) {
        auto& bound = ListOf(cmd).bound[first + i];
        bound.set = sets[i];
        if (count == 1 || offsets == 0) bound.offsets.assign(offset, offset + offsets);
        else bound.set = {}; // (whose offsets are whose)
    }
    State(cmd, 4, u64{first} << 8 | count,
          [=, s = Hold(cmd, sets, count), o = Hold(cmd, offset, offsets)](VkCommandBuffer to) {
              Real.vkCmdBindDescriptorSets(to, point, layout, first, count, s.data(), offsets, o.data());
          });
}
/// The writes point to copies of their own.
void PointToOwn(Kept& kept) {
    std::vector<std::vector<VkDescriptorImageInfo>> images;
    std::vector<std::vector<VkDescriptorBufferInfo>> buffers;
    std::vector<std::vector<VkBufferView>> texels;
    for (auto& write : kept.writes) {
        switch (write.descriptorType) {
        case VK_DESCRIPTOR_TYPE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            write.pImageInfo = images.emplace_back(Copy(write.pImageInfo, write.descriptorCount)).data();
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            write.pTexelBufferView = texels.emplace_back(Copy(write.pTexelBufferView, write.descriptorCount)).data();
            break;
        default:
            write.pBufferInfo = buffers.emplace_back(Copy(write.pBufferInfo, write.descriptorCount)).data();
            break;
        }
    }
    kept.images = std::move(images); // (moving keeps what the inner vectors point to)
    kept.buffers = std::move(buffers);
    kept.texels = std::move(texels);
}

// --- The steps' second run --------------------------------------------------------------------------
// Each draw's constants are copied twice into a slot: as they are, for the processor to read some frames
// later, and to draw with, after the few that tell where in the view it is were changed. Then its first
// vertices, read later too, and three of its own (Triangle).
constexpr u32 kConstantBytes = kStepBytes, kSlotBytes = 4 * kConstantBytes, kSlots = 64, kSlotsLater = 24;
struct Constants {
    VkBuffer buffer{};
    VmaAllocation memory{};
    u8* data{};
    u32 used = 0;
    std::array<std::pair<Step, u32>, kSlots> held{}; ///< whose, and where they begin
    std::array<std::vector<float>, 5> seen;          ///< by step
    std::array<std::vector<float>, 5> vertices;      ///< by step: both bindings' first bytes
    // PERF-GT7-871
    std::array<bool, kSlots> copied{};                ///< the card copied into it, the vertices too
    std::array<std::array<u32, 2>, kSlots> strides{}; ///< of those vertices
    std::array<std::array<u32, 2>, 5> seen_strides{}; ///< by step: of those in `vertices`
    std::array<u32, 5> made{};                        ///< by step: draws since the last one copied
#ifdef RYGT_VR_DEV
    std::array<std::vector<u8>, kSlots> check; ///< RYGT_TEST_STEP_CHECK
#endif
};
std::mutex g_constants_mutex;
Constants g_constants;

/// {index, value} of the constants to change, from those seen. "before": where the history's picture looked.
std::vector<std::pair<u32, float>> Changes(Step step, const std::vector<float>& c, const Aim& before) {
    const float side = static_cast<float>(g_sharp), grown = side / static_cast<float>(g_side);
    const Aim& a = g_aim;
    switch (step) {
    case Step::Fog: // pixel = place * [34, 35] + [32, 33]
        return {{32, c[32] * a.zoom_x * grown + side * (0.5f - a.x * a.zoom_x)},
                {33, c[33] * a.zoom_y * grown + side * (0.5f - a.y * a.zoom_y)},
                {34, c[34] * a.zoom_x * grown},
                {35, c[35] * a.zoom_y * grown}};
    case Step::Sky: // the same, * [6, 7] + [4, 5]
        return {{4, c[4] * a.zoom_x * grown + side * (0.5f - a.x * a.zoom_x)},
                {5, c[5] * a.zoom_y * grown + side * (0.5f - a.y * a.zoom_y)},
                {6, c[6] * a.zoom_x * grown},
                {7, c[7] * a.zoom_y * grown}};
    case Step::Smooth: { // pixels the motion and the shake of the view are multiplied with, then the history's offset
        // GFX-GT7-438: 12 and 13 turn a way in this picture's pixels into one in the game's 1920x1080. 14 and 15 make the way longer by
        // the enlargement, so these have to take it out again: the shader drops 0.08 of the history for each such pixel the
        // speed changes by, and dims what is brighter than its neighbours by 0.05 times the speed squared (its rule against
        // sparks). Five times too fast, uneven motion left the lines with one raw sample and that rule ate their edges.
        // Word "fastspeed": as it was.
        const bool fast = g_word && g_word("fastspeed");
        std::vector<std::pair<u32, float>> out{{12, c[12] / (grown * (fast ? 1.0f : a.zoom_x))},
                {13, c[13] / (grown * (fast ? 1.0f : a.zoom_y))},
                {14, c[14] * a.zoom_x * grown},
                {15, c[15] * a.zoom_y * grown},
                {16, c[16] * grown},
                {17, c[17] * grown},
                {24, c[24] + (a.x - before.x) * a.zoom_x * side},
                {25, c[25] + (a.y - before.y) * a.zoom_y * side}};
        // GFX-GT7-706: the wide view's constants have its own share.
        if (float share, falloff; c.size() > 22 && c[5] > 1.0f && TaaShare(share, falloff)) out.push_back({22, share});
        const float finer = JitterGrown(), way = grown / finer;
        const bool resized = a.zoom_x != before.zoom_x || a.zoom_y != before.zoom_y;
        if (a.jitter_x != 0.0f || a.jitter_y != 0.0f) { // as OwnJitter
            out.push_back({20, -2.0f * a.jitter_x / (a.zoom_x * finer)});
            out.push_back({21, 2.0f * a.jitter_y / (a.zoom_y * finer)});
            // The picture before is looked up without the jitter (GFX-GT7-370); 24 and 25 as seen are an
            // earlier frame's.
            const bool back = !(g_word && g_word("oldhist"));
            for (auto& [index, value] : out) {
                if (index == 24) value += -c[24] + (back ? c[14] * way * -2.0f * a.jitter_x : 0.0f);
                if (index == 25) value += -c[25] + (back ? c[15] * way * 2.0f * a.jitter_y : 0.0f);
            }
        }
        // GFX-GT7-705: the picture before had another size of view: the gaze was lost or found (AimSharpView).
        if (resized && a.zoom_x > 0.0f && a.zoom_y > 0.0f) {
            const float rx = before.zoom_x / a.zoom_x, ry = before.zoom_y / a.zoom_y;
            out.push_back({18, c[18] * rx});
            out.push_back({19, c[19] * ry});
            for (auto& [index, value] : out) {
                const float at_x = (a.x - before.x) * side, at_y = (a.y - before.y) * side;
                if (index == 24) value = side * 0.5f * (1.0f - rx) + at_x * before.zoom_x + rx * (value - at_x * a.zoom_x);
                if (index == 25) value = side * 0.5f * (1.0f - ry) + at_y * before.zoom_y + ry * (value - at_y * a.zoom_y);
            }
        }
        return out;
    }
    case Step::Final: { // places in the glow and in the overlay: place * [+2, +3] + [+0, +1]
        std::vector<std::pair<u32, float>> out;
        for (const u32 at : {72u, 73u, 40u, 41u}) {
            const float middle = at % 2 == 0 ? a.x : a.y, zoom = at % 2 == 0 ? a.zoom_x : a.zoom_y;
            out.push_back({at, c[at] + c[at + 2] * (middle - 0.5f / zoom)});
            out.push_back({at + 2, c[at + 2] / zoom});
        }
        return out;
    }
    default:
        return {};
    }
}

/// The smoothing and the final colour leave out the wide view's corners, which no lens shows. The sharp
/// view has no such corners: three vertices far out on the same plane, so that every place in the picture
/// gets the values it would have. False if the draw's vertices are not all floats.
bool Triangle(const Vertices& from, const std::vector<float>& seen, float* out, float places) {
    constexpr u32 kFloats = kConstantBytes / 8; // of each binding
    if (from.instances == 0 || from.attributes.empty()) return false;
    const VkVertexInputAttributeDescription2EXT* place = nullptr;
    u32 count = 64;
    for (const auto& attribute : from.attributes) {
        const bool floats = attribute.format == VK_FORMAT_R32_SFLOAT || attribute.format == VK_FORMAT_R32G32_SFLOAT ||
                            attribute.format == VK_FORMAT_R32G32B32_SFLOAT ||
                            attribute.format == VK_FORMAT_R32G32B32A32_SFLOAT;
        if (!floats || attribute.binding > 1 || from.bindings[attribute.binding].stride < 8) return false;
        count = std::min(count, kFloats * 4 / from.bindings[attribute.binding].stride);
        if (attribute.location == 0) place = &attribute;
    }
    if (!place) return false;
    const auto at = [&](u32 vertex, u32 axis) {
        return seen[place->binding * kFloats + vertex * from.bindings[place->binding].stride / 4 + place->offset / 4 +
                    axis];
    };
    std::array<u32, 3> best{};
    float most = 0.0f;
    for (u32 a = 0; a < count; ++a) {
        for (u32 b = a + 1; b < count; ++b) {
            for (u32 c = b + 1; c < count; ++c) {
                const float area = std::abs((at(b, 0) - at(a, 0)) * (at(c, 1) - at(a, 1)) -
                                            (at(b, 1) - at(a, 1)) * (at(c, 0) - at(a, 0)));
                if (std::abs(at(c, 0)) + std::abs(at(c, 1)) + std::abs(at(b, 0)) + std::abs(at(b, 1)) < 1e5f &&
                    area > most) {
                    most = area, best = {a, b, c};
                }
            }
        }
        if (a >= 3 && most > 0.0f) break; // (what follows may belong to something else)
    }
    if (most <= 0.0f) return false;
    for (u32 binding = 0; binding < 2; ++binding) {
        const u32 floats = from.bindings[binding].stride / 4;
        for (u32 i = 0; i < floats; ++i) {
            const auto value = [&](u32 n) { return seen[binding * kFloats + best[n] * floats + i]; };
            const float middle = (value(0) + value(1) + value(2)) / 3.0f;
            for (u32 n = 0; n < 3; ++n) {
                out[binding * kFloats + n * floats + i] =
                    (middle + 24.0f * (value(n) - middle)) * (binding == 1 ? places : 1.0f);
            }
        }
    }
    return true;
}

/// The draw's descriptors with the twins in place of the wide view's pictures.
std::shared_ptr<Kept> WithTwins(VkCommandBuffer cmd, const Kept& wide) {
    auto sharp = std::make_shared<Kept>();
    sharp->layout = wide.layout;
    sharp->writes = wide.writes;
    PointToOwn(*sharp);
    for (auto& write : sharp->writes) {
        if (!ImageType(write.descriptorType)) continue;
        auto* const images = const_cast<VkDescriptorImageInfo*>(write.pImageInfo);
        for (u32 i = 0; i < write.descriptorCount; ++i) {
            if (const VkImageView twin = TwinOf(cmd, images[i].imageView)) {
                if (write.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && PlainTwins()) { // PERF-GT7-734: not expected
                    static std::atomic<u32> kept{};
                    if (kept.fetch_add(1, std::memory_order_relaxed) < 8) {
                        std::fprintf(stderr, "[vr] SHADGT_VR_PLAIN_TWINS: a sharp draw stores into a picture; it gets the wide one\n");
                    }
                    continue;
                }
                images[i].imageView = twin;
                images[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            }
        }
    }
    return sharp;
}

/// PERF-GT7-871: why a step's constants are not made here but copied and changed by the card; null: they are.
/// What the draw before it left in the slots is needed too: the vertices, which Triangle reads, change with the race at most.
const char* WhyCopied(const Constants& k, const StepDraw& draw, const VkDescriptorBufferInfo& from, u64 size) {
    const auto step = static_cast<size_t>(draw.step);
    if (draw.told.bytes.empty()) return "not told";
    if (draw.told.buffer != from.buffer || draw.told.offset != from.offset || draw.told.flip != g_flips) return "told of another";
    const u32 reads = draw.step == Step::Final ? 76 : draw.step == Step::Fog ? 36 : draw.step == Step::Smooth ? 26 : 8; // Changes
    if (draw.told.bytes.size() < size || draw.constants_at % 4 != 0 || draw.constants_at + u64{reads} * 4 > size) return "too short";
    if (k.seen[step].empty() || k.vertices[step].empty() || g_flips - g_since < 48) return "new";
    if (draw.step == Step::Fog || draw.step == Step::Sky) return nullptr;
    if (k.made[step] >= 128) return "vertices due";
    for (u32 i = 0; i < 2; ++i) {
        if (draw.vertices.bindings[i].stride != k.seen_strides[step][i]) return "other vertices";
    }
    return nullptr;
}

/// Before the second run begins: the twins to read and the changed constants.
void Prepare(VkCommandBuffer cmd, StepDraw& draw) {
    if (draw.step == Step::Depth) {
        draw.sharp = WithTwins(cmd, *draw.wide);
        return;
    }
    const VkDescriptorBufferInfo* from = nullptr;
    for (const auto& write : draw.wide->writes) {
        if (write.dstBinding == 0 && write.pBufferInfo) from = write.pBufferInfo;
    }
    if (!from) return;
    std::scoped_lock lock{g_constants_mutex};
    Constants& k = g_constants;
    if (!k.buffer) {
        const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                      .size = u64{kSlots} * kSlotBytes,
                                      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                               VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT};
        const VmaAllocationCreateInfo host{
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO};
        VmaAllocationInfo made{};
        if (vmaCreateBuffer(g_allocator, &info, &host, &k.buffer, &k.memory, &made) != VK_SUCCESS) {
            k.buffer = {};
            return;
        }
        k.data = static_cast<u8*>(made.pMappedData);
        std::memset(k.data, 0, info.size);
    }
    const u32 slot = k.used++ % kSlots;
    if (k.used > kSlotsLater) { // the GPU is done with those of several frames ago
        const u32 old = (k.used - 1 - kSlotsLater) % kSlots;
        const auto [step, at] = k.held[old];
        vmaInvalidateAllocation(g_allocator, k.memory, u64{old} * kSlotBytes, kSlotBytes);
#ifdef RYGT_VR_DEV
        if (auto& check = k.check[old]; !check.empty()) { // PERF-GT7-871: against what the card read there
            static u64 same = 0, differ = 0;
            const u8* const card = k.data + u64{old} * kSlotBytes + kConstantBytes;
            const auto first = std::mismatch(check.begin(), check.end(), card).first;
            ++(first == check.end() ? same : differ);
            if (first != check.end() && (differ <= 40 || differ % 1000 == 0)) {
                std::fprintf(stderr, "[stepconst] DIFFERS: step %u, float %lld of %zu\n", static_cast<u32>(step),
                             static_cast<long long>((first - check.begin()) / 4), check.size() / 4);
            }
            if ((same + differ) % 600 == 0) std::fprintf(stderr, "[stepconst] check: %llu the same, %llu not\n", static_cast<unsigned long long>(same), static_cast<unsigned long long>(differ));
            check.clear();
        }
#endif
        std::vector<float> values(96);
        std::memcpy(values.data(), k.data + u64{old} * kSlotBytes + kConstantBytes + at, values.size() * 4);
        auto& seen = k.seen[static_cast<size_t>(step)];
#ifdef RYGT_VR_DEV
        if (seen.empty()) {
            std::string text;
            for (size_t i = 0; i < values.size(); ++i) {
                char one[32];
                std::snprintf(one, sizeof(one), " %zu:%g", i, values[i]);
                text += one;
            }
            std::fprintf(stderr, "[vr] constants of step %u:%s\n", static_cast<u32>(step), text.c_str());
        }
#endif
#ifdef RYGT_VR_DEV
        // SHADGT_VR_CAMLOG=<file>: the camera's place in each picture, to compare with the race's steps.
        static std::FILE* const places = [] {
            const char* const path = std::getenv("SHADGT_VR_CAMLOG");
            return path ? std::fopen(path, "w") : nullptr;
        }();
        if (places && step == Step::Fog) {
            std::fprintf(places, "c %.5f %.5f %.5f\n", values[64], values[65], values[66]);
        }
#endif
#ifdef RYGT_VR_DEV
        if (g_word && g_word("constlog")) { // what the game gives the full-screen steps, picture by picture
            static std::FILE* const out = std::fopen("constlog.bin", "wb");
            std::array<float, 256> f{};
            std::copy_n(values.begin(), std::min<size_t>(values.size(), f.size()), f.begin());
            const u32 head[2]{static_cast<u32>(step), static_cast<u32>(g_flips)};
            if (out) std::fwrite(head, sizeof(head), 1, out), std::fwrite(f.data(), sizeof(f), 1, out), std::fflush(out);
        }
#endif
        seen = std::move(values);
        auto& vertices = k.vertices[static_cast<size_t>(step)];
#ifdef RYGT_VR_DEV
        const bool first = vertices.empty();
#endif
        if (k.copied[old]) {
            vertices.resize(kConstantBytes / 4);
            std::memcpy(vertices.data(), k.data + u64{old} * kSlotBytes + 2 * kConstantBytes, kConstantBytes);
            k.seen_strides[static_cast<size_t>(step)] = k.strides[old];
        }
#ifdef RYGT_VR_DEV
        if (first) {
            std::string text;
            for (const u32 i : {0u, 128u}) {
                for (u32 n = 0; n < 24; ++n) text += " " + std::to_string(vertices[i + n]);
                text += " |";
            }
            for (const auto& a : draw.vertices.attributes) {
                text += " (" + std::to_string(a.location) + ": " + std::to_string(a.binding) + "+" +
                        std::to_string(a.offset) + " f" + std::to_string(a.format) + ")";
            }
            std::fprintf(stderr, "[vr] vertices of step %u, strides %u %u, seen in a draw of step %u:%s\n",
                         static_cast<u32>(step), draw.vertices.bindings[0].stride, draw.vertices.bindings[1].stride,
                         static_cast<u32>(draw.step), text.c_str());
        }
#endif
    }
    k.held[slot] = {draw.step, draw.constants_at};
    const u64 size = std::min<u64>(from->range, kConstantBytes) & ~u64{3};
    const u64 to_draw = u64{slot} * kSlotBytes;
    const std::array<VkBufferCopy, 2> copies{{{from->offset, to_draw, size},
                                              {from->offset, to_draw + kConstantBytes, size}}};
    // PERF-GT7-871 (SHADGT_VR_STEP_CONSTANTS=1): made here where the bytes are known, without copies and the three full stops.
    // What a step reads of the sharp view was drawn before the wide view's own barrier, as for Step::Depth.
    const char* const why = WhyCopied(k, draw, *from, size);
    const bool made = why == nullptr;
    k.copied[slot] = !made;
    k.strides[slot] = {draw.vertices.bindings[0].stride, draw.vertices.bindings[1].stride};
    k.made[static_cast<size_t>(draw.step)] = made ? k.made[static_cast<size_t>(draw.step)] + 1 : 0;
    std::vector<float> now;
    if (made) {
        now.resize(96);
        std::memcpy(now.data(), draw.told.bytes.data() + draw.constants_at, std::min<u64>(now.size() * 4, size - draw.constants_at));
        std::memcpy(k.data + to_draw, draw.told.bytes.data(), size);
        std::memcpy(k.data + to_draw + kConstantBytes, draw.told.bytes.data(), size);
    }
#ifdef RYGT_VR_DEV
    static const bool step_constants = [] {
        const char* const env = std::getenv("SHADGT_VR_STEP_CONSTANTS");
        return env && env[0] == '1';
    }();
    if (step_constants) {
        static std::map<std::pair<u32, std::string_view>, u64> counts;
        static u64 all = 0;
        ++counts[{static_cast<u32>(draw.step), made ? "made here" : why}];
        if (++all % 3000 == 0) {
            std::string text;
            for (const auto& [what, count] : counts) text += " | step " + std::to_string(what.first) + " " + std::string{what.second} + " " + std::to_string(count);
            std::fprintf(stderr, "[stepconst]%s\n", text.c_str());
        }
        // RYGT_TEST_STEP_CHECK=1: the card copies them too, compared when the slot is looked at again.
        static const bool checked = [] {
            const char* const env = std::getenv("RYGT_TEST_STEP_CHECK");
            return env && env[0] == '1';
        }();
        if (checked && made) {
            k.check[slot].assign(draw.told.bytes.begin(), draw.told.bytes.begin() + size);
            std::memset(k.data + to_draw + kConstantBytes, 0xff, kConstantBytes);
            Barrier(cmd, nullptr);
            Real.vkCmdCopyBuffer(cmd, from->buffer, k.buffer, 1, &copies[1]);
            Barrier(cmd, nullptr);
        }
    }
#endif
    if (!made) {
        Barrier(cmd, nullptr);
        Real.vkCmdCopyBuffer(cmd, from->buffer, k.buffer, 2, copies.data());
    }
    for (u32 i = 0; i < 2 && !made; ++i) {
        const VertexBinding& binding = draw.vertices.bindings[i];
        if (!binding.buffer || draw.step == Step::Fog || draw.step == Step::Sky) continue;
        const VkBufferCopy copy{binding.offset + u64{draw.vertices.base} * binding.stride,
                                to_draw + 2 * kConstantBytes + i * kConstantBytes / 2, 8 * u64{binding.stride}};
        if (copy.size <= kConstantBytes / 2) Real.vkCmdCopyBuffer(cmd, binding.buffer, k.buffer, 1, &copy);
    }
    const auto& seen = made ? now : k.seen[static_cast<size_t>(draw.step)];
    if (seen.empty()) return;
    if (!made) Barrier(cmd, nullptr);
    Aim before = g_aim;
    // GFX-GT7-370: the picture before is the step's last one: binding 4 of 5ab75ff4, 5 of the full TAA. Taken for
    // 4 there, the history was looked up as if the sharp view had not moved, whenever the eyes had.
    u32 history = 0;
    for (const auto& write : draw.wide->writes) {
        if (ImageType(write.descriptorType)) history = std::max(history, write.dstBinding);
    }
    if (g_word && g_word("oldhist")) history = 4;
    for (const auto& write : draw.wide->writes) {
        if (draw.step == Step::Smooth && write.dstBinding == history && ImageType(write.descriptorType)) {
            std::scoped_lock images{g_images_mutex};
            const auto view = g_views.find(write.pImageInfo->imageView);
            const auto source = view == g_views.end() ? g_images.end() : g_images.find(view->second.info.image);
            if (source != g_images.end() && source->second.twin.flip != 0) before = source->second.twin.aim;
        }
    }
    for (const auto& [index, value] : Changes(draw.step, seen, before)) {
        if (made) std::memcpy(k.data + to_draw + draw.constants_at + u64{index} * 4, &value, 4);
        else Real.vkCmdUpdateBuffer(cmd, k.buffer, to_draw + draw.constants_at + u64{index} * 4, 4, &value);
    }
    if (made) vmaFlushAllocation(g_allocator, k.memory, to_draw, 2 * kConstantBytes);
    auto sharp = WithTwins(cmd, *draw.wide);
    for (auto& write : sharp->writes) {
        if (write.dstBinding == 0 && write.pBufferInfo) {
            *const_cast<VkDescriptorBufferInfo*>(write.pBufferInfo) = {k.buffer, to_draw, size};
        }
    }
    if (draw.step != Step::Fog && draw.step != Step::Sky &&
        Triangle(draw.vertices, k.vertices[static_cast<size_t>(draw.step)],
                 reinterpret_cast<float*>(k.data + to_draw + 3 * kConstantBytes),
                 draw.step == Step::Smooth ? static_cast<float>(g_sharp) / static_cast<float>(g_side) : 1.0f)) {
        vmaFlushAllocation(g_allocator, k.memory, to_draw + 3 * kConstantBytes, kConstantBytes);
        draw.triangle = to_draw + 3 * kConstantBytes;
    }
    if (!made) Barrier(cmd, nullptr);
#ifdef RYGT_VR_DEV
    if (std::scoped_lock shots{g_shots_mutex}; g_shot_left > 0 && draw.step == Step::Smooth) { // word "twinshot"
        std::scoped_lock images{g_images_mutex};
        static u32 number = 0;
        for (const auto& write : draw.wide->writes) {
            if (!ImageType(write.descriptorType)) continue;
            const auto view = g_views.find(write.pImageInfo->imageView);
            const auto source = view == g_views.end() ? g_images.end() : g_images.find(view->second.info.image);
            if (source == g_images.end() || AspectOf(source->second.info.format) != VK_IMAGE_ASPECT_COLOR_BIT) continue;
            const std::string name = "taa" + std::to_string(number) + "-b" + std::to_string(write.dstBinding);
            if (source->second.twin.image) Take(cmd, source->second.twin.image, source->second.info.format, name + "-sharp", source->second.info.extent.width);
            Take(cmd, view->second.info.image, source->second.info.format, name + "-wide", g_side);
        }
        ++number;
    }
    if (static u32 told = 0, frames = 0; draw.step == Step::Smooth && ++frames > 1500 && told < 4) {
        ++told;
        std::string text;
        std::scoped_lock images{g_images_mutex};
        for (const auto& write : draw.wide->writes) {
            if (!ImageType(write.descriptorType)) continue;
            const auto view = g_views.find(write.pImageInfo->imageView);
            const auto source = view == g_views.end() ? g_images.end() : g_images.find(view->second.info.image);
            char one[200];
            if (source == g_images.end()) std::snprintf(one, sizeof(one), "\n   binding %u: not known", write.dstBinding);
            else std::snprintf(one, sizeof(one), "\n   binding %u: %ux%u format %d layer %u+%u, twin %d drawn %lld frames ago, at %.4f %.4f",
                write.dstBinding, source->second.info.extent.width, source->second.info.extent.height, source->second.info.format,
                view->second.info.subresourceRange.baseArrayLayer, view->second.info.subresourceRange.layerCount,
                source->second.twin.image != VkImage{}, static_cast<long long>(g_flips - source->second.twin.flip),
                source->second.twin.aim.x, source->second.twin.aim.y);
            text += one;
        }
        std::string values;
        for (const auto& [index, value] : Changes(draw.step, seen, before)) values += " " + std::to_string(index) + ":" + std::to_string(value);
        std::fprintf(stderr, "[vr] sharp TAA, now at %.4f %.4f, triangle %d:%s\n   constants%s\n", g_aim.x, g_aim.y, draw.triangle != 0, text.c_str(), values.c_str());
    }
#endif
    draw.sharp = std::move(sharp);
}

// --- Glass (GFX-GT7-452) ----------------------------------------------------------------------------------
// Lamp covers bend the look through them and take what is behind from the finished picture of the frame before, by its
// place in the view. The sharp view found the wide view's there: each of its pixels some five or more of the sharp one's,
// the Prius's lamps a heap of blocks, other ones in every picture. Here it gets its own picture before: the twin, moved to where the
// eyes look now, with a margin of the wide view's around it. Its height, which no other picture has, tells the shader (GlassPatch).
constexpr u32 kGlassMargin = 128, kGlassMore = 6;
constexpr u32 kGlassLayers = 2; ///< FIX-GT7-738: one an eye; with one the right eye's lamps showed the left eye's picture. FocusNoteImage keeps no picture of fewer
struct GlassState {
    VkImage image{};
    VmaAllocation memory{};
    bool fresh = true;
    u64 flip = 0;    ///< of what it holds
    VkImage from{};
    std::vector<std::pair<VkImageViewCreateInfo, VkImageView>> views;
    std::array<VkDescriptorPool, 16> pools{};
    u64 sets_flip = 0;
    std::unordered_map<VkDescriptorSet, VkDescriptorSet> sets; ///< this flip's: the wide view's to the sharp one's
};
std::mutex g_glass_mutex;
GlassState g_glass;
std::unordered_map<VkShaderModule, u32> g_glass_modules; ///< under g_steps_mutex

VkImageView GlassView(const VkImageViewCreateInfo& wide, const VkImageCreateInfo& from) { // g_glass_mutex held
    GlassState& g = g_glass;
    if (!g.image) {
        VkImageCreateInfo info = from;
        info.pNext = nullptr;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.extent = {g_sharp + 2 * kGlassMargin, g_sharp + 2 * kGlassMargin + kGlassMore, 1};
        info.arrayLayers = kGlassLayers;
        info.mipLevels = 1;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        const VmaAllocationCreateInfo device{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_allocator, &info, &device, &g.image, &g.memory, nullptr) != VK_SUCCESS) {
            g.image = {};
            return {};
        }
    }
    const u32 layer = std::min(wide.subresourceRange.baseArrayLayer, kGlassLayers - 1); // the eye
    for (const auto& [info, view] : g.views) {
        if (info.format == wide.format && info.subresourceRange.baseArrayLayer == layer &&
            std::memcmp(&info.components, &wide.components, sizeof(info.components)) == 0) return view;
    }
    VkImageViewCreateInfo info = wide;
    info.pNext = nullptr;
    info.image = g.image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
    VkImageView view{};
    if (Real.vkCreateImageView(g_device, &info, nullptr, &view) != VK_SUCCESS) return {};
    g.views.emplace_back(info, view);
    return view;
}
/// A copy of the bound set with the sharp view's picture in it; null if it cannot be.
VkDescriptorSet GlassSetFor(const GlassSet& glass, VkDescriptorSet wide, VkImageView view) { // g_glass_mutex held
    GlassState& g = g_glass;
    const u64 flip = g_presents; // not g_flips: it can stand still while the game's sets go round
    VkDescriptorPool& pool = g.pools[flip % g.pools.size()];
    if (g.sets_flip != flip) {
        g.sets_flip = flip;
        g.sets.clear();
        if (pool) Real.vkResetDescriptorPool(g_device, pool, 0);
    }
    if (const auto made = g.sets.find(wide); made != g.sets.end()) return made->second;
    if (!pool) {
        constexpr u32 kSets = 256;
        const std::array<VkDescriptorPoolSize, 5> sizes{{{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, kSets * 12},
                                                         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSets * 12},
                                                         {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kSets * 32},
                                                         {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kSets * 2},
                                                         {VK_DESCRIPTOR_TYPE_SAMPLER, kSets * 16}}};
        const VkDescriptorPoolCreateInfo info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                              .maxSets = kSets,
                                              .poolSizeCount = static_cast<u32>(sizes.size()),
                                              .pPoolSizes = sizes.data()};
        if (Real.vkCreateDescriptorPool(g_device, &info, nullptr, &pool) != VK_SUCCESS) {
            pool = {};
            return {};
        }
    }
    const VkDescriptorSetAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                               .descriptorPool = pool,
                                               .descriptorSetCount = 1,
                                               .pSetLayouts = &glass.layout};
    VkDescriptorSet set{};
    if (Real.vkAllocateDescriptorSets(g_device, &allocate, &set) != VK_SUCCESS) return {};
    std::vector<VkCopyDescriptorSet> copies;
    copies.reserve(glass.bindings.size());
    for (const auto& binding : glass.bindings) {
        if (binding.binding == glass.binding || binding.descriptorCount == 0) continue;
        copies.push_back({.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,
                          .srcSet = wide,
                          .srcBinding = binding.binding,
                          .dstSet = set,
                          .dstBinding = binding.binding,
                          .descriptorCount = binding.descriptorCount});
    }
    const VkDescriptorImageInfo picture{.imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                     .dstSet = set,
                                     .dstBinding = glass.binding,
                                     .descriptorCount = 1,
                                     .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                     .pImageInfo = &picture};
    Real.vkUpdateDescriptorSets(g_device, 1, &write, static_cast<u32>(copies.size()), copies.data());
    g.sets[wide] = set;
    return set;
}
Command GlassCommand(List& list, VkImageView seen, VkImageLayout layout, Command command) {
#ifdef RYGT_VR_DEV
    if (g_word && g_word("oldglass")) return command;
#endif
    const GlassSet& glass = *list.glass;
    if (glass.set >= list.bound.size() || !list.bound[glass.set].set) return command;
    VkImageViewCreateInfo view;
    VkImageCreateInfo from;
    {
        std::scoped_lock lock{g_images_mutex};
        const auto found = g_views.find(seen);
        if (found == g_views.end()) return command;
        view = found->second.info;
        const auto source = g_images.find(view.image);
        if (source == g_images.end() || AspectOf(source->second.info.format) != VK_IMAGE_ASPECT_COLOR_BIT ||
            source->second.twin.flip == 0) {
            return command;
        }
        from = source->second.info;
    }
    VkDescriptorSet sharp{};
    {
        std::scoped_lock lock{g_glass_mutex};
        if (const VkImageView own = GlassView(view, from)) sharp = GlassSetFor(glass, list.bound[glass.set].set, own);
    }
    if (!sharp) return command;
    const std::pair picture{view.image, layout};
    if (std::ranges::find(list.pass.glass, picture) == list.pass.glass.end()) list.pass.glass.push_back(picture);
#ifdef RYGT_VR_DEV
    if (static std::atomic<u32> told{}; told++ < 12) std::fprintf(stderr, "[vr] glass of the sharp view: binding %u of set %u, eye %u\n", glass.binding, glass.set, view.subresourceRange.baseArrayLayer);
#endif
    const auto& bound = list.bound[glass.set];
    const u32 count = static_cast<u32>(bound.offsets.size());
    return list.room.Keep([command, sharp, wide = bound.set, pipeline_layout = glass.pipeline_layout, at = glass.set, count,
                           offsets = list.room.Array(bound.offsets.data(), count)](VkCommandBuffer to) {
        Real.vkCmdBindDescriptorSets(to, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, at, 1, &sharp, count, offsets);
        command(to);
        Real.vkCmdBindDescriptorSets(to, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, at, 1, &wide, count, offsets);
    });
}
/// Before the second run begins: the picture its glass looks at.
void PrepareGlass(VkCommandBuffer cmd, VkImage seen, VkImageLayout layout) {
    std::scoped_lock lock{g_glass_mutex};
    GlassState& g = g_glass;
    if (!g.image || (g.flip == g_flips && g.from == seen)) return;
    g.flip = g_flips, g.from = seen;
    Twin twin;
    {
        std::scoped_lock images{g_images_mutex};
        const auto source = g_images.find(seen);
        if (source == g_images.end()) return;
        twin = source->second.twin;
    }
    std::array<VkImageMemoryBarrier2, 2> before{General(g.image, VK_IMAGE_ASPECT_COLOR_BIT, g.fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL),
                                                General(seen, VK_IMAGE_ASPECT_COLOR_BIT, layout)};
    g.fresh = false;
    Barrier(cmd, &before[0]);
    if (layout != VK_IMAGE_LAYOUT_GENERAL) Barrier(cmd, &before[1]);
    const auto now = WidePlaces();
    const std::array<s32, 2> size{static_cast<s32>(g_sharp + 2 * kGlassMargin), static_cast<s32>(g_sharp + 2 * kGlassMargin + kGlassMore)};
    const auto copy = [&](VkImage from, u32 side, const std::array<float, 4>& places) { // places: of its pixels in the wide view, as WidePlaces
        VkImageBlit region{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, kGlassLayers}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, kGlassLayers}};
        std::array<std::array<s32, 2>, 2> source, target;
        for (u32 axis = 0; axis < 2; ++axis) {
            const float margin = static_cast<float>(kGlassMargin);
            const auto there = [&](float at) { return (now[axis] + (at - margin) * now[axis + 2] - places[axis]) / places[axis + 2]; };
            const auto here = [&](s32 at) {
                const float place = (places[axis] + static_cast<float>(at) * places[axis + 2] - now[axis]) / now[axis + 2] + margin;
                return std::clamp(static_cast<s32>(std::lround(place)), 0, size[axis]);
            };
            const float last = static_cast<float>(side);
            source[axis] = {static_cast<s32>(std::ceil(std::clamp(there(0.0f), 0.0f, last))),
                            static_cast<s32>(std::floor(std::clamp(there(static_cast<float>(size[axis])), 0.0f, last)))};
            target[axis] = {here(source[axis][0]), here(source[axis][1])};
            if (source[axis][0] >= source[axis][1] || target[axis][0] >= target[axis][1]) return;
        }
        region.srcOffsets[0] = {source[0][0], source[1][0], 0}, region.srcOffsets[1] = {source[0][1], source[1][1], 1};
        // At the wide view's edge a strip stays free: something near it first, or an earlier frame's would be there.
        if (side == g_side && from == seen && (target[0][0] > 0 || target[1][0] > 0 || target[0][1] < size[0] || target[1][1] < size[1])) {
            region.dstOffsets[0] = {0, 0, 0}, region.dstOffsets[1] = {size[0], size[1], 1};
            Real.vkCmdBlitImage(cmd, from, VK_IMAGE_LAYOUT_GENERAL, g.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region, VK_FILTER_LINEAR);
            Barrier(cmd, nullptr);
        }
        region.dstOffsets[0] = {target[0][0], target[1][0], 0}, region.dstOffsets[1] = {target[0][1], target[1][1], 1};
        Real.vkCmdBlitImage(cmd, from, VK_IMAGE_LAYOUT_GENERAL, g.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region, VK_FILTER_LINEAR);
    };
    copy(seen, g_side, {0.0f, 0.0f, 1.0f, 1.0f});
    if (twin.image && twin.flip != 0 && twin.flip + 4 > g_flips) {
        Barrier(cmd, nullptr);
        copy(twin.image, g_sharp, PlacesOf(twin.aim));
    }
    if (layout != VK_IMAGE_LAYOUT_GENERAL) {
        auto after = General(seen, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        after.newLayout = layout;
        Barrier(cmd, &after);
    } else {
        Barrier(cmd, nullptr);
    }
}

void Viewports(VkCommandBuffer cmd, std::vector<VkViewport> viewports, std::vector<VkRect2D> scissors, bool moved) {
    if (moved) {
        for (auto& one : viewports) one = Moved(one);
        for (auto& one : scissors) one = Moved(one);
    } else if (g_sharp != g_side) {
        const float grown = static_cast<float>(g_sharp) / static_cast<float>(g_side);
        for (auto& v : viewports) v.x *= grown, v.y *= grown, v.width *= grown, v.height *= grown;
        const auto edge = [&](s64 at) {
            return static_cast<s32>(std::clamp(static_cast<float>(at) * grown + 0.5f, 0.0f, static_cast<float>(g_sharp)));
        };
        for (auto& r : scissors) {
            const s32 x0 = edge(r.offset.x), y0 = edge(r.offset.y);
            const s32 x1 = edge(s64{r.offset.x} + r.extent.width), y1 = edge(s64{r.offset.y} + r.extent.height);
            r = {{x0, y0}, {static_cast<u32>(x1 - x0), static_cast<u32>(y1 - y0)}};
        }
    }
    if (!viewports.empty()) Real.vkCmdSetViewportWithCount(cmd, static_cast<u32>(viewports.size()), viewports.data());
    if (!scissors.empty()) Real.vkCmdSetScissorWithCount(cmd, static_cast<u32>(scissors.size()), scissors.data());
}

Command OwnPlaces(Room& room, const std::array<u8, 16>& own, VkPipelineLayout layout, VkShaderStageFlags stages, Command command) {
    return room.Keep([=](VkCommandBuffer to) {
        Real.vkCmdPushConstants(to, layout, stages, 0, 16, own.data());
        command(to);
        if (PlacesMoved()) Real.vkCmdPushConstants(to, layout, stages, 0, 16, WidePlaces().data());
    });
}
std::shared_ptr<const Kept> KeptOf(const Pushed& pushed) {
    auto kept = std::make_shared<Kept>();
    kept->layout = pushed.layout;
    kept->writes = Copy(pushed.writes.data(), pushed.writes.size());
    PointToOwn(*kept);
    return kept;
}
Command StepCommand(Room& room, std::shared_ptr<StepDraw> draw, Command command) {
    return room.Keep([draw = std::move(draw), command](VkCommandBuffer to) {
        if (!draw->sharp) {
            command(to);
            return;
        }
        const auto push = [&](const Kept& kept) {
            Real.vkCmdPushDescriptorSetKHR(to, VK_PIPELINE_BIND_POINT_GRAPHICS, kept.layout, 0,
                                           static_cast<u32>(kept.writes.size()), kept.writes.data());
        };
        // The fog needs each pixel's direction, so it stays enlarged; the others only read by place.
        const bool plain = draw->step == Step::Smooth || draw->step == Step::Final;
        if (plain) Viewports(to, draw->viewports, draw->scissors, false);
        push(*draw->sharp);
        if (draw->triangle) {
            const std::array<VkBuffer, 2> own{g_constants.buffer, g_constants.buffer};
            const std::array<VkDeviceSize, 2> at{draw->triangle, draw->triangle + kConstantBytes / 2};
            const auto& wide = draw->vertices.bindings;
            const u32 count = wide[1].buffer ? 2 : 1;
            Real.vkCmdBindVertexBuffers(to, 0, count, own.data(), at.data());
            Real.vkCmdDraw(to, 3, draw->vertices.instances, 0, draw->vertices.first_instance);
            const std::array<VkBuffer, 2> buffers{wide[0].buffer, wide[1].buffer};
            const std::array<VkDeviceSize, 2> offsets{wide[0].offset, wide[1].offset};
            Real.vkCmdBindVertexBuffers(to, 0, count, buffers.data(), offsets.data());
        } else {
            command(to);
        }
        push(*draw->wide);
        if (plain) Viewports(to, draw->viewports, draw->scissors, true);
    });
}

void VKAPI_CALL PushSet(VkCommandBuffer cmd, VkPipelineBindPoint point, VkPipelineLayout layout, u32 set,
                        u32 count, const VkWriteDescriptorSet* writes) {
    Real.vkCmdPushDescriptorSetKHR(cmd, point, layout, set, count, writes);
#ifdef RYGT_VR_DEV
    if (g_trace_reads && Tracked(cmd)) {
        std::scoped_lock lock{g_trace_mutex};
        auto& reads = g_traces[cmd].bound[point == VK_PIPELINE_BIND_POINT_COMPUTE];
        if (count && writes[0].dstBinding == 0) reads.push.clear();
        for (u32 i = 0; i < count; ++i) {
            if (!ImageType(writes[i].descriptorType)) continue;
            for (u32 n = 0; n < writes[i].descriptorCount; ++n) {
                reads.push[u64{set} << 40 | u64{writes[i].dstBinding} << 16 | (writes[i].dstArrayElement + n)] = {
                    writes[i].pImageInfo[n].imageView, writes[i].descriptorType};
            }
        }
    }
#endif
    if (point != VK_PIPELINE_BIND_POINT_GRAPHICS || count == 0 || !Tracked(cmd)) return;
    List& list = ListOf(cmd);
    if (!list.tracked) return;
    VkWriteDescriptorSet* const own = list.room.Array(writes, count);
    for (u32 i = 0; i < count; ++i) { // they point to copies of their own
        auto& write = own[i];
        if (ImageType(write.descriptorType) || write.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
            write.pImageInfo = list.room.Array(write.pImageInfo, write.descriptorCount);
        } else if (write.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                   write.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
            write.pTexelBufferView = list.room.Array(write.pTexelBufferView, write.descriptorCount);
        } else {
            write.pBufferInfo = list.room.Array(write.pBufferInfo, write.descriptorCount);
        }
    }
    if (set == 0) list.pushed = {layout, {own, count}};
    State(cmd, 5, u64{set} << 32 | writes[0].dstBinding, [=](VkCommandBuffer to) {
        Real.vkCmdPushDescriptorSetKHR(to, point, layout, set, count, own);
    });
}
void VKAPI_CALL PushConstants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stages,
                              u32 offset, u32 size, const void* data) {
    Real.vkCmdPushConstants(cmd, layout, stages, offset, size, data);
    if (Tracked(cmd) && (stages & VK_SHADER_STAGE_FRAGMENT_BIT) && offset + size <= 256) {
        List& list = ListOf(cmd);
        std::memcpy(list.constants.data() + offset, data, size);
        if (offset == 0 && size >= 16) list.push_layout = layout, list.push_stages = stages;
    }
    if ((stages & VK_SHADER_STAGE_ALL_GRAPHICS) == 0 || !Tracked(cmd)) return;
    State(cmd, 6, u64{offset} << 32 | size,
          [=, kept = Hold(cmd, static_cast<const u8*>(data), size)](VkCommandBuffer to) {
              if (offset == 0 && size >= 16 && (stages & VK_SHADER_STAGE_FRAGMENT_BIT) && PlacesMoved()) {
                  std::array<u8, 256> moved;
                  if (size > moved.size()) return;
                  std::memcpy(moved.data(), kept.data(), size);
                  std::memcpy(moved.data(), WidePlaces().data(), 16);
                  Real.vkCmdPushConstants(to, layout, stages, offset, size, moved.data());
                  return;
              }
              Real.vkCmdPushConstants(to, layout, stages, offset, size, kept.data());
          });
}
void VKAPI_CALL VertexBuffers(VkCommandBuffer cmd, u32 first, u32 count, const VkBuffer* buffers,
                              const VkDeviceSize* offsets) {
    Real.vkCmdBindVertexBuffers(cmd, first, count, buffers, offsets);
    if (!Tracked(cmd)) return;
    for (u32 i = 0; i < count && first + i < 2; ++i) {
        auto& at = ListOf(cmd).vertices.bindings[first + i];
        at.buffer = buffers[i], at.offset = offsets[i];
    }
    State(cmd, 7, u64{first} << 32 | count,
          [=, b = Hold(cmd, buffers, count), o = Hold(cmd, offsets, count)](VkCommandBuffer to) {
              Real.vkCmdBindVertexBuffers(to, first, count, b.data(), o.data());
          });
}
void VKAPI_CALL VertexBuffers2(VkCommandBuffer cmd, u32 first, u32 count, const VkBuffer* buffers,
                               const VkDeviceSize* offsets, const VkDeviceSize* sizes,
                               const VkDeviceSize* strides) {
    Real.vkCmdBindVertexBuffers2(cmd, first, count, buffers, offsets, sizes, strides);
    if (!Tracked(cmd)) return;
    for (u32 i = 0; i < count && first + i < 2; ++i) {
        auto& at = ListOf(cmd).vertices.bindings[first + i];
        at.buffer = buffers[i], at.offset = offsets[i];
        if (strides) at.stride = static_cast<u32>(strides[i]);
    }
    State(cmd, 8, u64{first} << 32 | count,
          [=, b = Hold(cmd, buffers, count), o = Hold(cmd, offsets, count), s = Hold(cmd, sizes, count),
           t = Hold(cmd, strides, count)](VkCommandBuffer to) {
              Real.vkCmdBindVertexBuffers2(to, first, count, b.data(), o.data(), s.empty() ? nullptr : s.data(),
                                           t.empty() ? nullptr : t.data());
          });
}
void VKAPI_CALL VertexInput(VkCommandBuffer cmd, u32 bindings,
                            const VkVertexInputBindingDescription2EXT* binding, u32 attributes,
                            const VkVertexInputAttributeDescription2EXT* attribute) {
    Real.vkCmdSetVertexInputEXT(cmd, bindings, binding, attributes, attribute);
    if (!Tracked(cmd)) return;
    ListOf(cmd).vertices.attributes.assign(attribute, attribute + attributes);
    for (u32 i = 0; i < bindings; ++i) {
        if (binding[i].binding < 2) ListOf(cmd).vertices.bindings[binding[i].binding].stride = binding[i].stride;
    }
    State(cmd, 9, 0, [b = Hold(cmd, binding, bindings), a = Hold(cmd, attribute, attributes)](VkCommandBuffer to) {
        Real.vkCmdSetVertexInputEXT(to, static_cast<u32>(b.size()), b.data(), static_cast<u32>(a.size()),
                                    a.data());
    });
}
void VKAPI_CALL BlendConstants(VkCommandBuffer cmd, const float values[4]) {
    Real.vkCmdSetBlendConstants(cmd, values);
    if (!Tracked(cmd)) return;
    State(cmd, 10, 0, [kept = Hold(cmd, values, 4)](VkCommandBuffer to) {
        Real.vkCmdSetBlendConstants(to, kept.data());
    });
}
template <auto Member, typename T, u32 Kind>
void VKAPI_CALL PerTarget(VkCommandBuffer cmd, u32 first, u32 count, const T* values) {
    (Real.*Member)(cmd, first, count, values);
    if (!Tracked(cmd)) return;
    State(cmd, Kind, u64{first} << 32 | count, [=, kept = Hold(cmd, values, count)](VkCommandBuffer to) {
        (Real.*Member)(to, first, count, kept.data());
    });
}
void VKAPI_CALL SampleMask(VkCommandBuffer cmd, VkSampleCountFlagBits samples, const VkSampleMask* mask) {
    Real.vkCmdSetSampleMaskEXT(cmd, samples, mask);
    if (!Tracked(cmd)) return;
    State(cmd, 14, 0, [=, kept = *mask](VkCommandBuffer to) { Real.vkCmdSetSampleMaskEXT(to, samples, &kept); });
}
void VKAPI_CALL SampleLocations(VkCommandBuffer cmd, const VkSampleLocationsInfoEXT* info) {
    Real.vkCmdSetSampleLocationsEXT(cmd, info);
    if (!Tracked(cmd)) return;
    State(cmd, 15, 0, [i = *info, l = Hold(cmd, info->pSampleLocations, info->sampleLocationsCount)](VkCommandBuffer to) {
        VkSampleLocationsInfoEXT copy = i;
        copy.pSampleLocations = l.data();
        Real.vkCmdSetSampleLocationsEXT(to, &copy);
    });
}
#ifdef RYGT_VR_DEV
// --- What a frame consists of ("passcount"): its passes in order with their draws and dispatches --------
struct Counted {
    std::string name;
    u32 passes{}, draws{}, dispatches{};
};
std::atomic<bool> g_count{};
std::mutex g_count_mutex;
std::vector<Counted> g_counted;
void CountPass(const std::string& name) {
    std::scoped_lock lock{g_count_mutex};
    if (g_counted.empty() || g_counted.back().name != name) g_counted.push_back({name});
    ++g_counted.back().passes;
}
void CountWork(bool draw) {
    std::scoped_lock lock{g_count_mutex};
    if (g_counted.empty()) g_counted.push_back({"before"});
    ++(draw ? g_counted.back().draws : g_counted.back().dispatches);
}
void CountFrame(bool wanted) {
    static int frames = 0;
    if (!wanted) {
        frames = 0;
        g_count = false;
        return;
    }
    if (frames > 4) return;
    std::scoped_lock lock{g_count_mutex};
    if (g_count) {
        u32 passes = 0, draws = 0, dispatches = 0;
        for (const Counted& c : g_counted) {
            std::fprintf(stderr, "[count] %u %s passes %u draws %u dispatches %u\n", frames, c.name.c_str(), c.passes,
                         c.draws, c.dispatches);
            passes += c.passes, draws += c.draws, dispatches += c.dispatches;
        }
        std::fprintf(stderr, "[count] %u total passes %u draws %u dispatches %u\n", frames, passes, draws, dispatches);
    }
    g_counted.clear();
    g_count = ++frames <= 4;
}
// --- What each pass costs and gets through ("passstats"), one frame: the wide one and its twin apart ----------
struct Measured {
    std::string name;
    u32 draws{};
    std::string shader; ///< the last draw's
};
std::string ShaderOfLast(VkCommandBuffer cmd);
constexpr u32 MeasuredMost = 1024;
std::atomic<bool> g_measure{};
std::mutex g_measure_mutex;
std::vector<Measured> g_measured;
VkQueryPool g_measure_stats{}, g_measure_times{};
int g_measure_wait = 0;
// Outside a pass. ~0: not measured.
u32 MeasureBegin(VkCommandBuffer cmd, std::string name) {
    if (!g_measure.load(std::memory_order_relaxed)) return ~0u;
    u32 at;
    {
        std::scoped_lock lock{g_measure_mutex};
        at = static_cast<u32>(g_measured.size());
        if (at >= MeasuredMost) return ~0u;
        g_measured.push_back({std::move(name)});
    }
    Real.vkCmdResetQueryPool(cmd, g_measure_stats, at, 1);
    Real.vkCmdResetQueryPool(cmd, g_measure_times, at * 2, 2);
    Real.vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_measure_times, at * 2);
    Real.vkCmdBeginQuery(cmd, g_measure_stats, at, 0);
    return at;
}
void MeasureEnd(VkCommandBuffer cmd, u32 at, u32 draws, std::string shader = {}) {
    if (at == ~0u) return;
    Real.vkCmdEndQuery(cmd, g_measure_stats, at);
    Real.vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_measure_times, at * 2 + 1);
    std::scoped_lock lock{g_measure_mutex};
    g_measured[at].draws = draws;
    if (shader.empty() && g_measured[at].name.starts_with("sharp-of ")) shader = g_measured[std::stoul(g_measured[at].name.substr(9))].shader;
    g_measured[at].shader = std::move(shader);
}
/// Word "passavg": a frame in ten measured again and again; every 12 of them the mean of each shader's passes (its last draw's), dearest first.
void MeasureAverage(const Measured& one, double us, u64 pixels, bool end) {
    struct Sum {
        double us{}, most{};
        u64 pixels{};
        u32 passes{};
    };
    static std::map<std::string, Sum> sums;
    static u32 frames = 0;
    if (!end) {
        Sum& sum = sums[(one.name.starts_with("sharp") ? "sharp " : one.name == "between" ? "between " : "wide  ") + one.shader];
        sum.us += us, sum.most = std::max(sum.most, us), sum.pixels += pixels, ++sum.passes;
        return;
    }
    if (++frames < 12) return;
    std::vector<std::pair<std::string, Sum>> all(sums.begin(), sums.end());
    std::ranges::sort(all, [](const auto& a, const auto& b) { return a.second.us > b.second.us; });
    double total = 0;
    for (const auto& [name, sum] : all) total += sum.us;
    std::fprintf(stderr, "[passavg] %u frames, %.0f us a frame in passes and between\n", frames, total / frames);
    for (size_t i = 0; i < std::min<size_t>(all.size(), 40); ++i) {
        const Sum& sum = all[i].second;
        std::fprintf(stderr, "[passavg] %7.1f us %5.1f passes, dearest %6.0f, %8.2f M pixels  %s\n", sum.us / frames, double(sum.passes) / frames, sum.most,
                     double(sum.pixels) / frames / 1e6, all[i].first.c_str());
    }
    sums.clear(), frames = 0;
}
void MeasureFrame(bool wanted, bool average) {
    static bool before = false, averaging = false;
    const bool start = (wanted && !before) || average;
    before = wanted;
    if (g_measure) {
        g_measure = false;
        g_measure_wait = averaging ? 9 : 60; // until the card is surely done with it
    } else if (g_measure_wait > 0 && --g_measure_wait == 0) {
        std::scoped_lock lock{g_measure_mutex};
        u64 ended = 0;
        std::string last;
        for (u32 i = 0; i < g_measured.size(); ++i) {
            u64 s[8]{}, t[2]{};
            if (Real.vkGetQueryPoolResults(g_device, g_measure_stats, i, 1, sizeof(s), s, sizeof(s),
                                           VK_QUERY_RESULT_64_BIT) != VK_SUCCESS ||
                Real.vkGetQueryPoolResults(g_device, g_measure_times, i * 2, 2, sizeof(t), t, sizeof(u64),
                                           VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) {
                continue;
            }
            if (averaging) {
                MeasureAverage(g_measured[i], double(t[1] - t[0]) / 1000.0, s[5], false);
                if (i == 0) ended = t[0];
                if (t[0] > ended) MeasureAverage({.name = "between", .shader = last + " > " + g_measured[i].shader}, double(t[0] - ended) / 1000.0, 0, false);
                ended = std::max(ended, t[1]), last = g_measured[i].shader;
                continue;
            }
            std::fprintf(stderr,
                         "[pass] %u %s draws %u us %.1f prims %llu vs %llu gs %llu clipin %llu clipout %llu fs %llu "
                         "patches %llu tes %llu\n",
                         i, g_measured[i].name.c_str(), g_measured[i].draws, double(t[1] - t[0]) / 1000.0, s[0], s[1],
                         s[2], s[3], s[4], s[5], s[6], s[7]);
        }
        if (averaging) MeasureAverage({}, 0, 0, true);
        else std::fprintf(stderr, "[pass] end %zu\n", g_measured.size());
        g_measured.clear();
    } else if (start && g_measure_wait == 0) {
        if (!g_measure_stats) {
            VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            info.queryCount = MeasuredMost;
            info.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT |
                                      VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
                                      VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_INVOCATIONS_BIT |
                                      VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT |
                                      VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
                                      VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT |
                                      VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_CONTROL_SHADER_PATCHES_BIT |
                                      VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_EVALUATION_SHADER_INVOCATIONS_BIT;
            if (Real.vkCreateQueryPool(g_device, &info, nullptr, &g_measure_stats) != VK_SUCCESS) return;
            info.queryType = VK_QUERY_TYPE_TIMESTAMP;
            info.queryCount = MeasuredMost * 2;
            info.pipelineStatistics = 0;
            if (Real.vkCreateQueryPool(g_device, &info, nullptr, &g_measure_times) != VK_SUCCESS) return;
        }
        averaging = average;
        g_measure = true;
    }
}
std::string ShaderOfLast(VkCommandBuffer cmd) {
    std::scoped_lock lock{g_trace_mutex};
    const std::string& name = g_traces[cmd].bound[0].pipeline;
    const size_t at = name.find("fs_0x");
    return at == std::string::npos ? (name.empty() ? "?" : name.substr(0, 40)) : name.substr(at + 13, 8);
}
#endif
#ifdef RYGT_VR_DEV
thread_local bool t_pass_hidden = false; ///< DIAG-GT7-847
#endif
template <auto Member>
struct DrawHook;
template <typename... Args, void(VKAPI_PTR* Table::*Member)(VkCommandBuffer, Args...)>
struct DrawHook<Member> {
    static void VKAPI_CALL Call(VkCommandBuffer cmd, Args... args) {
        const StarBox stars = std::exchange(t_next_stars, {});
        bool wide = true;
        if (!NotWide().empty()) {
            const List& list = ListOf(cmd);
            wide = !(list.tracked && list.not_wide && list.pass.active && list.pass.info.layerCount == 2);
        }
        u32 trail = 0;
        if (CardTrail::On()) { // DIAG-GT7-737
            static thread_local u32 many = 0;
            // A draw with its arguments in memory notes its end each time, and where they are (offset in their buffer).
            constexpr bool indirect = std::is_same_v<std::tuple_element_t<0, std::tuple<Args...>>, VkBuffer>;
            const bool ends = (++many & 7) == 0 || indirect;
            const std::tuple<Args...> all{args...};
            u32 first = 0, second = 0;
            if constexpr (indirect) first = static_cast<u32>(std::get<1>(all));
            if constexpr (std::is_same_v<std::tuple_element_t<0, std::tuple<Args...>>, u32>) first = std::get<0>(all), second = std::get<1>(all);
            const List& list = ListOf(cmd);
            trail = CardTrail::Begin(cmd, 'D', BoundIn(cmd).pipelines[0], first, second,
                                     list.pass.active ? static_cast<u32>(list.pass.commands.size()) : 0, ends);
            if (!ends) trail = 0;
        }
#ifdef RYGT_VR_DEV
        if (t_pass_hidden) wide = false; // DIAG-GT7-847
#endif
        if (wide) (Real.*Member)(cmd, args...);
        CardTrail::End(cmd, trail);
#ifdef RYGT_VR_DEV
        if (g_count.load(std::memory_order_relaxed)) CountWork(true);
        if (g_measure.load(std::memory_order_relaxed)) ++ListOf(cmd).measured_draws;
        if (Tracked(cmd)) TraceDraw(cmd);
#endif
        if (!Tracked(cmd)) return;
        u32 base = 0, instances = 0, first_instance = 0;
        const std::tuple<Args...> all{args...};
        if constexpr (std::is_same_v<decltype(Member), decltype(&Table::vkCmdDraw)>) {
            if constexpr (sizeof...(Args) == 4) {
                instances = std::get<1>(all), base = std::get<2>(all), first_instance = std::get<3>(all);
            }
        } else if constexpr (std::is_same_v<decltype(Member), decltype(&Table::vkCmdDrawIndexed)>) {
            instances = std::get<1>(all), base = static_cast<u32>(std::get<3>(all)), first_instance = std::get<4>(all);
        }
        if (stars.known) {
            Draw(cmd, base, instances, first_instance, [=, seen_by = ListOf(cmd).viewports](VkCommandBuffer to) {
                g_star_draws.fetch_add(1, std::memory_order_relaxed);
                if (InSharpView(stars, seen_by)) {
                    (Real.*Member)(to, args...);
                } else {
                    g_stars_left_out.fetch_add(1, std::memory_order_relaxed);
                }
            });
            return;
        }
        Draw(cmd, base, instances, first_instance, [=](VkCommandBuffer to) {
#ifdef RYGT_VR_DEV
            if (Ab::HiddenNow() == Ab::SharpBit) return; // DIAG-GT7-847
#endif
            (Real.*Member)(to, args...);
        });
    }
};
template <auto Member>
void Drawing() {
    auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    if (d.*Member) d.*Member = &DrawHook<Member>::Call;
}

void VKAPI_CALL BeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* info) {
#ifdef RYGT_VR_DEV
    t_pass_hidden = Ab::PassHidden(info->renderArea.extent.width, info->renderArea.extent.height);
    if (g_measure.load(std::memory_order_relaxed)) {
        List& list = ListOf(cmd);
        list.measured_draws = 0;
        list.measured = MeasureBegin(
            cmd, "wide " + std::to_string(info->renderArea.extent.width) + "x" +
                     std::to_string(info->renderArea.extent.height) + "x" + std::to_string(info->layerCount) + " c" +
                     std::to_string(info->colorAttachmentCount) +
                     (info->pDepthAttachment && info->pDepthAttachment->imageView ? "d" : "") +
                     (info->pNext ? "n" : ""));
    }
#endif
    if (CardTrail::On()) { // DIAG-GT7-737
        BoundIn(cmd).pass = CardTrail::Begin(cmd, 'P', {}, info->renderArea.extent.width, info->renderArea.extent.height,
                                             info->layerCount << 16 | info->colorAttachmentCount);
    }
    Real.vkCmdBeginRendering(cmd, info);
#ifdef RYGT_VR_DEV
    if (info->layerCount == 1 && info->colorAttachmentCount != 0) { // DIAG-GT7-800: the small picture spray is drawn into, and when its size changes
        const u32 w = info->renderArea.extent.width, h = info->renderArea.extent.height;
        if ((w == g_side * 3 / 8 && h == g_side / 2) || (w == g_side / 4 && h == g_side / 3) || (w == g_side * 3 / 16 && h == g_side / 4) || (w == g_side / 8 && h == g_side / 6) || (w == g_side * 5 / 16 && h == g_side * 5 / 12) || (w == g_side * 5 / 32 && h == g_side * 5 / 24)) {
            static std::mutex mutex;
            static u32 last = 0, told = 0;
            static u64 since = 0;
            std::scoped_lock lock{mutex};
            if (w != last) {
                if (++told < 400) std::fprintf(stderr, "[spray] %u -> %ux%u, picture %llu, %llu at the last size\n", last, w, h, static_cast<unsigned long long>(g_flips.load()), static_cast<unsigned long long>(g_flips.load() - since));
                last = w, since = g_flips.load();
            }
        }
    }
    ListOf(cmd).mirror = info->renderArea.extent.width == mirror_width && info->renderArea.extent.height == mirror_height && info->colorAttachmentCount != 0
                             ? info->pColorAttachments[0].imageView : VkImageView{};
    if (g_count.load(std::memory_order_relaxed)) {
        CountPass(std::to_string(info->renderArea.extent.width) + "x" + std::to_string(info->renderArea.extent.height) +
                  "x" + std::to_string(info->layerCount) + " c" + std::to_string(info->colorAttachmentCount) +
                  (info->pDepthAttachment && info->pDepthAttachment->imageView ? " depth" : ""));
    }
#endif
    if (!Tracked(cmd)) return;
#ifdef RYGT_VR_DEV
    if (g_log.load(std::memory_order_relaxed)) {
        std::scoped_lock lock{g_trace_mutex};
        std::string line = "PASS " + std::to_string(info->renderArea.extent.width) + "x" +
                           std::to_string(info->renderArea.extent.height) + "x" +
                           std::to_string(info->layerCount);
        for (u32 i = 0; i < info->colorAttachmentCount; ++i) {
            line += " colour " + Describe(info->pColorAttachments[i].imageView);
        }
        if (info->pDepthAttachment) line += " depth " + Describe(info->pDepthAttachment->imageView);
        Line(cmd, line);
    }
#endif
    List& list = ListOf(cmd);
    Pass& pass = list.pass;
    pass.active = (info->layerCount == 2 || (info->layerCount == 1 && g_steps_on)) && info->renderArea.extent.width == g_side &&
                  info->renderArea.extent.height == g_side;
    if (!pass.active) return;
    pass.info = *info;
    pass.rates = IsSoftRates(info->pNext) ? *static_cast<const VkRenderingFragmentShadingRateAttachmentInfoKHR*>(info->pNext)
                                          : VkRenderingFragmentShadingRateAttachmentInfoKHR{}; // PERF-GT7-845
    pass.colors = Copy(info->pColorAttachments, info->colorAttachmentCount);
    pass.depth = info->pDepthAttachment ? *info->pDepthAttachment : VkRenderingAttachmentInfo{};
    pass.stencil = info->pStencilAttachment ? *info->pStencilAttachment : VkRenderingAttachmentInfo{};
    pass.draws = 0;
    pass.commands.clear();
    pass.steps.clear();
    pass.glass.clear();
    std::ranges::sort(list.state, {}, &List::Set::sequence);
    for (const auto& set : list.state) pass.commands.push_back(set.command);
}

/// GFX-GT7-446: a lamp's glare is drawn only when its test point was seen (FIX-SGT-314). The sharp view left that
/// condition out and showed the glares of lamps behind cars too. The answers do not change before the pass is repeated.
/// Word "allglares": as before.
void VKAPI_CALL BeginCondition(VkCommandBuffer cmd, const VkConditionalRenderingBeginInfoEXT* info) {
    Real.vkCmdBeginConditionalRenderingEXT(cmd, info);
    List& list = ListOf(cmd);
#ifdef RYGT_VR_DEV
    if (g_word && g_word("allglares")) return;
#endif
    if (!list.tracked || !list.pass.active) return;
    list.condition = true;
    list.pass.commands.push_back(list.room.Keep([kept = *info](VkCommandBuffer to) {
        Real.vkCmdBeginConditionalRenderingEXT(to, &kept);
    }));
}
void VKAPI_CALL EndCondition(VkCommandBuffer cmd) {
    Real.vkCmdEndConditionalRenderingEXT(cmd);
    List& list = ListOf(cmd);
    if (!std::exchange(list.condition, false) || !list.pass.active) return;
    list.pass.commands.push_back(list.room.Keep([](VkCommandBuffer to) { Real.vkCmdEndConditionalRenderingEXT(to); }));
}

void VKAPI_CALL EndRendering(VkCommandBuffer cmd) {
    Real.vkCmdEndRendering(cmd);
    const u32 trail_wide = CardTrail::On() ? std::exchange(BoundIn(cmd).pass, 0) : 0; // DIAG-GT7-737
    CardTrail::End(cmd, trail_wide);
#ifdef RYGT_VR_DEV
    if (const VkImageView view = std::exchange(ListOf(cmd).mirror, VkImageView{}); view && g_mirror_shots.load(std::memory_order_relaxed) > 0) {
        TakeMirror(cmd, view);
    }
    u32 number_wide = ~0u;
    if (List& list = ListOf(cmd); list.measured != ~0u) {
        number_wide = std::exchange(list.measured, ~0u);
        MeasureEnd(cmd, number_wide, list.measured_draws, ShaderOfLast(cmd));
    }
#endif
    if (!Tracked(cmd)) return;
    List& list = ListOf(cmd);
    Pass& pass = list.pass;
    if (!std::exchange(pass.active, false) || (pass.draws == 0 && pass.info.colorAttachmentCount == 0 &&
                                               pass.depth.loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR)) {
        return;
    }
    const VkImageView first = pass.colors.empty() ? VkImageView{} : pass.colors[0].imageView;
    VkImage twin{};
    bool whole = true;
    const auto swap = [&](VkRenderingAttachmentInfo& at, VkImage* image = nullptr) {
        if (!at.imageView) return;
        at.imageView = TwinOf(cmd, at.imageView, image);
        at.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        whole &= at.imageView != VkImageView{};
    };
    for (size_t i = 0; i < pass.colors.size(); ++i) swap(pass.colors[i], i == 0 ? &twin : nullptr);
    if (pass.info.pDepthAttachment) swap(pass.depth);
    if (pass.info.pStencilAttachment) swap(pass.stencil);
    static std::atomic<u32> missed{};
    if (!whole) {
        if (missed++ < 10) std::fprintf(stderr, "[vr] a pass of %u draws has a target without a twin\n", pass.draws);
        return;
    }
    for (const auto& step : pass.steps) Prepare(cmd, *step);
    for (const auto& [seen, layout] : pass.glass) PrepareGlass(cmd, seen, layout);
    VkRenderingInfo info = pass.info;
    info.pNext = pass.rates.imageView ? &pass.rates : nullptr; // full detail, soft things aside
#ifdef RYGT_VR_DEV
    if (static std::atomic<u32> told{}; pass.rates.imageView && told++ < 3) std::fprintf(stderr, "[vr] a soft pass of %u draws in the sharp view\n", pass.draws);
#endif
    info.renderArea = {{0, 0}, {g_sharp, g_sharp}};
    info.pColorAttachments = pass.colors.data();
    info.pDepthAttachment = pass.info.pDepthAttachment ? &pass.depth : nullptr;
    info.pStencilAttachment = pass.info.pStencilAttachment ? &pass.stencil : nullptr;
#ifdef RYGT_VR_DEV
    const u32 measured = number_wide == ~0u ? ~0u : MeasureBegin(cmd, "sharp-of " + std::to_string(number_wide));
#endif
    Real.vkCmdBeginRendering(cmd, &info);
    if (CardTrail::On()) { // DIAG-GT7-737
        const u32 trail = CardTrail::Begin(cmd, 'S', {}, trail_wide, static_cast<u32>(pass.commands.size()), pass.draws);
        u32 at = 0, part = 0;
        for (const Command& command : pass.commands) {
            if (at % 32 == 0) part = CardTrail::Begin(cmd, 'M', {}, trail_wide, at, at + 31);
            command(cmd);
            if (++at % 32 == 0) CardTrail::End(cmd, std::exchange(part, 0));
        }
        CardTrail::End(cmd, part);
        Real.vkCmdEndRendering(cmd);
        CardTrail::End(cmd, trail);
    } else {
        for (const Command& command : pass.commands) command(cmd);
        Real.vkCmdEndRendering(cmd);
    }
#ifdef RYGT_VR_DEV
    MeasureEnd(cmd, measured, pass.draws);
#endif
    {
        std::scoped_lock images{g_images_mutex};
        for (u32 i = 0; i < pass.info.colorAttachmentCount; ++i) {
            const auto view = g_wide_of.find(pass.colors[i].imageView);
            if (view == g_wide_of.end()) continue;
            Twin& drawn = g_images.at(view->second).twin;
            drawn.aim = g_aim;
            drawn.flip = g_flips;
        }
    }
    // The second run left its viewport and scissor: put the wide view's back.
    if (list.push_layout) {
        Real.vkCmdPushConstants(cmd, list.push_layout, list.push_stages, 0, 16, list.constants.data());
    }
    if (!list.viewports.empty()) {
        Real.vkCmdSetViewportWithCount(cmd, static_cast<u32>(list.viewports.size()), list.viewports.data());
    }
    if (!list.scissors.empty()) {
        Real.vkCmdSetScissorWithCount(cmd, static_cast<u32>(list.scissors.size()), list.scissors.data());
    }
#ifdef RYGT_VR_DEV
    const u32 number = ++g_pass_number;
    std::scoped_lock lock{g_shots_mutex};
    const auto format_of = [&] {
        std::scoped_lock images{g_images_mutex};
        return g_views.at(first).info.format;
    };
    if (g_shot_left > 0 && !g_word("taashot") && twin && (!g_steps_on || !pass.steps.empty() || format_of() == VK_FORMAT_A2B10G10R10_UNORM_PACK32)) {
        VkImage original{};
        VkFormat format{};
        {
            std::scoped_lock images{g_images_mutex};
            const auto& view = g_views.at(first);
            original = view.info.image;
            format = view.info.format;
        }
        --g_shot_left;
        const std::string name = std::to_string(number) + "-" + std::to_string(pass.draws);
        Take(cmd, twin, format, name + "-focus", g_sharp);
        Take(cmd, original, format, name + "-wide", g_side);
    }
#endif
}

void VKAPI_CALL ClearDepth(VkCommandBuffer cmd, VkImage image, VkImageLayout layout,
                           const VkClearDepthStencilValue* value, u32 count, const VkImageSubresourceRange* ranges) {
    Real.vkCmdClearDepthStencilImage(cmd, image, layout, value, count, ranges);
    if (!Tracked(cmd)) return;
    VkImage twin{};
    {
        std::scoped_lock lock{g_images_mutex};
        const auto found = g_images.find(image);
        if (found != g_images.end() && !found->second.twin.fresh) twin = found->second.twin.image;
    }
    if (twin) Real.vkCmdClearDepthStencilImage(cmd, twin, VK_IMAGE_LAYOUT_GENERAL, value, count, ranges);
}
void VKAPI_CALL ClearColor(VkCommandBuffer cmd, VkImage image, VkImageLayout layout, const VkClearColorValue* value,
                           u32 count, const VkImageSubresourceRange* ranges) {
    Real.vkCmdClearColorImage(cmd, image, layout, value, count, ranges);
    if (!Tracked(cmd)) return;
    VkImage twin{};
    {
        std::scoped_lock lock{g_images_mutex};
        const auto found = g_images.find(image);
        if (found != g_images.end() && !found->second.twin.fresh) twin = found->second.twin.image;
    }
    if (twin) Real.vkCmdClearColorImage(cmd, twin, VK_IMAGE_LAYOUT_GENERAL, value, count, ranges);
}
void VKAPI_CALL Dispatch(VkCommandBuffer cmd, u32 x, u32 y, u32 z) {
    const u32 trail = CardTrail::On() ? CardTrail::Begin(cmd, 'C', BoundIn(cmd).pipelines[1], x, y, z) : 0; // DIAG-GT7-737
    Real.vkCmdDispatch(cmd, x, y, z);
    CardTrail::End(cmd, trail);
#ifdef RYGT_VR_DEV
    if (g_count.load(std::memory_order_relaxed)) CountWork(false);
    if (!Tracked(cmd)) return;
    if (g_log.load(std::memory_order_relaxed)) {
        std::scoped_lock lock{g_trace_mutex};
        Line(cmd, "COMPUTE " + std::to_string(x) + "x" + std::to_string(y) + "x" + std::to_string(z) + " " +
                      ReadsOf(g_traces[cmd].bound[1]));
    }
    // Of the game's compute work only the long one-row dispatches grow with the eye's size.
    if (g_compute.load(std::memory_order_relaxed) && x >= 512 && y == 1) {
        Real.vkCmdDispatch(cmd, x, y, z);
    }
#endif
}
void VKAPI_CALL DispatchIndirect(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset) {
    const u32 trail = CardTrail::On() ? CardTrail::Begin(cmd, 'I', BoundIn(cmd).pipelines[1], 0, 0, 0) : 0; // DIAG-GT7-737
    Real.vkCmdDispatchIndirect(cmd, buffer, offset);
    CardTrail::End(cmd, trail);
#ifdef RYGT_VR_DEV
    if (g_log.load(std::memory_order_relaxed)) {
        std::scoped_lock lock{g_trace_mutex};
        Line(cmd, "COMPUTE indirect " + ReadsOf(g_traces[cmd].bound[1]));
    }
#endif
}
#ifdef RYGT_VR_DEV

void VKAPI_CALL CopyImage(VkCommandBuffer cmd, VkImage from, VkImageLayout a, VkImage to, VkImageLayout b,
                          u32 count, const VkImageCopy* regions) {
    Real.vkCmdCopyImage(cmd, from, a, to, b, count, regions);
    std::scoped_lock lock{g_trace_mutex};
    Line(cmd, "COPY " + Describe(from) + " to " + Describe(to));
}
void VKAPI_CALL BlitImage(VkCommandBuffer cmd, VkImage from, VkImageLayout a, VkImage to, VkImageLayout b,
                          u32 count, const VkImageBlit* regions, VkFilter filter) {
    Real.vkCmdBlitImage(cmd, from, a, to, b, count, regions, filter);
    std::scoped_lock lock{g_trace_mutex};
    Line(cmd, "BLIT " + Describe(from) + " to " + Describe(to));
}
void VKAPI_CALL ImageToBuffer(VkCommandBuffer cmd, VkImage from, VkImageLayout a, VkBuffer to, u32 count,
                              const VkBufferImageCopy* regions) {
    Real.vkCmdCopyImageToBuffer(cmd, from, a, to, count, regions);
    std::scoped_lock lock{g_trace_mutex};
    Line(cmd, "COPY " + Describe(from) + " to buffer");
}
void VKAPI_CALL BufferToImage(VkCommandBuffer cmd, VkBuffer from, VkImage to, VkImageLayout a, u32 count,
                              const VkBufferImageCopy* regions) {
    Real.vkCmdCopyBufferToImage(cmd, from, to, a, count, regions);
    std::scoped_lock lock{g_trace_mutex};
    Line(cmd, "COPY buffer to " + Describe(to));
}
void VKAPI_CALL UpdateSets(VkDevice device, u32 count, const VkWriteDescriptorSet* writes, u32 copies,
                           const VkCopyDescriptorSet* copy) {
    Real.vkUpdateDescriptorSets(device, count, writes, copies, copy);
    if (!g_trace_reads) return;
    std::scoped_lock lock{g_trace_mutex};
    for (u32 i = 0; i < count; ++i) {
        if (!ImageType(writes[i].descriptorType)) continue;
        for (u32 n = 0; n < writes[i].descriptorCount; ++n) {
            g_set_views[writes[i].dstSet][writes[i].dstBinding << 8 | (writes[i].dstArrayElement + n)] = {
                writes[i].pImageInfo[n].imageView, writes[i].descriptorType};
        }
    }
}
/// What was recorded for a frame, list by list as they ended.
VkResult VKAPI_CALL EndCommandBuffer(VkCommandBuffer cmd) {
    {
        std::scoped_lock lock{g_trace_mutex};
        if (const auto at = g_traces.find(cmd); at != g_traces.end() && !at->second.lines.empty()) {
            if (std::FILE* file = std::fopen((std::string{std::getenv("SHADGT_VR_TEST")} + ".trace").c_str(), "a")) {
                std::fprintf(file, "--- list\n");
                for (const auto& line : at->second.lines) std::fprintf(file, "%s\n", line.c_str());
                if (at->second.repeats) std::fprintf(file, "      ... and %u more\n", at->second.repeats);
                std::fclose(file);
            }
            at->second = {};
        }
    }
    return Real.vkEndCommandBuffer(cmd);
}
#endif

VkResult VKAPI_CALL CreateView(VkDevice device, const VkImageViewCreateInfo* info,
                               const VkAllocationCallbacks* allocator, VkImageView* view) {
    const VkResult result = Real.vkCreateImageView(device, info, allocator, view);
#ifdef RYGT_VR_DEV
    if (result == VK_SUCCESS) {
        std::scoped_lock lock{g_trace_mutex};
        g_known_views[*view] = {info->image, info->viewType};
    }
#endif
    if (result == VK_SUCCESS) {
        std::scoped_lock lock{g_images_mutex};
        if (g_images.contains(info->image)) {
            View kept{.info = *info};
            kept.info.pNext = nullptr;
            g_views[*view] = kept;
        } else {
            g_views.erase(*view);
        }
    }
    return result;
}

} // namespace

void FocusNoteImage(VkImage image, const VkImageCreateInfo& info) {
    if (g_side == 0) return;
#ifdef RYGT_VR_DEV
    {
        static u32 number = 0;
        std::scoped_lock trace{g_trace_mutex};
        g_known[image] = {++number, info.extent.width, info.extent.height, info.arrayLayers, info.format};
    }
#endif
    std::scoped_lock lock{g_images_mutex};
    if (info.extent.width == g_side && info.extent.height == g_side && info.arrayLayers >= 2 &&
        (info.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) {
        Source source{.info = info};
        source.info.pNext = nullptr;
        source.info.extent.width = source.info.extent.height = g_sharp;
        source.info.queueFamilyIndexCount = 0;
        source.info.pQueueFamilyIndices = nullptr;
        if (PlainTwins()) source.info.usage &= ~VkImageUsageFlags{VK_IMAGE_USAGE_STORAGE_BIT}; // PERF-GT7-734
        source.info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        g_images[image] = source;
    }
}

void FocusDropImage(VkImage image) {
    if (g_side == 0) return;
    std::scoped_lock lock{g_images_mutex};
    const auto source = g_images.find(image);
    if (source == g_images.end()) return;
    const Twin& twin = source->second.twin;
    std::erase_if(g_views, [&](const auto& one) {
        const View& view = one.second;
        if (view.info.image != image) return false;
        if (view.twin) {
            g_wide_of.erase(view.twin);
            Real.vkDestroyImageView(g_device, view.twin, nullptr);
        }
        return true;
    });
    if (twin.whole) Real.vkDestroyImageView(g_device, twin.whole, nullptr);
    if (twin.image) {
        g_twin_bytes -= twin.bytes;
        vmaDestroyImage(g_allocator, twin.image, twin.memory);
    }
    g_images.erase(source);
}

void GlassNoteModule(VkShaderModule module, u32 binding) {
    if (g_side == 0) return;
    std::unique_lock lock{g_steps_mutex};
    if (binding != ~0u) g_glass_modules[module] = binding;
    else if (!g_glass_modules.empty()) g_glass_modules.erase(module);
}
u32 GlassBindingOf(VkShaderModule module) {
    if (g_side == 0 || !module) return ~0u;
    std::shared_lock lock{g_steps_mutex};
    const auto found = g_glass_modules.find(module);
    return found == g_glass_modules.end() ? ~0u : found->second;
}
void GlassNext(VkImageView seen, VkImageLayout layout) {
    t_next_glass = {seen, layout};
}
bool StepReads(u32 program) {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_STEP_CONSTANTS");
        return env && env[0] == '1' && FocusWanted();
    }();
    return on && std::ranges::any_of(kSteps, [program](const auto& one) { return one.first == program && one.second != Step::Depth; });
}
void StepNext(VkBuffer buffer, VkDeviceSize offset, std::span<const u8> bytes) {
    t_next_step.buffer = buffer, t_next_step.offset = offset, t_next_step.flip = g_flips;
    t_next_step.bytes.assign(bytes.begin(), bytes.end());
    t_step_told = true;
}

void FocusNotePipeline(VkPipeline pipeline, const std::string& name, bool window_places, const GlassSet* glass) {
    if (g_side == 0) return;
    CardTrail::Name(pipeline, name);
#ifdef RYGT_VR_DEV
    {
        std::scoped_lock lock{g_trace_mutex};
        g_names[pipeline] = name;
    }
#endif
    std::unique_lock lock{g_steps_mutex};
    g_step_of.erase(pipeline);
    g_not_wide.erase(pipeline);
    g_window_places.erase(pipeline);
    if (window_places) g_window_places.insert(pipeline);
    if (glass) g_glass_of[pipeline] = std::make_shared<const GlassSet>(*glass);
    else g_glass_of.erase(pipeline);
    for (const u64 shader : NotWide()) {
        char text[32];
        std::snprintf(text, sizeof(text), "fs_0x%016llx", static_cast<unsigned long long>(shader));
        if (name.find(text) != std::string::npos) g_not_wide[pipeline] = true;
    }
    for (const auto& [shader, step] : kSteps) {
        char text[32];
        std::snprintf(text, sizeof(text), "fs_0x%016x", shader);
        if (name.find(text) != std::string::npos) g_step_of[pipeline] = step;
    }
}

// GFX-GT7-430: known by four of its numbers, which no other of GT7's shaders holds together.
bool TaaPatch(std::span<const u32> code, std::vector<u32>& out) {
    static const bool wanted = FocusWanted() && TaaShareWanted() > 0.0f;
    if (!wanted || code.size() <= 5 || code[0] != 0x07230203) return false;
    constexpr std::array<u32, 4> kNumbers{std::bit_cast<u32>(-1000.0f), std::bit_cast<u32>(0.05f),
                                          std::bit_cast<u32>(0.01f), std::bit_cast<u32>(-65000.0f)};
    u32 seen = 0;
    for (size_t at = 5; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at || op == 54) break; // constants come before the first function
        for (u32 i = 0; op == 43 && words == 4 && i < 4; ++i) {
            if (code[at + 3] == kNumbers[i]) seen |= 1u << i;
        }
        at += words;
    }
    if (seen != 15) return false;
    out.assign(std::begin(::VR_TAA_FRAG), std::end(::VR_TAA_FRAG));
    return true;
}

// PERF-GT7-803: falling rain (hull 11dde19e, ps 1448492e) is up to 23,500 streaks an eye, each cut into 8 triangles wherever it is, and
// lit at all four corners. Now a streak too faint for the pixel shader's own limit, or outside the view (the sharp view's window when
// that is drawn), gets level 0 and no lamps, and only corner 0, the one that is read, is lit. SHADGT_VR_RAIN_CULL=0: as the game has it.
// PERF-GT7-849: on by default. How much rain falls differs from start to start: at Suzuka 7 to 314 million of its pixels a picture in the sharp view, up to
// 2.3 ms. All of the rain hidden: +5.4 % pictures there, with this +3.2 %. No streak shows in daylight or under Tokyo's lamps either way.
// PERF-GT7-855: nearly all of them are 0.1 to 0.4 % opaque, some 28 one over the other at every pixel in heavy rain (100 to 400 million pixels in the sharp
// view). SHADGT_VR_RAIN_FAINT=<opacity>: of the fainter ones some are drawn, as strong as that, so that the light stays the same: by their number in
// the draw, so the same ones in both eyes and in both views. 0.001: all of them.
// With it, SHADGT_VR_RAIN_FINE=1 to 5: streaks at the game's least width are that much narrower in the sharp view, with the same light in all.
bool RainPatch(std::span<const u32> code, std::vector<u32>& out) {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_RAIN_CULL");
        return FocusWanted() && !(env && env[0] == '0');
    }();
    if (!wanted || g_side == 0 || code.size() != kRainWords || code[0] != 0x07230203 || code[3] != kRainBound) return false;
    for (const auto& change : kRainChanges) {
        if (code[change.at] != change.was) return false;
    }
    static const float fine = [] {
        const char* const env = std::getenv("SHADGT_VR_RAIN_FINE");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 1.0f, 5.0f) : 1.0f;
    }();
    static const float faint = [] { // PERF-GT7-855
        const char* const env = std::getenv("SHADGT_VR_RAIN_FAINT");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.0f, 1.0f) : 0.001f;
    }();
    std::vector<u32> changed(code.begin(), code.end());
    for (const auto& change : kRainChanges) changed[change.at] = change.now;
    changed[3] = kRainNewBound;
    const float side = static_cast<float>(g_side), sharp = static_cast<float>(g_sharp);
    out.clear();
    out.reserve(code.size() + kRainAdded.size());
    size_t from = 0;
    for (const auto& insert : kRainInserts) {
        out.insert(out.end(), changed.begin() + from, changed.begin() + insert.before);
        for (u32 i = 0; i < insert.count; ++i) {
            const u32 word = kRainAdded[insert.first + i];
            out.push_back(word == kRainSide ? std::bit_cast<u32>(2.0f / side) : word == kRainSharp ? std::bit_cast<u32>(2.0f * sharp / side) : word == kRainFine ? std::bit_cast<u32>(1.0f / fine) : word == kRainFaint ? std::bit_cast<u32>(faint) : word);
        }
        from = insert.before;
    }
    out.insert(out.end(), changed.begin() + from, changed.end());
    std::fprintf(stderr, "[vr] rain that cannot be seen is left out (%zu words more)\n", out.size() - code.size());
    return true;
}

bool SprayWanted() {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SPRAY");
        return FocusWanted() && !(env && env[0] == '0');
    }();
    return wanted;
}

// GFX-GT7-787: known by its numbers too. Not the one for a depth with several samples a pixel, which the headset's has not.
bool SprayPatch(std::span<const u32> code, std::vector<u32>& out) {
    if (!SprayWanted() || code.size() <= 5 || code[0] != 0x07230203) return false;
    constexpr std::array<u32, 3> kNumbers{0x410028f6u, 0xc080a9a0u, 0x3a03126fu}; // 8.01, -4.0207, 0.0005
    u32 seen = 0;
    for (size_t at = 5; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at || op == 54) break;
        if (op == 25 && words > 6 && code[at + 6] != 0) return false;
        for (u32 i = 0; op == 43 && words == 4 && i < 3; ++i) {
            if (code[at + 3] == kNumbers[i]) seen |= 1u << i;
        }
        at += words;
    }
    if (seen != 7) return false;
    out.assign(std::begin(::VR_SPRAY_FRAG), std::end(::VR_SPRAY_FRAG));
    return true;
}

// GFX-GT7-371: the game's materials take from the pixel's number where on the screen they are: for the motion
// they write (this place less the one before), their lights (a grid of 16 pixels), the ambient light. The sharp
// view's pixels have other numbers, so there nearly everything seemed to move and the game's TAA dropped its
// history. Here a pixel shader's own place becomes the wide view's when the push constants 2 and 3 (else half
// the viewport's size, 0.5 at least, of use to some vertex shaders only) say how: place * [2, 3] + [0, 1].
// GFX-GT7-429: but not in the noise that shadows, reflections and lights are softened with, fract(52.98 *
// fract(dot(place, (0.0671, 0.00584)))): it evens out over neighbouring pixels only by their own numbers. From
// the wide view's it was a weave over road, walls and lines that the TAA kept, and that crawled along the
// white lines. There the pixel's own place goes in. SHADGT_VR_NOISE=0: as before.
// GFX-GT7-441: nor in the tile of 64 x 64 noise that fading things are thinned out with, by whole places & 63 (the paint
// on the road, ps a382832b, and 20 more). By the wide view's places some 9 x 7 pixels of the sharp one shared a number and
// went together: the white lines of Lago Maggiore were in pieces, others in every picture.
bool FocusPatch(std::span<const u32> code, std::vector<u32>& out) {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_PLACES");
        return FocusWanted() && !(env && env[0] == '0');
    }();
    static const bool own_noise = [] {
        const char* const env = std::getenv("SHADGT_VR_NOISE");
        return !(env && env[0] == '0');
    }();
    constexpr u32 kNoiseX = std::bit_cast<u32>(0.06711056f), kNoiseY = std::bit_cast<u32>(0.00583715f);
    constexpr u32 kHeader = 5;
    if (!wanted || code.size() <= kHeader || code[0] != 0x07230203) return false;
    u32 place = 0, f32_type = 0, u32_type = 0, bool_type = 0, pointer = 0, block = 0, functions = 0;
    std::unordered_map<u32, std::vector<u32>> structs;
    std::unordered_map<u32, u32> points_to, numbers; // pointer type of push constants: to; constant: value
    std::array<u32, 4> index{};
    std::unordered_map<u32, u32> chains; // to an element of the place
    std::vector<std::pair<size_t, u32>> loads;
    struct Noise {
        size_t at;
        u32 operand, load;
        bool direct; ///< the place itself, else a sum with it
        size_t whole = 0; ///< where the place was made a whole number, for the tile
    };
    std::vector<Noise> noises;
    std::unordered_map<u32, size_t> wholes; // value: where it was made a whole number of a place
    u32 tile = 0;
    std::unordered_map<u32, std::pair<u32, bool>> placed; // value: its load, whether the place itself
    std::array<u32, 2> noise_numbers{};
    for (size_t at = kHeader; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at) return false;
        const u32* const w = &code[at];
        switch (op) {
        case 71: // OpDecorate BuiltIn FragCoord
            if (words == 4 && w[2] == 11 && w[3] == 15) place = w[1];
            break;
        case 20: bool_type = w[1]; break;
        case 21: if (w[2] == 32 && w[3] == 0) u32_type = w[1]; break;
        case 22: if (w[2] == 32 && words == 3) f32_type = w[1]; break;
        case 30: structs[w[1]].assign(w + 2, w + words); break;
        case 32: // OpTypePointer PushConstant
            if (w[2] == 9) {
                points_to[w[1]] = w[3];
                if (w[3] == f32_type) pointer = w[1];
            }
            break;
        case 43:
            if (words == 4 && w[1] == f32_type && w[3] == kNoiseX) noise_numbers[0] = w[2];
            if (words == 4 && w[1] == f32_type && w[3] == kNoiseY) noise_numbers[1] = w[2];
            if (words == 4 && w[1] == u32_type) {
                numbers[w[2]] = w[3];
                if (w[3] == 63) tile = w[2];
                if (w[3] < 4) index[w[3]] = w[2];
            }
            break;
        case 59: // OpVariable
            if (w[3] == 9) {
                const auto& members = structs[points_to[w[1]]];
                if (members.size() == 11 && std::all_of(members.begin(), members.begin() + 4, [&](u32 one) { return one == f32_type; })) block = w[2];
            }
            break;
        case 54: if (functions == 0) functions = static_cast<u32>(at); break;
        case 65: // OpAccessChain
        case 66:
            if (words == 5 && w[3] == place && place != 0) {
                const auto number = numbers.find(w[4]);
                if (number != numbers.end() && number->second < 2) chains[w[2]] = number->second;
            }
            break;
        case 61: // OpLoad
            if (const auto chain = chains.find(w[3]); chain != chains.end() && w[1] == f32_type) {
                placed[w[2]] = {static_cast<u32>(loads.size()), true};
                loads.emplace_back(at, chain->second);
            }
            break;
        case 129: // OpFAdd
            for (const u32 i : {3u, 4u}) {
                if (const auto one = placed.find(w[i]); one != placed.end() && one->second.second) placed[w[2]] = {one->second.first, false};
            }
            break;
        case 109: // OpConvertFToU
        case 110: // OpConvertFToS
            if (placed.contains(w[3])) wholes[w[2]] = at;
            break;
        case 199: // OpBitwiseAnd
            for (const u32 i : {3u, 4u}) {
                const auto one = wholes.find(w[i]);
                if (!own_noise || one == wholes.end() || tile == 0 || w[7 - i] != tile) continue;
                const auto& [load, direct] = placed.at(code[one->second + 3]);
                noises.push_back({at, i, load, direct, one->second});
                break;
            }
            break;
        case 133: // OpFMul
            for (const u32 i : {3u, 4u}) {
                const auto one = placed.find(w[i]);
                const u32 by = w[7 - i];
                if (own_noise && one != placed.end() && by != 0 && by == noise_numbers[loads[one->second.first].second]) {
                    noises.push_back({at, i, one->second.first, one->second.second});
                }
            }
            break;
        default: break;
        }
        at += words;
    }
    if (loads.empty() || block == 0 || functions == 0 || f32_type == 0) return false;
    u32 next = code[3];
    out.assign(code.begin(), code.begin() + functions);
    const auto put = [&](u32 op, std::initializer_list<u32> rest) {
        out.push_back(static_cast<u32>(rest.size() + 1) << 16 | op);
        out.insert(out.end(), rest);
    };
    if (bool_type == 0) put(20, {bool_type = next++});
    if (u32_type == 0) put(21, {u32_type = next++, 32, 0});
    if (pointer == 0) put(32, {pointer = next++, 9, f32_type});
    for (u32 i = 0; i < 4; ++i) {
        if (index[i] == 0) put(43, {u32_type, index[i] = next++, i});
    }
    const u32 zero = next++, half = next++;
    put(43, {f32_type, zero, std::bit_cast<u32>(0.0f)});
    put(43, {f32_type, half, std::bit_cast<u32>(0.5f)});
    size_t from = functions;
    std::vector<u32> raws(loads.size());
    size_t noise = 0;
    const auto own_places = [&](size_t before) {
        for (; noise < noises.size() && noises[noise].at < before; ++noise) {
            const Noise& one = noises[noise];
            const u32 words = code[one.at] >> 16, value = one.whole ? code[one.whole + 3] : code[one.at + one.operand], placed_as = code[loads[one.load].first + 2];
            out.insert(out.end(), code.begin() + from, code.begin() + one.at);
            u32 own = raws[one.load];
            if (!one.direct) {
                const u32 off = next++, sum = next++;
                put(131, {f32_type, off, own, placed_as}); // OpFSub
                put(129, {f32_type, sum, value, off});
                own = sum;
            }
            if (one.whole) {
                const u32 number = next++;
                put(code[one.whole] & 0xffff, {code[one.whole + 1], number, own});
                own = number;
            }
            out.insert(out.end(), code.begin() + one.at, code.begin() + one.at + words);
            out[out.size() - words + one.operand] = own;
            from = one.at + words;
        }
    };
    for (size_t load = 0; load < loads.size(); ++load) {
        const auto [at, axis] = loads[load];
        own_places(at);
        const u32 words = code[at] >> 16, result = code[at + 2];
        out.insert(out.end(), code.begin() + from, code.begin() + at + words);
        from = at + words;
        const u32 raw = next++;
        out[out.size() - words + 2] = raw;
        raws[load] = raw;
        const u32 scale_at = next++, scale = next++, start_at = next++, start = next++;
        put(65, {pointer, scale_at, block, index[axis + 2]});
        put(61, {f32_type, scale, scale_at});
        put(65, {pointer, start_at, block, index[axis]});
        put(61, {f32_type, start, start_at});
        const u32 more = next++, less = next++, is = next++, product = next++, moved = next++;
        put(186, {bool_type, more, scale, zero}); // OpFOrdGreaterThan
        put(184, {bool_type, less, scale, half}); // OpFOrdLessThan
        put(167, {bool_type, is, more, less});    // OpLogicalAnd
        put(133, {f32_type, product, raw, scale});
        put(129, {f32_type, moved, product, start});
        put(169, {f32_type, result, is, moved, raw}); // OpSelect
    }
    own_places(code.size());
    out.insert(out.end(), code.begin() + from, code.end());
    out[3] = next;
    return true;
}

// PERF-GT7-714: GT7 draws nearly every mesh twice in a row, for the left and the right eye, and only a few numbers of the
// flat words are others: which eye, and where its camera is. The recorder puts the second draw into the first as more
// instances; here each shader reads its words by the eye. A pixel shader takes the eye from the layer it draws into, a
// vertex shader from the instance's number, if the draw says it is one for both (its first instance has bit 30 set).
u32 EyesPatch(std::span<const u32> code, std::vector<u32>& out) {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_PAIRS"); // off: the shaders stay as they are; 0: only the draws
        return FocusWanted() && !(env && env[0] == 'o');
    }();
    constexpr u32 kHeader = 5;
    if (!wanted || code.size() <= kHeader || code[0] != 0x07230203) return 0;
    u32 model = ~0u, entry = 0, u32_type = 0, input_pointer = 0, layer_in = 0, layer_out = 0, instance = 0;
    size_t entry_at = 0, first_type = 0, functions = 0, prologue = 0, first_memory = 0;
    bool layer_capable = false;
    std::unordered_set<u32> flats, layers;
    std::unordered_map<u32, u32> numbers, pointee; // constant: value; pointer type: to
    std::unordered_set<u32> plain; // 32 bit types
    struct Read { size_t at; u32 index; };
    std::vector<Read> reads;
    std::vector<size_t> instances;
    u32 function = 0, most = 0;
    bool opened = false;
    for (size_t at = kHeader; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at) return 0;
        const u32* const w = &code[at];
        if (first_type == 0 && op >= 19 && op <= 39) first_type = at;
        switch (op) {
        case 14: first_memory = at; break;
        case 17: layer_capable |= w[1] == 2 || w[1] == 69; break;
        case 15:
            if (model != ~0u) return 0;
            model = w[1], entry = w[2], entry_at = at;
            if (model != 0 && model != 4) return 0;
            break;
        case 5: // OpName
            if (words == 5 && std::memcmp(w + 2, "srt_flatbuf", 12) == 0) flats.insert(w[1]);
            break;
        case 71:
            if (words == 4 && w[2] == 11) {
                if (w[3] == 9) layers.insert(w[1]);
                if (w[3] == 43) instance = w[1];
                if (w[3] == 4425) return 0; // the first instance's number as it is
            }
            break;
        case 21: if (w[2] == 32) { plain.insert(w[1]); if (w[3] == 0) u32_type = w[1]; } break;
        case 22: if (w[2] == 32) plain.insert(w[1]); break;
        case 32:
            pointee[w[1]] = w[3];
            if (w[2] == 1 && w[3] == u32_type && u32_type != 0) input_pointer = w[1];
            break;
        case 43: if (words == 4 && w[1] == u32_type) numbers[w[2]] = w[3]; break;
        case 59:
            if (layers.contains(w[2])) (w[3] == 1 ? layer_in : layer_out) = w[2];
            break;
        case 54:
            if (functions == 0) functions = at;
            function = w[2];
            opened = false;
            break;
        case 248:
            if (function == entry && !opened) opened = true, prologue = at + words;
            break;
        case 57:
        case 68:
        case 83:
            for (u32 i = 3; i < words; ++i) if (flats.contains(w[i])) return 0;
            break;
        case 61:
            if (flats.contains(w[3])) return 0;
            if (instance != 0 && w[3] == instance) {
                if (function != entry || w[1] != u32_type) return 0;
                instances.push_back(at);
            }
            break;
        case 65:
        case 66:
            if (flats.contains(w[3])) {
                const auto number = words == 6 ? numbers.find(w[5]) : numbers.end();
                if (number == numbers.end() || number->second >= 4096 || function != entry || !plain.contains(pointee[w[1]])) return 0;
                most = std::max(most, number->second);
                reads.push_back({at, number->second});
            }
            break;
        default: break;
        }
        at += words;
        if (opened && prologue == at && at < code.size() && (code[at] & 0xffff) == 59) prologue += code[at] >> 16;
    }
    if (model == ~0u || reads.empty() || u32_type == 0 || first_type == 0 || functions == 0 || prologue == 0 || first_memory == 0) return 0;
    if (model == 0 && (layer_out == 0 || instance == 0)) return 0;
    const u32 pitch = (most + 16) / 16 * 16;
    u32 next = code[3];
    out.clear();
    out.reserve(code.size() + reads.size() * 4 + 64);
    const auto put = [&](u32 op, std::initializer_list<u32> rest) {
        out.push_back(static_cast<u32>(rest.size() + 1) << 16 | op);
        out.insert(out.end(), rest);
    };
    size_t from = 0;
    const auto upto = [&](size_t at) {
        out.insert(out.end(), code.begin() + from, code.begin() + at);
        from = at;
    };
    const bool new_layer = model == 4 && layer_in == 0;
    if (new_layer) layer_in = next++;
    upto(kHeader);
    if (model == 4 && !layer_capable) put(17, {69});
    if (new_layer) { // one more in the entry point's list
        upto(entry_at);
        const u32 words = code[entry_at] >> 16;
        out.push_back((words + 1) << 16 | 15);
        out.insert(out.end(), code.begin() + entry_at + 1, code.begin() + entry_at + words);
        out.push_back(layer_in);
        from = entry_at + words;
        upto(first_type);
        put(71, {layer_in, 11, 9});
        put(71, {layer_in, 14});
    }
    upto(functions);
    if (new_layer) {
        if (input_pointer == 0) put(32, {input_pointer = next++, 1, u32_type});
        put(59, {input_pointer, layer_in, 1});
    }
    const u32 pitch_number = next++, thirty = next++, low_bits = next++;
    put(43, {u32_type, pitch_number, pitch});
    put(43, {u32_type, thirty, 30});
    put(43, {u32_type, low_bits, kBothEyes - 1});
    upto(prologue);
    u32 eye = next++, number = 0;
    if (model == 4) {
        put(61, {u32_type, eye, layer_in});
    } else {
        const u32 raw = next++, both = next++, low = next++;
        number = next++;
        put(61, {u32_type, raw, instance});
        put(194, {u32_type, both, raw, thirty});  // OpShiftRightLogical
        put(199, {u32_type, low, raw, low_bits}); // OpBitwiseAnd
        put(194, {u32_type, number, low, both});
        put(199, {u32_type, eye, low, both});
    }
    const u32 off = next++;
    put(132, {u32_type, off, eye, pitch_number}); // OpIMul
    size_t one = 0, two = 0;
    while (one < reads.size() || two < instances.size()) {
        if (two >= instances.size() || (one < reads.size() && reads[one].at < instances[two])) {
            const size_t at = reads[one++].at;
            upto(at);
            const u32 word = next++;
            put(128, {u32_type, word, code[at + 5], off}); // OpIAdd
            upto(at + 6);
            out.back() = word;
        } else {
            const size_t at = instances[two++];
            upto(at);
            put(83, {u32_type, code[at + 2], number}); // OpCopyObject
            from = at + (code[at] >> 16);
        }
    }
    upto(code.size());
    out[3] = next;
    return pitch;
}
static std::unordered_map<VkShaderModule, u32> g_eyes_modules; // under g_steps_mutex
void EyesNoteModule(VkShaderModule module, u32 words) {
    if (g_side == 0) return;
    std::unique_lock lock{g_steps_mutex};
    if (words != 0) g_eyes_modules[module] = words;
    else if (!g_eyes_modules.empty()) g_eyes_modules.erase(module);
}
u32 EyesWordsOf(VkShaderModule module) {
    if (g_side == 0 || !module) return 0;
    std::shared_lock lock{g_steps_mutex};
    const auto found = g_eyes_modules.find(module);
    return found == g_eyes_modules.end() ? 0 : found->second;
}

u32 GlassPatch(std::span<const u32> code, std::vector<u32>& out) {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_GLASS"); // 0: as before
        return FocusWanted() && !(env && env[0] == '0');
    }();
    constexpr u32 kHeader = 5;
    if (!wanted || g_side == 0 || code.size() <= kHeader || code[0] != 0x07230203) return ~0u;
    // The place is a * w, b * w with one w = 1 / c.
    std::vector<u32> made(code[3]); // value: where
    u32 f32_type = 0, u32_type = 0, bool_type = 0, pair_type = 0, pair_whole = 0, pointer = 0, block = 0, whole_zero = 0;
    size_t functions = 0;
    bool asks_sizes = false;
    std::array<u32, 4> index{};
    std::unordered_map<u32, std::vector<u32>> structs;
    std::unordered_map<u32, u32> points_to, binding_of;
    std::unordered_set<u32> ones, plain; // constants 1.0; types of plain pictures
    std::vector<std::pair<size_t, u32>> looks; // where, its picture
    u32 binding = ~0u;
    const auto word = [&](u32 value, u32 at) { return code[made[value] + at]; };
    const auto is = [&](u32 value, u32 op) { return value < made.size() && made[value] != 0 && (code[made[value]] & 0xffff) == op; };
    const auto factors = [&](u32 value) -> std::array<u32, 2> {
        if (is(value, 124)) value = word(value, 3); // OpBitcast
        if (is(value, 197)) { // OpBitwiseOr: its lowest bit was exchanged
            for (const u32 side : {word(value, 3), word(value, 4)}) {
                if (!is(side, 199)) continue; // OpBitwiseAnd
                for (u32 one : {word(side, 3), word(side, 4)}) {
                    if (is(one, 124)) one = word(one, 3);
                    if (is(one, 133)) return {word(one, 3), word(one, 4)};
                }
            }
        }
        if (is(value, 133)) return {word(value, 3), word(value, 4)};
        return {};
    };
    for (size_t at = kHeader; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at) return ~0u;
        const u32* const w = &code[at];
        switch (op) {
        case 15: if (w[1] != 4) return ~0u; break; // OpEntryPoint: Fragment
        case 17: asks_sizes |= w[1] == 50; break;  // OpCapability ImageQuery
        case 71: if (words == 4 && w[2] == 33) binding_of[w[1]] = w[3]; break;
        case 20: bool_type = w[1]; break;
        case 21: if (w[2] == 32 && w[3] == 0) u32_type = w[1]; break;
        case 22: if (w[2] == 32 && words == 3) f32_type = w[1]; break;
        case 23:
            if (w[2] == f32_type && w[3] == 2) pair_type = w[1];
            if (w[2] == u32_type && w[3] == 2) pair_whole = w[1];
            break;
        case 25: if (w[2] == f32_type && w[3] == 1 && w[4] != 1 && w[5] == 0 && w[6] == 0 && w[7] == 1) plain.insert(w[1]); break;
        case 30: structs[w[1]].assign(w + 2, w + words); break;
        case 32:
            if (w[2] == 9) {
                points_to[w[1]] = w[3];
                if (w[3] == f32_type) pointer = w[1];
            }
            break;
        case 43:
            if (words == 4 && w[1] == f32_type && w[3] == std::bit_cast<u32>(1.0f)) ones.insert(w[2]);
            if (words == 4 && w[1] == u32_type && w[3] < 4) index[w[3]] = w[2];
            break;
        case 59:
            if (w[3] == 9) {
                const auto& members = structs[points_to[w[1]]];
                if (members.size() == 11 && std::all_of(members.begin(), members.begin() + 4, [&](u32 one) { return one == f32_type; })) block = w[2];
            }
            break;
        case 54: if (functions == 0) functions = at; break;
        case 61: case 80: case 86: case 124: case 133: case 136: case 197: case 199:
            if (w[2] < made.size()) made[w[2]] = static_cast<u32>(at);
            break;
        case 87: { // OpImageSampleImplicitLod
            if (!is(w[4], 80) || (code[made[w[4]]] >> 16) != 5 || !is(w[3], 86)) break;
            const u32 picture = word(w[3], 3);
            if (!is(picture, 61) || !plain.contains(word(picture, 1))) break;
            const auto a = factors(word(w[4], 3)), b = factors(word(w[4], 4));
            const bool one_way = std::ranges::any_of(a, [&](u32 one) {
                return one != 0 && (one == b[0] || one == b[1]) && is(one, 136) && ones.contains(word(one, 3));
            });
            const auto bound = binding_of.find(word(picture, 3));
            if (!one_way || bound == binding_of.end() || (binding != ~0u && binding != bound->second)) break;
            binding = bound->second;
            looks.emplace_back(at, picture);
            break;
        }
        default: break;
        }
        at += words;
    }
    if (looks.empty() || block == 0 || functions == 0 || pair_type == 0 || u32_type == 0) return ~0u;
    u32 next = code[3];
    out.assign(code.begin(), code.begin() + kHeader);
    const auto put = [&](u32 op, std::initializer_list<u32> rest) {
        out.push_back(static_cast<u32>(rest.size() + 1) << 16 | op);
        out.insert(out.end(), rest);
    };
    if (!asks_sizes) put(17, {50});
    out.insert(out.end(), code.begin() + kHeader, code.begin() + functions);
    if (bool_type == 0) put(20, {bool_type = next++});
    if (pair_whole == 0) put(23, {pair_whole = next++, u32_type, 2});
    if (pointer == 0) put(32, {pointer = next++, 9, f32_type});
    for (u32 i = 0; i < 4; ++i) {
        if (index[i] == 0) put(43, {u32_type, index[i] = next++, i});
    }
    whole_zero = index[0];
    const u32 width = g_sharp + 2 * kGlassMargin, tall = width + kGlassMore;
    const u32 height = next++, side = next++, margin = next++;
    const std::array<u32, 2> per{next++, next++};
    put(43, {u32_type, height, tall});
    put(43, {f32_type, side, std::bit_cast<u32>(static_cast<float>(g_side))});
    put(43, {f32_type, margin, std::bit_cast<u32>(static_cast<float>(kGlassMargin))});
    put(43, {f32_type, per[0], std::bit_cast<u32>(1.0f / static_cast<float>(width))});
    put(43, {f32_type, per[1], std::bit_cast<u32>(1.0f / static_cast<float>(tall))});
    size_t from = functions;
    for (const auto& [at, picture] : looks) {
        out.insert(out.end(), code.begin() + from, code.begin() + at);
        from = at;
        const u32 size = next++, high = next++, own = next++;
        put(103, {pair_whole, size, picture, whole_zero}); // OpImageQuerySizeLod
        put(81, {u32_type, high, size, 1});
        put(170, {bool_type, own, high, height}); // OpIEqual
        std::array<u32, 2> place;
        for (u32 axis = 0; axis < 2; ++axis) {
            const u32 was = word(code[at + 4], 3 + axis);
            const u32 start_at = next++, start = next++, scale_at = next++, scale = next++;
            put(65, {pointer, start_at, block, index[axis]});
            put(61, {f32_type, start, start_at});
            put(65, {pointer, scale_at, block, index[axis + 2]});
            put(61, {f32_type, scale, scale_at});
            const u32 pixel = next++, off = next++, there = next++, inside = next++, part = next++;
            put(133, {f32_type, pixel, was, side});
            put(131, {f32_type, off, pixel, start});
            put(136, {f32_type, there, off, scale});
            put(129, {f32_type, inside, there, margin});
            put(133, {f32_type, part, inside, per[axis]});
            put(169, {f32_type, place[axis] = next++, own, part, was}); // OpSelect
        }
        const u32 both = next++, words = code[at] >> 16;
        put(80, {pair_type, both, place[0], place[1]});
        out.insert(out.end(), code.begin() + at, code.begin() + at + words);
        out[out.size() - words + 4] = both;
        from = at + words;
    }
    out.insert(out.end(), code.begin() + from, code.end());
    out[3] = next;
    return binding;
}

// FEAT-GT7-730: the interface is drawn onto the finished picture, behind the anti-aliasing, and looks once a pixel at pictures
// that have one size only. The wide view shows them several times smaller: lettering and icons were crumbs that flickered
// with every move of the head. Its shaders with a picture (ps e636f112: letters, b4d8eead: icons, f74903c8 and e21aace6:
// masks; known by what they look at) take 16 looks spread over the pixel instead, the wider the more of the picture's own
// pixels it covers. Up to 1.4 of them all 16 are the old look, and their mean is its value.
// How far it is to the next pixel is asked at the start: the look itself is behind tests that a neighbour may fail.
bool InterfacePatch(std::span<const u32> code, std::vector<u32>& out) {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_INTERFACE_AA"); // 0: as before
        return FocusWanted() && !(env && env[0] == '0');
    }();
    static const bool mirrors_wanted = [] { // GFX-GT7-799
        const char* const env = std::getenv("SHADGT_VR_MIRROR_AA"); // 0: as before
        return FocusWanted() && !(env && env[0] == '0');
    }();
    constexpr u32 kHeader = 5;
    if ((!wanted && !mirrors_wanted) || code.size() <= kHeader || code.size() > 16384 || code[0] != 0x07230203) return false;
    std::vector<u32> made(code[3]); // value of the main function: where, if it can be made earlier too
    std::unordered_set<u32> fixed, plain, deep; // values from before the functions; types of plain pictures, of layered or multisampled ones
    std::unordered_map<u32, u32> points_to, area; // pointer type: to; pointer or its type: storage class
    u32 entry = 0, function = 0, glsl = 0, f32_type = 0, u32_type = 0, pair_type = 0, pair_whole = 0, four_type = 0;
    u32 pictures = 0, depths = 0, looks = 0, others = 0;
    size_t functions = 0, early = 0, look = 0;
    bool asks_sizes = false, by_place = false, mirror = false;
    const auto is = [&](u32 value, u32 op) { return value < made.size() && made[value] != 0 && (code[made[value]] & 0xffff) == op; };
    for (size_t at = kHeader; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at) return false;
        const u32* const w = &code[at];
        switch (op) {
        case 11: if (words == 6 && std::memcmp(w + 2, "GLSL.std.450", 13) == 0) glsl = w[1]; break;
        case 15: // OpEntryPoint: Fragment
            if (w[1] != 4 || entry != 0) return false;
            entry = w[2];
            break;
        case 17: asks_sizes |= w[1] == 50; break; // OpCapability ImageQuery
        case 7: mirror |= words == 5 && w[2] == 0x34387830u && w[3] == 0x35656430u && w[4] == 0x3035u; break; // "0x840de550"
        case 71: by_place |= words == 4 && w[2] == 11 && w[3] == 15; break; // OpDecorate BuiltIn FragCoord
        case 21: if (w[2] == 32 && w[3] == 0) u32_type = w[1]; break;
        case 22: if (w[2] == 32 && words == 3) f32_type = w[1]; break;
        case 23:
            if (w[2] == f32_type && w[3] == 2) pair_type = w[1];
            if (w[2] == f32_type && w[3] == 4) four_type = w[1];
            if (w[2] == u32_type && w[3] == 2) pair_whole = w[1];
            break;
        case 25:
            if (w[2] == f32_type && w[3] == 1 && w[4] != 1 && w[7] == 1) (w[5] == 0 && w[6] == 0 ? plain : deep).insert(w[1]);
            break;
        case 32:
            area[w[1]] = w[2];
            points_to[w[1]] = w[3];
            break;
        case 43: fixed.insert(w[2]); break;
        case 54:
            if (functions == 0) functions = at;
            function = w[2];
            break;
        case 59: // OpVariable
            area[w[2]] = w[3];
            if (functions == 0) {
                fixed.insert(w[2]);
                pictures += plain.contains(points_to[w[1]]);
                depths += deep.contains(points_to[w[1]]);
            }
            break;
        case 246: case 247: case 249: case 250: case 251: // the end of a block
            if (function == entry && early == 0) early = at;
            break;
        case 65:
        case 66: area[w[2]] = area[w[1]]; [[fallthrough]];
        case 12: case 61: case 80: case 81: case 86: case 103: case 112: case 124: case 127: case 129: case 131: case 133: case 136:
            if (function == entry && w[2] < made.size()) made[w[2]] = static_cast<u32>(at);
            break;
        case 87: // OpImageSampleImplicitLod
            if (function == entry && w[1] == four_type && is(w[4], 80) && is(w[3], 86) && is(code[made[w[3]] + 3], 61) &&
                plain.contains(code[made[code[made[w[3]] + 3]] + 1])) {
                ++looks;
                look = at;
            } else {
                ++others;
            }
            break;
        case 88: case 89: case 90: case 91: case 92: case 93: case 94: case 95: case 96: case 97: case 98: ++others; break;
        default: break;
        }
        at += words;
    }
    // One picture to look at, and the scene's depth (an eye's layer of it, or multisampled) at the pixel's place.
    // Or the glass of the car's mirrors: 4 x 3 of its picture's pixels to one of the view's, so a lamp showed in one eye and not in the other.
    if (mirror ? !mirrors_wanted || looks != 1 || others != 0 || pictures != 1 || depths != 0
               : !wanted || !by_place || looks != 1 || others != 1 || pictures != 1 || depths != 1) return false;
    if (glsl == 0 || u32_type == 0 || pair_type == 0 || early == 0) return false;
    early = std::min(early, look);
    u32 next = code[3];
    // What the look needs, made a second time at the end of the first block; 0 if that can't be done.
    std::vector<u32> copied;
    std::unordered_map<u32, u32> copies;
    const std::function<u32(u32)> sooner = [&](u32 value) -> u32 {
        if (fixed.contains(value)) return value;
        if (const auto copy = copies.find(value); copy != copies.end()) return copy->second;
        const size_t at = value < made.size() ? made[value] : 0;
        if (at == 0 || copies.size() >= 256) return 0;
        if (at < early) return value;
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        std::vector<u32> one(code.begin() + at, code.begin() + at + words);
        u32 first = 3, last = words;
        if (op == 81) last = 4; // OpCompositeExtract
        if (op == 12) { // OpExtInst: FMin, FMax, FClamp, FMix, Fma
            if (one[3] != glsl || (one[4] != 37 && one[4] != 40 && one[4] != 43 && one[4] != 46 && one[4] != 50)) return 0;
            first = 5;
        }
        if (op == 61) { // OpLoad: only of what no shader writes
            const auto from = area.find(one[3]);
            if (words != 4 || from == area.end() || (from->second > 2 && from->second != 9)) return 0;
        }
        for (u32 i = first; i < last; ++i) {
            if ((one[i] = sooner(one[i])) == 0) return 0;
        }
        one[2] = next++;
        copied.insert(copied.end(), one.begin(), one.end());
        return copies[value] = one[2];
    };
    const u32 words = code[look] >> 16, both = code[look + 3], place = code[look + 4];
    const u32 picture = sooner(code[made[both] + 3]), both_soon = sooner(both), place_soon = sooner(place);
    if (picture == 0 || both_soon == 0 || place_soon == 0) return false;
    out.assign(code.begin(), code.begin() + kHeader);
    const auto put = [&](u32 op, std::initializer_list<u32> rest) {
        out.push_back(static_cast<u32>(rest.size() + 1) << 16 | op);
        out.insert(out.end(), rest);
    };
    if (!asks_sizes) put(17, {50});
    out.insert(out.end(), code.begin() + kHeader, code.begin() + functions);
    if (pair_whole == 0) put(23, {pair_whole = next++, u32_type, 2});
    const u32 whole_zero = next++, zero = next++, one = next++, share = next++;
    put(43, {u32_type, whole_zero, 0});
    put(43, {f32_type, zero, std::bit_cast<u32>(0.0f)});
    put(43, {f32_type, one, std::bit_cast<u32>(1.0f)});
    put(43, {f32_type, share, std::bit_cast<u32>(1.0f / 16.0f)});
    std::array<u32, 16> offs, sum;
    for (u32 i = 0; i < 16; ++i) {
        put(43, {f32_type, offs[i] = next++, std::bit_cast<u32>((static_cast<float>(i) + 0.5f) / 16.0f - 0.5f)});
    }
    out.insert(out.end(), code.begin() + functions, code.begin() + early);
    out.insert(out.end(), copied.begin(), copied.end());
    // The step along each side of the pixel, in the picture's own pixels of the level it is read at (4^level: a picture with
    // smaller levels is smoothed by them already). Of its length the looks cover 1 - 2 / length^2.
    const u32 whole_size = next++, size = next++, levels = next++, level = next++, twice = next++, power = next++, least = next++;
    put(103, {pair_whole, whole_size, picture, whole_zero}); // OpImageQuerySizeLod
    put(112, {pair_type, size, whole_size});                 // OpConvertUToF
    put(105, {pair_type, levels, both_soon, place_soon});    // OpImageQueryLod
    put(81, {f32_type, level, levels, 0});
    put(129, {f32_type, twice, level, level});
    put(12, {f32_type, power, glsl, 29, twice}); // Exp2
    put(129, {f32_type, least, power, power});
    std::array<u32, 2> steps;
    for (u32 axis = 0; axis < 2; ++axis) {
        const u32 raw = next++, texels = next++, square = next++, length = next++, part = next++, rest = next++, spread = next++;
        put(207 + axis, {pair_type, raw, place_soon}); // OpDPdx, OpDPdy
        put(133, {pair_type, texels, raw, size});
        put(148, {f32_type, square, texels, texels});    // OpDot
        put(12, {f32_type, length, glsl, 40, square, one}); // FMax
        put(136, {f32_type, part, least, length});
        put(131, {f32_type, rest, one, part});
        put(12, {f32_type, spread, glsl, 43, rest, zero, one}); // FClamp
        put(142, {pair_type, steps[axis] = next++, raw, spread}); // OpVectorTimesScalar
    }
    out.insert(out.end(), code.begin() + early, code.begin() + look);
    // A turned grid: 16 different places across and 16 down.
    for (u32 i = 0; i < 16; ++i) {
        const u32 x = next++, y = next++, down = next++, at = next++;
        put(142, {pair_type, x, steps[0], offs[i]});
        put(142, {pair_type, y, steps[1], offs[i % 4 * 4 + i / 4]});
        put(129, {pair_type, down, place, y});
        put(129, {pair_type, at, down, x});
        out.insert(out.end(), code.begin() + look, code.begin() + look + words);
        out[out.size() - words + 2] = sum[i] = next++;
        out[out.size() - words + 4] = at;
    }
    for (u32 left = 16; left > 1; left /= 2) { // in pairs: 16 of one value add up without rounding
        for (u32 i = 0; i < left / 2; ++i) {
            const u32 more = next++;
            put(129, {four_type, more, sum[2 * i], sum[2 * i + 1]});
            sum[i] = more;
        }
    }
    put(142, {four_type, code[look + 2], sum[0], share});
    out.insert(out.end(), code.begin() + look + words, code.end());
    out[3] = next;
    return true;
}

bool FocusWanted() {
    static const bool wanted = [] {
#ifdef RYGT_VR_DEV
        if (std::getenv("SHADGT_VR_FOCUS_TEST")) return true;
#endif
        const char* const env = std::getenv("SHADGT_VR_FOCUS");
        return env && env[0] == '1';
    }();
    return wanted;
}

bool FocusPushes(u64 fragment_hash) {
    return FocusWanted() && std::ranges::any_of(kSteps, [&](const auto& step) { return step.first == fragment_hash; });
}

bool FocusReady() {
    return g_side != 0 && (g_sharp == g_side || g_apart);
}

u32 FocusSide() {
    return g_sharp;
}

void StarsNext(const StarBox& seen) {
    t_next_stars = seen;
}

StarCounts TakeStarCounts() {
    return {.asked = g_star_draws.exchange(0), .left_out = g_stars_left_out.exchange(0)};
}

void FocusAim(float x, float y, float zoom_x, float zoom_y, float jitter_x, float jitter_y, float dense) {
    ++g_flips;
    g_aim.dense = dense;
    g_aim.jitter_x = jitter_x, g_aim.jitter_y = jitter_y;
    if (!g_fixed_zoom) g_aim.zoom_x = std::max(zoom_x, 1.0f), g_aim.zoom_y = std::max(zoom_y, 1.0f);
    // No further than the wide view's edges.
    const float half_x = 0.5f / g_aim.zoom_x, half_y = 0.5f / g_aim.zoom_y;
    g_aim.x = std::clamp(x, half_x, 1.0f - half_x);
    g_aim.y = std::clamp(y, half_y, 1.0f - half_y);
}

bool FocusPicture(VkCommandBuffer cmd, VkImage wide, FocusShown& shown) {
    if (!g_on || !g_steps_on) return false;
    // Until the steps' constants are seen, and not those of the race before: 24 slots are up to 12 pictures (GFX-GT7-437).
    const bool known = [] {
        std::scoped_lock lock{g_constants_mutex};
        return !g_constants.seen[size_t(Step::Smooth)].empty() && !g_constants.seen[size_t(Step::Final)].empty();
    }();
    if (!known || g_flips - g_since < 24) return false;
    std::scoped_lock lock{g_images_mutex};
    const auto source = g_images.find(wide);
    if (source == g_images.end() || source->second.twin.flip != g_flips ||
        source->second.info.format != VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
        return false;
    }
    Twin& twin = source->second.twin;
    if (!twin.whole) {
        const VkImageViewCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                         .image = twin.image,
                                         .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                         .format = source->second.info.format,
                                         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2}};
        if (Real.vkCreateImageView(g_device, &info, nullptr, &twin.whole) != VK_SUCCESS) return false;
    }
    Barrier(cmd, nullptr);
    shown = {twin.image, twin.whole, g_sharp, twin.aim.x, twin.aim.y, twin.aim.zoom_x, twin.aim.zoom_y,
             twin.aim.dense};
    return true;
}

void FocusFlip(bool eyes) {
    if (g_side == 0) return;
    ++g_presents;
    bool on = eyes, steps = true;
#ifdef RYGT_VR_DEV
    static const bool told = std::getenv("SHADGT_VR_FOCUS_TEST") != nullptr;
    if (told) {
        on = g_word("twin");
        steps = g_word("steps");
    }
    const bool log = g_word("twinlog");
    static bool logged = false;
    g_log = log && !logged; // one frame
    logged = log;
    g_compute = g_word("twincs");
    static bool told_trail = false; // word "trail"
    if (const bool asked = g_word("trail"); asked != told_trail && (told_trail = asked)) CardTrail::Report("asked");
    CountFrame(g_word("passcount"));
    MeasureFrame(g_word("passstats"), g_word("passavg"));
    { // DIAG-GT7-805: pictures that came late, by the clock [made] uses
        const u64 now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        static u64 before = now;
        if (now - before > 60) std::fprintf(stderr, "[late] at %llu: a picture after %llu ms\n", static_cast<unsigned long long>(now), static_cast<unsigned long long>(now - before));
        before = now;
    }
#endif
    if (on && !g_on) g_since = g_flips.load();
    g_on = on;
    g_steps_on = (g_sharp == g_side || g_apart) && steps;
#ifdef RYGT_VR_DEV
    std::scoped_lock lock{g_shots_mutex};
    static bool shot = false;
    const bool wanted = g_word("twinshot") || g_word("taashot") || g_word("mirrorshot");
    if (wanted && !shot && g_word("mirrorshot")) {
        g_mirror_shots = 200;
        g_shot_wait = 60;
    } else if (wanted && !shot) {
        g_shot_left = 40;
        g_shot_wait = 60;
    } else if (g_shot_wait > 0) {
        if (g_shot_wait <= 57) g_shot_left = 0; // three flips: the recorder's frame ends elsewhere
        if (g_shot_wait == 54) g_mirror_shots = 0;
        if (--g_shot_wait == 0) {
            for (Shot& one : g_shots) {
                vmaInvalidateAllocation(g_allocator, one.memory, 0, VK_WHOLE_SIZE);
                const std::string path = std::string{std::getenv("SHADGT_VR_TEST")} + ".twin-" + one.name + ".bin";
                if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
                    const u32 head[2]{one.side, static_cast<u32>(one.format)};
                    std::fwrite(head, sizeof(head), 1, file);
                    std::fwrite(one.data, u64{one.side} * (one.name.starts_with("mirror") ? mirror_height * 2 : one.side) * (one.format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4),
                                1, file);
                    std::fclose(file);
                }
                vmaDestroyBuffer(g_allocator, one.buffer, one.memory);
            }
            std::fprintf(stderr, "[vr] %zu twin pictures written\n", g_shots.size());
            g_shots.clear();
        }
    }
    shot = wanted;
#endif
}

void FocusStart(VmaAllocator allocator, VkDevice device, u32 side, bool (*word)(const char*)) {
    if (side == 0 || !FocusWanted()) return;
    auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    Real = d;
    g_word = word;
    g_allocator = allocator;
    g_device = device;
    g_sharp = side;
    if (const char* const sharp = std::getenv("SHADGT_VR_SHARP_PIXELS"); sharp && std::atoi(sharp) > 0) {
        g_sharp = static_cast<u32>(std::clamp(std::atoi(sharp), 960, 4096)) & ~15u;
        g_apart = true;
    }
    g_aim.zoom_x = g_aim.zoom_y = std::max(6496.0f / static_cast<float>(g_sharp), 1.0f); // until FocusAim
#ifdef RYGT_VR_DEV
    if (const char* const sharp = std::getenv("SHADGT_VR_FOCUS_PIXELS")) g_sharp = static_cast<u32>(std::atoi(sharp));
    if (const char* const zoom = std::getenv("SHADGT_VR_FOCUS_ZOOM")) {
        g_fixed_zoom = true;
        g_aim.zoom_x = g_aim.zoom_y = static_cast<float>(std::atof(zoom));
    }
#endif
    g_side = side;
    d.vkBeginCommandBuffer = BeginCommandBuffer;
    d.vkCmdSetViewportWithCount = SetViewports;
    d.vkCmdSetScissorWithCount = SetScissors;
    d.vkCmdBindPipeline = BindPipeline;
    d.vkCmdBindDescriptorSets = BindSets;
    if (d.vkCmdPushDescriptorSetKHR) d.vkCmdPushDescriptorSetKHR = PushSet;
    d.vkCmdPushConstants = PushConstants;
    d.vkCmdBindVertexBuffers = VertexBuffers;
    d.vkCmdBindVertexBuffers2 = VertexBuffers2;
    if (d.vkCmdSetVertexInputEXT) d.vkCmdSetVertexInputEXT = VertexInput;
    d.vkCmdSetBlendConstants = BlendConstants;
    if (d.vkCmdSetColorBlendEnableEXT)
        d.vkCmdSetColorBlendEnableEXT = PerTarget<&Table::vkCmdSetColorBlendEnableEXT, VkBool32, 11>;
    if (d.vkCmdSetColorBlendEquationEXT)
        d.vkCmdSetColorBlendEquationEXT =
            PerTarget<&Table::vkCmdSetColorBlendEquationEXT, VkColorBlendEquationEXT, 12>;
    if (d.vkCmdSetColorWriteMaskEXT)
        d.vkCmdSetColorWriteMaskEXT = PerTarget<&Table::vkCmdSetColorWriteMaskEXT, VkColorComponentFlags, 13>;
    if (d.vkCmdSetSampleMaskEXT) d.vkCmdSetSampleMaskEXT = SampleMask;
    if (d.vkCmdSetSampleLocationsEXT) d.vkCmdSetSampleLocationsEXT = SampleLocations;
    Simple<&Table::vkCmdBindIndexBuffer>();
    Simple<&Table::vkCmdSetStencilWriteMask>(true);
    Simple<&Table::vkCmdSetStencilReference>(true);
    Simple<&Table::vkCmdSetStencilCompareMask>(true);
    Simple<&Table::vkCmdSetStencilOp>(true);
    Simple<&Table::vkCmdSetStencilTestEnable>();
    Simple<&Table::vkCmdSetRasterizerDiscardEnable>();
    Simple<&Table::vkCmdSetPrimitiveRestartEnable>();
    Simple<&Table::vkCmdSetLineWidth>();
    Simple<&Table::vkCmdSetFrontFace>();
    Simple<&Table::vkCmdSetDepthWriteEnable>();
    Simple<&Table::vkCmdSetDepthTestEnable>();
    Simple<&Table::vkCmdSetDepthCompareOp>();
    Simple<&Table::vkCmdSetDepthBoundsTestEnable>();
    Simple<&Table::vkCmdSetDepthBounds>();
    Simple<&Table::vkCmdSetDepthBiasEnable>();
    Simple<&Table::vkCmdSetDepthBias>();
    Simple<&Table::vkCmdSetCullMode>();
    Simple<&Table::vkCmdSetPrimitiveTopology>();
    Simple<&Table::vkCmdSetAttachmentFeedbackLoopEnableEXT>();
    Simple<&Table::vkCmdSetTessellationDomainOriginEXT>();
    Simple<&Table::vkCmdSetRasterizationSamplesEXT>();
    Simple<&Table::vkCmdSetProvokingVertexModeEXT>();
    Simple<&Table::vkCmdSetPolygonModeEXT>();
    Simple<&Table::vkCmdSetPatchControlPointsEXT>();
    Simple<&Table::vkCmdSetLogicOpEnableEXT>();
    Simple<&Table::vkCmdSetLogicOpEXT>();
    Simple<&Table::vkCmdSetDepthClipNegativeOneToOneEXT>();
    Simple<&Table::vkCmdSetDepthClipEnableEXT>();
    Simple<&Table::vkCmdSetDepthClampEnableEXT>();
    Simple<&Table::vkCmdSetCoverageReductionModeNV>();
    Simple<&Table::vkCmdSetCoverageModulationModeNV>();
    Simple<&Table::vkCmdSetAlphaToCoverageEnableEXT>();
    Drawing<&Table::vkCmdDraw>();
    Drawing<&Table::vkCmdDrawIndexed>();
    Drawing<&Table::vkCmdDrawIndirect>();
    Drawing<&Table::vkCmdDrawIndexedIndirect>();
    Drawing<&Table::vkCmdDrawIndirectCount>();
    Drawing<&Table::vkCmdDrawIndexedIndirectCount>();
    d.vkCmdBeginRendering = BeginRendering;
    d.vkCmdEndRendering = EndRendering;
    if (d.vkCmdBeginConditionalRenderingEXT && d.vkCmdEndConditionalRenderingEXT) {
        d.vkCmdBeginConditionalRenderingEXT = BeginCondition;
        d.vkCmdEndConditionalRenderingEXT = EndCondition;
    }
    d.vkCmdClearDepthStencilImage = ClearDepth;
    d.vkCmdClearColorImage = ClearColor;
    CardTrail::Start(allocator, device);
#ifndef RYGT_VR_DEV
    if (CardTrail::On())
#endif
    {
        d.vkCmdDispatch = Dispatch;
        d.vkCmdDispatchIndirect = DispatchIndirect;
    }
    d.vkCreateImageView = CreateView;
#ifdef RYGT_VR_DEV
    d.vkCmdCopyImage = CopyImage;
    d.vkCmdBlitImage = BlitImage;
    d.vkCmdCopyImageToBuffer = ImageToBuffer;
    d.vkCmdCopyBufferToImage = BufferToImage;
    d.vkUpdateDescriptorSets = UpdateSets;
    d.vkEndCommandBuffer = EndCommandBuffer;
#endif
    std::fprintf(stderr, "[vr] sharp view ready: %u wide, %u sharp\n", side, g_sharp);
}

} // namespace Vulkan::RytyVr

#endif
