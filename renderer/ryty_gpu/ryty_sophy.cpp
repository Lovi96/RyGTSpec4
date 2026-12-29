// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-464: Gran Turismo Sophy drives the computer cars of the PS4 game (GT7 1.71 or 1.73).
//
// SHADGT_GT7_SOPHY_DIR=<folder> turns it on (SHADGT_GT7_SOPHY=0 turns it off again). The folder holds three
// files of the player's own PS5 copy of GT7 1.71, laid out as there: eboot.bin, contents\0\8\PMRUT (the agent's
// description) and contents\9\M\6JKA3 (its network). Nothing of the PS5 game is part of RyGT: the files are
// read when the first race starts (ryty_sophy_core.cpp runs them).
//
// The PS4 game has what Sophy needs, left over from its development and unused in the shop version:
//  - a record of every car's state and data, in the PS5 game's layout, and a function that fills them
//    (Version::fill), which nothing calls;
//  - a command entry for every car: throttle, brake and steering that replace the game's own driver.
// Each frame of a race the records are filled. Ten times a second a copy of them goes to a thread of its
// own, which asks Sophy; its answer is written to the command entries in the next frame. The player's car is
// left alone. When Sophy cannot go on (no PS5 copy, a track without lines, an error) the entries are given
// back and the game's own drivers take over again.
//
// DIAG-GT7-465: SHADGT_DIAG_GT7_SOPHY_LOG=<file> writes one line for every car and decision (diagnostics builds).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <immintrin.h>
#include <mutex>
#include <string>
#include "common/diagnostics.h"
#include "common/types.h"
#include "ryty_gpu/native/entry_hook.h"
#include "ryty_gpu/ryty_sophy.h"
#include "ryty_gpu/ryty_vr_places.h"

namespace Vulkan {
bool RytyGt7RaceBeforeStart(); // FIX-GT7-339, ryty_game_patch.cpp
}

namespace RytySophy {
namespace {

// The PS4 game's code and variables (eboot addresses), and the fields of its main object that moved.
struct Version {
    u64 frame;      // a per-frame update; the race's own is the call with the object at engine_frame_list
    u64 fill;       // (records*, race*, records + 0x18d10, float seconds): fills the records
    u64 player_car; // int (int, void*): the index of the player's car
    u64 engine;     // [[this]] is the game's main object
    u64 engine_race, engine_service, engine_frame_list, engine_drivers; // in the main object
    u64 engine_speed; // there: how many race steps of 1/60 s a frame makes (float), 8 in fast forward
    // FIX-GT7-350: how the game runs a frame's race steps.
    u64 steps;             // void (main object, int): sets how many
    u64 tasks_begin;       // void (tasks, 0, 1)
    u64 tasks_run;         // void (tasks*, float seconds): makes them
    u64 engine_tasks;      // the tasks, in the main object
    u64 step_scale;        // [this] + 0x20: how many steps 1/60 s has, 1 but for FEAT-GT7-317 (float)
};
constexpr Version k171{0x2364960, 0x1c9f110, 0x1f4b890, 0x6355c48, 0x2558, 0x2e7a0, 0x9c3a8, 0x364e8, 0x99834, 0x1ee71c0, 0x3049220, 0x3047f00, 0x2eaa8, 0x58faaf0};
// FEAT-GT7-821: the bytes below and all other offsets in this file are the same in 1.73.
constexpr Version k173{0x208a190, 0x1ab7aa0, 0x1d4cbf0, 0x6810688, 0x2560, 0x2e7c0, 0x9c5e8, 0x369e8, 0x99a74, 0x1d03630, 0x31697d0, 0x31684f0, 0x2eac8, 0x5cfe620};
const Version* g_version = &k171; // set by Install, before anything reads it
constexpr u8 kFrameBytes[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
constexpr u8 kFillBytes[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec};
constexpr u8 kStepsBytes[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec};
constexpr u8 kTasksBeginBytes[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28};
constexpr u8 kTasksRunBytes[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x78};
constexpr u8 kPlayerCarBytes[] = {0x55, 0x48, 0x89, 0xe5, 0xb8, 0xff, 0xff, 0xff, 0xff, 0x85, 0xff, 0x7e, 0x2a, 0x48, 0x8b, 0x8e};
// In the records object ([[engine + engine_service] + 8]).
constexpr u64 kSpecs = 0x470, kSpecsSize = kSpecSize * kMaxCars + kMaxCars; // the cars' data
constexpr u64 kStates = 0x4540, kStatesHead = 0x6b0, kStateStride = 0x2d0;
constexpr u64 kStatesSize = kStatesHead + kStateStride * kMaxCars;
constexpr u64 kPlayerIndex = 0x444, kFillWork = 0x18d10, kCommandsOn = 0x18cec;
constexpr u64 kSpecsFilled = 0x18cee; // the game fills the cars' data once and notes it here
constexpr u64 kSpecMass = 0x34;
constexpr u64 kEntries = 0x3814, kEntryStride = 0x54, kActive = 0x3ea4;
// In a command entry.
constexpr u64 kEntryOn = 0x1c, kEntryScale = 0x20; // the command in use
constexpr u64 kEntryCommand = 0x24, kEntryPending = 0x48, kEntryLife = 0x4c, kEntryKeep = 0x50, kActiveOn = 0x1c;
// In a car's state.
constexpr u64 kStatePosition = 0, kStateSpeed = 0x9c, kStateGear = 0xb0, kStateDistance = 0xb8,
              kStateEdges = 0x13c, kStateControls = 0x164, kStateOff = 0x2a4, kStateHitCar = 0x2b2,
              kStateHitWall = 0x2b3, kStatePit = 0x2b9, kStateThere = 0x2c2;

constexpr double kDecision = 0.1; // Sophy decides ten times a second, as in the PS5 game
constexpr float kDecisionSteps = 6.0f; // which is every six race steps

using FrameFn = u64 PS4_SYSV_ABI (*)(u64, u64, u64, u64, u64, u64, __m128, __m128, __m128, __m128, __m128, __m128, __m128, __m128);
using FillFn = void PS4_SYSV_ABI (*)(u64, u64, u64, float);
using StepsFn = void PS4_SYSV_ABI (*)(u64, s32);
using TasksBeginFn = void PS4_SYSV_ABI (*)(u64, u64, u32);
using TasksRunFn = void PS4_SYSV_ABI (*)(u64, float);
using PlayerCarFn = s32 PS4_SYSV_ABI (*)(s32, u64);

u8* g_base = nullptr;
FrameFn g_frame_original = nullptr;
StepsFn g_steps_original = nullptr; // FIX-GT7-350
double g_steps_time = 0.0;          // the seconds of the race that its last steps took
std::string g_ps5;
bool g_all_tracks = false;
bool g_official_only = true; // FEAT-GT7-333
bool g_sign = true; // FEAT-GT7-467
std::atomic<int> g_driven_count{0}; // FEAT-GT7-468: for the sign in the headset
std::FILE* g_log = nullptr;

bool Readable(u64 address, u64 size) {
    // The range may lie over several regions (pages of one block with different protection).
    if (address < 0x10000) return false;
    const u64 end = address + size;
    do {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            return false;
        }
        address = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize;
    } while (address < end);
    return true;
}
template <typename T>
T At(u64 address) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(address), sizeof(T));
    return v;
}
// A pointer in the game's memory: 0 if it cannot be read.
u64 Ptr(u64 address) {
    return address && Readable(address, 8) ? At<u64>(address) : 0;
}
u64 Game(u64 eboot_va) {
    return reinterpret_cast<u64>(g_base) + Native::kEbootToExe + eboot_va;
}
double Seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- the track's lines ---------------------------------------------------------------------------------

