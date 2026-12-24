// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#ifdef RYGT_VR_DEV

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <span>
#include <vector>

#include "ryty_gpu/ryty_vr_events.h"
#include "video_core/renderer_vulkan/vk_instance.h"

/// DIAG-GT7-782 (SHADGT_VR_PROBE=1, development builds): every vertex and tessellation evaluation shader writes the
/// vertices it puts at an impossible place (w 0, not a number, further than 1e6, or x and y both 0) into a buffer the CPU
/// reads. Where a picture had a wrong surface the word flash then says which shader drew it.
namespace Vulkan::RytyVr::Probe {
struct Entry {
    std::uint32_t shader, vertex, instance;
    float x, y, z, w;
    std::uint32_t at;
};
static_assert(sizeof(Entry) == 32);
constexpr std::uint32_t kEntries = 1u << 14, kHead = 64;
inline std::atomic<std::uint64_t> g_address{0};
inline volatile std::uint32_t* g_words = nullptr;

inline bool Wanted() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_PROBE");
        return env && env[0] == '1';
    }();
    return on;
}

inline std::uint64_t Init(const Instance& instance) {
    static const std::uint64_t address = [&]() -> std::uint64_t {
        if (!Wanted()) return 0;
        const vk::Device device = instance.GetDevice();
        constexpr std::uint64_t size = kHead + kEntries * sizeof(Entry);
        const auto [buffer_result, buffer] = device.createBuffer(vk::BufferCreateInfo{
            .size = size, .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress});
        if (buffer_result != vk::Result::eSuccess) return 0;
        const auto requirements = device.getBufferMemoryRequirements(buffer);
        const auto properties = instance.GetPhysicalDevice().getMemoryProperties();
        constexpr auto wanted = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
        std::uint32_t type = ~0u;
        for (std::uint32_t i = 0; i < properties.memoryTypeCount && type == ~0u; ++i) {
            if (((requirements.memoryTypeBits >> i) & 1) && (properties.memoryTypes[i].propertyFlags & wanted) == wanted) type = i;
        }
        if (type == ~0u) return 0;
        const vk::MemoryAllocateFlagsInfo flags{.flags = vk::MemoryAllocateFlagBits::eDeviceAddress};
        const auto [memory_result, memory] = device.allocateMemory(
            vk::MemoryAllocateInfo{.pNext = &flags, .allocationSize = requirements.size, .memoryTypeIndex = type});
        if (memory_result != vk::Result::eSuccess || device.bindBufferMemory(buffer, memory, 0) != vk::Result::eSuccess) return 0;
        const auto [map_result, mapped] = device.mapMemory(memory, 0, size);
        if (map_result != vk::Result::eSuccess) return 0;
        std::memset(mapped, 0, size);
        g_words = static_cast<volatile std::uint32_t*>(mapped);
        const std::uint64_t at = device.getBufferAddress(vk::BufferDeviceAddressInfo{.buffer = buffer});
        std::fprintf(stderr, "[probe] at %llx\n", (unsigned long long)at);
        g_address.store(at);
        return at;
    }();
    return address;
}

