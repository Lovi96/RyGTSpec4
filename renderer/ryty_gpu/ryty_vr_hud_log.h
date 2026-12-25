// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#ifdef RYGT_VR_DEV

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include <intrin.h>
#include <windows.h>

#include "common/types.h"
#include "ryty_gpu/native/safe_page_snapshot.h"
#include "ryty_gpu/ryty_vr_hud_steady.h"

namespace Vulkan {
bool RytyGt7RaceOnTrack(); // ryty_game_patch.cpp
}

/// DIAG-GT7-873 (RYGT_TEST_HUD_LOG=1, development builds, GT7 1.73): why a panel of the display in the car jumps forward by about a
/// picture of driving. It only watches: two hooks, and every read of the game's memory may fail.
///
/// The panels (GTEngine::VRContainer, update 0x3865970) are placed on the processor: first the camera is read, then the car
/// (GTEngine::InterpolatedCarStatus). Each of the two is a pair of snapshots in a ring of five and two weights. The picture's tick
/// (0x1d03a00) moves every car to its new pair first (0x1d04099 -> 0x225cf00) and the camera later (0x1d042e4 to 0x1d0443c). A panel that
/// is updated between the two gets the new car with the old camera. The log tells whether that happens.
///
/// RYGT_TEST_HUD_LOG=1 looks before and after each update with guarded reads: 20 us an update, enough to move the updates out of the way.
/// RYGT_TEST_HUD_LOG=2 is the light one: before the game's update only a time stamp, after it plain reads into a ring in memory (each
/// object is checked once, when it is first met). A thread of its own makes the same lines from it, up to half a second later, and a line
/// "[hud] timing" with how the panels' updates lie against the tick, its switch of the player's car and its switch of the camera.
/// Lengths in the lines are cm in the car's own axes (x, y, z as the game has them), addresses are 1.73's.
namespace Vulkan::RytyVr::HudLog {

inline int Mode() {
    static const int mode = [] {
        const char* const env = std::getenv("RYGT_TEST_HUD_LOG");
        return !env ? 0 : env[0] == '1' ? 1 : env[0] == '2' ? 2 : 0;
    }();
    return mode;
}
inline bool Wanted() {
    return Mode() != 0;
}
inline bool Light() {
    return Mode() == 2;
}

using Tick = void(PS4_SYSV_ABI*)(u8*, float, float);
inline Tick g_tick{};

using HudSteady::g_steps;

constexpr double kJump = 0.05;      // m
constexpr double kUnit = 0.0005;    // m: the panels' own unit
constexpr u32 kLines = 40;          // long ones a race
constexpr u32 kShort = 3000;        // short ones a race: one for every update that is off
constexpr u32 kStays = 60;          // updates after which a jump is taken for the panel's new place
constexpr double kPause = 250;      // ms without an update: nothing to compare with

inline double Now() { // ms
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

template <typename T>
bool Read(u64 at, T& out) {
    return at >= 0x10000 && at < 0x7fff'ffff'0000 && Native::CopyPageWithoutFault(&out, reinterpret_cast<const void*>(at), sizeof(T));
}

struct V3 {
    double x = 0, y = 0, z = 0;
    V3 operator-(const V3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    V3 operator+(const V3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    double Length() const { return std::sqrt(x * x + y * y + z * z); }
};

inline void Say(const char* text) {
    std::fprintf(stderr, "[hud] %s\n", text);
    std::fflush(stderr);
}

/// The pictures: a number for each, given when the game asks for the head's pose, and what became of those with a panel that was off.
struct Pictures {
    std::atomic<u64> now{};
    std::atomic<double> ms{};
    std::atomic<u32> thread{};
    std::atomic<u32> shown{}, longer{}, late{}, dropped{}, off_shown{}, off_longer{}, off_late{}, off_dropped{}; ///< since the last summary
    std::mutex lock;
    struct End {
        u64 picture = 0;
        u32 held = 0; ///< refreshes; 0: never shown
        s64 late = 0;
    };
    std::array<End, 512> ends{}; ///< of the last ones, by their number
    std::array<u64, 64> off{};   ///< waiting for their end; 0: free
    u64 off_last = 0;
    u64 last = 0, last_refresh = 0; ///< the one the headset has now
    s64 last_late = 0;
};
inline Pictures g_pictures_seen;

/// The game begins a picture: its number, 0 without the log.
inline u64 NotePicture() {
    if (!Wanted()) return 0;
    g_pictures_seen.ms = Now(), g_pictures_seen.thread = GetCurrentThreadId();
    return ++g_pictures_seen.now;
}
/// Tells the end of the pictures that wait for it, if it is known. Under the lock.
inline void TellEnds(Pictures& p) {
    for (u64& one : p.off) {
        if (one == 0 || one >= p.last) continue;
        const Pictures::End& end = p.ends[one % p.ends.size()];
        const auto number = static_cast<unsigned long long>(one);
        char text[160];
        if (end.picture != one) {
            std::snprintf(text, sizeof(text), "picture %llu (panel off): not followed", number);
        } else if (end.held == 0) {
            ++p.off_dropped;
            std::snprintf(text, sizeof(text), "picture %llu (panel off): NEVER SHOWN", number);
        } else {
            ++p.off_shown, p.off_longer += end.held > 1, p.off_late += end.late > 0;
            std::snprintf(text, sizeof(text), "picture %llu (panel off): shown for %u refresh%s, %lld late", number, end.held, end.held == 1 ? "" : "es",
                          static_cast<long long>(end.late));
        }
        Say(text);
        one = 0;
    }
}
inline void PictureOff(u64 picture) {
    Pictures& p = g_pictures_seen;
    std::scoped_lock lock{p.lock};
    if (picture == 0 || picture == p.off_last) return;
    p.off_last = picture;
    *std::ranges::min_element(p.off) = picture; // a free one, else the oldest
}
/// The headset is given this picture from this refresh on, `late` refreshes after the one meant for it. Now the end of the one before is known.
inline void PictureShown(u64 picture, u64 refresh, s64 late) {
    if (!Wanted() || picture == 0) return;
    Pictures& p = g_pictures_seen;
    std::scoped_lock lock{p.lock};
    if (p.last != 0 && picture > p.last) {
        const u32 held = u32(std::max<u64>(refresh - p.last_refresh, 1));
        ++p.shown, p.longer += held > 1, p.late += p.last_late > 0, p.dropped += u32(picture - p.last - 1);
        p.ends[p.last % p.ends.size()] = {p.last, held, p.last_late};
        for (u64 one = std::max(p.last + 1, picture - std::min<u64>(picture, 64)); one < picture; ++one) p.ends[one % p.ends.size()] = {one, 0, 0};
    }
    p.last = picture, p.last_refresh = refresh, p.last_late = late;
    if (!Light()) TellEnds(p); // else the log's own thread does
}

/// What a car's status and a camera have in common.
struct Pair {
    u64 at = 0;
    std::array<u64, 2> snapshot{}, sum{}; ///< `sum` of a snapshot's first 0x150 bytes: place, turn, speed
    std::array<float, 2> weight{};
    std::array<int, 2> slot{-1, -1}; ///< in the ring of five
    std::array<u64, 2> step{};       ///< the race step that wrote it last; 0: not known
    V3 place;
    std::array<double, 4> turn{0, 0, 0, 1};
    bool ok = false;

    /// The race step it stands for, between the two.
    double Step() const { return step[0] && step[1] ? double(step[0]) * weight[0] + double(step[1]) * weight[1] : 0.0; }
    bool SameSnapshots(const Pair& o) const { return at == o.at && snapshot == o.snapshot; }
    bool SameWeights(const Pair& o) const { return std::abs(weight[1] - o.weight[1]) < 1e-3f; }
    /// A snapshot is another one now though the pointer to it is the same.
    bool Overwritten(const Pair& o) const {
        if (!ok || !o.ok || at != o.at) return false;
        for (int i = 0; i < 2; ++i)
            for (int k = 0; k < 2; ++k)
                if (snapshot[i] == o.snapshot[k] && sum[i] != o.sum[k]) return true;
        return false;
    }
};

/// The parts of a snapshot that say where it is.
struct Snapshot {
    std::array<float, 4> turn{};
    std::array<float, 3> place{}, more{}; ///< `more`: 0x2243510 adds it to a car's place
};
/// From the two snapshots to the place between them. The game turns along the arc; the two are a race step apart, where the straight line
/// is as good.
inline void Blend(Pair& p, const std::array<Snapshot, 2>& two) {
    for (size_t i = 0; i < 2; ++i) {
        const double w = p.weight[i];
        const Snapshot& s = two[i];
        p.place = p.place + V3{w * (double(s.place[0]) + s.more[0]), w * (double(s.place[1]) + s.more[1]), w * (double(s.place[2]) + s.more[2])};
    }
    double dot = 0, length = 0;
    for (size_t k = 0; k < 4; ++k) dot += double(two[0].turn[k]) * two[1].turn[k];
    for (size_t k = 0; k < 4; ++k) {
        p.turn[k] = p.weight[0] * double(two[0].turn[k]) + (dot < 0 ? -1 : 1) * p.weight[1] * double(two[1].turn[k]);
        length += p.turn[k] * p.turn[k];
    }
    if (!(length > 0.25 && length < 4) || !std::isfinite(p.place.Length())) return;
    for (double& k : p.turn) k /= std::sqrt(length);
    p.ok = true;
}
inline void FindSlots(Pair& p, bool car) {
    for (size_t i = 0; i < 2; ++i) {
        p.slot[i] = car ? HudSteady::SlotOf(p.snapshot[i], p.at - HudSteady::kCarRing, HudSteady::kCarStride)
                        : HudSteady::SlotOf(p.snapshot[i], p.at - HudSteady::kCameraRing, HudSteady::kCameraStride);
    }
}

inline Pair ReadPair(u64 at, bool car) {
    Pair p;
    p.at = at;
    struct {
        std::array<u64, 2> snapshot;
        std::array<float, 2> weight;
    } head;
    if (!at || !Read(at + (car ? 0x20 : 0x8), head)) return p;
    p.snapshot = head.snapshot, p.weight = head.weight;
    FindSlots(p, car);
    std::array<Snapshot, 2> two;
    for (size_t i = 0; i < 2; ++i) {
        std::array<u8, 0x150> bytes;
        if (!Read(p.snapshot[i], bytes)) return p;
        u64 sum = 0xcbf29ce484222325;
        for (size_t k = 0; k < bytes.size(); k += 8) {
            u64 word;
            std::memcpy(&word, &bytes[k], 8);
            sum = (sum ^ word) * 0x100000001b3, sum ^= sum >> 29;
        }
        p.sum[i] = sum;
        if (p.slot[i] >= 0) p.step[i] = (car ? g_steps.car : g_steps.camera)[size_t(p.slot[i])];
        std::memcpy(two[i].turn.data(), &bytes[0], 16);
        std::memcpy(two[i].place.data(), &bytes[0x10], 12);
        if (car) std::memcpy(two[i].more.data(), &bytes[0x118], 12);
    }
    Blend(p, two);
    return p;
}

/// A direction of the world in the axes that `q` turns into the world's.
inline V3 Into(const std::array<double, 4>& q, const V3& v) {
    const double x = -q[0], y = -q[1], z = -q[2], w = q[3];
    const V3 t{2 * (y * v.z - z * v.y), 2 * (z * v.x - x * v.z), 2 * (x * v.y - y * v.x)};
    return {v.x + w * t.x + y * t.z - z * t.y, v.y + w * t.y + z * t.x - x * t.z, v.z + w * t.z + x * t.y - y * t.x};
}

/// Where the eye is, from the node's place and in the car's axes: the point of the node's space that a matrix (its rows are where the
/// three axes and the origin go) sends to x = y = w = 0. No knowledge of the projection is needed.
inline std::optional<V3> EyeOf(const float* m) {
    const auto column = [&](int row) { return V3{m[row * 4], m[row * 4 + 1], m[row * 4 + 3]}; };
    const V3 a = column(0), b = column(1), c = column(2), o = column(3);
    const auto det = [](const V3& p, const V3& q, const V3& r) {
        return p.x * (q.y * r.z - q.z * r.y) - q.x * (p.y * r.z - p.z * r.y) + r.x * (p.y * q.z - p.z * q.y);
    };
    const double d = det(a, b, c);
    if (!std::isfinite(d) || std::abs(d) < 1e-18) return std::nullopt;
    const V3 n{-o.x, -o.y, -o.z};
    const V3 at{det(n, b, c) / d * kUnit, -det(a, n, c) / d * kUnit, det(a, b, n) / d * kUnit}; // the node's y points down
    return std::isfinite(at.Length()) ? std::optional{at} : std::nullopt;
}

/// Everything about one panel at one moment.
struct Look {
    double ms = 0;
    Pair car, camera;
    int camera_slot = -1;                          ///< the manager's, *(race+0x9ae18)+0x74
    std::array<u32, 5> key{};                      ///< panel +0xa8: car slot, car code, third value, panel number, placed (a byte)
    std::array<float, 13> entry{};                 ///< panel +0xbc to +0xec: base, place, turn, size
    std::array<float, 9> layout{};                 ///< node +0x3d0: scale, place (x, -y, z in kUnit), turn in degrees
    std::array<float, 48> matrix{};                ///< node +0x410: left eye, right eye, camera
    bool panel_ok = false, node_ok = false, drawn = false;
    u32 thread = 0;
    u64 picture = 0;                               ///< the one that had begun last,
    double picture_ms = 0;                         ///< when,
    bool picture_same = false;                     ///< and whether on this thread

    int Number() const { return int(key[3]); }
    V3 CarFromCamera() const { return Into(car.turn, car.place - camera.place); }
    /// The panel's place from the eye (0, 1) or the camera (2).
    std::optional<V3> PlaceFrom(int eye) const {
        const std::optional<V3> at = EyeOf(&matrix[size_t(eye) * 16]);
        if (!at) return std::nullopt;
        return V3{layout[3] * kUnit, -layout[4] * kUnit, layout[5] * kUnit} - *at;
    }
};

struct Way { ///< the objects that stay the same during one update
    u64 car = 0, holder = 0;
};
inline Way FindWay(u64 context) {
    Way way;
    std::array<u64, 4> c;
    if (!Read(context, c)) return way;
    Read(c[1] + 0x10, way.car);
    if (u64 race = 0; Read(c[3], race) && race) Read(race + 0x9ae18, way.holder);
    return way;
}
inline u64 FindCamera(u64 holder, int& slot) {
    slot = -1;
    if (!Read(holder + 0x74, slot) || slot < 0 || slot > 7) return 0;
    u64 list = 0, set = 0, views = 0, view = 0;
    int own = -1;
    if (!Read(holder + 8 + u64(slot) * 0x20, list) || !Read(list, set) || !Read(set + 0xe8, own) || own < 0 || own > 7) return 0;
    return Read(set + 0x28 + u64(own) * 0x40, views) && Read(views, view) && view ? view + 0x6c0 : 0;
}

inline Look Take(u64 panel, const Way& way) {
    Look look;
    look.ms = Now(), look.thread = GetCurrentThreadId();
    look.picture = g_pictures_seen.now, look.picture_ms = g_pictures_seen.ms, look.picture_same = g_pictures_seen.thread == look.thread;
    look.camera = ReadPair(FindCamera(way.holder, look.camera_slot), false); // in the order of the game: the camera first
    look.car = ReadPair(way.car, true);
    std::array<u8, 0x50> fields;
    if (!Read(panel + 0xa0, fields)) return look;
    u64 node = 0;
    std::memcpy(&node, &fields[0], 8);
    std::memcpy(look.key.data(), &fields[0x8], sizeof(look.key));
    look.key[4] &= 0xff;
    std::memcpy(look.entry.data(), &fields[0x1c], sizeof(look.entry));
    look.panel_ok = true;
    std::array<u8, 0x418> body; // node +0xc0 to +0x4d8
    if (!Read(node + 0xc0, body)) return look;
    std::memcpy(look.layout.data(), &body[0x310], sizeof(look.layout));
    std::memcpy(look.matrix.data(), &body[0x350], sizeof(look.matrix));
    look.node_ok = true;
    look.drawn = (body[0] & 1) != 0 && body[0x410] != 0; // cleared when the update leaves early
    return look;
}

/// The picture's tick: when it ran, and what it left behind.
struct Ticks {
    std::atomic<u64> begun{}, ended{};
    std::atomic<double> begun_ms{}, ended_ms{}, length_ms{};
    std::atomic<u32> thread{};
    std::atomic<u64> car{}, camera{}; ///< the objects the panels read last
    std::mutex lock;
    u64 left_by = 0; ///< `ended` when the two below were read
    Pair left_car, left_camera;
};
inline Ticks g_ticks;

struct TickTimes {
    u64 begun = 0, ended = 0;
    double begun_ms = 0, ended_ms = 0;
    u32 thread = 0;
    bool switching = false; ///< the light log: the update lies between the tick's switch of the car and that of the camera, if only in part
    bool Running() const { return begun != ended; }
};
inline TickTimes Times() {
    TickTimes t;
    t.ended = g_ticks.ended.load(), t.begun = g_ticks.begun.load(); // this order: never "ended" without "begun"
    t.begun_ms = g_ticks.begun_ms.load(), t.ended_ms = g_ticks.ended_ms.load(), t.thread = g_ticks.thread.load();
    return t;
}

struct Known { ///< one panel, from update to update
    u64 panel = 0, pass = 0;
    int number = 0;
    bool have = false;
    Look last;                        ///< its last update
    V3 offset;                        ///< its last right place: the car from the camera,
    std::array<V3, 2> place{};        ///< and the panel from the eyes
    bool jumping = false, told = false;
    double since = 0;
    u32 lasted = 0, jump = 0; ///< `jump`: its number in the race
    std::string line;
};

struct Window { ///< ten seconds
    double from = 0;
    u32 updates = 0, passes = 0, overlapped = 0, apart = 0, apart_right = 0, jumps = 0, jumps_overlapped = 0, jumps_apart = 0,
        overwritten = 0, unread = 0, within = 0, steps_apart = 0, steps_apart_right = 0;
    double way = 0, way_ms = 0, own_ms = 0, off_sum = 0, off_most = 0, rest_sum = 0, rest_most = 0, within_most = 0, tick_ms = 0, steps_most = 0;
    std::array<u32, 6> slots{}; ///< camera's slot minus the car's, 0 to 4; 5: not known
    struct Panel {
        int number = 0;
        u32 updates = 0, jumps = 0;
        V3 offset;       ///< the car from the camera, summed up
        double most = 0; ///< largest change of either place against the last right one
    };
    std::array<Panel, 24> panels{};
    u32 panel_count = 0;
    Panel* Of(int number) {
        for (u32 i = 0; i < panel_count; ++i)
            if (panels[i].number == number) return &panels[i];
        if (panel_count == panels.size()) return nullptr;
        panels[panel_count].number = number;
        return &panels[panel_count++];
    }
};

struct State {
    std::mutex lock;
    bool racing = false;
    u32 race = 0, lines = 0, shorts = 0, jumps = 0;
    double start = 0, speed = 0;
    u64 pass = 0;
    u32 in_pass = 0;                 ///< panels of this pass so far
    std::optional<V3> pass_offset;   ///< of its first one,
    double pass_z = 0;
    u64 pass_car = 0, pass_camera = 0;
    int pass_number = 0;
    bool pass_jumping = false;
    std::optional<V3> car;           ///< in the last pass
    double car_ms = 0;
    std::array<u64, 5> slots{};      ///< in the whole race
    std::array<Known, 48> panels{};
    Window window;
};
inline State g_state;

template <size_t Size, typename... Args>
void Add(std::array<char, Size>& text, size_t& used, const char* format, Args... args) {
    const int more = std::snprintf(text.data() + used, Size - used, format, args...);
    if (more > 0) used = std::min(used + size_t(more), Size - 1);
}

inline void Finish(Known& k, double ms, const char* how) {
    char text[160];
    std::snprintf(text, sizeof(text), "%sjump %u of panel #%d lasted %u update%s, %.1f ms, %s", k.told ? " | " : "", k.jump, k.number, k.lasted,
                  k.lasted == 1 ? "" : "s", ms - k.since, how);
    if (k.told) Say((k.line + text).c_str());
    else Say(text);
    k.jumping = false;
}

inline void Summary(State& s, double now, const char* when) {
    Window& w = s.window;
    if (w.updates) {
        std::array<char, 2600> text;
        size_t used = 0;
        const u32 n = w.updates;
        Add(text, used, "%s race %u t %.1f s: %u updates in %u passes, speed %.1f m/s | jumps %u (tick beside them %u, slots apart %u) | "
            "updates with the tick beside them %u, with slots apart %u (no jump then: %u), snapshot overwritten %u, not readable %u | "
            "camera slot - car slot 0:%u 1:%u 2:%u 3:%u 4:%u ?:%u | change of place mean %.2f most %.1f cm | matrix-inputs z mean %.2f most %.1f cm | "
            "panels of one pass apart %u, most %.1f cm | "
            "tick %.2f ms, this log %.2f us an update | panels", when, s.race, (now - s.start) / 1000, n, w.passes, w.way_ms > 0 ? w.way * 1000 / w.way_ms : 0.0,
            w.jumps, w.jumps_overlapped, w.jumps_apart, w.overlapped, w.apart, w.apart_right, w.overwritten, w.unread,
            w.slots[0], w.slots[1], w.slots[2], w.slots[3], w.slots[4], w.slots[5], w.off_sum / n * 100, w.off_most * 100, w.rest_sum / n * 100, w.rest_most * 100, w.within, w.within_most * 100,
            w.tick_ms / n, w.own_ms * 1000 / n);
        for (u32 i = 0; i < w.panel_count; ++i) {
            const Window::Panel& p = w.panels[i];
            const double c = p.updates ? 100.0 / p.updates : 0.0;
            Add(text, used, " #%d: %u upd %u jumps, car-camera (%.1f %.1f %.1f) most change %.1f;", p.number, p.updates, p.jumps, p.offset.x * c, p.offset.y * c,
                p.offset.z * c, p.most * 100);
        }
        Add(text, used, " | car's step - camera's: apart in %u updates (no jump then: %u), most %.2f", w.steps_apart, w.steps_apart_right, w.steps_most);
        if (HudSteady::g_on) {
            HudSteady::Counts& c = HudSteady::g_counts;
            Add(text, used, " | steady: %llu updates, %llu given the camera's tick instead of the car's own, %llu made again, %llu left to the game",
                static_cast<unsigned long long>(c.updates.exchange(0)), static_cast<unsigned long long>(c.repaired.exchange(0)),
                static_cast<unsigned long long>(c.again.exchange(0)), static_cast<unsigned long long>(c.as_game.exchange(0)));
        }
        Pictures& p = g_pictures_seen;
        Add(text, used, " | pictures: %u shown (%u for 2+ refreshes, %u late), %u never shown; with a panel off: %u shown (%u, %u), %u never", p.shown.exchange(0),
            p.longer.exchange(0), p.late.exchange(0), p.dropped.exchange(0), p.off_shown.exchange(0), p.off_longer.exchange(0), p.off_late.exchange(0), p.off_dropped.exchange(0));
        Say(text.data());
    }
    w = {};
    w.from = now;
}

/// Which of the ways to jump this one looks like. `disagree`: the car is elsewhere from the camera, now or in the finished matrix.
inline const char* Kind(bool disagree, bool apart, bool overwritten, bool table) {
    if (overwritten) return "b: SNAPSHOT OVERWRITTEN under an unchanged pointer";
    if (table && !disagree) return "c: ANOTHER TABLE ENTRY OR LAYOUT";
    if (apart) return "a: CAR AND CAMERA FROM DIFFERENT TICKS";
    if (disagree) return "a?: car and camera disagree, though what lies there now is from the usual slots";
    return "e: only the eye or the node's own centring moved";
}

/// True: a new pass of the interface begins with this update.
inline bool Note(State& s, u64 panel, const Look& before, const Look& after, const TickTimes& t0, const TickTimes& t1) {
    Window& w = s.window;
    if (!after.car.ok || !after.camera.ok || !after.panel_ok || !after.node_ok) {
        ++w.unread;
        return false;
    }
    if (!after.drawn) return false; // no place of this picture
    Known* known = nullptr;
    for (Known& one : s.panels) {
        if (one.panel == panel || one.panel == 0) {
            known = &one;
            break;
        }
    }
    if (!known) { // full: the one that was away longest
        known = &*std::ranges::min_element(s.panels, {}, [](const Known& one) { return one.last.ms; });
        if (known->jumping) Finish(*known, after.ms, "then forgotten");
        *known = {};
    }
    Known& k = *known;
    if (k.panel == 0) k.panel = panel, k.number = after.Number();
    const bool new_pass = k.pass == s.pass || s.pass == 0;
    if (new_pass) { // it had its turn: a new pass of the interface begins
        ++s.pass, ++w.passes;
        s.in_pass = 0, s.pass_offset.reset(), s.pass_jumping = false;
        if (s.car && after.ms - s.car_ms < kPause && after.ms > s.car_ms) {
            if (const double way = (after.car.place - *s.car).Length(); way < 20) {
                w.way += way, w.way_ms += after.ms - s.car_ms;
                s.speed += (way * 1000 / (after.ms - s.car_ms) - s.speed) * 0.05;
            }
        }
        s.car = after.car.place, s.car_ms = after.ms;
    }
    k.pass = s.pass;
    ++s.in_pass;

    const V3 offset = after.CarFromCamera();
    std::array<std::optional<V3>, 3> places{after.PlaceFrom(0), after.PlaceFrom(1), after.PlaceFrom(2)};
    const std::array<V3, 2> place{places[0].value_or(V3{}), places[1].value_or(V3{})};

    // The slots: in step they are always the same distance apart, whatever that is.
    const bool slots_known = after.car.slot[0] >= 0 && after.camera.slot[0] >= 0;
    const int distance = slots_known ? (after.camera.slot[0] - after.car.slot[0] + 5) % 5 : 5;
    ++w.slots[size_t(distance)];
    if (slots_known) ++s.slots[size_t(distance)];
    const int usual = int(std::ranges::max_element(s.slots) - s.slots.begin());
    const bool car_switched = !before.car.SameSnapshots(after.car), camera_switched = !before.camera.SameSnapshots(after.camera);
    const bool apart = (slots_known && distance != usual) || car_switched || camera_switched || !after.car.SameWeights(after.camera) || t0.switching;
    bool overwritten = before.car.Overwritten(after.car) || before.camera.Overwritten(after.camera), since_tick = false;
    if (!Light() && !t0.Running() && t0.begun == t1.begun) { // no tick meanwhile: what the last one left must still be there
        std::scoped_lock lock{g_ticks.lock};
        since_tick = g_ticks.left_by == t1.ended && (g_ticks.left_car.Overwritten(after.car) || g_ticks.left_camera.Overwritten(after.camera));
        overwritten |= since_tick;
    }
    const bool overlapped = t0.Running() || t1.begun != t0.begun;
    const double steps = after.car.Step() != 0 && after.camera.Step() != 0 ? after.car.Step() - after.camera.Step() : 0.0;
    const bool steps_apart = std::abs(steps) > 0.01;
    w.steps_apart += steps_apart, w.steps_most = std::max(w.steps_most, std::abs(steps));

    ++w.updates, w.overlapped += overlapped, w.apart += apart, w.overwritten += overwritten;
    Window::Panel* const of = w.Of(k.number = after.Number());
    if (of) ++of->updates, of->offset = of->offset + offset;

    // What the finished matrix says against what is in the car, the camera and the table now. z only: x and y have the node's
    // centring in them. Not 0: the game used something else than what is there after the update.
    const double rest = places[2] ? places[2]->z - (offset.z + after.entry[5]) : 0.0;
    w.rest_sum += std::abs(rest), w.rest_most = std::max(w.rest_most, std::abs(rest));

    // How far the car is before the left eye, as the finished matrix has it: the same for all panels of a car.
    const double camera_z = places[0] ? places[0]->z - after.entry[5] : 0.0;
    double within = 0;
    if (!s.pass_offset) {
        s.pass_offset = offset, s.pass_z = camera_z, s.pass_car = after.car.at, s.pass_camera = after.camera.at, s.pass_number = k.number;
    } else if (s.pass_car == after.car.at && s.pass_camera == after.camera.at) {
        within = std::abs(camera_z - s.pass_z);
        w.within_most = std::max(w.within_most, within), w.within += within > kJump;
    }

    const bool fresh = !k.have || after.ms - k.last.ms > kPause || k.last.car.at != after.car.at;
    if (fresh) {
        if (k.jumping) Finish(k, after.ms, "then a break");
        k.have = true, k.last = after, k.offset = offset, k.place = place;
        return new_pass;
    }
    const V3 moved = offset - k.offset;
    const std::array<V3, 2> shifted{places[0] ? place[0] - k.place[0] : V3{}, places[1] ? place[1] - k.place[1] : V3{}};
    const double most = std::max(shifted[0].Length(), shifted[1].Length()); // the matrices are what is drawn; `moved` is what lies there now
    w.off_sum += most, w.off_most = std::max(w.off_most, most);
    if (of) of->most = std::max(of->most, most);
    const bool off = most > kJump || (within > kJump && !s.pass_jumping);
    if (apart && !off) ++w.apart_right;
    if (steps_apart && !off) ++w.steps_apart_right;

    if (k.jumping && !off) {
        Finish(k, after.ms, "back");
    } else if (k.jumping && ++k.lasted >= kStays) {
        Finish(k, after.ms, "and stays: taken as its place");
        k.last = after, k.offset = offset, k.place = place;
        return new_pass;
    } else if (!k.jumping && off) {
        k.jumping = true, k.since = after.ms, k.lasted = 1, k.jump = ++s.jumps;
        ++w.jumps, w.jumps_overlapped += overlapped, w.jumps_apart += apart;
        if (of) ++of->jumps;
        k.told = s.lines < kLines;
        if (k.told) {
            ++s.lines;
            const Look& last = k.last;
            const V3 car = Into(after.car.turn, after.car.place - last.car.place), camera = Into(after.car.turn, after.camera.place - last.camera.place);
            double entry = 0, layout = 0;
            for (size_t i = 0; i < after.entry.size(); ++i) entry = std::max(entry, double(std::abs(after.entry[i] - last.entry[i])));
            for (size_t i = 0; i < after.layout.size(); ++i)
                layout = std::max(layout, std::abs(double(after.layout[i]) - last.layout[i]) * (i < 3 ? 1.0 : i < 6 ? kUnit : 0.0175)); // size, m, degrees
            const bool table = entry > 1e-3 || layout > 1e-3 || after.key != last.key;
            // The eyes' matrix moved, what lies there now did not: the update read a pair that was switched meanwhile.
            const bool torn = !table && std::abs(shifted[0].z - moved.z) > kJump;
            std::array<char, 2600> text;
            size_t used = 0;
            Add(text, used, "jump %u/%u race %u t %.3f s, panel #%d (%llx, %u. of its pass, thread %lu) %s | ", s.lines, kLines, s.race, (after.ms - s.start) / 1000, k.number,
                static_cast<unsigned long long>(panel), s.in_pass, static_cast<unsigned long>(after.thread), Kind(moved.Length() > kJump || within > kJump || std::abs(rest) > kJump || torn, apart, overwritten, table));
            Add(text, used, "car-camera moved (%.1f %.1f %.1f) to (%.1f %.1f %.1f), panel from left eye (%.1f %.1f %.1f) to (%.1f %.1f %.1f), right (%.1f %.1f %.1f), "
                "matrix-inputs z %.1f, against panel #%d of the pass %.1f | ", moved.x * 100, moved.y * 100, moved.z * 100, offset.x * 100, offset.y * 100, offset.z * 100,
                shifted[0].x * 100, shifted[0].y * 100, shifted[0].z * 100, place[0].x * 100, place[0].y * 100, place[0].z * 100, shifted[1].x * 100, shifted[1].y * 100,
                shifted[1].z * 100, rest * 100, s.pass_number, within * 100);
            Add(text, used, "in %.2f ms the car went (%.1f %.1f %.1f), the camera (%.1f %.1f %.1f), speed %.1f m/s | ", after.ms - last.ms, car.x * 100, car.y * 100, car.z * 100,
                camera.x * 100, camera.y * 100, camera.z * 100, s.speed);
            const auto pair = [&](const char* name, const Pair& was, const Pair& a, const Pair& b) {
                Add(text, used, "%s slots last %d/%d, before %d/%d w %.3f/%.3f sums %08x/%08x, after %d/%d w %.3f/%.3f sums %08x/%08x | ", name, was.slot[0], was.slot[1],
                    a.slot[0], a.slot[1], a.weight[0], a.weight[1], u32(a.sum[0]), u32(a.sum[1]), b.slot[0], b.slot[1], b.weight[0], b.weight[1], u32(b.sum[0]), u32(b.sum[1]));
            };
            pair("car", last.car, before.car, after.car);
            pair("camera", last.camera, before.camera, after.camera);
            Add(text, used, "manager's slot %d->%d->%d, usual distance %d, now %d | ", last.camera_slot, before.camera_slot, after.camera_slot, usual, distance);
            Add(text, used, "car at (%.3f %.3f %.3f), camera at (%.3f %.3f %.3f) | ", after.car.place.x, after.car.place.y, after.car.place.z, after.camera.place.x,
                after.camera.place.y, after.camera.place.z);
            Add(text, used, "tick %s (begun %.3f ms, ended %.3f ms before the update began, thread %u, %llu begun during it)%s | ", t0.Running() ? "RUNNING" : "idle",
                before.ms - t0.begun_ms, before.ms - t0.ended_ms, t1.thread, static_cast<unsigned long long>(t1.begun - t0.begun),
                since_tick ? ", snapshot changed since it ended" : "");
            Add(text, used, "table %s (entry %.4f, layout %.4f): key %u %u %u placed %u base (%.3f %.3f %.3f) place (%.3f %.3f %.3f) layout place (%.1f %.1f %.1f) scale %.3f",
                table ? "CHANGED" : "same", entry, layout, after.key[0], after.key[1], after.key[2], after.key[4], after.entry[0], after.entry[1], after.entry[2], after.entry[3],
                after.entry[4], after.entry[5], after.layout[3], after.layout[4], after.layout[5], after.layout[0]);
            k.line.assign(text.data(), used);
        }
    }
    if (k.jumping) { // one short line for every update that is off, at once
        const u64 picture = after.picture;
        PictureOff(picture);
        if (s.shorts < kShort) {
            ++s.shorts;
            std::array<char, 900> text;
            size_t used = 0;
            Add(text, used, "off: race %u t %.3f s, jump %u update %u, panel #%d (%u. of its pass), picture %llu (begun %.2f ms before, %s thread) | ", s.race,
                (after.ms - s.start) / 1000, k.jump, k.lasted, k.number, s.in_pass, static_cast<unsigned long long>(picture), before.ms - after.picture_ms,
                after.picture_same ? "same" : "other");
            Add(text, used, "car-camera moved (%.1f %.1f %.1f), left eye (%.1f %.1f %.1f), matrix-inputs z %.1f | ", moved.x * 100, moved.y * 100, moved.z * 100,
                shifted[0].x * 100, shifted[0].y * 100, shifted[0].z * 100, rest * 100);
            const auto step = [&](const char* name, const Pair& a, const Pair& b) {
                Add(text, used, "%s step %.2f (%llu/%llu) -> %.2f (%llu/%llu), ", name, a.Step(), static_cast<unsigned long long>(a.step[0]),
                    static_cast<unsigned long long>(a.step[1]), b.Step(), static_cast<unsigned long long>(b.step[0]), static_cast<unsigned long long>(b.step[1]));
            };
            step("car", before.car, after.car);
            step("camera", before.camera, after.camera);
            Add(text, used, "tick %s, begun %.3f ms before, on thread %u, this one %u, %llu begun during it%s%s", t0.Running() ? "RUNNING" : "idle", before.ms - t0.begun_ms,
                t1.thread, after.thread, static_cast<unsigned long long>(t1.begun - t0.begun), t0.switching ? ", BETWEEN ITS SWITCH OF CAR AND CAMERA" : "",
                overwritten ? ", snapshot OVERWRITTEN" : "");
            Say(text.data());
        }
    }
    if (s.in_pass == 1) s.pass_jumping = k.jumping;
    if (!k.jumping) k.offset = offset, k.place = place;
    k.last = after;
    return new_pass;
}

// --- Is the step noted for a picture the one it was drawn from? (DIAG-GT7-877) ----------------------------------------------------------
// PoseHook notes the race's steps so far, after the game took the state it draws. The camera of the last whole tick before that taking tells
// by its snapshots which step it really stands for. The two may differ by any number, but always by the same.

struct StepCheck {
    std::array<std::atomic<u64>, 1024> total{}; ///< the race's steps as PoseHook counts them, by HudSteady's number of the call
    std::atomic<double> left{};                 ///< where the last whole tick left the camera; 0: not known
    std::atomic<bool> running{};
    // The render thread's.
    double taken = 0, difference = 0, usual = 0, from = 0;
    bool in_tick = false, have = false, told_usual = false;
    u32 all = 0, changed = 0, changed_in_tick = 0, between = 0;
    std::array<u32, 7> off{}; ///< -3 to 3 and beyond, from the first
};
inline StepCheck g_step_check;

inline void NoteTotal(u64 steps) {
    if (HudSteady::g_steps_on) g_step_check.total[g_steps.count.load(std::memory_order_relaxed) % g_step_check.total.size()] = steps;
}
/// The tick's thread.
inline void TickBegins() {
    g_step_check.running = true;
}
inline void TickEnds(const u8* race) {
    StepCheck& c = g_step_check;
    double at = 0;
    if (HudSteady::g_steps_on && RytyGt7RaceOnTrack()) {
        if (const u64 camera = HudSteady::CameraObject(reinterpret_cast<u64>(race))) {
            const HudSteady::Two two = HudSteady::ReadTwo(camera + 8);
            for (size_t i = 0; i < 2; ++i) {
                const int slot = HudSteady::SlotOf(two.snapshot[i], camera - HudSteady::kCameraRing, HudSteady::kCameraStride);
                const u64 call = slot < 0 ? 0 : g_steps.camera[size_t(slot)].load(std::memory_order_relaxed);
                if (call == 0) {
                    at = 0;
                    break;
                }
                float weight;
                std::memcpy(&weight, &two.weight[i], 4);
                at += double(weight) * double(c.total[call % c.total.size()].load(std::memory_order_relaxed));
            }
        }
    }
    c.left = at, c.running = false;
}
/// The render thread has the state it builds the next picture from.
inline void StateTaken() {
    if (!Wanted()) return;
    g_step_check.in_tick = g_step_check.running, g_step_check.taken = g_step_check.left;
}
inline void CheckSteps(u64 steps) {
    StepCheck& c = g_step_check;
    if (!Wanted() || c.taken == 0 || !RytyGt7RaceOnTrack()) return;
    const double difference = double(steps) - c.taken;
    if (!c.told_usual) c.told_usual = true, c.usual = std::round(difference);
    ++c.all;
    c.between += std::abs(c.taken - std::round(c.taken)) > 0.01;
    if (c.have && std::abs(difference - c.difference) > 0.01) ++c.changed, c.changed_in_tick += c.in_tick;
    c.difference = difference, c.have = true;
    ++c.off[size_t(std::clamp<s64>(s64(std::round(difference - c.usual)), -3, 3) + 3)];
    const double now = Now();
    if (c.from == 0) c.from = now;
    if (now - c.from < 10000) return;
    std::array<char, 600> text;
    std::snprintf(text.data(), text.size(), "steps: %u pictures; noted step less the camera's: %.0f as a rule, others by -3 to 3: %u %u %u (%u) %u %u %u; it changed from one picture to the next %u times, "
        "%u of them with a tick running when the state was taken (then unsure); cameras between two steps: %u", c.all, c.usual, c.off[0], c.off[1], c.off[2], c.off[3], c.off[4], c.off[5], c.off[6],
        c.changed, c.changed_in_tick, c.between);
    Say(text.data());
    c.all = c.changed = c.changed_in_tick = c.between = 0, c.off = {}, c.from = now;
}

/// A race begins or ends for the log. Under the lock.
inline void Enter(State& s, double ms) {
    const u32 race = s.race + 1;
    s.racing = true, s.race = race, s.lines = s.shorts = s.jumps = 0, s.start = ms, s.speed = 0, s.pass = 0, s.car.reset(), s.slots = {};
    for (Known& k : s.panels) k = {};
    s.window = {};
    s.window.from = ms;
}
inline void Leave(State& s, double ms) {
    for (Known& k : s.panels)
        if (k.jumping) Finish(k, ms, "until the race ended");
    Summary(s, ms, "end of");
    s.racing = false;
}

inline void PS4_SYSV_ABI UpdateHook(u8* panel, u8* context) {
    State& s = g_state;
    if (!RytyGt7RaceOnTrack()) {
        if (s.racing) {
            std::scoped_lock lock{s.lock};
            Leave(s, Now());
        }
        HudSteady::Call(panel, context);
        return;
    }
    const double start = Now();
    const u64 at = reinterpret_cast<u64>(panel);
    const Way way = FindWay(reinterpret_cast<u64>(context));
    const TickTimes t0 = Times();
    const Look before = Take(at, way);
    const double called = Now();
    HudSteady::Call(panel, context);
    const double back = Now();
    const Look after = Take(at, way);
    const TickTimes t1 = Times();
    if (after.car.ok) g_ticks.car = after.car.at;
    if (after.camera.ok) g_ticks.camera = after.camera.at;

    std::scoped_lock lock{s.lock};
    if (!s.racing) Enter(s, start);
    if (start - s.window.from > 10000) Summary(s, start, "10 s of");
    s.window.tick_ms += g_ticks.length_ms; // of the last whole one: the updates mostly run beside or inside one
    Note(s, at, before, after, t0, t1);
    s.window.own_ms += called - start + Now() - back;
}

inline void PS4_SYSV_ABI TickHook(u8* race, float a, float b) {
    const double begun = Now();
    g_ticks.thread = GetCurrentThreadId();
    g_ticks.begun_ms = begun;
    ++g_ticks.begun;
    TickBegins();
    g_tick(race, a, b);
    TickEnds(race);
    const double ended = Now();
    g_ticks.ended_ms = ended, g_ticks.length_ms = ended - begun;
    const u64 count = ++g_ticks.ended;
    if (!RytyGt7RaceOnTrack()) return;
    const Pair car = ReadPair(g_ticks.car, true), camera = ReadPair(g_ticks.camera, false);
    std::scoped_lock lock{g_ticks.lock};
    g_ticks.left_by = count, g_ticks.left_car = car, g_ticks.left_camera = camera;
}

// --- The light log (RYGT_TEST_HUD_LOG=2) ------------------------------------------------------------------------------------------------

using CarSwitch = void(PS4_SYSV_ABI*)(u8*, u8*);                                         // 0x225cf00: a car takes its new snapshots
using FrameInfo = u8*(PS4_SYSV_ABI*)(u8*, u64, u64, u8*, u64, u64, float, double, float); // 0x1d06eb0: the last call before the camera's
inline CarSwitch g_car_switch{};
inline FrameInfo g_frame_info{};

struct LightTick { ///< time stamps; 0: not seen
    std::atomic<u64> ready{}; ///< its number, once it is whole
    u64 begin = 0, car = 0, camera = 0, end = 0;
    u32 thread = 0;
};
struct LightUpdate {
    std::atomic<u64> ready{};
    u64 begin = 0, end = 0, noted = 0, panel = 0, picture = 0;
    double picture_ms = 0;
    u32 thread = 0, picture_thread = 0;
    int camera_slot = -1;
    bool good = false, drawn = false;
    Pair car, camera; ///< pointers, weights, slots, steps; the place is worked out later
    std::array<Snapshot, 2> car_two, camera_two;
    std::array<u32, 5> key{};
    std::array<float, 13> entry{};
    std::array<float, 9> layout{};
    std::array<float, 48> matrix{};
};
struct LightRing {
    std::array<LightUpdate, 4096> updates;
    std::array<LightTick, 1024> ticks;
    std::atomic<u64> next_update{}, next_tick{};
    std::atomic<LightTick*> now{};     ///< the tick that runs
    std::atomic<u64> car{};            ///< the player's, as the panels have it
    std::array<std::atomic<u64>, 256> checked{};
};
inline LightRing g_light;

/// Whether the object can be read, asked once. The game has just used it itself; this is for a wrong idea of what lies where.
inline bool Checked(u64 at, u64 size) {
    std::atomic<u64>& entry = g_light.checked[((at >> 4) ^ (at >> 13)) % g_light.checked.size()];
    if (entry.load(std::memory_order_relaxed) == at) return true;
    u8 byte;
    for (u64 k = 0; k < size; k += 0x1000)
        if (!Read(at + k, byte)) return false;
    if (!Read(at + size - 1, byte)) return false;
    entry.store(at, std::memory_order_relaxed);
    return true;
}

inline void LightPair(Pair& p, std::array<Snapshot, 2>& two, u64 at, bool car) {
    p = {};
    p.at = at;
    const HudSteady::Two now = HudSteady::ReadTwo(at + (car ? 0x20 : 0x8));
    p.snapshot = now.snapshot;
    std::memcpy(p.weight.data(), now.weight.data(), 8);
    FindSlots(p, car);
    for (size_t i = 0; i < 2; ++i) {
        if (p.slot[i] < 0) return;
        p.step[i] = (car ? g_steps.car : g_steps.camera)[size_t(p.slot[i])].load(std::memory_order_relaxed);
        const u8* const from = reinterpret_cast<const u8*>(p.snapshot[i]);
        std::memcpy(two[i].turn.data(), from, 16);
        std::memcpy(two[i].place.data(), from + 0x10, 12);
        if (car) std::memcpy(two[i].more.data(), from + 0x118, 12);
    }
    p.ok = true;
}

inline void PS4_SYSV_ABI LightUpdateHook(u8* panel, u8* context) {
    if (!RytyGt7RaceOnTrack()) {
        HudSteady::Call(panel, context);
        return;
    }
    const u64 begin = __rdtsc();
    HudSteady::Call(panel, context);
    const u64 end = __rdtsc();

    using HudSteady::Get;
    LightRing& l = g_light;
    const u64 number = l.next_update.fetch_add(1, std::memory_order_relaxed);
    LightUpdate& u = l.updates[number % l.updates.size()];
    u.ready.store(0, std::memory_order_release);
    const u64 at = reinterpret_cast<u64>(panel), from = reinterpret_cast<u64>(context);
    u.begin = begin, u.end = end, u.panel = at, u.good = u.drawn = false;
    u.thread = GetCurrentThreadId(), u.picture_thread = g_pictures_seen.thread.load(std::memory_order_relaxed);
    u.picture = g_pictures_seen.now.load(std::memory_order_relaxed), u.picture_ms = g_pictures_seen.ms.load(std::memory_order_relaxed);
    const u64 of_car = Get<u64>(from + 8), race_at = Get<u64>(from + 0x18);
    const u64 status = of_car ? Get<u64>(of_car + 0x10) : 0, race = race_at ? Get<u64>(race_at) : 0;
    const u64 camera = race ? HudSteady::CameraObject(race) : 0, node = Get<u64>(at + 0xa0);
    if (status && camera && node && Checked(status - HudSteady::kCarRing, HudSteady::kCarRing + 0x40) &&
        Checked(camera - HudSteady::kCameraRing, HudSteady::kCameraRing + 0x20) && Checked(node, 0x4d8)) {
        u.camera_slot = Get<s32>(Get<u64>(race + 0x9ae18) + 0x74);
        LightPair(u.camera, u.camera_two, camera, false);
        LightPair(u.car, u.car_two, status, true);
        l.car.store(status - 0x8a70, std::memory_order_relaxed);
        std::memcpy(u.key.data(), panel + 0xa8, sizeof(u.key));
        std::memcpy(u.entry.data(), panel + 0xbc, sizeof(u.entry));
        const u8* const body = reinterpret_cast<const u8*>(node);
        std::memcpy(u.layout.data(), body + 0x3d0, sizeof(u.layout));
        std::memcpy(u.matrix.data(), body + 0x410, sizeof(u.matrix));
        u.drawn = (body[0xc0] & 1) != 0 && body[0x4d0] != 0;
        u.good = u.car.ok && u.camera.ok;
    }
    u.noted = __rdtsc();
    u.ready.store(number + 1, std::memory_order_release);
}

inline void PS4_SYSV_ABI LightTickHook(u8* race, float a, float b) {
    LightRing& l = g_light;
    const u64 number = l.next_tick.fetch_add(1, std::memory_order_relaxed);
    LightTick& t = l.ticks[number % l.ticks.size()];
    t.ready.store(0, std::memory_order_release);
    t.car = t.camera = t.end = 0, t.thread = GetCurrentThreadId();
    l.now.store(&t, std::memory_order_release);
    TickBegins();
    t.begin = __rdtsc();
    g_tick(race, a, b);
    t.end = __rdtsc();
    TickEnds(race);
    l.now.store(nullptr, std::memory_order_relaxed);
    t.ready.store(number + 1, std::memory_order_release);
}
inline void PS4_SYSV_ABI CarSwitchHook(u8* car, u8* info) {
    if (reinterpret_cast<u64>(car) == g_light.car.load(std::memory_order_relaxed))
        if (LightTick* const t = g_light.now.load(std::memory_order_relaxed)) t->car = __rdtsc(); // just before the switch (0x225d062)
    g_car_switch(car, info);
}
/// RYGT_TEST_HUD_GAP=<us>, with the light log: the tick waits that long between the cars' switch and the camera's. Few starts of the game
/// have the panels' updates fall in there by themselves; 400 brings it about in each, to test SHADGT_VR_HUD_STEADY.
inline void HoldGap() {
    static const u32 us = [] {
        const char* const env = std::getenv("RYGT_TEST_HUD_GAP");
        return env ? std::min(u32(std::strtoul(env, nullptr, 10)), 2000u) : 0u;
    }();
    if (us == 0) return;
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until) _mm_pause();
}
inline u8* PS4_SYSV_ABI FrameInfoHook(u8* race, u64 which, u64 a, u8* b, u64 c, u64 d, float x, double y, float z) {
    u8* const info = g_frame_info(race, which, a, b, c, d, x, y, z);
    if (u32(which) == 1) { // the other call, with 0, comes long after
        HoldGap();
        if (LightTick* const t = g_light.now.load(std::memory_order_relaxed)) t->camera = __rdtsc(); // just before the switch
    }
    return info;
}

struct Span { ///< us
    u32 count = 0;
    double sum = 0, least = 0, most = 0;
    void Take(double us) {
        least = count ? std::min(least, us) : us, most = count ? std::max(most, us) : us;
        ++count, sum += us;
    }
    double Mean() const { return count ? sum / count : 0; }
};
struct Timing {
    Span to_car, window, tick;                                     ///< the tick: begin to the car's switch, that to the camera's, all of it
    Span from_begin, from_car, from_camera, before_end, pass, gap; ///< a pass: its begin from the tick's points; its length; from the window
    std::array<u32, 5> phase{};                                    ///< updates that begin in: idle, begin to car, car to camera, camera to end, unknown
    u32 in_window = 0, same_thread = 0, updates = 0;
};

/// The log's own thread: makes lines from the ring.
struct LightReader {
    struct Tick {
        u64 number, begin, car, camera, end;
        u32 thread;
    };
    std::array<Tick, 256> ticks{}; ///< the last ones, by their number
    u64 tick_next = 0, update_next = 0, lost = 0;
    u64 tsc_0 = 0;
    double ms_0 = 0, per_ms = 0;
    u64 pass_begin = 0, pass_end = 0;
    Timing timing;

    double Ms(u64 tsc) const { return ms_0 + double(s64(tsc - tsc_0)) / per_ms; }
    double Us(u64 from, u64 to) const { return double(s64(to - from)) / per_ms * 1000; }
    /// The last tick that began before this, or null.
    const Tick* Before(u64 tsc) const {
        for (u64 n = tick_next; n > 0 && n + ticks.size() > tick_next; --n) {
            const Tick& t = ticks[(n - 1) % ticks.size()];
            if (t.number == n && s64(tsc - t.begin) >= 0) return &t;
        }
        return nullptr;
    }
    const Tick* Number(u64 n) const {
        const Tick* const t = n ? &ticks[(n - 1) % ticks.size()] : nullptr;
        return t && t->number == n ? t : nullptr;
    }
    TickTimes At(u64 tsc) const {
        TickTimes t;
        if (const Tick* const k = Before(tsc)) {
            const bool over = s64(tsc - k->end) >= 0;
            const Tick* const last = over ? k : Number(k->number - 1);
            t.begun = k->number, t.ended = over ? k->number : k->number - 1;
            t.begun_ms = Ms(k->begin), t.ended_ms = last ? Ms(last->end) : 0, t.thread = k->thread;
        }
        return t;
    }

    void TakeTicks(bool racing) {
        const u64 written = g_light.next_tick.load(std::memory_order_acquire);
        if (written > tick_next + g_light.ticks.size() / 2) tick_next = written - g_light.ticks.size() / 2;
        for (; tick_next < written; ++tick_next) {
            const LightTick& from = g_light.ticks[tick_next % g_light.ticks.size()];
            if (from.ready.load(std::memory_order_acquire) != tick_next + 1) return; // it still runs
            Tick& t = ticks[tick_next % ticks.size()];
            t = {tick_next + 1, from.begin, from.car, from.camera, from.end, from.thread};
            if (!racing) continue;
            timing.tick.Take(Us(t.begin, t.end));
            if (t.car) timing.to_car.Take(Us(t.begin, t.car));
            if (t.car && t.camera) timing.window.Take(Us(t.car, t.camera));
        }
    }

    /// The pass before is whole: how far was it from the nearest stretch between a tick's two switches?
    void EndPass() {
        if (!pass_begin) return;
        timing.pass.Take(Us(pass_begin, pass_end));
        double nearest = 1e9;
        const Tick* const last = Before(pass_end);
        for (u64 n = last ? last->number + 1 : 0; last && n > 0 && n + 3 > last->number; --n) { // the next one, too
            const Tick* const t = Number(n);
            if (!t || !t->car || !t->camera) continue;
            const double before = Us(pass_end, t->car), after = Us(t->camera, pass_begin);
            nearest = std::min(nearest, std::max({before, after, 0.0}));
        }
        if (nearest < 1e9) timing.gap.Take(nearest), timing.in_window += nearest == 0.0;
        pass_begin = 0;
    }

    void TimingLine(const State& s) {
        const Timing& t = timing;
        std::array<char, 1500> text;
        size_t used = 0;
        const auto span = [&](const char* name, const Span& one) { Add(text, used, "%s %.1f (%.1f to %.1f)", name, one.Mean(), one.least, one.most); };
        Add(text, used, "timing race %u, us, mean (least to most) | %u ticks: ", s.race, t.tick.count);
        span("begin to the car's switch", t.to_car), span(", from there to the camera's", t.window), span(", whole", t.tick);
        Add(text, used, " | %u passes begin: ", t.pass.count);
        span("after the tick's begin", t.from_begin), span(", after the car's switch", t.from_car), span(", after the camera's", t.from_camera);
        span(", before the tick's end", t.before_end), span("; they last", t.pass);
        span(" | from a pass to the nearest stretch between the switches", t.gap);
        Add(text, used, ", %u passes touch one | updates that begin with no tick %u, before the car's switch %u, BETWEEN THE SWITCHES %u, after the camera's %u, unknown %u; "
            "on the tick's thread %u of %u", t.in_window, t.phase[0], t.phase[1], t.phase[2], t.phase[3], t.phase[4], t.same_thread, t.updates);
        if (lost) Add(text, used, " | %llu updates lost", static_cast<unsigned long long>(lost));
        Say(text.data());
        timing = {}, lost = 0;
    }

    static Look MakeLook(const LightUpdate& u, double ms) {
        Look look;
        look.ms = ms, look.camera_slot = u.camera_slot, look.thread = u.thread;
        look.picture = u.picture, look.picture_ms = u.picture_ms, look.picture_same = u.picture_thread == u.thread;
        if (!u.good) return look;
        look.car = u.car, look.camera = u.camera;
        look.car.ok = look.camera.ok = false; // until it is worked out
        Blend(look.car, u.car_two), Blend(look.camera, u.camera_two);
        look.key = u.key, look.key[4] &= 0xff;
        look.entry = u.entry, look.layout = u.layout, look.matrix = u.matrix;
        look.panel_ok = look.node_ok = true, look.drawn = u.drawn;
        return look;
    }

    void TakeUpdate(State& s, const LightUpdate& u) {
        const double ms = Ms(u.begin);
        std::scoped_lock lock{s.lock};
        if (!s.racing) Enter(s, ms), timing = {}, pass_begin = 0;
        if (ms - s.window.from > 10000) Summary(s, ms, "10 s of"), TimingLine(s);
        const Look before = MakeLook(u, ms);
        Look after = before;
        after.ms = Ms(u.end);
        TickTimes t0 = At(u.begin);
        const TickTimes t1 = At(u.end);
        const Tick* const tick = Before(u.begin);
        const Tick* const last = Before(u.end);
        for (const Tick* const t : {tick, last})
            if (t && t->car && t->camera && s64(t->camera - u.begin) > 0 && s64(u.end - t->car) > 0) t0.switching = true;
        const bool new_pass = Note(s, u.panel, before, after, t0, t1);
        s.window.own_ms += Us(u.end, u.noted) / 1000;
        if (!after.drawn) return;
        ++timing.updates;
        if (tick) {
            s.window.tick_ms += Us(tick->begin, tick->end) / 1000;
            timing.same_thread += t0.Running() && tick->thread == u.thread;
            ++timing.phase[!t0.Running() ? 0 : !tick->car || !tick->camera ? 4 : s64(u.begin - tick->car) < 0 ? 1 : s64(u.begin - tick->camera) < 0 ? 2 : 3];
        }
        if (new_pass) {
            EndPass();
            pass_begin = u.begin;
            // The tick whose switch of the camera is nearest: the one that runs or ran last, or the next.
            const Tick* closest = tick;
            if (const Tick* const next = tick ? Number(tick->number + 1) : nullptr; next && next->camera && tick->camera &&
                std::abs(Us(u.begin, next->camera)) < std::abs(Us(u.begin, tick->camera))) closest = next;
            if (closest) {
                timing.from_begin.Take(Us(closest->begin, u.begin)), timing.before_end.Take(Us(u.begin, closest->end));
                if (closest->car) timing.from_car.Take(Us(closest->car, u.begin));
                if (closest->camera) timing.from_camera.Take(Us(closest->camera, u.begin));
            }
        }
        pass_end = u.end;
    }

    void Turn() {
        State& s = g_state;
        const u64 tsc = __rdtsc();
        const double ms = Now();
        if (tsc_0 == 0) {
            tsc_0 = tsc, ms_0 = ms;
            return;
        }
        per_ms = double(tsc - tsc_0) / (ms - ms_0);
        TakeTicks(s.racing);
        const u64 until = tsc - u64(per_ms * 100); // the ticks around it are whole by then
        const u64 written = g_light.next_update.load(std::memory_order_acquire);
        if (const u64 most = g_light.updates.size() - 256; written > update_next + most) lost += written - most - update_next, update_next = written - most;
        for (; update_next < written; ++update_next) {
            const LightUpdate& u = g_light.updates[update_next % g_light.updates.size()];
            if (u.ready.load(std::memory_order_acquire) != update_next + 1 || s64(u.end - until) > 0) break;
            TakeUpdate(s, u);
        }
        if (s.racing && update_next == written && !RytyGt7RaceOnTrack()) {
            std::scoped_lock lock{s.lock};
            EndPass();
            Leave(s, ms);
            TimingLine(s);
        }
        std::scoped_lock lock{g_pictures_seen.lock};
        TellEnds(g_pictures_seen);
    }
};

inline void StartLight() {
    std::thread{[] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        static LightReader reader;
        for (;; Sleep(250)) reader.Turn();
    }}.detach();
}

} // namespace Vulkan::RytyVr::HudLog
#endif