// A line object: the count, "closed", the side, the bytes a point, the packing, the scale, three offsets,
// the points (+0x28) and each point's distance along the track (+0x30). Packed coordinates are big-endian.
bool ReadLine(u64 object, TrackLine& line, u8& side) {
    if (!Readable(object, 0x38)) return false;
    const u32 count = At<u32>(object);
    side = At<u8>(object + 5);
    const u8 stride = At<u8>(object + 6), packing = At<u8>(object + 7);
    const float scale = At<float>(object + 8);
    const u64 data = At<u64>(object + 0x28), distances = At<u64>(object + 0x30);
    const u64 point_size = packing ? stride : 12;
    if (count < 8 || count > 200000 || !point_size || !Readable(data, count * point_size) ||
        !Readable(distances, count * 4ull)) {
        return false;
    }
    line.resize(count);
    for (u32 i = 0; i < count; ++i) {
        const u8* p = reinterpret_cast<const u8*>(data + i * point_size);
        float xyz[3] = {};
        if (!packing) {
            std::memcpy(xyz, p, 12);
        } else {
            const u8* end = p + stride;
            u32 widths = packing;
            for (int axis = 0; axis < 3; ++axis, widths >>= 2) {
                const u32 width = widths & 3;
                if (p + width > end) return false;
                s32 v = 0;
                if (width == 1) v = static_cast<s8>(p[0]);
                if (width == 2) v = static_cast<s16>(p[0] << 8 | p[1]);
                if (width == 3) v = static_cast<s32>(static_cast<u32>(p[0] << 24 | p[1] << 16 | p[2] << 8)) >> 8;
                p += width;
                xyz[axis] = static_cast<float>(v) * scale + At<float>(object + 0xc + axis * 4);
            }
        }
        line[i] = {xyz[0], xyz[1], xyz[2], At<float>(distances + i * 4ull)};
    }
    return true;
}

// The game's number for the track and layout of this race (11 = High Speed Ring, 16 = Fuji, 896 = Autopolis),
// kept in two of the race's objects. FIX-GT7-466: each place is read on its own (-1 if it is not there): in some
// races they are not both there, or not yet, and "not read" was taken for "a track Sophy does not know".
struct CourseNumbers {
    int a = -1, b = -1;
    bool Any() const { return a > 0 || b > 0; }
};
CourseNumbers ReadCourseNumbers(u64 race) {
    CourseNumbers n;
    const u64 a = Ptr(race + 0x60), b = Ptr(Ptr(race + 0x30) + 0x4b8);
    if (a && Readable(a + 0x48, 4)) n.a = At<std::int32_t>(a + 0x48);
    if (b && Readable(b + 0x40, 4)) n.b = At<std::int32_t>(b + 0x40);
    if (n.a <= 0 || n.a > 100000) n.a = -1;
    if (n.b <= 0 || n.b > 100000) n.b = -1;
    return n;
}

// FEAT-GT7-333: layouts of Sophy's training that Polyphony never lets her race on, neither in GT7's custom and
// world races nor in the Power Pack. On High Speed Ring reversed her cars weave and spin.
bool TrainedButNotOffered(int course) {
    switch (course) {
    case 451:  // Tokyo Expressway, East Counterclockwise
    case 601:  // Dragon Trail, Seaside reversed
    case 747:  // Deep Forest reversed
    case 837:  // Fuji, Short Course
    case 853:  // Dragon Trail, Gardens reversed
    case 898:  // Autopolis, Shortcut Course
    case 1034: // Trial Mountain reversed
    case 1069: // High Speed Ring reversed
    case 1328: // Eiger Nordwand reversed
    case 1339: // Nuerburgring Endurance reversed
        return true;
    default:
        return false;
    }
}

// FIX-GT7-338: layouts of the Power Pack's Sophy races that are not in the list of her training. She drives them on the PS5.
bool InPowerPackOnly(int course) {
    switch (course) {
    case 4:    // Daytona, Tri-Oval
    case 122:  // Willow Springs, Big Willow
    case 351:  // Tokyo Expressway, Central Clockwise
    case 453:  // Sardegna, Windmills
    case 599:  // Sardegna, Windmills reversed
    case 1292: // Grand Valley, Highway 1
    case 1299: // Grand Valley, South
    case 1309: // Lake Louise, Long Track
        return true;
    default:
        return false;
    }
}