inline bool Patch(std::span<const std::uint32_t> code, std::vector<std::uint32_t>& out) {
    using u32 = std::uint32_t;
    const std::uint64_t address = g_address.load(std::memory_order_relaxed);
    constexpr std::size_t kHeader = 5;
    if (address == 0 || code.size() <= kHeader || code[0] != 0x07230203) return false;
    u32 entry = 0, model = ~0u, position = 0, block = 0, block_member = 0, block_variable = 0, vertex = 0, instance = 0;
    u32 bool_type = 0, u32_type = 0, u64_type = 0, f32_type = 0, four = 0, output_four = 0, physical = 0;
    std::size_t capability_end = 0, model_at = 0, functions = 0;
    bool has_int64 = false, has_physical = false;
    std::map<u32, u32> pointee, variable_type;
    std::vector<std::size_t> returns;
    u32 function = 0, shader = 0;
    for (std::size_t at = kHeader; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || words > code.size() - at) return false;
        const u32* const w = &code[at];
        if (op != 17 && capability_end == 0) capability_end = at;
        switch (op) {
        case 17: has_int64 |= w[1] == 11; has_physical |= w[1] == 5347; break;
        case 14: model_at = at; break;
        case 7: // OpString: the emitter writes the program's number there
            if (const char* const text = reinterpret_cast<const char*>(w + 2); words >= 4 && text[0] == '0' && text[1] == 'x') shader = u32(std::strtoull(text, nullptr, 16));
            break;
        case 15:
            if (model != ~0u) return false;
            model = w[1], entry = w[2];
            if (model != 0 && model != 2) return false;
            break;
        case 71:
            if (words == 4 && w[2] == 11) {
                if (w[3] == 0) position = w[1];
                if (w[3] == 42) vertex = w[1];
                if (w[3] == 43) instance = w[1];
            }
            break;
        case 72: if (words == 5 && w[3] == 11 && w[4] == 0) block = w[1], block_member = w[2]; break;
        case 20: bool_type = w[1]; break;
        case 21: if (w[3] == 0) (w[2] == 32 ? u32_type : w[2] == 64 ? u64_type : function) = w[1]; break;
        case 22: if (w[2] == 32 && words == 3) f32_type = w[1]; break;
        case 23: if (w[2] == f32_type && w[3] == 4) four = w[1]; break;
        case 32:
            pointee[w[1]] = w[3];
            if (w[2] == 3 && w[3] == four && four != 0) output_four = w[1];
            if (w[2] == 5349 && w[3] == u32_type && u32_type != 0) physical = w[1];
            break;
        case 59: variable_type[w[2]] = w[1]; if (w[3] == 3 && block != 0 && pointee[w[1]] == block) block_variable = w[2]; break;
        case 54: if (functions == 0) functions = at; function = w[2]; break;
        case 253: if (function == entry) returns.push_back(at); break;
        default: break;
        }
        at += words;
    }
    // These put millions of vertices there in every picture (lettering, by their numbers).
    for (const u32 usual : {0xe6ecd7cfu, 0x776103f2u, 0xbe4254f7u, 0x72d3a762u}) if (shader == usual) return false;
    if (shader == 0 || model == ~0u || returns.empty() || functions == 0 || model_at == 0 || !u32_type || !f32_type || !four || !bool_type) return false;
    if (position == 0 && (block_variable == 0 || output_four == 0)) return false;
    if (position != 0 && pointee[variable_type[position]] != four) return false;
    const auto whole = [&](u32 v) { return v != 0 && variable_type.contains(v) && pointee[variable_type[v]] == u32_type ? v : 0; };
    vertex = whole(vertex), instance = whole(instance);
    u32 next = code[3];
    out.clear();
    out.reserve(code.size() + 160 + returns.size() * 200);
    const auto put = [&](u32 op, std::initializer_list<u32> rest) {
        out.push_back(u32(rest.size() + 1) << 16 | op);
        out.insert(out.end(), rest);
    };
    std::size_t from = 0;
    const auto upto = [&](std::size_t at) { out.insert(out.end(), code.begin() + from, code.begin() + at); from = at; };
    upto(capability_end);
    if (!has_int64) put(17, {11});
    if (!has_physical) {
        put(17, {5347});
        static constexpr char name[36] = "SPV_KHR_physical_storage_buffer";
        out.push_back(9u << 16 | 10);
        for (u32 i = 0; i < 8; ++i) { u32 v; std::memcpy(&v, name + i * 4, 4); out.push_back(v); }
    }
    upto(model_at);
    put(14, {5348, code[model_at + 2]});
    from = model_at + 3;
    upto(functions);
    if (!u64_type) put(21, {u64_type = next++, 64, 0});
    if (!physical) put(32, {physical = next++, 5349, u32_type});
    const auto number = [&](u32 v) { const u32 id = next++; put(43, {u32_type, id, v}); return id; };
    const auto real = [&](float v) { const u32 id = next++; put(43, {f32_type, id, std::bit_cast<u32>(v)}); return id; };
    const auto wide = [&](std::uint64_t v) { const u32 id = next++; put(43, {u64_type, id, u32(v), u32(v >> 32)}); return id; };
    const u32 zero = number(0), one = number(1), mask = number(kEntries - 1), name = number(shader), member = number(block_member);
    const u32 f_zero = real(0), far_out = real(1e6f), far_less = real(-1e6f);
    const u32 counter = wide(address), base = wide(address + kHead), stride = wide(sizeof(Entry));
    u32 steps[8];
    for (u32 i = 0; i < 8; ++i) steps[i] = wide(i * 4);
    for (const std::size_t at : returns) {
        upto(at);
        u32 place = position;
        if (place == 0) { place = next++; put(65, {output_four, place, block_variable, member}); }
        const u32 whole_place = next++;
        put(61, {four, whole_place, place});
        u32 part[4], bits[4];
        for (u32 i = 0; i < 4; ++i) { part[i] = next++; put(81, {f32_type, part[i], whole_place, i}); }
        u32 bad = 0;
        const auto either = [&](u32 test) { if (!bad) { bad = test; return; } const u32 id = next++; put(166, {bool_type, id, bad, test}); bad = id; };
        const auto ask = [&](u32 op, u32 a, u32 b) { const u32 id = next++; put(op, {bool_type, id, a, b}); return id; };
        either(ask(180, part[3], f_zero));
        for (const u32 i : {0u, 1u, 3u}) {
            either(ask(183, part[i], part[i])); // not a number
            either(ask(186, part[i], far_out));
            either(ask(184, part[i], far_less));
        }
        const u32 x0 = ask(180, part[0], f_zero), y0 = ask(180, part[1], f_zero), both = next++;
        put(167, {bool_type, both, x0, y0});
        either(both);
        const u32 yes = next++, after = next++;
        put(247, {after, 0});
        put(250, {bad, yes, after});
        put(248, {yes});
        const u32 pointer = next++, index = next++, slot = next++, slot_wide = next++, offset = next++, row = next++;
        put(120, {physical, pointer, counter});
        put(234, {u32_type, index, pointer, one, zero, one});
        put(199, {u32_type, slot, index, mask});
        put(113, {u64_type, slot_wide, slot});
        put(132, {u64_type, offset, slot_wide, stride});
        put(128, {u64_type, row, base, offset});
        for (u32 i = 0; i < 4; ++i) { bits[i] = next++; put(124, {u32_type, bits[i], part[i]}); }
        const auto input = [&](u32 v) { if (!v) return zero; const u32 id = next++; put(61, {u32_type, id, v}); return id; };
        const u32 values[8]{name, input(vertex), input(instance), bits[0], bits[1], bits[2], bits[3], index};
        for (u32 i = 0; i < 8; ++i) {
            const u32 cell = next++, to = next++;
            put(128, {u64_type, cell, row, steps[i]});
            put(120, {physical, to, cell});
            put(62, {to, values[i], 2, 4});
        }
        put(249, {after});
        put(248, {after});
    }
    upto(code.size());
    out[3] = next;
    return true;
}

