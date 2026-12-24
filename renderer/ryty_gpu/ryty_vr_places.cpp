// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-820: see ryty_vr_places.h.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

#include "ryty_gpu/ryty_vr_places.h"

namespace Vulkan::RytyVr::Places {

namespace {

struct Place {
    u32 v171, v173;
    u16 bytes; ///< how many of kBytes, from `first` on; 0: a variable, or code nothing compares
    u16 first;
};
#include "ryty_gpu/ryty_vr_places.inc" // kPlaces, by v171, and kBytes

Update g_update = Update::None;
constexpr u64 kNowhere = 0x7000'0000'0000; // added to the game's address: never mapped

const Place* Find(u64 address) {
    const auto it = std::ranges::lower_bound(kPlaces, address, {}, [](const Place& p) { return u64{p.v171}; });
    return it != std::end(kPlaces) && it->v171 == address ? &*it : nullptr;
}

} // namespace

bool g_moved = false;

Update Detect(const u8* game) {
    if (g_update != Update::None) return g_update;
    static constexpr std::array<u8, 20> getter{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55,
                                               0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x48, 0x06, 0x00, 0x00};
    const auto there = [&](u64 pose, u64 vr_switch) {
        return std::memcmp(game + pose, getter.data(), getter.size()) == 0 &&
               std::memcmp(game + vr_switch, getter.data(), 13) == 0;
    };
    if (there(0x3456bf0, 0x30550c0)) {
        g_update = Update::V171;
    } else if (there(0x3563b40, 0x3175660)) {
        g_update = Update::V173;
        g_moved = true;
    }
    return g_update;
}

Update Running() {
    return g_update;
}

bool Known(u64 address) {
    return !g_moved || Find(address) != nullptr;
}

u64 Lookup(u64 address) {
    if (const Place* const place = Find(address)) return place->v173;
    static std::atomic<int> told{};
    if (told++ < 40) {
        std::fprintf(stderr, "[vr] FEAT-GT7-820: %#llx of 1.71 is not known in 1.73\n", static_cast<unsigned long long>(address));
    }
    return kNowhere;
}

std::span<const u8> Bytes(u64 address, std::span<const u8> of_171) {
    if (!g_moved) return of_171;
    const Place* const place = Find(address);
    if (!place || place->bytes < of_171.size() || of_171.empty()) return {};
    return std::span{kBytes}.subspan(place->first, of_171.size());
}

} // namespace Vulkan::RytyVr::Places