// The lap's length from its centre line. On some tracks the line's first point carries it (and is really at 0), on others
// the last, which is the first again. FIX-GT7-352: on others still both are at 0 (Watkins Glen's short course), and
// the last part, from the point with the largest distance to the first one, is missing: 37 m at Watkins Glen. The
// cars that start behind that part braked and turned into the wall before it.
float LapLength(const TrackLine& centre) {
    float length = 0.0f;
    for (size_t i = 0; i < centre.size(); ++i) {
        const auto& a = centre[i];
        const auto& b = centre[(i + 1) % centre.size()];
        length = std::max(length, a[3]);
        if (b[3] >= a[3]) continue;
        const float part = std::hypot(b[0] - a[0], b[1] - a[1], b[2] - a[2]);
        if (part < 500.0f) length = std::max(length, a[3] + part - b[3]); // more: a course that is no lap
    }
    return length;
}

// The race's track: a centre line and two edges, each point with its distance along the track.
bool ReadTrack(u64 course, Track& track) {
    if (!Readable(course, 0x70)) return false;
    const u64 centres = At<u64>(course + 0x38), edges_a = At<u64>(course + 0x58), edges_b = At<u64>(course + 0x28);
    const u32 centre_count = At<u32>(course + 0x24), count_a = At<u32>(course + 0x60), count_b = At<u32>(course + 0x1c);
    u8 side = 0;
    if (!centre_count || centre_count > 64 || !ReadLine(Ptr(centres), track.centre, side)) return false;
    const bool use_a = edges_a && count_a > 0 && count_a < 8;
    const u64 edges = use_a ? edges_a : edges_b;
    const u32 edge_count = use_a ? count_a : count_b;
    if (!edges || edge_count < 2 || edge_count > 8 || !Readable(edges, edge_count * 8ull)) return false;
    bool right = false, left = false;
    for (u32 i = 0; i < edge_count; ++i) {
        TrackLine line;
        if (!ReadLine(At<u64>(edges + i * 8ull), line, side)) continue;
        if (side == 0) track.right = std::move(line), right = true;
        if (side == 1) track.left = std::move(line), left = true;
    }
    if (!right || !left) return false;
    track.length = LapLength(track.centre);
    for (TrackLine* line : {&track.right, &track.left, &track.centre}) {
        if ((*line)[0][3] > (*line)[1][3]) (*line)[0][3] = 0.0f;
        const auto& a = line->front();
        const auto& b = line->back();
        if (std::fabs(a[0] - b[0]) + std::fabs(a[1] - b[1]) + std::fabs(a[2] - b[2]) < 1e-3f) line->pop_back();
    }
    return track.length > 100.0f && track.length < 100000.0f;
}

// FIX-GT7-353: she sees a track's edges but not how high a kerb is. At the chicane near the end of Tokyo Expressway's
// South Clockwise the edges lie on the far side of the two sausage kerbs: she cut across them at 145 km/h, the first
// threw the car into the air, and it landed in the barrier behind the second. There the edge is moved inwards for her,
// so that the kerbs lie outside. That alone kept her off the kerbs, but she braked for it too late and hit the outer
// wall at about 100 km/h: without the kerbs the chicane is a turn of 50 m radius. So her speed is limited there too.
constexpr int kKerbCourse = 362;

float Setting(const char* set, float otherwise, float least, float most) {
    return set && *set ? std::clamp(std::strtof(set, nullptr), least, most) : otherwise;
}

void KeepOffKerbs(Track& track) {
    if (track.course != kKerbCourse && track.course_other != kKerbCourse) return;
    // Tuned in the game: at 80 km/h she uses the flat kerbs with these and stays off the sausages.
    static const float first = Setting(std::getenv("SHADGT_GT7_SOPHY_KERB_MARGIN_RIGHT"), 0.3f, 0.0f, 5.0f);
    static const float second = Setting(std::getenv("SHADGT_GT7_SOPHY_KERB_MARGIN"), 1.4f, 0.0f, 5.0f);
    struct Kerb {
        TrackLine& edge;
        float from, to; // metres along the lap
        float metres;
    };
    for (const Kerb& kerb : {Kerb{track.left, 4380.0f, 4412.0f, first}, Kerb{track.right, 4406.0f, 4440.0f, second}}) {
        for (auto& point : kerb.edge) {
            if (point[3] < kerb.from || point[3] > kerb.to) continue;
            const auto away = [&](const auto& c) { return std::hypot(c[0] - point[0], c[2] - point[2]); };
            const auto& middle = *std::min_element(track.centre.begin(), track.centre.end(),
                                                   [&](const auto& a, const auto& b) { return away(a) < away(b); });
            const float distance = away(middle);
            if (distance < 1.0f) continue;
            // the full width in the middle of the kerb, less and less towards its ends
            const float part = std::min({1.0f, (point[3] - kerb.from) / 8.0f + 0.2f, (kerb.to - point[3]) / 8.0f + 0.2f});
            const float move = std::min(kerb.metres * part, distance - 1.0f) / distance;
            point[0] += (middle[0] - point[0]) * move;
            point[2] += (middle[2] - point[2]) * move;
        }
    }
}

// Brakes for the chicane in her place where she is too fast for it. Speeds in m/s, the distance along the lap in metres.
void SlowForKerbs(float distance, float speed, float& throttle, float& brake) {
    constexpr float kFrom = 4150.0f, kTurn = 4385.0f, kEnd = 4430.0f, kBraking = 6.5f;
    static const float most = Setting(std::getenv("SHADGT_GT7_SOPHY_KERB_SPEED"), 80.0f, 0.0f, 300.0f) / 3.6f;
    if (most <= 0.0f || distance < kFrom || distance > kEnd) return;
    const float allowed = std::sqrt(most * most + 2.0f * kBraking * std::max(0.0f, kTurn - distance));
    const float over = speed - allowed;
    throttle = std::min(throttle, std::clamp(-over / 2.0f, 0.0f, 1.0f));
    // in the turn itself the tyres are needed for turning: only a clear excess is braked away there
    if (const float excess = distance < kTurn ? over : over - 2.0f; excess > 0.0f) brake = std::max(brake, std::min(excess / 2.0f, 1.0f));
}