/// DIAG-GT7-784: what the draws of the shaders found so far read: the memory behind a wrong surface.
struct Read {
    std::int64_t at;
    std::uint64_t base, size, home; ///< home: 1 the per-frame copy, 0 neither that nor a region, else the region's start
    std::uint32_t shader, stride;
    std::uint16_t slot;
    char kind; ///< v: a vertex buffer, b: a shader's buffer
};
inline std::array<Read, 1u << 17> g_reads{};
inline std::uint32_t g_read = 0;
inline bool Follows(std::uint64_t shader) {
    if (!g_words) return false;
    for (const std::uint32_t one : {0xbb4d7c31u, 0xd34078bfu}) if (std::uint32_t(shader) == one) return true;
    return false;
}
inline void NoteRead(std::uint64_t shader, char kind, std::uint32_t slot, std::uint64_t base, std::uint64_t size, std::uint32_t stride, std::uint64_t home) {
    g_reads[g_read++ % g_reads.size()] = {Events::Now(), base, size, home, std::uint32_t(shader), stride, std::uint16_t(slot), kind};
}
/// The largest and the lately changed ones: by slot, how many ranges, sizes, homes.
inline void PrintReads(std::FILE* out, int ms) {
    struct Sum { std::uint32_t n = 0; std::uint64_t least = ~0ull, most = 0; std::map<std::uint64_t, std::uint32_t> homes; std::map<std::uint64_t, std::pair<std::uint64_t, std::uint32_t>> bases; };
    std::map<std::array<std::uint32_t, 4>, Sum> by;
    const std::int64_t now = Events::Now();
    for (std::uint32_t i = 0; i < g_reads.size() - 1024; ++i) {
        const Read e = g_reads[(g_read - 1 - i) % g_reads.size()];
        if (e.at == 0 || now - e.at > ms * std::int64_t{1000}) break;
        Sum& s = by[{e.shader, std::uint32_t(e.kind), e.slot, e.stride}];
        ++s.n, s.least = std::min(s.least, e.size), s.most = std::max(s.most, e.size);
        ++s.homes[e.home];
        auto& b = s.bases[e.base];
        b.first = std::max(b.first, e.size), ++b.second;
    }
    for (const auto& [key, s] : by) {
        std::fprintf(out, "[reads] %08x %c%u stride %u: %u draws, %llx to %llx bytes, %zu ranges; homes", key[0], char(key[1]), key[2], key[3], s.n, (unsigned long long)s.least, (unsigned long long)s.most, s.bases.size());
        std::uint32_t shown = 0;
        for (const auto& [home, n] : s.homes) if (shown++ < 6) std::fprintf(out, " %llx:%u", (unsigned long long)home, n);
        std::fprintf(out, "; ranges");
        shown = 0;
        for (const auto& [base, b] : s.bases) if (shown++ < 6) std::fprintf(out, " %llx+%llx:%u", (unsigned long long)base, (unsigned long long)b.first, b.second);
        std::fprintf(out, "\n");
    }
}

