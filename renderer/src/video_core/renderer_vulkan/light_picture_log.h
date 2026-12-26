// SPDX-License-Identifier: GPL-2.0-or-later
// DIAG-GT7-335 (test build, not for upstream): GT7's light pictures (small square pictures of six or
// more layers): when a shader first reads one, and when the renderer lets one go that the card had
// drawn. A picture that is let go and then read again from game memory is a black light probe.
#pragma once

#include <algorithm>
#include <array>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "video_core/renderer_vulkan/vk_rasterizer_native_internal.h"

namespace Vulkan::LightPictureLog {

struct Dropped {
    VAddr begin, end;
    u64 frame;
};
inline std::mutex g_mutex;
inline std::unordered_map<VAddr, u64> g_said; ///< by address: the frame of the last line
inline std::vector<Dropped> g_dropped;
inline u32 g_lines = 0;
constexpr u32 MostLines = 3000;

inline bool Is(const Native::ImageEntry& e) {
    return Common::IsGt7() && !e.info.props.is_depth && e.info.resources.layers >= 6 &&
           e.info.size.width == e.info.size.height && e.info.size.width >= 8 && e.info.size.width <= 512;
}

/// Whether game memory holds only zeros there, by up to 256 looks of 64 bytes (2: not readable).
inline int Zero(VAddr at, u64 size) {
    const u64 step = std::max<u64>(size / 256, 64) & ~u64{63};
    for (u64 offset = 0; offset + 64 <= size; offset += step) {
        std::array<u64, 8> bytes{};
        if (!Core::RytyMemory::GuardedCopy(bytes.data(), reinterpret_cast<const void*>(at + offset), 64)) return 2;
        if (std::ranges::any_of(bytes, [](u64 v) { return v != 0; })) return 0;
    }
    return 1;
}

inline void Say(const char* what, const Native::ImageEntry& e, u64 frame, u64 program, const char* note) {
    const auto& i = e.info;
    std::fprintf(stderr,
                 "[light] frame %llu %s %s %llx+%llx %ux%u mips %u layers %u format %u; program %llx; made %llu, "
                 "last used %llu, written %llu, uploads %u, hash %d, kept %d, foreign %d, game memory zero %d%s\n",
                 (unsigned long long)frame, what, e.from_cpu ? "texture" : "target", (unsigned long long)i.guest_address,
                 (unsigned long long)i.guest_size, u32(i.size.width), u32(i.size.height), u32(i.resources.levels),
                 u32(i.resources.layers), u32(i.pixel_format), (unsigned long long)program, (unsigned long long)e.made_frame,
                 (unsigned long long)e.last_use.load(), (unsigned long long)e.write_version.load(), e.total_uploads.load(),
                 int(e.content_hash != 0), int(e.kept.load()),
                 int(e.foreign_clock.load() > e.write_version.load()), Zero(i.guest_address, i.guest_size), note);
}

inline void Read(const Native::ImageEntry& e, u64 frame, u64 program) {
    if (!Is(e)) return;
    std::scoped_lock lock{g_mutex};
    if (g_lines >= MostLines) return;
    const VAddr begin = e.info.guest_address, end = begin + std::max<u64>(e.info.guest_size, 1);
    const auto lost = std::ranges::find_if(g_dropped, [&](const Dropped& d) { return begin < d.end && d.begin < end; });
    const bool after_drop = lost != g_dropped.end();
    const auto said = g_said.find(begin);
    if (!after_drop && said != g_said.end() && frame < said->second + 1200) return;
    g_said[begin] = frame;
    ++g_lines;
    Say("read", e, frame, program, after_drop ? "; READ AFTER IT WAS LET GO" : "");
    if (after_drop) g_dropped.erase(lost);
}

inline void Drop(const Native::ImageEntry& e, u64 frame) {
    if (e.from_cpu || !Is(e)) return;
    std::scoped_lock lock{g_mutex};
    if (g_lines >= MostLines) return;
    ++g_lines;
    Say("LET GO", e, frame, 0, e.reused.load() ? "; replaced" : "");
    if (g_dropped.size() >= 256) g_dropped.erase(g_dropped.begin());
    g_dropped.push_back({e.info.guest_address, e.info.guest_address + std::max<u64>(e.info.guest_size, 1), frame});
}

} // namespace Vulkan::LightPictureLog