// ---- Sophy's thread ----------------------------------------------------------------------------------------

struct Shared {
    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable done; // FIX-GT7-350: a step is over
    // to the thread
    bool race_waiting = false, step_waiting = false;
    Track track;
    u64 race_id = 0;
    std::vector<u8> states = std::vector<u8>(kStatesSize), specs = std::vector<u8>(kSpecsSize);
    int cars = 0;
    std::vector<int> drive;
    double asked = 0.0;
    // from the thread
    bool busy = false;
    bool race_ready = false, race_failed = false;
    bool answer = false;
    u64 answer_race = 0;
    std::vector<int> answer_drive;
    u8 commands[kCommandSize * kMaxCars] = {};
    bool gone = false; // Sophy cannot be loaded at all: nothing more is tried
};
Shared g;

void Line(const u8* state, int car, bool driven, double time, std::array<float, 2> out, double ms) {
    const auto f = [&](u64 o) {
        float v;
        std::memcpy(&v, state + o, 4);
        return v;
    };
    s32 gear;
    std::memcpy(&gear, state + kStateGear, 4);
    std::fprintf(g_log, "%.3f,%d,%d,%.2f,%.2f,%.2f,%.2f,%d,%d,%d,%.4f,%.3f,%.3f,%d,%.4f,%.4f,%.2f\n", time, car, driven,
                 f(kStateDistance), f(kStateSpeed), f(kStateEdges), f(kStateEdges + 4),
                 state[kStateOff] + state[kStateOff + 1] + state[kStateOff + 2] + state[kStateOff + 3],
                 state[kStateHitWall], state[kStateHitCar], f(kStateControls), f(kStateControls + 4),
                 f(kStateControls + 8), gear, out[0], out[1], ms);
}

DWORD WINAPI Thread(void*) {
    Core core;
    bool loaded = false;
    std::vector<u8> states(kStatesSize), specs(kSpecsSize);
    std::vector<int> drive;
    Track track;
    u8 commands[kCommandSize * kMaxCars];
    const double begin = Seconds();
    for (;;) {
        bool race = false;
        u64 race_id = 0;
        int cars = 0;
        {
            std::unique_lock lock(g.mutex);
            g.busy = false;
            g.wake.wait(lock, [] { return g.race_waiting || g.step_waiting; });
            g.busy = true;
            race_id = g.race_id;
            if (g.race_waiting) {
                race = true;
                track = std::move(g.track);
                g.race_waiting = g.step_waiting = false;
            } else {
                states.swap(g.states);
                specs.swap(g.specs);
                drive = g.drive;
                cars = g.cars;
                g.step_waiting = false;
            }
        }
        std::string error;
        try {
        if (race) {
            if (!loaded) {
                const double t = Seconds();
                loaded = core.Load(g_ps5, error);
                if (!loaded) {
                    std::fprintf(stderr, "[sophy] FEAT-GT7-464: Sophy is off: %s\n", error.c_str());
                    std::lock_guard lock(g.mutex);
                    g.gone = g.race_failed = true;
                    return 0;
                }
                std::fprintf(stderr, "[sophy] FEAT-GT7-464: the PS5 program and the network are loaded (%.2f s)\n", Seconds() - t);
            }
            // The second number can be another one (15 on Tokyo's 351), so it only counts here when the first is missing.
            const bool power_pack = InPowerPackOnly(track.course >= 0 ? track.course : track.course_other);
            if (!g_all_tracks && !power_pack && !core.Knows(track.course) && !core.Knows(track.course_other)) {
                if (track.course < 0 && track.course_other < 0) {
                    std::fprintf(stderr, "[sophy] FIX-GT7-466: this race's track number could not be read: the game's own drivers\n");
                } else {
                    std::fprintf(stderr, "[sophy] FEAT-GT7-464: Sophy was not trained on this track (number %d or %d): the game's own drivers\n",
                                 track.course, track.course_other);
                }
                std::lock_guard lock(g.mutex);
                g.race_failed = true;
                continue;
            }
            if (!g_all_tracks && g_official_only &&
                (TrainedButNotOffered(track.course) || TrainedButNotOffered(track.course_other))) {
                std::fprintf(stderr, "[sophy] FEAT-GT7-333: GT7 does not offer Sophy on this track (number %d or %d): the game's own drivers\n",
                             track.course, track.course_other);
                std::lock_guard lock(g.mutex);
                g.race_failed = true;
                continue;
            }
            const bool ok = core.StartRace(track, error);
            if (ok) {
                std::fprintf(stderr, "[sophy] FEAT-GT7-464: Sophy drives on this track (%.0f m, %zu points)\n",
                             static_cast<double>(track.length), track.centre.size());
            } else {
                std::fprintf(stderr, "[sophy] FEAT-GT7-464: no Sophy in this race: %s\n", error.c_str());
            }
            std::lock_guard lock(g.mutex);
            (ok ? g.race_ready : g.race_failed) = true;
            continue;
        }
        const double t = Seconds();
        const bool ok = core.Step(states.data() + kStatesHead, kStateStride, specs.data(), cars, drive, commands, error);
        const double ms = (Seconds() - t) * 1000.0;
        if (!ok) std::fprintf(stderr, "[sophy] FEAT-GT7-464: Sophy stopped in this race: %s\n", error.c_str());
        if (Common::DiagnosticsBuilt && g_log && ok) {
            for (int c = 0; c < cars; ++c) {
                const auto at = std::find(drive.begin(), drive.end(), c);
                const bool driven = at != drive.end();
                Line(states.data() + kStatesHead + kStateStride * c, c, driven, t - begin,
                     driven ? core.LastOutput(at - drive.begin()) : std::array<float, 2>{}, ms);
            }
            std::fflush(g_log);
        }
        std::lock_guard lock(g.mutex);
        if (!ok) {
            g.race_failed = true;
            g.race_ready = false;
        } else if (race_id == g.race_id) {
            std::memcpy(g.commands, commands, sizeof(commands));
            g.answer_drive = drive;
            g.answer_race = race_id;
            g.answer = true;
        }
        g.done.notify_one();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[sophy] FEAT-GT7-464: Sophy is off: %s\n", e.what());
            std::lock_guard lock(g.mutex);
            g.gone = g.race_failed = true;
            return 0;
        }
    }
}

