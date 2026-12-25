// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "common/types.h"

/// FIX-GT7-874 (SHADGT_VR_HUD_STEADY=0: off, GT7 1.73): the panels of the display in the car are placed with the car and the camera of one tick.
///
/// GTEngine::VRContainer's update (0x3865970) takes the camera first (0x3865ac4, used at 0x3865b2d and 0x3865b65), then the car (0x3865b7f,
/// 0x3865b8f). Both are pairs of snapshots in rings of five, with two weights. The picture's tick (0x1d03a00) switches the cars first
/// (0x1d04099 -> 0x225cf00), the camera later (0x1d042e4 to 0x1d0443c). An update that reads the car after its switch and the camera
/// before that one's gets the new car with the old camera: the panel lands a picture of driving too far forward.
///
/// Here the update gets a copy of the car's status whose snapshots and weights are those of the camera's. Which car snapshot belongs to
/// which of the camera's is told by the race step that wrote them. If the camera was switched meanwhile the update is made once more, with
/// the new pair. Nothing waits, and nothing is kept from one picture to the next: the game's own code computes the matrices anew each
/// time, with the head's pose of that moment, so the panel cannot lag behind the head.
namespace Vulkan::RytyVr::HudSteady {

using Update = void(PS4_SYSV_ABI*)(u8* panel, u8* context);
inline Update g_update{};    ///< the game's
inline bool g_on = false;    ///< set before the game runs, as is
inline bool g_steps_on = false;

inline bool Wanted() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_HUD_STEADY");
        return !env || env[0] != '0';
    }();
    return on;
}

/// Which race step wrote each slot of the two rings. The game swaps the slots right before a step, separately for the cars (race+0x140)
/// and the cameras (race+0x1d0); +8 is the slot written next.
struct Steps {
    std::atomic<u64> count{};
    std::array<std::atomic<u64>, 5> car{}, camera{};
};
inline Steps g_steps;
/// The race is about to make a step (0x1d03630).
inline void NoteStep(const u8* race) {
    if (!g_steps_on) return;
    static const u8* of = nullptr; // another race object: its rings start anew
    if (of != race) {
        of = race;
        for (size_t i = 0; i < 5; ++i) g_steps.car[i] = 0, g_steps.camera[i] = 0;
    }
    s32 car = -1, camera = -1;
    std::memcpy(&car, race + 0x148, 4), std::memcpy(&camera, race + 0x1d8, 4);
    const u64 step = ++g_steps.count;
    if (car >= 0 && car < 5) g_steps.car[size_t(car)] = step;
    if (camera >= 0 && camera < 5) g_steps.camera[size_t(camera)] = step;
}

template <typename T>
T Get(u64 at) { // another thread may write it
    return *reinterpret_cast<const volatile T*>(at);
}

/// The first camera of the first screen, as the update finds it (0x36557d0, 0x3656220); 0: there is none.
inline u64 CameraObject(u64 race) {
    const u64 manager = Get<u64>(race + 0x9ae18);
    if (!manager) return 0;
    const s32 slot = Get<s32>(manager + 0x74);
    if (slot < 0 || slot > 7) return 0;
    const u64 sets = Get<u64>(manager + 8 + u64(slot) * 0x20);
    if (!sets || sets == Get<u64>(manager + 0x10 + u64(slot) * 0x20)) return 0;
    const u64 set = Get<u64>(sets);
    const s32 own = set ? Get<s32>(set + 0xe8) : -1;
    if (own < 0 || own > 7) return 0;
    const u64 views = Get<u64>(set + 0x28 + u64(own) * 0x40);
    if (!views || views == Get<u64>(set + 0x30 + u64(own) * 0x40)) return 0;
    const u64 view = Get<u64>(views);
    return view ? view + 0x6c0 : 0;
}

/// Two snapshots and their weights: at +8 of a camera, at +0x20 of a car's status.
struct Two {
    std::array<u64, 2> snapshot{};
    std::array<u32, 2> weight{}; ///< the floats' bits
    bool operator==(const Two&) const = default;
};
inline Two ReadTwo(u64 at) {
    return {{Get<u64>(at), Get<u64>(at + 8)}, {Get<u32>(at + 0x10), Get<u32>(at + 0x14)}};
}