/// One picture on: remembers where the log stood. Print: what the last `pictures` left in it, by shader.
inline std::uint32_t g_marks[16]{}, g_mark = 0;
inline void Step() { if (g_words) g_marks[++g_mark % 16] = g_words[0]; }
inline void Print(std::FILE* out, const char* title, std::uint32_t pictures) {
    if (!g_words) return;
    const std::uint32_t to = g_words[0], from = g_marks[(g_mark - std::min(pictures, 15u)) % 16];
    struct Sum { std::uint32_t n = 0; Entry shown[3]{}; };
    std::map<std::uint32_t, Sum> by;
    const auto* const rows = reinterpret_cast<volatile Entry*>(const_cast<std::uint32_t*>(g_words) + kHead / 4);
    for (std::uint32_t at = to - from > kEntries ? to - kEntries : from; at != to; ++at) {
        Entry e;
        std::memcpy(&e, const_cast<const Entry*>(&rows[at % kEntries]), sizeof(e));
        Sum& sum = by[e.shader];
        if (sum.n < 3) sum.shown[sum.n] = e;
        ++sum.n;
    }
    std::fprintf(out, "[probe] %s: %u in %u pictures\n", title, to - from, pictures);
    for (const auto& [shader, sum] : by) {
        std::fprintf(out, "[probe]   %08x: %u", shader, sum.n);
        for (std::uint32_t i = 0; i < std::min(sum.n, 3u); ++i) {
            const Entry& e = sum.shown[i];
            std::fprintf(out, "; v%u i%x %g %g %g %g", e.vertex, e.instance, e.x, e.y, e.z, e.w);
        }
        std::fprintf(out, "\n");
    }
}
} // namespace Vulkan::RytyVr::Probe
#endif