// ---- in the game's own thread -------------------------------------------------------------------------------

struct Racing {
    u64 race = 0, course = 0, records = 0;
    bool asked_for_race = false;
    bool driving = false;        // command entries are in use
    std::vector<int> driven;     // the cars whose entries are in use
    std::vector<int> named;      // the cars whose names are marked
    double last_frame = 0.0, since_decision = 0.0, last_answer = 0.0;
    float last_position[3] = {};
    bool told_no_track = false;
    double number_asked = 0.0;   // FIX-GT7-466: since when the track's number is waited for
    bool kerbs = false;          // FIX-GT7-353: the track with the kerbs she does not see
    bool specs_there = false;    // the cars' data was filled with the cars in place
    bool told_bad = false;       // FIX-GT7-340
};
Racing r;

// FIX-GT7-791: takes a car's command away, as the game's own function for it does (0x1c8d8a0). The next command
// and the one in use are separate: the game copies the first over the second and keeps using that until it is
// cleared. Left there it came back with the next race's first command for any car, also on the car that had
// become the player's in the meantime (a race with fewer cars): that car no longer took pedals, gears or steering.
void ClearEntry(u64 records, int car) {
    u8* entry = reinterpret_cast<u8*>(records + kEntries + car * kEntryStride);
    std::memset(entry, 0, kEntryScale);
    const float one = 1.0f;
    std::memcpy(entry + kEntryScale, &one, sizeof(one));
    entry[kEntryPending] = 0;
}

// FEAT-GT7-467: a car Sophy drives shows it wherever the game shows its driver: "(Sophy)" after the name
// ("T. Reyes (Sophy)": the standings of a race on a screen, the results) and Polyphony's own flag in place of the
// country's (also in the tag over a car, which is all the headset shows). Both are in the engine's list of the race's
// drivers, one entry a car, which the game's displays read again and again. They go back when Sophy lets the car go.
constexpr u64 kDriverStride = 0x238, kDriverSlot = 0x11, kDriverName = 0x1c, kDriverCountry = 0x3c;
constexpr std::size_t kDriverNameSize = 32;
constexpr char kNameMark[] = " (Sophy)";
constexpr std::size_t kNameMarkSize = sizeof(kNameMark) - 1;
constexpr char kSophyFlag[4] = {'P', 'D', 'I', 0}; // the game's code for Polyphony's flag; no driver of its own has it
char g_countries[kMaxCars][4] = {};                // the codes the flag replaced

void MarkName(int car, bool on) {
    if (!g_sign || car < 0 || car >= kMaxCars) return;
    const u64 list = Ptr(Ptr(Ptr(Game(g_version->engine))) + g_version->engine_drivers);
    if (!list) return;
    const u64 entry = list + car * kDriverStride;
    if (!Readable(entry, kDriverCountry + 4) || At<u8>(entry + kDriverSlot) != car) return;
    char* name = reinterpret_cast<char*>(entry + kDriverName);
    const std::size_t length = strnlen(name, kDriverNameSize);
    if (length == 0 || length >= kDriverNameSize) return;
    const bool marked = length > kNameMarkSize && !std::memcmp(name + length - kNameMarkSize, kNameMark, kNameMarkSize);
    if (on && !marked && length + kNameMarkSize < kDriverNameSize) {
        // The game may read the name at any moment: the new end is written first, the old end goes last.
        std::memcpy(name + length + 1, kNameMark + 1, kNameMarkSize); // with its closing zero
        name[length] = kNameMark[0];
    } else if (!on && marked) {
        name[length - kNameMarkSize] = 0;
    }
    char* country = reinterpret_cast<char*>(entry + kDriverCountry);
    const bool flagged = !std::memcmp(country, kSophyFlag, 4);
    if (on && !flagged) {
        std::memcpy(g_countries[car], country, 4);
        std::memcpy(country, kSophyFlag, 4);
    } else if (!on && flagged) {
        std::memcpy(country, g_countries[car], 4);
    }
}

// FIX-GT7-340: neither infinite nor "not a number". By its bits, whatever the compiler assumes about floats.
bool Finite(const u8* value) {
    u32 bits;
    std::memcpy(&bits, value, sizeof(bits));
    return (bits & 0x7f800000u) != 0x7f800000u;
}

// FIX-GT7-340: one line a race on which value of which car went bad, from what the game's records say now.
void TellBad(int car, const u8* command, const u8* states) {
    if (r.told_bad) return;
    r.told_bad = true;
    float c[3];
    std::memcpy(c, command, sizeof(c));
    std::fprintf(stderr, "[sophy] FIX-GT7-340: car %d got no valid command (%g %g %g), the game drives it. Bad values (car:field):", car,
                 c[0], c[1], c[2]);
    // The fields of a state that are floats and that she reads.
    constexpr struct { u64 from, to; } kFloats[]{{0x0, 0xac}, {0xb8, 0xbc}, {0x134, 0x174}, {0x180, 0x194}, {0x1a4, 0x1f4}};
    int told = 0;
    for (int i = 0; i < kMaxCars; ++i) {
        const u8* state = states + kStatesHead + kStateStride * i;
        if (!state[kStateThere]) continue;
        for (const auto& range : kFloats) {
            for (u64 at = range.from; at < range.to; at += 4) {
                if (!Finite(state + at) && told++ < 24) std::fprintf(stderr, " %d:%llx", i, static_cast<unsigned long long>(at));
            }
        }
    }
    std::fprintf(stderr, " (%d in all)\n", told);
}

void SignName(int car) {
    MarkName(car, true);
    if (std::find(r.named.begin(), r.named.end(), car) == r.named.end()) r.named.push_back(car);
}