// The rings lie before the objects that point into them: the cars' at 0x1810 of AsyncCarRenderer, whose status is at 0x8a70; the
// camera's at 0x30, 0x690 before the camera.
constexpr u64 kCarRing = 0x7260, kCarStride = 0x16e0, kCameraRing = 0x690, kCameraStride = 0x150;
/// The slot in the ring at `ring`, or -1.
inline int SlotOf(u64 snapshot, u64 ring, u64 stride) {
    const u64 from = snapshot - ring;
    return snapshot >= ring && from < 5 * stride && from % stride == 0 ? int(from / stride) : -1;
}

struct Counts {
    std::atomic<u64> updates{}, repaired{}, again{}, as_game{};
};
inline Counts g_counts; ///< `repaired`: the car's own pair was another one, `again`: the camera was switched meanwhile

/// The update with the car of the camera's tick; false: it was not made, something is not as known.
inline bool Place(u8* panel, u8* context) {
    alignas(16) std::array<u8, 0x80> mine; // on the caller's stack, 0x80 long there too
    std::memcpy(mine.data(), context, mine.size());
    u64 of_car = 0, race_at = 0;
    std::memcpy(&of_car, &mine[0x8], 8), std::memcpy(&race_at, &mine[0x18], 8);
    if (!of_car || !race_at) return false;
    alignas(16) std::array<u8, 0x48> car; // its slot, itself and its status at +0x10
    std::memcpy(car.data(), reinterpret_cast<const void*>(of_car), car.size());
    u64 status = 0;
    std::memcpy(&status, &car[0x10], 8);
    const u64 race = Get<u64>(race_at);
    if (!status || !race) return false;
    const u64 ring = status - kCarRing;
    alignas(16) std::array<u8, 0x1a0> copy;
    const void* const pointers[2]{copy.data(), car.data()};
    std::memcpy(&car[0x10], &pointers[0], 8), std::memcpy(&mine[0x8], &pointers[1], 8);

    for (int tries = 0; tries < 3; ++tries) {
        const Two live = ReadTwo(status + 0x20);
        const u64 camera = CameraObject(race);
        if (!camera || SlotOf(live.snapshot[0], ring, kCarStride) < 0 || SlotOf(live.snapshot[1], ring, kCarStride) < 0) return false;
        const Two seen = ReadTwo(camera + 8);
        Two two = seen; // the weights are the camera's
        std::array<size_t, 2> slot{};
        std::array<u64, 2> step{};
        for (size_t i = 0; i < 2; ++i) {
            const int of_camera = SlotOf(seen.snapshot[i], camera - kCameraRing, kCameraStride);
            step[i] = of_camera < 0 ? 0 : g_steps.camera[size_t(of_camera)].load();
            if (step[i] == 0) return false;
            while (slot[i] < 5 && g_steps.car[slot[i]].load() != step[i]) ++slot[i];
            if (slot[i] == 5) return false;
            two.snapshot[i] = ring + slot[i] * kCarStride;
        }
        std::memcpy(copy.data(), reinterpret_cast<const void*>(status), copy.size());
        std::memcpy(&copy[0x20], two.snapshot.data(), 16), std::memcpy(&copy[0x30], two.weight.data(), 8);
        g_update(panel, mine.data());
        // Did the camera stay, and did the race leave the snapshots alone?
        if (CameraObject(race) == camera && ReadTwo(camera + 8) == seen && g_steps.car[slot[0]].load() == step[0] && g_steps.car[slot[1]].load() == step[1]) {
            if (two != live) g_counts.repaired.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        g_counts.again.fetch_add(1, std::memory_order_relaxed);
    }
    return false;
}

inline void Call(u8* panel, u8* context) {
    if (g_on) {
        g_counts.updates.fetch_add(1, std::memory_order_relaxed);
        if (Place(panel, context)) return;
        g_counts.as_game.fetch_add(1, std::memory_order_relaxed);
    }
    g_update(panel, context);
}

inline void PS4_SYSV_ABI UpdateHook(u8* panel, u8* context) {
    Call(panel, context);
}

} // namespace Vulkan::RytyVr::HudSteady