// Gives the cars back to the game's own drivers.
void Release() {
    for (int car : r.named) MarkName(car, false);
    r.named.clear();
    if (!r.driving) return;
    r.driving = false;
    g_driven_count.store(0, std::memory_order_relaxed);
    if (!Readable(r.records, kCommandsOn + 1)) return;
    for (int car : r.driven) {
        ClearEntry(r.records, car);
        *reinterpret_cast<u8*>(r.records + kActive + car * kEntryStride + kActiveOn) = 0;
    }
    *reinterpret_cast<u8*>(r.records + kCommandsOn) = 0;
    r.driven.clear();
}

void NewRace(u64 race, u64 course, u64 records) {
    Release();
    r.race = race;
    r.course = course;
    r.records = records;
    r.asked_for_race = false;
    r.told_no_track = false;
    r.number_asked = 0.0;
    r.kerbs = false;
    r.specs_there = false;
    r.told_bad = false;
    r.since_decision = 0.0;
    std::lock_guard lock(g.mutex);
    ++g.race_id;
    g.race_ready = g.race_failed = g.answer = g.race_waiting = g.step_waiting = false;
}

// Gives the cars the commands of one decision.
void Command(u64 records, int player, double now, const std::vector<int>& answer_drive, const u8* commands) {
    const u8* states = reinterpret_cast<const u8*>(records + kStates);
    // Sophy's commands: the entry's command with "from outside" set, kept until the next one.
    for (size_t i = 0; i < answer_drive.size(); ++i) {
        const int car = answer_drive[i];
        if (car == player) continue;
        u8* entry = reinterpret_cast<u8*>(records + kEntries + car * kEntryStride);
        // FIX-GT7-339: a car in the pits is the game's too (0: on the track, 4: parked in practice or qualifying). She
        // held the throttle of the parked ones down and turned their wheels until the game sent them out.
        if (states[kStatesHead + kStateStride * car + kStatePit] != 0) {
            if (std::erase(r.driven, car)) {
                ClearEntry(records, car);
                *reinterpret_cast<u8*>(records + kActive + car * kEntryStride + kActiveOn) = 0;
            }
            SignName(car);
            continue;
        }
        u8 command[kCommandSize];
        std::memcpy(command, commands + kCommandSize * i, kCommandSize);
        // FIX-GT7-340: one car with a bad value in its data can spoil the commands of all. The game takes them as they
        // are; such a car goes back to its own driver until she has a valid one again.
        if (!Finite(command) || !Finite(command + 4) || !Finite(command + 8)) {
            TellBad(car, command, states);
            if (std::erase(r.driven, car)) {
                ClearEntry(records, car);
                *reinterpret_cast<u8*>(records + kActive + car * kEntryStride + kActiveOn) = 0;
            }
            MarkName(car, false);
            continue;
        }
        if (r.kerbs) {
            const u8* state = states + kStatesHead + kStateStride * car;
            float place[2], pedals[2]; // throttle, brake
            std::memcpy(&place[0], state + kStateDistance, 4);
            std::memcpy(&place[1], state + kStateSpeed, 4);
            std::memcpy(pedals, command, sizeof(pedals));
            SlowForKerbs(place[0], place[1] / 3.6f, pedals[0], pedals[1]);
            std::memcpy(command, pedals, sizeof(pedals));
        }
        command[0x1d] = 1;
        std::memcpy(entry + kEntryCommand, command, kCommandSize);
        std::memset(entry + kEntryLife, 0, 4);
        entry[kEntryKeep] = 1;
        entry[kEntryPending] = 1;
        if (std::find(r.driven.begin(), r.driven.end(), car) == r.driven.end()) r.driven.push_back(car);
        SignName(car); // again with every answer: a restart of the race writes the names anew
    }
    *reinterpret_cast<u8*>(records + kCommandsOn) = 1;
    g_driven_count.store(int(r.driven.size()), std::memory_order_relaxed);
    r.driving = true;
    r.last_answer = now;
}

void OnFrame() {
    // The game's objects. Any of them may be missing or half made outside a race.
    const u64 engine = Ptr(Ptr(Game(g_version->engine)));
    if (!engine) return;
    const u64 race = Ptr(engine + g_version->engine_race);
    const u64 records = Ptr(Ptr(engine + g_version->engine_service) + 8);
    const u64 course = race ? Ptr(Ptr(Ptr(race)) + 0x170) : 0;
    if (!race || !records || !course || !Readable(records, kFillWork + 0x100) || !Readable(race, 0x5a8)) {
        if (r.race) NewRace(0, 0, 0);
        return;
    }
    if (race != r.race || course != r.course || records != r.records) NewRace(race, course, records);
    if (At<u64>(race + 0x5a0) != 0) { // the game's own test for "no records now"
        Release();
        return;
    }
    const u64 grid = Ptr(race + 0x30);
    if (!grid || !Readable(grid, 0xd8)) return;

    bool ready, failed, gone, busy, answer;
    std::vector<int> answer_drive;
    u8 commands[kCommandSize * kMaxCars];
    {
        std::lock_guard lock(g.mutex);
        ready = g.race_ready;
        failed = g.race_failed;
        gone = g.gone;
        busy = g.busy || g.race_waiting || g.step_waiting;
        answer = g.answer && g.answer_race == g.race_id;
        if (answer) {
            answer_drive = g.answer_drive;
            std::memcpy(commands, g.commands, sizeof(commands));
            g.answer = false;
        }
    }
    if (gone || failed) {
        Release();
        return;
    }
    const double now = Seconds();
    double passed = std::clamp(now - r.last_frame, 1.0 / 500.0, 0.1);
    r.last_frame = now;
    // FIX-GT7-350: fast forward (practice and qualifying) makes eight race steps a frame. Ten decisions a real second
    // were one in 0.8 s of the race there: her cars hit the walls and shuffled. Now they go by the race's time, this
    // comes after every six steps (StepsHook), and the game waits for her, so she drives as she does at normal speed.
    float* const speed = reinterpret_cast<float*>(engine + g_version->engine_speed);
    const bool fast = r.driving && *speed > 1.0f;
    if (fast) {
        if (!g_steps_original) *speed = std::min(*speed, kDecisionSteps); // then a frame makes six at most
        passed = g_steps_original ? std::max(g_steps_time, 1.0 / 500.0) : *speed / 60.0;
    }
    // The records, as the PS5 game fills them every frame.
    const auto player_car = reinterpret_cast<PlayerCarFn>(Game(g_version->player_car));
    const s32 player = player_car(At<s32>(grid + 0xd0), At<u64>(race + 0x540));
    *reinterpret_cast<s32*>(records + kPlayerIndex) = player;
    // FIX-GT7-791: whatever happened before, no command may be there for the player's own car.
    if (player >= 0 && player < kMaxCars) {
        const u8* entry = reinterpret_cast<const u8*>(records + kEntries + player * kEntryStride);
        if (entry[kEntryOn] || entry[kEntryPending]) {
            ClearEntry(records, player);
            std::erase(r.driven, player);
            MarkName(player, false);
            g_driven_count.store(int(r.driven.size()), std::memory_order_relaxed);
            std::fprintf(stderr, "[sophy] FIX-GT7-791: an old command for the player's car (%d) was taken away\n", player);
        }
    }
    // The cars' data is filled once only, and the first fill of a session comes before any car is there:
    // it is asked for again until every car in the race has its data.
    if (!r.specs_there) *reinterpret_cast<u8*>(records + kSpecsFilled) = 0;
    reinterpret_cast<FillFn>(Game(g_version->fill))(records, race, records + kFillWork, static_cast<float>(passed));
    if (!r.specs_there) {
        int with_data = 0, there = 0;
        for (int c = 0; c < kMaxCars; ++c) {
            if (!At<u8>(records + kStates + kStatesHead + kStateStride * c + kStateThere)) continue;
            ++there;
            with_data += At<float>(records + kSpecs + kSpecSize * c + kSpecMass) > 1.0f;
        }
        r.specs_there = there > 0 && with_data == there;
        if (!r.specs_there) return;
    }

    if (!r.asked_for_race) {
        Track track;
        if (!ReadTrack(course, track)) {
            if (!r.told_no_track) {
                const CourseNumbers n = ReadCourseNumbers(race);
                std::fprintf(stderr, "[sophy] FEAT-GT7-464: this track's lines are not there yet (number %d or %d)\n", n.a, n.b);
            }
            r.told_no_track = true;
            return;
        }
        // FIX-GT7-466: the track's number may come a little after its lines: up to 10 s are waited for it.
        const CourseNumbers numbers = ReadCourseNumbers(race);
        if (!numbers.Any() && !g_all_tracks) {
            if (r.number_asked == 0.0) r.number_asked = now;
            if (now - r.number_asked < 10.0) return;
        }
        track.course = numbers.a;
        track.course_other = numbers.b;
        KeepOffKerbs(track);
        r.kerbs = track.course == kKerbCourse || track.course_other == kKerbCourse;
        r.asked_for_race = true;
        std::lock_guard lock(g.mutex);
        g.track = std::move(track);
        g.race_waiting = true;
        g.wake.notify_one();
        return;
    }
    if (!ready) return;

    const u8* states = reinterpret_cast<const u8*>(records + kStates);
    // FIX-GT7-339: before the countdown the cars are the game's, as on the PS5. She was given them as soon as the race was
    // loaded, and revved and steered them on the grid while the cameras still showed it. The names have her sign already.
    if (Vulkan::RytyGt7RaceBeforeStart()) {
        if (r.driving) Release(); // the race was started again
        r.since_decision += passed;
        if (r.since_decision < kDecision || player < 0) return;
        r.since_decision = 0.0;
        for (int c = 0; c < kMaxCars; ++c) {
            if (c != player && states[kStatesHead + kStateStride * c + kStateThere]) SignName(c);
        }
        return;
    }
    if (answer) {
        Command(records, player, now, answer_drive, commands);
    } else if (r.driving && now - r.last_answer > 0.5) {
        Release(); // Sophy fell silent: better the game's driver than an old command
    }

    r.since_decision += passed;
    if (r.since_decision < kDecision - 0.002 || busy) return;
    r.since_decision = 0.0;
    int cars = 0;
    std::vector<int> drive;
    for (int c = 0; c < kMaxCars; ++c) {
        if (!states[kStatesHead + kStateStride * c + kStateThere]) continue;
        cars = c + 1;
        if (c != player) drive.push_back(c);
    }
    if (player < 0 || player >= cars || drive.empty()) {
        Release(); // no player's car: a replay or a demonstration, which is not Sophy's to drive
        return;
    }
    // A car that is suddenly somewhere else: the race was started again, so Sophy starts again too.
    float position[3];
    std::memcpy(position, states + kStatesHead + kStateStride * drive[0] + kStatePosition, sizeof(position));
    const float moved = std::fabs(position[0] - r.last_position[0]) + std::fabs(position[1] - r.last_position[1]) +
                        std::fabs(position[2] - r.last_position[2]);
    std::memcpy(r.last_position, position, sizeof(position));
    if (moved > 60.0f && r.driving) {
        NewRace(race, course, records);
        return;
    }
    std::unique_lock lock(g.mutex);
    std::memcpy(g.states.data(), states, kStatesSize);
    std::memcpy(g.specs.data(), reinterpret_cast<const void*>(records + kSpecs), kSpecsSize);
    g.cars = cars;
    g.drive = std::move(drive);
    g.step_waiting = true;
    g.wake.notify_one();
    if (!fast) return;
    // Some milliseconds; an answer that takes longer is used in a later frame, as at normal speed.
    if (!g.done.wait_for(lock, std::chrono::milliseconds(50), [] { return g.answer || g.race_failed; }) || !g.answer) return;
    g.answer = false;
    Command(records, player, now, g.answer_drive, g.commands);
}

// FIX-GT7-350: the steps of a fast-forwarded frame, cut where a decision of Sophy's is due. OnFrame runs once more
// after the last of them, on this same thread. The game itself makes steps in a loop like this one when it looks for a
// place in a replay. Their number follows the time that passed, so a lower frame rate does not slow the race down.
void PS4_SYSV_ABI StepsHook(u64 engine, s32 steps) {
    static double last = 0.0, owed = 0.0;
    static int since = 0; // steps since the last decision
    const float speed = At<float>(engine + g_version->engine_speed);
    if (!r.driving || !(speed > 1.0f)) {
        last = 0.0;
        since = 0;
        g_steps_original(engine, steps);
        return;
    }
    const u64 scale_at = Ptr(Game(g_version->step_scale));
    const float scale = scale_at ? std::clamp(At<float>(scale_at + 0x20), 0.25f, 8.0f) : 1.0f;
    const int decision = std::max(1, static_cast<int>(std::lround(kDecisionSteps * scale)));
    const double now = Seconds();
    owed = last == 0.0 ? steps : owed + std::min(now - last, 0.05) * 60.0 * scale * speed; // full speed down to 20 fps
    last = now;
    int left = static_cast<int>(owed);
    owed -= left;
    const u64 tasks = engine + g_version->engine_tasks;
    for (;;) {
        const int due = std::min(left, decision - since);
        g_steps_original(engine, due);
        g_steps_time = due * kDecision / decision;
        since = (since + due) % decision;
        left -= due;
        if (left == 0) return; // the game makes these itself
        reinterpret_cast<TasksBeginFn>(Game(g_version->tasks_begin))(At<u64>(tasks), 0, 1);
        reinterpret_cast<TasksRunFn>(Game(g_version->tasks_run))(tasks, 1.0f / 60.0f);
        OnFrame();
    }
}

u64 PS4_SYSV_ABI FrameHook(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, __m128 x0, __m128 x1, __m128 x2, __m128 x3,
                           __m128 x4, __m128 x5, __m128 x6, __m128 x7) {
    const u64 result = g_frame_original(a, b, c, d, e, f, x0, x1, x2, x3, x4, x5, x6, x7);
    // Several objects share this function; the race's is the first in the main object's list.
    const u64 engine = Ptr(Ptr(Game(g_version->engine)));
    if (engine && a == Ptr(Ptr(Ptr(Ptr(engine + g_version->engine_frame_list) + 0x40) + 8))) OnFrame();
    return result;
}

} // namespace

int DrivenCars() { return g_driven_count.load(std::memory_order_relaxed); }

void Install(u8* exe_base) {
    // The folder alone turns Sophy on; SHADGT_GT7_SOPHY=0 turns it off without forgetting the folder.
    const char* ps5 = std::getenv("SHADGT_GT7_SOPHY_DIR");
    if (!ps5 || !*ps5) return;
    if (const char* on = std::getenv("SHADGT_GT7_SOPHY"); on && on[0] == '0' && !on[1]) return;
    for (const char* file : {"eboot.bin", "contents/0/8/PMRUT", "contents/9/M/6JKA3"}) {
        std::error_code error;
        if (!std::filesystem::is_regular_file(std::filesystem::path(ps5) / file, error)) {
            std::fprintf(stderr, "[sophy] FEAT-GT7-464: %s is not in %s, Sophy is off\n", file, ps5);
            return;
        }
    }
    g_base = exe_base;
    g_ps5 = ps5;
    if (const char* all = std::getenv("SHADGT_GT7_SOPHY_ALL_TRACKS")) g_all_tracks = all[0] == '1' && !all[1];
    if (const char* official = std::getenv("SHADGT_GT7_SOPHY_OFFICIAL_TRACKS")) g_official_only = !(official[0] == '0' && !official[1]);
    if (const char* sign = std::getenv("SHADGT_GT7_SOPHY_SIGN")) g_sign = !(sign[0] == '0' && !sign[1]);
    const auto matches = [&](u64 va, const auto& bytes) {
        return Readable(Game(va), sizeof(bytes)) && std::memcmp(reinterpret_cast<const void*>(Game(va)), bytes, sizeof(bytes)) == 0;
    };
    if (Vulkan::RytyVr::Places::Running() == Vulkan::RytyVr::Places::Update::V173) g_version = &k173; // FEAT-GT7-821
    if (!matches(g_version->frame, kFrameBytes) || !matches(g_version->fill, kFillBytes) ||
        !matches(g_version->player_car, kPlayerCarBytes)) {
        std::fprintf(stderr, "[sophy] FEAT-GT7-464: neither GT7 1.71 nor 1.73, Sophy is off\n");
        return;
    }
    if (const char* log = Common::DiagEnv("SHADGT_DIAG_GT7_SOPHY_LOG"); log && *log) { // DIAG-GT7-465
        g_log = std::fopen(log, "w");
        if (g_log) std::fprintf(g_log, "t,car,sophy,distance,kmh,edge_left,edge_right,off,wall,hit,steer,throttle,brake,gear,out_steer,out_pedal,ms\n");
    }
    // The PS5 code is deep in places; 4 MB of stack is more than it was seen to use.
    const HANDLE thread = CreateThread(nullptr, 4 << 20, &Thread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!thread) return;
    CloseHandle(thread);
    static Native::NearCode code{exe_base};
    g_frame_original = reinterpret_cast<FrameFn>(
        Native::HookEntry(code, exe_base, g_version->frame, kFrameBytes, reinterpret_cast<void*>(&FrameHook),
                          "FEAT-GT7-464 race frame"));
    if (g_frame_original && matches(g_version->steps, kStepsBytes) &&
        matches(g_version->tasks_begin, kTasksBeginBytes) && matches(g_version->tasks_run, kTasksRunBytes)) {
        g_steps_original = reinterpret_cast<StepsFn>(
            Native::HookEntry(code, exe_base, g_version->steps, kFrameBytes, reinterpret_cast<void*>(&StepsHook),
                              "FIX-GT7-350 race steps"));
    }
    if (g_frame_original) std::fprintf(stderr, "[sophy] FEAT-GT7-464: Sophy will drive the computer cars (PS5 game in %s)\n", ps5);
}

} // namespace RytySophy
