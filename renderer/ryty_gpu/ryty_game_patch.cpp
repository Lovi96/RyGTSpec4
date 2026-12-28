// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// GTS-001: run-time patches of GT Sport's code (CUSA03220 v1.69), applied in DllMain before the
// game's code runs. Each patch checks the original bytes first and is skipped when they differ
// (another game version, another converter build). The game's files are not changed.
//
// SHADGT_PATCH=<rva>:<original hex>:<new hex>[,...] applies arbitrary patches the same way, for
// experiments (RVA in GTSport.exe: eboot.bin address + 0x10000).

#include "common/read_once.h"
#include "common/game_title.h"
#include "ryty_gpu/native/gt7_shape_pump.h" // PERF-GT7-260
#include "ryty_gpu/gts_replay_play.h"
#include "ryty_gpu/ryty_pro_mode.h"
#include "common/scope_exit.h"
#include "ryty_gpu/gt7_car_sign.h"
#include "video_core/amdgpu/draw_identity.h" // FEAT-SGT-079 (free80)
#include "video_core/renderer_vulkan/smooth_mirror.h" // FEAT-SGT-511
#include "ryty_gpu/draw_identity_stub.h"     // FEAT-SGT-079 (free80)
#include <cstdio>
#include <array>
#include <algorithm>
#include <bit>
#include <array>
#include <cmath>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <functional>
#include <intrin.h>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <windows.h>
#include <fmt/format.h>
#include <xbyak/xbyak.h>
#include <nlohmann/json.hpp>

#include "common/diagnostics.h"
#include "common/ryty_config.h"
#include "common/perf_monitor.h"
#include "common/types.h"
#include "core/debug_state.h"
#include "core/memory.h"
#include "ryty_gpu/native/cascade_side.h"
#include "ryty_gpu/native/entry_hook.h"
#include "ryty_gpu/gt7_late_frames.h" // PERF-SGT-501
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_places.h" // FEAT-GT7-821
#include "ryty_gpu/ryty_wheel.h"
#include "ryty_gpu/ryty_rig.h"
#include "ryty_gpu/ryty_sophy.h"
#include "ryty_gpu/native/menu_snapshot_session.h"
#include "ryty_gpu/native/menu_capture_compile_guard.h"
#include "ryty_gpu/native/menu_compile_policy.h"
#include "ryty_gpu/native/scene_history_origin.h"
#include "input/telemetry_haptics_output.h"
#include "input/trigger_feedback.h"
#include "ryty_gpu/ryty_dlssg.h"
#include "common/thread.h"
#include "ryty_gpu/prepare_tour.h"
#include "video_core/renderer_vulkan/shader_capture.h"
#include "video_core/renderer_vulkan/build_queue.h" // FEAT-SGT-388
#include "video_core/renderer_vulkan/race_preload.h" // PERF-GT7-810
#include "ryty_gpu/gt7_menu_layout.h"
#include "ryty_gpu/gt7_mirror_size.h"
#include "ryty_gpu/ryty_dlss_layout.h"
#include "ryty_gpu/wide_scene_size.h"
#include "core/file_format/psf.h"
#include "common/ryty_param_sfo.h"
#include "ryty_gpu/gt7_preset_options.h"
#include "ryty_gpu/gt7_race_clock.h" // FEAT-GT7-317
#include "ryty_gpu/gt7_race_rate.h"
#include "ryty_gpu/ryty_gt7_hdr_status.h"

namespace Vulkan {
void RytyWatchWrites(std::uint64_t address, std::uint32_t ms, std::string label); // DIAG-067
struct RytySceneExtent {
    std::uint32_t width{}, height{};
};
RytySceneExtent RytySceneSize(); // WIDE-001
bool RytyWideScene();
bool RytyTallScreen(); // FEAT-SGT-203
bool RytyTallNativeScene(); // FEAT-SGT-210
bool RytyWideViews();
bool RytyGtsInRace();
float RytyDisplayAspect();
bool RytyRaceRunning();     // GAME-006
bool RytyRaceStartSignal(); // GAME-006
}
namespace Gt7Mirror {
void RaceFrame(); // FIX-GT7-328
}

namespace {

struct Patch {
    u64 rva;
    std::vector<u8> original;
    std::vector<u8> replacement;
    std::string name;
};

std::vector<u8> ParseHex(const std::string& text) {
    std::vector<u8> bytes;
    for (size_t i = 0; i + 1 < text.size(); i += 2) {
        bytes.push_back(static_cast<u8>(std::strtoul(text.substr(i, 2).c_str(), nullptr, 16)));
    }
    return bytes;
}

bool Apply(u8* base, const Patch& patch) {
    u8* target = base + patch.rva;
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(target, &info, sizeof(info)) || info.State != MEM_COMMIT) {
        std::fprintf(stderr, "[patch] %s: %#llx is not mapped\n", patch.name.c_str(),
                     static_cast<unsigned long long>(patch.rva));
        return false;
    }
    if (patch.original.size() != patch.replacement.size() ||
        std::memcmp(target, patch.original.data(), patch.original.size()) != 0) {
        std::fprintf(stderr, "[patch] %s: original bytes at %#llx differ, not applied\n",
                     patch.name.c_str(), static_cast<unsigned long long>(patch.rva));
        return false;
    }
    DWORD old_protect = 0;
    if (!VirtualProtect(target, patch.replacement.size(), PAGE_EXECUTE_READWRITE, &old_protect)) {
        return false;
    }
    std::memcpy(target, patch.replacement.data(), patch.replacement.size());
    DWORD ignored = 0;
    VirtualProtect(target, patch.replacement.size(), old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), target, patch.replacement.size());
    std::fprintf(stderr, "[patch] %s applied at %#llx\n", patch.name.c_str(),
                 static_cast<unsigned long long>(patch.rva));
    return true;
}

// DIAG-097 (temporary): GT Sport's per-course view distances, GTRender::EnvironmentSetting::Misc
// (reflection field list at eboot 0x2be6ac0; defaults set by its constructor at 0x6c7370). The
// three calls of that constructor are redirected through a stub so every Misc instance is known;
// a thread logs their values when the game changes them (SHADGT_ENV_DIAG=1) and can scale chosen
// fields (SHADGT_ENV_SCALE=far=0.5,farPassFar=0.5,...) to test how draw counts react.
struct MiscField {
    const char* name;
    u32 offset;
};
constexpr MiscField kMiscFields[] = {
    {"far", 0x0},          {"baseNear", 0x4},        {"extra_far", 0xc},
    {"depthPassFar", 0x10}, {"envFar", 0x18},         {"localEnvFar", 0x1c},
    {"mirrorFar", 0x24},    {"reflectFar", 0x30},     {"farPassBaseNear", 0x34},
    {"farPassFar", 0x38},   {"occluderFar", 0x3c},    {"tree_far", 0xbc},
    {"tree_far_mirror", 0xc0}, {"tree_lod_off0", 0xc4}, {"tree_lod_off1", 0xc8},
    {"tree_lod_off2", 0xcc},
    // EnvironmentSetting::lod (LODSetting at 0x54c): discreteBase, smoothMeshLODBase,
    // nonOnboardLODScale. Only meaningful for instances built by the EnvironmentSetting
    // constructor (site 0).
    {"lod.discreteBase", 0x54c}, {"lod.smoothMeshLODBase", 0x550},
    {"lod.nonOnboardLODScale", 0x558},
    // FEAT-GTS-537: how far the first shadow cascade reaches (ShadowMap::splitDist, 8 m), in general and in the cockpit.
    // The words behind it are no distances; the last holds three flags.
    {"shadow.splitDist", 0x3dc}, {"shadowOnBoard.splitDist", 0x430},
};
constexpr u64 kMiscCtor = 0x6c7370;
constexpr u64 kMiscCtorCalls[] = {0x10de5b9, 0x6c712a, 0x6c8faa};
constexpr u64 kTextRvaShift = 0x10000;

// FEAT-GT7-821: GT7's update 1.73 has the same code at other addresses. A place or a run of bytes that
// differs is given for both updates; any game but 1.73 gets 1.71's, whose bytes are checked as before.
bool Gt7Is173() {
    return Vulkan::RytyVr::Places::Running() == Vulkan::RytyVr::Places::Update::V173;
}
struct Gt7Place {
    u64 v171, v173;
    operator u64() const { return Gt7Is173() ? v173 : v171; }
};
std::span<const u8> Gt7Bytes(std::span<const u8> v171, std::span<const u8> v173) {
    return Gt7Is173() ? v173 : v171;
}

using MiscCtorFn = void(PS4_SYSV_ABI*)(void*);
MiscCtorFn g_misc_ctor = nullptr;

struct MiscInstance {
    u8* base;
    int site;
    float seen[std::size(kMiscFields)];    // last value the game left there
    float written[std::size(kMiscFields)]; // last value written by the scale override
    std::string reject;
};
std::mutex g_misc_mutex;
std::vector<MiscInstance> g_misc;
float g_misc_scale[std::size(kMiscFields)];
bool g_misc_any_scale = false;

bool ReadableRange(const void* address, size_t size) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
        return false;
    }
    return static_cast<const u8*>(address) + size <=
           static_cast<const u8*>(info.BaseAddress) + info.RegionSize;
}

// Instances are often temporaries that the game frees again; one whose memory was reused must
// not be written. Only whole EnvironmentSettings whose near/far planes and four LODSettings all
// hold plausible values pass.
bool LooksLikeEnvironmentSetting(const u8* base, std::string* reject_log = nullptr) {
    if (!ReadableRange(base, 0x590)) {
        return false;
    }
    const auto f = [base](u32 offset) {
        float value;
        std::memcpy(&value, base + offset, 4);
        return value;
    };
    const auto in = [](float value, float lo, float hi) { return value >= lo && value <= hi; };
    if (!in(f(0x0), 10.0f, 1e6f) || !in(f(0x4), 0.001f, 10.0f) || !in(f(0x8), 0.01f, 10.0f) ||
        !in(f(0x14), 0.001f, 100.0f) || !in(f(0x18), 1.0f, 1e6f) || !in(f(0x1c), 1.0f, 1e7f) ||
        !in(f(0x24), 1.0f, 1e6f) || !in(f(0x28), 1.0f, 1e6f) || !in(f(0x2c), 0.001f, 100.0f) ||
        base[0x40] > 1) {
        return false;
    }
    for (const u32 lod : {0x54c, 0x55c, 0x56c, 0x57c}) {
        if (!in(f(lod), 0.0f, 100.0f) || !in(f(lod + 4), 0.0f, 100.0f) || base[lod + 8] > 1 ||
            !in(f(lod + 0xc), 0.001f, 10.0f)) {
            if (reject_log) {
                *reject_log = fmt::format("LODSetting at {:#x}: {} {} {} {}", lod, f(lod),
                                          f(lod + 4), base[lod + 8], f(lod + 0xc));
            }
            return false;
        }
    }
    return true;
}

void MiscMonitor() {
#ifndef NDEBUG
    // SHADGT_ENV_AB=<seconds>: the scale is on and off for alternating periods of the same run,
    // with draws per frame and frame rate logged for each state (run-to-run differences of the
    // test race are larger than the effects measured).
    const char* ab_env = Common::DiagEnv("SHADGT_ENV_AB");
    const u32 ab_ticks = ab_env ? static_cast<u32>(std::atof(ab_env) * 10.0) : 0;
    struct AbTotals {
        u64 draws, frames, ticks;
    } ab[2]{};
    u64 last_draws = Common::GetWorkCounters().draws.load();
    u64 last_frames = DebugState.GetFrameNum();
    for (u32 tick = 0;; ++tick) {
        Sleep(100);
        const bool scale_on = ab_ticks == 0 || (tick / ab_ticks) % 2 == 0;
        if (ab_ticks) {
            const u64 draws = Common::GetWorkCounters().draws.load();
            const u64 frames = DebugState.GetFrameNum();
            // The first tick after a switch still shows the previous state's frames.
            if (tick % ab_ticks != 0) {
                auto& totals = ab[scale_on ? 0 : 1];
                totals.draws += draws - last_draws;
                totals.frames += frames - last_frames;
                ++totals.ticks;
            }
            last_draws = draws;
            last_frames = frames;
            if (tick % 200 == 199) {
                const auto line = [](const AbTotals& t) {
                    return fmt::format("{:.0f} draws/frame, {:.1f} fps",
                                       double(t.draws) / std::max<u64>(1, t.frames),
                                       t.frames * 10.0 / std::max<u64>(1, t.ticks));
                };
                std::fprintf(stderr, "[env] DIAG-097 A/B: scaled %s; original %s\n",
                             line(ab[0]).c_str(), line(ab[1]).c_str());
                std::fflush(stderr);
                ab[0] = ab[1] = {};
            }
        }
#else
    for (;;) {
        Sleep(100);
        constexpr bool scale_on = true;
#endif
        std::scoped_lock lock{g_misc_mutex};
        for (auto& instance : g_misc) {
            const size_t span = 0x590;
#ifndef NDEBUG
            std::string reject;
            if (instance.site != 0 || !LooksLikeEnvironmentSetting(instance.base, &reject)) {
                if (!reject.empty() && reject != instance.reject) {
                    std::fprintf(stderr, "[env] DIAG-097 misc %p rejected: %s\n", instance.base,
                                 reject.c_str());
                    instance.reject = reject;
                }
                continue;
            }
#else
            if (instance.site != 0 || !LooksLikeEnvironmentSetting(instance.base)) {
                continue;
            }
#endif
            // SHADGT_ENV_SET=<hex offset>:<i|f|b><value>,...: fields of every EnvironmentSetting
            // set to a value (graphics-option experiments: shadow splitCount at 0x3d8/0x42c...).
            static const auto env_sets = [] {
                struct Set {
                    u32 offset;
                    char type;
                    double value;
                };
                std::vector<Set> sets;
                if (const char* env = std::getenv("SHADGT_ENV_SET")) {
                    std::string text = env;
                    size_t at = 0;
                    while (at < text.size()) {
                        const size_t end = std::min(text.find(',', at), text.size());
                        const std::string item = text.substr(at, end - at);
                        const size_t colon = item.find(':');
                        if (colon != std::string::npos && colon + 2 <= item.size()) {
                            sets.push_back({static_cast<u32>(std::strtoul(item.substr(0, colon).c_str(), nullptr, 16)),
                                            item[colon + 1], std::atof(item.c_str() + colon + 2)});
                        }
                        at = end + 1;
                    }
                }
                return sets;
            }();
            for (const auto& set : env_sets) {
                if (!scale_on || set.offset + 4 > span) {
                    continue;
                }
                u8* field = instance.base + set.offset;
                if (set.type == 'i') {
                    s32 old;
                    std::memcpy(&old, field, 4);
                    const s32 value = static_cast<s32>(set.value);
                    if (old != value) {
                        std::fprintf(stderr, "[env] SHADGT_ENV_SET %p+%#x: %d -> %d\n", instance.base, set.offset, old, value);
                        std::memcpy(field, &value, 4);
                    }
                } else if (set.type == 'f') {
                    float old;
                    std::memcpy(&old, field, 4);
                    const float value = static_cast<float>(set.value);
                    if (old != value) {
                        std::fprintf(stderr, "[env] SHADGT_ENV_SET %p+%#x: %g -> %g\n", instance.base, set.offset, old, value);
                        std::memcpy(field, &value, 4);
                    }
                } else if (set.type == 'b') {
                    const u8 value = static_cast<u8>(set.value);
                    if (*field != value) {
                        std::fprintf(stderr, "[env] SHADGT_ENV_SET %p+%#x: %u -> %u\n", instance.base, set.offset, *field, value);
                        *field = value;
                    }
                }
            }
#ifndef NDEBUG
            std::string changes;
#endif
            for (size_t i = 0; i < std::size(kMiscFields); ++i) {
                if (kMiscFields[i].offset >= span) {
                    continue;
                }
                float* field = reinterpret_cast<float*>(instance.base + kMiscFields[i].offset);
                const float value = *field;
                if (value == instance.written[i]) {
                    if (!scale_on) {
                        *field = instance.seen[i]; // A/B: back to the game's value
                        instance.written[i] = -1.0f;
                    }
                    continue; // our own override
                }
                if (value != instance.seen[i]) {
#ifndef NDEBUG
                    changes += fmt::format(" {}={}", kMiscFields[i].name, value);
#endif
                    instance.seen[i] = value;
                }
                // A copy of another instance's already scaled value is not scaled again.
                const bool copied_override = std::ranges::any_of(
                    g_misc, [&](const MiscInstance& other) { return other.written[i] == value; });
                if (scale_on && g_misc_scale[i] != 1.0f && value > 0.0f && !copied_override) {
                    const float scaled = value * g_misc_scale[i];
                    *field = scaled;
                    instance.written[i] = scaled;
                    static u32 told = 0; // this thread's alone
                    if (told++ < 48) {
                        std::fprintf(stderr, "[env] SHADGT_ENV_SCALE %s: %g -> %g\n", kMiscFields[i].name, value, scaled);
                    }
                }
            }
#ifndef NDEBUG
            if (!changes.empty()) {
                std::fprintf(stderr, "[env] DIAG-097 misc %p (site %d):%s\n", instance.base,
                             instance.site, changes.c_str());
                std::fflush(stderr);
            }
            // SHADGT_ENV_WATCH=<hex offset>: which code reads that field of the first instance that
            // gets a course's values (a hardware read/write watch, at once and again 40 s later).
            static const char* watch_env = Common::DiagEnv("SHADGT_ENV_WATCH");
            static const u32 watch_offset =
                watch_env ? static_cast<u32>(std::strtoul(watch_env, nullptr, 16)) : 0;
            static u8* watched = nullptr;
            static u32 watch_tick = 0;
            float far_plane;
            std::memcpy(&far_plane, instance.base, 4);
            if (watch_env && !watched && far_plane != 1000.0f) {
                watched = instance.base;
                watch_tick = tick;
                Vulkan::RytyWatchWrites(reinterpret_cast<u64>(watched) + watch_offset, 3000,
                                        fmt::format("rw env+{:#x}", watch_offset));
            } else if (watch_env && watched == instance.base && tick == watch_tick + 400) {
                Vulkan::RytyWatchWrites(reinterpret_cast<u64>(watched) + watch_offset, 2000,
                                        fmt::format("rw env+{:#x} later", watch_offset));
            }
#endif
        }
    }
}

void RecordMisc(void* self, int site) {
    static std::once_flag started;
    std::call_once(started, [] {
        std::thread{MiscMonitor}.detach();
    });
    std::scoped_lock lock{g_misc_mutex};
    for (auto& instance : g_misc) {
        if (instance.base == self) {
            instance.site = site;
            std::fill(std::begin(instance.seen), std::end(instance.seen), -1.0f);
            return;
        }
    }
    MiscInstance instance{static_cast<u8*>(self), site, {}, {}, {}};
    std::fill(std::begin(instance.seen), std::end(instance.seen), -1.0f);
    std::fill(std::begin(instance.written), std::end(instance.written), -1.0f);
    g_misc.push_back(instance);
#ifndef NDEBUG
    // SHADGT_ENV_WATCH_NEW=<hex offset>: reads and writes of that field of each new
    // EnvironmentSetting for its first 1.5 s (skipped while another watch runs).
    // (Not during boot: the watch logs through the renderer's log, which starts later.)
    static const auto first_record = std::chrono::steady_clock::now();
    if (const char* env = Common::DiagEnv("SHADGT_ENV_WATCH_NEW");
        env && site == 0 && std::chrono::steady_clock::now() - first_record > std::chrono::seconds{30}) {
        const u32 offset = static_cast<u32>(std::strtoul(env, nullptr, 16));
        Vulkan::RytyWatchWrites(reinterpret_cast<u64>(self) + offset, 1500,
                                fmt::format("rw new env {} +{:#x}", self, offset));
    }
#endif
}

template <int Site>
void PS4_SYSV_ABI MiscCtorHook(void* self) {
    g_misc_ctor(self);
    RecordMisc(self, Site);
}

// Memory for jump stubs within +-2 GB of the game's code, so its rel32 calls can reach them.
u8* AllocNear(u8* base, size_t size = 0x1000) {
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const u64 granularity = system.dwAllocationGranularity;
    for (u64 distance = granularity; distance < (1ULL << 30); distance += granularity) {
        for (const s64 sign : {-1, 1}) {
            const u64 address =
                (reinterpret_cast<u64>(base) + sign * static_cast<s64>(distance)) & ~(granularity - 1);
            if (void* memory = VirtualAlloc(reinterpret_cast<void*>(address), size,
                                            MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
                return static_cast<u8*>(memory);
            }
        }
    }
    return nullptr;
}

// GTS-002: the Lewis Hamilton Time Trial Challenge. v1.69 is Polyphony's end-of-service build: its
// main menu (gtmode.ad, setupDisplay) shows the mode only when the player's inventory says the free
// add-on was downloaded, i.e. when the KeyValue ints unlock_dlc_gm_LewisHamilton and
// dlc_gm_validLewisHamilton are 1. The servers that set them are gone, but all ten events, Lewis's
// ghosts and voice-overs are in the game's files. The KeyValue lookup that MKeyValue::getInt calls
// answers 1 for those two keys; every other key is untouched. SHADGT_LEWIS=0 turns this off.
constexpr u64 kKeyValueGetIntCall = 0x212204; // call of the lookup inside MKeyValue::getInt
constexpr u64 kKeyValueLookup = 0xbae080;     // bool lookup(store, const char* key, s64* value)

using KeyValueLookupFn = bool(PS4_SYSV_ABI*)(void*, const char*, s64*);
KeyValueLookupFn g_key_value_lookup = nullptr;

// GTS-004: every special paint (matte, chrome, colour-shift and maker colours, bought with mileage
// points from the shut-down servers). The inventory (inventory.ad) asks KeyValue for
// unlock_sp_paint_<id>; those answer 1. Off by default (Lance: the paints don't show on the car);
// SHADGT_PAINTS=1 turns it on.
bool g_unlock_lewis = false;
bool g_unlock_paints = false;

bool PS4_SYSV_ABI KeyValueLookupHook(void* store, const char* key, s64* value) {
    const bool found = g_key_value_lookup(store, key, value);
    if (key && g_unlock_lewis && (std::strcmp(key, "unlock_dlc_gm_LewisHamilton") == 0 ||
                                  std::strcmp(key, "dlc_gm_validLewisHamilton") == 0)) {
        *value = 1;
        return true;
    }
    if (key && g_unlock_paints && std::strncmp(key, "unlock_sp_paint", 15) == 0) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[patch] GTS-004 special paints unlocked (first key %s)\n", key);
        }
        *value = 1;
        return true;
    }
    return found;
}

// Points the rel32 call or tail jump at `call_rva` (which must go to `target_rva`) at `hook` through
// a stub. A hook on a tail jump calls the target itself and returns to the caller's caller, as the
// target would have (FEAT-SGT-127: the scene's load commands end in tail jumps).
bool RedirectCall(u8* base, u8* stub, u64 call_rva, u64 target_rva, void* hook, const char* name) {
    u8* call = base + call_rva + kTextRvaShift;
    s32 rel = 0;
    std::memcpy(&rel, call + 1, 4);
    if ((call[0] != 0xe8 && call[0] != 0xe9) || call + 5 + rel != base + target_rva + kTextRvaShift) {
        std::fprintf(stderr, "[patch] %s: call at %#llx differs, not applied\n", name,
                     static_cast<unsigned long long>(call_rva));
        return false;
    }
    const u8 jump[6] = {0xff, 0x25, 0, 0, 0, 0}; // jmp qword ptr [rip]
    std::memcpy(stub, jump, 6);
    std::memcpy(stub + 6, &hook, 8);
    FlushInstructionCache(GetCurrentProcess(), stub, 16);
    const s32 new_rel = static_cast<s32>(stub - (call + 5));
    DWORD old_protect = 0;
    if (!VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &old_protect)) {
        return false;
    }
    std::memcpy(call + 1, &new_rel, 4);
    DWORD ignored = 0;
    VirtualProtect(call, 5, old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), call, 5);
    std::fprintf(stderr, "[patch] %s applied at %#llx\n", name,
                 static_cast<unsigned long long>(call_rva));
    return true;
}

#include "ryty_gpu/ryty_gt7_hdr_status.inl"

// DIAG-GT7-808: SHADGT_RIVAL_CARS=<file> gives a race's rivals cars the game has not shown yet, so
// that a run of races draws (and stores the shaders of) every car. The file lists the car codes
// already given; each new one is added. GT7's BuildCarFromEntry (0x1aa0880) looks the entry's car
// label up; the answer is swapped there, one new car for each car the game picked, and the entry's
// colours are left to the new car's default. The player's own car (from the garage) goes another way.
constexpr Gt7Place kGt7EntryCarCall{0x1aa090d, 0x2e294ee};   // in BuildCarFromEntry: the car code of a label
constexpr Gt7Place kGt7CarOfLabel{0x14dbce0, 0x2b6f0d0};     // {bool, const s32*} (const std::string* label)
constexpr Gt7Place kGt7CarLabels{0x14e91b0, 0x2b7c850};      // const std::vector<std::string>* ()
struct Gt7CarCode {
    u64 known;
    const s32* code;
};
using Gt7CarOfLabelFn = Gt7CarCode(PS4_SYSV_ABI*)(const void*);
using Gt7CarLabelsFn = const u64*(PS4_SYSV_ABI*)();
Gt7CarOfLabelFn g_gt7_car_of_label = nullptr;
Gt7CarLabelsFn g_gt7_car_labels = nullptr;

// The same for the player's own car: SHADGT_PLAYER_CAR=<car code>. The race takes a copy of the
// garage's car (BuildEntries, 0x1aaaa1f); it becomes a new car of that code, in its default colour.
constexpr Gt7Place kGt7PlayerCarCall{0x1aaaac6, 0x2e3351e};   // in BuildEntries, on the player's car
constexpr Gt7Place kGt7PlayerCarTarget{0x1aaafe0, 0x2e33a40}; // (car, float, float)
constexpr Gt7Place kGt7SetCarCode{0x225f990, 0x2aa45a0};      // (car, code)
constexpr Gt7Place kGt7DefaultColour{0x226ec20, 0x2ab36a0};   // s32 (car)
constexpr Gt7Place kGt7SetColour{0x226e670, 0x2ab30f0};       // (car, colour)
using Gt7PlayerCarFn = void*(PS4_SYSV_ABI*)(void*, float, float);
u8* g_gt7_base = nullptr;
s32 g_gt7_player_car = 0;

void* PS4_SYSV_ABI Gt7PlayerCar(void* car, float a, float b) {
    const auto at = [](u64 rva) { return g_gt7_base + rva + kTextRvaShift; };
    std::fprintf(stderr, "[patch] DIAG-GT7-808: the player drives car %d\n", g_gt7_player_car);
    reinterpret_cast<void(PS4_SYSV_ABI*)(void*, s32)>(at(kGt7SetCarCode))(car, g_gt7_player_car);
    const s32 colour = reinterpret_cast<s32(PS4_SYSV_ABI*)(void*)>(at(kGt7DefaultColour))(car);
    reinterpret_cast<void(PS4_SYSV_ABI*)(void*, s32)>(at(kGt7SetColour))(car, colour);
    return reinterpret_cast<Gt7PlayerCarFn>(at(kGt7PlayerCarTarget))(car, a, b);
}

Gt7CarCode PS4_SYSV_ABI Gt7RivalCar(u8* entry) {
    static std::mutex mutex;
    static std::vector<s32> left;             // cars not given yet
    static std::unordered_map<s32, s32*> given;       // the game's car -> the new one
    static bool listed = false;
    const Gt7CarCode own = g_gt7_car_of_label(entry);
    if (!(own.known & 1) || !own.code || !std::getenv("SHADGT_RIVAL_CARS")) {
        return own;
    }
    std::scoped_lock lock{mutex};
    const char* const path = std::getenv("SHADGT_RIVAL_CARS");
    if (!listed) {
        listed = true;
        std::unordered_set<s32> done;
        if (std::FILE* file = std::fopen(path, "r")) {
            s32 code = 0;
            while (std::fscanf(file, "%d", &code) == 1) {
                done.insert(code);
            }
            std::fclose(file);
        }
        // The list from an earlier run, if there is one: the game's builder of it failed once (bad_alloc, 23 December).
        const std::string all_path = std::string(path) + ".all"; // "code label"
        size_t all = 0;
        if (std::FILE* file = std::fopen(all_path.c_str(), "r")) {
            s32 code = 0;
            while (std::fscanf(file, "%d %*s", &code) == 1) {
                ++all;
                if (!done.contains(code)) {
                    left.push_back(code);
                }
            }
            std::fclose(file);
        }
        constexpr u64 kStringSize = 0x28;
        const u64* const labels = all ? nullptr : g_gt7_car_labels();
        const u64* range = labels;
        for (; labels && range < labels + 2; ++range) {
            if (range[0] > 0x10000 && range[1] > range[0] && (range[1] - range[0]) % kStringSize == 0) {
                break;
            }
        }
        if (labels && range < labels + 2) {
            std::FILE* const names = std::fopen(all_path.c_str(), "w");
            for (u64 at = range[0]; at < range[1]; at += kStringSize, ++all) {
                const Gt7CarCode car = g_gt7_car_of_label(reinterpret_cast<const void*>(at));
                if (names && (car.known & 1) && car.code) {
                    const u64* const text = reinterpret_cast<const u64*>(at);
                    std::fprintf(names, "%d %s\n", *car.code,
                                 text[4] < 16 ? reinterpret_cast<const char*>(text + 1)
                                              : reinterpret_cast<const char*>(text[1]));
                }
                if ((car.known & 1) && car.code && !done.contains(*car.code)) {
                    left.push_back(*car.code);
                }
            }
            if (names) {
                std::fclose(names);
            }
        }
        std::fprintf(stderr, "[patch] DIAG-GT7-808: %zu cars, %zu not shown yet\n", all, left.size());
    }
    auto it = given.find(*own.code);
    if (it == given.end()) {
        if (left.empty()) {
            return own;
        }
        it = given.emplace(*own.code, new s32{left.front()}).first;
        left.erase(left.begin());
        if (std::FILE* file = std::fopen(path, "a")) {
            std::fprintf(file, "%d\n", *it->second);
            std::fclose(file);
        }
        std::fprintf(stderr, "[patch] DIAG-GT7-808: rival car %d instead of %d, %zu left\n",
                     *it->second, it->first, left.size());
    }
    const s32 none = -1;
    std::memcpy(entry + 0x108, &none, 4);
    std::memcpy(entry + 0x10c, &none, 4);
    return {1, it->second};
}

void InstallGt7RivalCars(u8* base) {
    const char* const path = std::getenv("SHADGT_RIVAL_CARS");
    const char* const player = std::getenv("SHADGT_PLAYER_CAR");
    g_gt7_player_car = player ? std::atoi(player) : 0;
    if (!(path && path[0]) && g_gt7_player_car <= 0) {
        return;
    }
    u8* stub = AllocNear(base);
    if (!stub) {
        return;
    }
    // Any car may race on snow and dirt: the entry's rules (0x1ab6xxx) no longer find a wrong tire there.
    // The menu's own question first: CourseUtil's IsTireValid(...) says yes: mov byte [rdi], 1; ret.
    Apply(base, Patch{Gt7Place{0x1090340, 0x1145ff0} + kTextRvaShift, {0x55, 0x48, 0x89, 0xe5},
                      {0xc6, 0x07, 0x01, 0xc3}, "DIAG-GT7-808 any tire is valid"});
    Apply(base, Patch{Gt7Place{0x1ab67f4, 0x2e3f05f} + kTextRvaShift, {0x75, 0x11}, {0xeb, 0x11},
                      "DIAG-GT7-808 any tire on dirt"});
    const u8 far_off = Gt7Is173() ? 0xbf : 0xb3; // of the jump's distance
    Apply(base, Patch{Gt7Place{0x1ab6818, 0x2e3f083} + kTextRvaShift, {0x0f, 0x84, far_off, 0x04, 0x00, 0x00},
                      {0x90, 0x90, 0x90, 0x90, 0x90, 0x90},
                      "DIAG-GT7-808 any tire on snow"});
    g_gt7_car_of_label = reinterpret_cast<Gt7CarOfLabelFn>(base + kGt7CarOfLabel + kTextRvaShift);
    g_gt7_car_labels = reinterpret_cast<Gt7CarLabelsFn>(base + kGt7CarLabels + kTextRvaShift);
    RedirectCall(base, stub, kGt7EntryCarCall, kGt7CarOfLabel,
                 reinterpret_cast<void*>(&Gt7RivalCar), "DIAG-GT7-808 rivals' cars");
    if (g_gt7_player_car > 0) {
        g_gt7_base = base;
        RedirectCall(base, stub + 16, kGt7PlayerCarCall, kGt7PlayerCarTarget,
                     reinterpret_cast<void*>(&Gt7PlayerCar), "DIAG-GT7-808 the player's car");
    }
}


void InstallLewisChallenge(u8* base) {
    const char* env = std::getenv("SHADGT_LEWIS");
    const char* paints = std::getenv("SHADGT_PAINTS");
    g_unlock_lewis = !(env && env[0] == '0');
    g_unlock_paints = paints && paints[0] == '1'; // off: they unlock but don't show on the car
    if (!g_unlock_lewis && !g_unlock_paints) {
        return;
    }
    u8* stub = AllocNear(base);
    if (!stub) {
        std::fprintf(stderr, "[patch] GTS-002: no memory near the game's code for the hook\n");
        return;
    }
    g_key_value_lookup = reinterpret_cast<KeyValueLookupFn>(base + kKeyValueLookup + kTextRvaShift);
    RedirectCall(base, stub, kKeyValueGetIntCall, kKeyValueLookup,
                 reinterpret_cast<void*>(&KeyValueLookupHook), "GTS-002 Lewis Hamilton Challenge");
}

// GTS-003: the Livery Editor offline. The main menu (gtmode.ad, setupDisplay) disables the Livery
// button whenever the game is offline (`disable: [!enable_menu || DisableLivery]`, enable_menu =
// online), although the editor itself has an offline mode that saves liveries locally. The menu
// script is patched while the game reads it: that one condition uses completed_playgo (true once the
// game is installed) instead of enable_menu, like the Garage button. The bytes are only changed
// where the whole original sequence (78 bytes of v1.69's GTMODE.ADC) is found in one 4 KB read.
// SHADGT_LIVERY=0 turns this off.
struct ScriptPatch {
    const char* name;
    std::vector<u8> original;
    size_t offset; // of `replacement` inside `original`
    std::vector<u8> replacement;
};
std::vector<ScriptPatch> g_script_patches;

struct GuestIoVec {
    u8* base;
    u64 length;
};
// The game's file read (eboot 0x1be7930); its buffered streams refill 4 KB at a time from these
// three calls, which is how scripts are read.
constexpr u64 kFileRead = 0x1be7930;
constexpr u64 kStreamRefillCalls[] = {0x17626ef, 0x170f88e, 0x1762a38};
using FileReadFn = s64(PS4_SYSV_ABI*)(void*, GuestIoVec*);
FileReadFn g_file_read = nullptr;

// GTS-005: whole-script replacements. A file in <exe dir>\patches\scripts replaces the game script
// whose symbol table starts the same way (its own path names, which a patched script keeps). It is served chunk by chunk as the game reads the original, so it may not be larger
// than the original (adcpatch pads it with zeros to the original size).
struct ScriptReplacement {
    std::string name;
    std::vector<u8> data;
};
std::vector<ScriptReplacement> g_script_replacements;
std::mutex g_replacement_mutex;
std::vector<std::pair<void*, std::pair<const ScriptReplacement*, size_t>>> g_active_replacements;

// The bytes after the "ADCH012" header and the symbol count (which grows when a patch adds names):
// the start of the symbol table, i.e. the script's own path names.
const u8* ScriptKey(const u8* data, size_t size) {
    if (size < 8 + 4 + 120 || std::memcmp(data, "ADCH012", 8) != 0) {
        return nullptr;
    }
    size_t extra = 0;
    for (u8 b = data[8]; b & 0x80; b <<= 1) {
        ++extra;
    }
    return data + 8 + 1 + extra;
}

void ServeReplacement(void* file, u8* begin, s64 read) {
    std::scoped_lock lock{g_replacement_mutex};
    auto it = std::find_if(g_active_replacements.begin(), g_active_replacements.end(),
                           [file](const auto& entry) { return entry.first == file; });
    // FIX-105: the game stops reading a script once it has parsed it, so a replacement smaller than
    // the original (zero padding at the end) can stay active. The next script read through the same
    // stream object then got the padding (zeros) instead of its own bytes: GRIM.ADC with the
    // livery ban checks replaced left NP.ADC empty ("stream is not adhoc script code") and the game
    // crashed at boot. A read that starts with a script header is always a new script.
    if (it != g_active_replacements.end() && read >= 8 && std::memcmp(begin, "ADCH012", 8) == 0) {
        g_active_replacements.erase(it);
        it = g_active_replacements.end();
    }
    if (it == g_active_replacements.end()) {
        const u8* key = ScriptKey(begin, static_cast<size_t>(read));
        for (const auto& replacement : g_script_replacements) {
            const u8* own = ScriptKey(replacement.data.data(), replacement.data.size());
            if (key && own && std::memcmp(key, own, 120) == 0) {
                g_active_replacements.push_back({file, {&replacement, 0}});
                it = std::prev(g_active_replacements.end());
                std::fprintf(stderr, "[patch] GTS-005 serving %s\n", replacement.name.c_str());
                break;
            }
        }
        if (it == g_active_replacements.end()) {
            return;
        }
    }
    auto& [replacement, offset] = it->second;
    const size_t available = offset < replacement->data.size() ? replacement->data.size() - offset : 0;
    const size_t count = std::min<size_t>(available, static_cast<size_t>(read));
    std::memcpy(begin, replacement->data.data() + offset, count);
    std::memset(begin + count, 0, static_cast<size_t>(read) - count);
    offset += static_cast<size_t>(read);
    if (offset >= replacement->data.size()) {
        g_active_replacements.erase(it);
    }
}

void LoadScriptReplacements() {
    // FIX-230: Unicode and long-path safe.
    const std::wstring dir = Common::RytyExeDirW() + L"patches\\scripts\\";
    WIN32_FIND_DATAW found{};
    HANDLE find = FindFirstFileW((dir + L"*.ADC").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        FILE* f = _wfopen((dir + found.cFileName).c_str(), L"rb");
        if (!f) {
            continue;
        }
        std::string name;
        for (const wchar_t* c = found.cFileName; *c; ++c) {
            name += *c < 0x80 ? static_cast<char>(*c) : '?';
        }
        ScriptReplacement replacement{name, {}};
        std::fseek(f, 0, SEEK_END);
        replacement.data.resize(static_cast<size_t>(std::ftell(f)));
        std::fseek(f, 0, SEEK_SET);
        const size_t got = std::fread(replacement.data.data(), 1, replacement.data.size(), f);
        std::fclose(f);
        if (got == replacement.data.size() && got >= 128) {
            std::fprintf(stderr, "[patch] GTS-005 script replacement %s (%zu bytes)\n",
                         replacement.name.c_str(), got);
            g_script_replacements.push_back(std::move(replacement));
        }
    } while (FindNextFileW(find, &found));
    FindClose(find);
}

// FIX-110: whether a race (a race_* project) or the menus (gtmode, arcade and the other menu
// projects) run, from the project script the game loads when it switches. Overlays a race loads
// (dialogs, the meter, the pause menu) don't change it. The renderer skips draws for new
// pipelines only in races; in the menus some scenes draw once into a texture they keep showing.
std::atomic<bool> g_in_race{false};
std::atomic<bool> g_project_hooks{false}; // FIX-GT7-140: the GTS-003 script-read hook is in
// WIDE-015: the race "session" for the wide picture: from a race_* project until the menus proper.
// The pre-race screen's own pages (Change Conditions, Change Car, Select Course) load menu projects
// (course_select, car_select, garage, ...) on top of the race and return to it without reloading
// it, so those keep the session (and the race's wide cameras) going.
std::atomic<bool> g_race_session{false};
// WIDE-059: the replay's photo mode is open (photo, with gallery loaded along).
std::atomic<bool> g_photo_mode{false};
// FIX-SGT-049: the Scapes editor's stage object, learnt at its takePhoto command; forgotten when
// photo mode ends (the stage goes with the editor). See InstallPhotoCaptureWatch.
std::atomic<u64> g_photo_stage{0};
std::atomic<int> g_menu_screen{0}; // WIDE-020: 1 main menu, 2 Home, 3 livery editor

// WIDE-013: the cameras the race's own screens create (the pre-race screen's overhead view) take
// their aspect from two constructor defaults (fov 60, near 0.1, far 5000, aspect 16:9 at
// 0x141dee040 (0x6bea53) and 0x141dee0c0 (0x714ea3)). The game's menus use them too and are
// composed 16:9, so they are widened only while a race project is loaded.
u8* g_wide_base = nullptr;
float g_wide_aspect = 0.0f;

void SetRaceViewDefaults(bool race) {
    if (!g_wide_base || g_wide_aspect <= 0.0f) {
        return;
    }
    const float value = race ? g_wide_aspect : 16.0f / 9.0f;
    for (const u64 rva : {0x1dee04cull, 0x1dee0ccull}) {
        u8* target = g_wide_base + rva;
        DWORD old_protect = 0;
        if (!VirtualProtect(target, 4, PAGE_READWRITE, &old_protect)) {
            continue;
        }
        std::memcpy(target, &value, 4);
        DWORD ignored = 0;
        VirtualProtect(target, 4, old_protect, &ignored);
    }
    std::fprintf(stderr, "[patch] WIDE-013 race view defaults: aspect %.3f\n", value);
}


extern "C" void RytyReplayVideoSetReplay(bool replay); // GTS-015, gts_replay_video.cpp

void NoteProjectScript(const u8* data, s64 read) {
    if (read < 16 || std::memcmp(data, "ADCH012", 8) != 0) {
        return;
    }
    const std::string_view head{reinterpret_cast<const char*>(data),
                                static_cast<size_t>(std::min<s64>(read, 200))};
    const auto at = head.find("projects/gt7sp/");
    if (at == std::string_view::npos) {
        return;
    }
    std::string_view name = head.substr(at + 15);
#ifndef NDEBUG
    if (std::getenv("SHADGT_LOG_PROJECTS")) {
        // DIAG-135: every project script the game loads, with the time.
        SYSTEMTIME now;
        GetLocalTime(&now);
        const std::string_view path = name.substr(0, name.find_first_of(".\0", 0));
        std::fprintf(stderr, "[projects] %02d:%02d:%02d.%03d %.*s\n", now.wHour, now.wMinute,
                     now.wSecond, now.wMilliseconds, static_cast<int>(std::min<size_t>(path.size(), 80)),
                     path.data());
    }
#endif
    name = name.substr(0, name.find('/'));
    static constexpr std::string_view menus[] = {
        "gtmode", "arcade", "campaign", "garage", "brand_central", "gallery", "livery2",
        "photo", "scapes", "play_photo", "option", "ps_store", "car_select", "course_select",
        "event_setting", "preview", "car_preview", "online", "boot", "demo"};
    // "race" itself is the races' shared script, which the game also loads at boot (before the
    // gift car's thumbnail is drawn); a race runs one of the race_* projects.
    const bool race = name.starts_with("race_");
    if (!race && std::find(std::begin(menus), std::end(menus), name) == std::end(menus)) {
        return;
    }
    RytyReplayVideoSetReplay(name == "race_replay"); // GTS-015
    // WIDE-058: the replay's photo mode (photo, with gallery loaded along) is part of the session
    // too: as a menu it set the views back to 16:9 and the replay stayed 16:9 in the middle
    // with its TV cameras until the replay was loaded again.
    static constexpr std::string_view race_pages[] = {
        "course_select", "car_select", "garage", "event_setting", "preview", "car_preview",
        "option", "photo", "gallery"};
    const bool session = race || (g_race_session.load(std::memory_order_relaxed) &&
                                  std::find(std::begin(race_pages), std::end(race_pages), name) !=
                                      std::end(race_pages));
    const bool photo_mode = Native::PhotoEditorAfterProject(name, g_photo_mode.load());
    g_photo_mode.store(photo_mode, std::memory_order_relaxed); // WIDE-059
    if (!photo_mode) {
        g_photo_stage.store(0, std::memory_order_relaxed); // FIX-SGT-049
    }
    if (g_race_session.exchange(session) != session) {
        std::fprintf(stderr, "[patch] WIDE-015 %.*s: %s\n", static_cast<int>(name.size()),
                     name.data(), session ? "race screens (wide)" : "menus");
    }
    // WIDE-020: the menu screens shown wide (their 3D scenes full width): the main menu (gtmode),
    // Home (garage) and the livery editor (livery2, which loads gallery along with it).
    int screen = 0;
    if (!session) {
        if (name == "gtmode") screen = 1;
        else if (name == "garage") screen = 2;
        else if (name == "livery2") screen = 3;
        else if (name == "gallery" && g_menu_screen.load(std::memory_order_relaxed) == 3) screen = 3;
    }
    // WIDE-041: the menu screens show the game's 16:9 picture in the middle with ambient sides,
    // so their views keep the game's 16:9 aspect.
    if (g_menu_screen.exchange(screen) != screen) {
        std::fprintf(stderr, "[patch] WIDE-020 %.*s: menu screen %d\n", static_cast<int>(name.size()),
                     name.data(), screen);
    }
    const bool wide_views = session; // WIDE-041: not on the menu screens
    static std::atomic<int> views_were{-1};
    if (views_were.exchange(wide_views ? 1 : 0) != (wide_views ? 1 : 0)) {
        SetRaceViewDefaults(wide_views);
    }
    if (g_in_race.exchange(race) != race) {
        std::fprintf(stderr, "[patch] FIX-110 %.*s: %s\n", static_cast<int>(name.size()),
                     name.data(), race ? "race, new pipelines are built in the background"
                                       : "menus, draws wait for new pipelines");
    }
}

#ifndef NDEBUG
// DIAG-163: the first 60 scripts the game loads, with their source path and the time since the
// first one, so a boot that ends early shows how far its scripts got. SHADGT_LOG_BOOT=0 turns it off.
void NoteBootScript(const u8* data, s64 read) {
    static const bool off = std::getenv("SHADGT_LOG_BOOT") && std::getenv("SHADGT_LOG_BOOT")[0] == '0';
    static std::atomic<int> count{0};
    static const auto first = std::chrono::steady_clock::now();
    if (off || read < 16 || std::memcmp(data, "ADCH012", 8) != 0) {
        return;
    }
    const int number = ++count;
    if (number > 60) {
        return;
    }
    // After the header: the symbol count (one byte, plus one more per leading 1 bit of the first,
    // as ScriptKey reads it), then length-prefixed names; the first is the compiled unit
    // (_build/.works/gt7sp/network/network.adl, out/.work/projects/gt7sp/gallery/_tmp_gallery.adi).
    size_t at = 9;
    for (u8 b = data[8]; b & 0x80; b <<= 1) {
        ++at;
    }
    std::string name = "?";
    if (at < size_t(read) && !(data[at] & 0x80) && at + 1 + data[at] <= size_t(read)) {
        name.assign(reinterpret_cast<const char*>(data + at + 1), data[at]);
    }
    for (const std::string_view prefix : {"_build/.works/", "out/.work/"}) {
        if (name.starts_with(prefix)) {
            name.erase(0, prefix.size());
        }
    }
    for (char& c : name) {
        c = (c >= 32 && c < 127) ? c : '.';
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - first)
                        .count();
    std::fprintf(stderr, "[boot] script %d (+%lld ms): %s\n", number, static_cast<long long>(ms),
                 name.c_str());
}

#endif

s64 PS4_SYSV_ABI StreamRefillHook(void* file, GuestIoVec* iov) {
    const s64 read = g_file_read(file, iov);
    if (read <= 0 || !iov || !iov->base) {
        return read;
    }
    u8* const begin = iov->base;
    u8* const end = begin + read;
    if (!g_script_replacements.empty()) {
        ServeReplacement(file, begin, read);
    }
#ifndef NDEBUG
    NoteBootScript(begin, read); // DIAG-163
#endif
    NoteProjectScript(begin, read); // FIX-110
#ifndef NDEBUG
    static const bool log_scripts = std::getenv("SHADGT_LOG_SCRIPTS") != nullptr;
    if (log_scripts) {
        // DIAG-107: the start of each script chunk read (first 48 printable bytes).
        std::string text;
        for (s64 i = 0; i < std::min<s64>(read, 160) && text.size() < 120; ++i) {
            text += (begin[i] >= 32 && begin[i] < 127) ? static_cast<char>(begin[i]) : '.';
        }
        std::fprintf(stderr, "[scripts] file %p read %lld: %s\n", file, static_cast<long long>(read), text.c_str());
    }
#endif
    for (const auto& patch : g_script_patches) {
        u8* found = std::search(begin, end, patch.original.begin(), patch.original.end());
        if (found != end) {
            std::memcpy(found + patch.offset, patch.replacement.data(), patch.replacement.size());
            std::fprintf(stderr, "[patch] %s applied to the menu script\n", patch.name);
        }
    }
    return read;
}

#ifndef NDEBUG
// PB-3 (SHADGT_SCAN_READS=1): the game's other file reads (all calls of the read function but the
// script streams') are scanned for PS4 shader programs, to see which shaders a loading screen
// brings in before anything is drawn with them.
constexpr u64 kOtherReadCalls[] = {
    0x5cc8ea,  0x5cc91b,  0x5d84c5,  0xf25606,  0xf25701,  0xf257ff,  0xf2ed8a,  0x1392444,
    0x180f065, 0x180f140, 0x18142cc, 0x183950f, 0x1839580, 0x1839c58, 0x183a258, 0x183ca63,
    0x183cc19, 0x183d377, 0x1877647, 0x18776a9, 0x18776db, 0x18777c4, 0x18c3de5, 0x18ddc63,
    0x1a5c9dd, 0x1a5d5ba, 0x1a5d9a0, 0x1a5e39c, 0x1a5e404, 0x1a5e4fd, 0x1a5e887, 0x1a5e8d3,
    0x1a5ecbf, 0x1be2785, 0x1be75eb, 0x1be8458, 0x1beea2a, 0x1beea91, 0x1beebf1, 0x1beecd5,
    0x1bef7d0, 0x1bef8cb, 0x1ca59cb};
std::mutex g_scan_mutex;
std::unordered_set<u64> g_scanned_programs;
u64 g_scan_reads = 0, g_scan_bytes = 0, g_scan_programs = 0;
auto g_scan_window = std::chrono::steady_clock::now();

s64 PS4_SYSV_ABI ScanReadHook(void* file, GuestIoVec* iov) {
    const s64 read = g_file_read(file, iov);
    if (read <= 0 || !iov || !iov->base) {
        return read;
    }
    const std::string_view data{reinterpret_cast<const char*>(iov->base), size_t(read)};
    u64 found = 0, fresh = 0;
    for (size_t at = data.find("OrbShdr"); at != std::string_view::npos && at + 32 <= data.size();
         at = data.find("OrbShdr", at + 7)) {
        u64 hash;
        std::memcpy(&hash, data.data() + at + 16, sizeof(hash));
        ++found;
        std::scoped_lock lock{g_scan_mutex};
        fresh += g_scanned_programs.insert(hash).second ? 1 : 0;
    }
    std::scoped_lock lock{g_scan_mutex};
    ++g_scan_reads;
    g_scan_bytes += u64(read);
    g_scan_programs += fresh;
    const auto now = std::chrono::steady_clock::now();
    if (now - g_scan_window >= std::chrono::seconds{2} && g_scan_reads != 0) {
        std::fprintf(stderr, "[patch] PB-3 reads in 2 s: %llu (%llu MB), %llu new shader programs (%zu in all)\n",
                     static_cast<unsigned long long>(g_scan_reads),
                     static_cast<unsigned long long>(g_scan_bytes >> 20),
                     static_cast<unsigned long long>(g_scan_programs), g_scanned_programs.size());
        g_scan_reads = g_scan_bytes = g_scan_programs = 0;
        g_scan_window = now;
    }
    return read;
}

void InstallShaderLoadScan(u8* base) {
    if (!(std::getenv("SHADGT_SCAN_READS") && std::getenv("SHADGT_SCAN_READS")[0] == '1')) {
        return;
    }
    u8* stubs = AllocNear(base);
    if (!stubs) {
        return;
    }
    g_file_read = reinterpret_cast<FileReadFn>(base + kFileRead + kTextRvaShift);
    for (size_t i = 0; i < std::size(kOtherReadCalls); ++i) {
        RedirectCall(base, stubs + i * 16, kOtherReadCalls[i], kFileRead,
                     reinterpret_cast<void*>(&ScanReadHook), "PB-3 file reads");
    }
}

#endif

void InstallScriptPatches(u8* base) {
    const char* livery = std::getenv("SHADGT_LIVERY");
    if (!(livery && livery[0] == '0')) {
        // STRING_CONST 'disable', ARRAY_CONST 1, VARIABLE_EVAL enable_menu [7], UNARY_OPERATOR
        // __not__, LOGICAL_OR, VARIABLE_EVAL VariableManager.get, STRING_CONST
        // 'GameDemo::DisableLivery', CALL 1. enable_menu [7] becomes completed_playgo [2].
        g_script_patches.push_back(
            {"GTS-003 Livery Editor offline",
             ParseHex("940200001d811e940200003201000000940200002601000000811c070000009402000022160000"
                      "0000407001000094020000260300000076777800000000940200001d8142940200000601000000"),
             25, ParseHex("811302000000")});
    }
    if (const char* menu = std::getenv("SHADGT_DEBUG_MENU"); !(menu && menu[0] == '0')) {
        // GTS-013: the Debug Menu button stays in the quick menu with GTS-012 (which makes
        // GetVersionBuild() "no-build"). overlay_menu2's WINDOWS.onInitialize shows
        // alias_MainMenu.alias_Button_DebugMenu where GetVersionBuild() == "debug" (or
        // Grim3.isDebug(), or UserData::DebugMenu); that == becomes != (BINARY_OPERATOR symbol 8
        // __eq__ -> 0x17 __ne__ in this script). VARIABLE_EVAL GetVersionBuild, CALL 0,
        // STRING_CONST 'debug', BINARY_OPERATOR, at line 402. Every other debug check stays retail.
        g_script_patches.push_back(
            {"GTS-013 quick menu Debug Menu button",
             ParseHex("260200000080d980d907000000920100000600000000920100001d80da920100000508"),
             34, ParseHex("17")});
        // GTS-016: the Replays menu entry the game keeps for its developer MoTeC export, which
        // RyGT's patched gallery script (adcpatch gallery.ad) turns into "Export this Video"
        // (GTS-019). The script adds the entry only when GetVersionBuild() == "debug" (line 465), so
        // the retail build (GTS-012) hid it; that __eq__ (symbol 0x3b) becomes __ne__ (0x40).
        g_script_patches.push_back(
            {"GTS-016 Replays menu Export this Video",
             ParseHex("d1010000260200000081558155000000"
                      "00d101000006000000"
                      "00d10100001d8156d101000005"
                      "3b000000"),
             38, ParseHex("40")});
    }
    if (!(std::getenv("SHADGT_SCRIPTS") && std::getenv("SHADGT_SCRIPTS")[0] == '0')) {
        LoadScriptReplacements();
    }
    // The hook stays in without patches too: FIX-110 reads which project the game loads.
    u8* stubs = AllocNear(base);
    if (!stubs) {
        std::fprintf(stderr, "[patch] GTS-003: no memory near the game's code for the hooks\n");
        return;
    }
    g_file_read = reinterpret_cast<FileReadFn>(base + kFileRead + kTextRvaShift);
    bool hooked = false;
    for (size_t i = 0; i < std::size(kStreamRefillCalls); ++i) {
        hooked |= RedirectCall(base, stubs + i * 16, kStreamRefillCalls[i], kFileRead,
                               reinterpret_cast<void*>(&StreamRefillHook), "GTS-003 script reads");
    }
    g_project_hooks.store(hooked, std::memory_order_relaxed); // FIX-GT7-140
#ifndef NDEBUG
    InstallShaderLoadScan(base);
#endif
}

// DIAG-GT7-043: SHADGT_DUMP_SCRIPTS=<folder> saves every Adhoc script GT7 loads, one file each, with
// the time it was loaded in stderr. Since version 15 a script's body is encrypted: the loader reads
// the "ADCH015" header and 16 bytes, makes a decrypting stream from them and reads through it. What
// that stream's read returns is saved, so this sees what the game itself gets.
constexpr Gt7Place kGt7MakeScriptStream{0x2bec690, 0x294bc10};     // void make(Stream** out, Stream** in, u8* iv)
constexpr Gt7Place kGt7MakeScriptStreamCall{0x2b7e712, 0x28dbcd3}; // its call in the script loader
constexpr Gt7Place kGt7ScriptStreamRead{0x2beb2f0, 0x294a870};     // u64 read(Stream*, u8* to, u64 size)
constexpr u8 kGt7ScriptStreamReadStart[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                            0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x78};
using MakeScriptStreamFn = void(PS4_SYSV_ABI*)(void**, void*, void*);
using ScriptStreamReadFn = u64(PS4_SYSV_ABI*)(void*, u8*, u64);
MakeScriptStreamFn g_make_script_stream = nullptr;
ScriptStreamReadFn g_script_stream_read = nullptr;
std::string g_script_dump_folder;
std::mutex g_script_dump_mutex;
std::vector<std::pair<void*, FILE*>> g_script_dumps;
int g_script_dump_count = 0;

// FIX-GT7-060: Arcade opens on the same course, weather and car at every launch: it keeps them in
// its context for one session only. As the game reads Arcade's scripts, this adds to their bytecode:
// the top screen writes the choices to a file, and the context's first read of the course and of the
// car takes them from it. Nothing changes on disk but that file. Every function touched is checked
// by name and sizes first; if one differs, the script stays as it is. SHADGT_ARCADE_MEMORY=0 turns it off.
constexpr const char* kArcadeMemoryFile = "/APP_DATA/arcade_last.txt";

// Operands of each Adhoc instruction: s symbol, S count and symbols, i 32 bits, b 8 bits, h 16 bits,
// q 64 bits, F a code frame. An opcode without an entry stops the reading.
constexpr std::array<const char*, 76> kAdhocOperands = [] {
    std::array<const char*, 76> a{};
    a[2] = "s";    a[3] = "S";   a[4] = "s";   a[5] = "s";   a[6] = "i";   a[7] = "sS";  a[8] = "";
    a[9] = "i";    a[10] = "sF"; a[11] = "Sss"; a[12] = "i"; a[13] = "i";  a[14] = "i";  a[15] = "i";
    a[20] = "sF";  a[21] = "S";  a[22] = "";   a[23] = "";   a[25] = "i";  a[26] = "S";  a[28] = "s";
    a[29] = "s";   a[30] = "i";  a[31] = "";   a[32] = "i";  a[33] = "s";  a[34] = "s";  a[35] = "S";
    a[36] = "Si";  a[37] = "S";  a[38] = "Si"; a[39] = "s";  a[40] = "F";  a[41] = "F";  a[43] = "q";
    a[44] = "";    a[45] = "ib"; a[47] = "s";  a[48] = "s";  a[49] = "ii"; a[50] = "i";  a[51] = "";
    a[52] = "";    a[53] = "";   a[54] = "";   a[55] = "b";  a[56] = "";   a[57] = "";   a[58] = "i";
    a[59] = "q";   a[60] = "q";  a[61] = "";   a[62] = "";   a[63] = "i";  a[64] = "i";  a[65] = "b";
    a[66] = "";    a[67] = "i";  a[69] = "s";  a[70] = "i";  a[71] = "";   a[72] = "b";  a[73] = "b";
    a[74] = "h";   a[75] = "h";
    return a;
}();

void WriteVarint(std::vector<u8>& out, u32 value) {
    if (value < 0x80) {
        out.push_back(static_cast<u8>(value));
    } else if (value < 0x4000) {
        out.push_back(static_cast<u8>(0x80 | (value >> 8)));
        out.push_back(static_cast<u8>(value));
    } else if (value < 0x200000) {
        out.push_back(static_cast<u8>(0xc0 | (value >> 16)));
        out.push_back(static_cast<u8>(value >> 8));
        out.push_back(static_cast<u8>(value));
    } else {
        out.push_back(static_cast<u8>(0xe0 | (value >> 24)));
        out.push_back(static_cast<u8>(value >> 16));
        out.push_back(static_cast<u8>(value >> 8));
        out.push_back(static_cast<u8>(value));
    }
}

// Instructions to add to a function. New symbols are always written in full.
class AdhocCode {
public:
    AdhocCode(u32 at, u32 line) : at_{at}, line_{line} {}

    void Sym(std::string_view name) {
        bytes_.push_back(0);
        WriteVarint(bytes_, static_cast<u32>(name.size()));
        bytes_.insert(bytes_.end(), name.begin(), name.end());
        ++symbols_;
    }
    void Op(u8 op) {
        U32(line_);
        bytes_.push_back(op);
        ++count_;
    }
    void U32(u32 value) {
        for (int i = 0; i < 4; ++i) {
            bytes_.push_back(static_cast<u8>(value >> (i * 8)));
        }
    }
    void Var(u8 op, std::initializer_list<std::string_view> names, u32 slot) {
        Op(op);
        U32(static_cast<u32>(names.size()));
        for (const auto name : names) {
            Sym(name);
        }
        U32(slot);
    }
    void Eval(std::initializer_list<std::string_view> names, u32 slot) { Var(38, names, slot); }
    void Store(std::string_view name, u32 slot) {
        Var(36, {name}, slot);
        Op(57);
    }
    void Attr(u8 op, std::string_view name) {
        Op(op);
        U32(1);
        Sym(name);
    }
    void Get(std::string_view name) { Attr(37, name); }
    void Call(u32 args) {
        Op(6);
        U32(args);
    }
    void Method(std::string_view name) {
        Get(name);
        Call(0);
    }
    // FEAT-SGT-333: gives the frame back for one tick, as the game's waits do
    // (SceneFaceEvent.WaitUnderSetup: `while (sf.isUnderSetup()) yield`).
    void YieldTick() {
        Op(56);
        Op(55);
        bytes_.push_back(2);
    }
    void Text(std::string_view text) {
        Op(29);
        Sym(text);
    }
    void Int(s32 value) {
        Op(12);
        U32(static_cast<u32>(value));
    }
    void Bool(bool value) {
        Op(65);
        bytes_.push_back(value ? 1 : 0);
    }
    void Binary(std::string_view name) {
        Op(5);
        Sym(name);
    }
    void Element(s32 index, std::string_view array, u32 slot) {
        Eval({array}, slot);
        Int(index);
        Op(62);
    }
    // A jump to fill in later; returns where its target goes.
    size_t Jump(u8 op) {
        Op(op);
        U32(0);
        return bytes_.size() - 4;
    }
    u32 Here() const { return at_ + count_; }
    void Land(size_t jump, u32 target) {
        for (int i = 0; i < 4; ++i) {
            bytes_[jump + i] = static_cast<u8>(target >> (i * 8));
        }
    }
    // A jump to an instruction of the original function, which moves by what is added here.
    void JumpToOriginal(u8 op, u32 original) { later_.emplace_back(Jump(op), original); }
    void Finish() {
        for (const auto& [jump, original] : later_) {
            Land(jump, original + count_);
        }
    }

    const std::vector<u8>& Bytes() const { return bytes_; }
    u32 Count() const { return count_; }
    u32 Symbols() const { return symbols_; }

private:
    u32 at_;
    u32 line_;
    u32 count_{};
    u32 symbols_{};
    std::vector<u8> bytes_;
    std::vector<std::pair<size_t, u32>> later_;
};

// parts = the file's fields; the returned jumps are taken if there's no usable file.
std::vector<size_t> ArcadeReadParts(AdhocCode& code, u32 statics, u32 file, u32 parts) {
    std::vector<size_t> fail;
    code.Eval({"pdistd", "Exist", "pdistd::Exist"}, statics);
    code.Text(kArcadeMemoryFile);
    code.Call(1);
    fail.push_back(code.Jump(15));
    code.Eval({"pdistd", "ReadFile", "pdistd::ReadFile"}, statics + 1);
    code.Text(kArcadeMemoryFile);
    code.Call(1);
    code.Text("buffer");
    code.Op(62);
    code.Store("arcade_file", file);
    code.Eval({"arcade_file"}, file);
    code.Op(22);
    code.Binary("__ne__");
    fail.push_back(code.Jump(15));
    code.Eval({"arcade_file"}, file);
    code.Method("toString");
    code.Get("split");
    code.Text(",");
    code.Call(1);
    code.Store("arcade_parts", parts);
    code.Eval({"arcade_parts"}, parts);
    code.Get("size");
    code.Int(3);
    code.Binary("__ge__");
    fail.push_back(code.Jump(15));
    return fail;
}

struct ArcadeSite {
    std::string_view root;
    std::string_view method;
    u32 count, locals, statics, at;
    void (*make)(AdhocCode&, const ArcadeSite&);
    u32 local; // ctx or ctrl
    u32 after; // what follows the code once it found what it wanted
    // What the added code needs on top of the function's own (FEAT-SGT-127 needs more statics).
    u32 extra_stack = 8, extra_locals = 4, extra_statics = 2;
    // The op of the instruction at `at`, checked before the code goes in: a variable's evaluation
    // (38), or FEAT-SGT-322 the function's end (56).
    u8 at_op = 38;
};

// if (!courseInfo_.nickName_) { <here> list = GetCourseList(); ... }
void MakeArcadeCourse(AdhocCode& code, const ArcadeSite& site) {
    const u32 parts = site.locals + 1;
    const auto fail = ArcadeReadParts(code, site.statics, site.locals, parts);
    code.Eval({"self"}, 0);
    code.Method("GetCourseList");
    code.Get("indexOf");
    code.Element(0, "arcade_parts", parts);
    code.Call(1);
    code.Int(1);
    code.Op(34);
    code.Sym("__uminus__");
    code.Binary("__gt__");
    const size_t unknown = code.Jump(15);
    code.Element(0, "arcade_parts", parts);
    code.Eval({"ctx"}, site.local);
    code.Get("courseInfo_");
    code.Attr(3, "nickName_");
    code.Op(57);
    code.Element(1, "arcade_parts", parts);
    code.Method("toUInt");
    code.Eval({"ctx"}, site.local);
    code.Get("courseInfo_");
    code.Attr(3, "weatherID_");
    code.Op(57);
    code.JumpToOriginal(13, site.after);
    for (const size_t jump : fail) {
        code.Land(jump, code.Here());
    }
    code.Land(unknown, code.Here());
}

// if (!playersState_.cp_) { <here> list = GetPresetCarList(); ... }
void MakeArcadeCar(AdhocCode& code, const ArcadeSite& site) {
    const u32 parts = site.locals + 1;
    const u32 iterator = site.locals + 2;
    const u32 car = site.locals + 3;
    const auto fail = ArcadeReadParts(code, site.statics, site.locals, parts);
    code.Eval({"self"}, 0);
    code.Method("GetPresetCarList");
    code.Get("iterator");
    code.Store("arcade_in", iterator);
    const u32 loop = code.Here();
    code.Eval({"arcade_in"}, iterator);
    code.Get("fetch_next");
    const size_t done = code.Jump(15);
    code.Eval({"arcade_in"}, iterator);
    code.Op(8);
    code.Store("arcade_car", car);
    code.Eval({"arcade_car"}, car);
    code.Method("getCarLabel");
    code.Element(2, "arcade_parts", parts);
    code.Binary("__eq__");
    code.Land(code.Jump(15), loop);
    code.Eval({"arcade_car"}, car);
    code.Eval({"ctx"}, site.local);
    code.Get("playersState_");
    code.Attr(3, "cp_");
    code.Op(57);
    code.JumpToOriginal(13, site.after);
    code.Land(done, code.Here());
    for (const size_t jump : fail) {
        code.Land(jump, code.Here());
    }
}

// At the top screen's refreshes, once ctrl is known and not nil: writes the current choices.
void MakeArcadeSave(AdhocCode& code, const ArcadeSite& site) {
    code.Eval({"ctrl"}, site.local);
    code.Method("GetPlayersState");
    code.Get("cp_");
    code.Op(22);
    code.Binary("__ne__");
    const size_t no_car = code.Jump(15);
    code.Eval({"pdistd", "WriteFile", "pdistd::WriteFile"}, site.statics);
    code.Text(kArcadeMemoryFile);
    code.Eval({"ctrl"}, site.local);
    code.Method("GetCourseInfo");
    code.Get("nickName_");
    code.Text(",");
    code.Eval({"ctrl"}, site.local);
    code.Method("GetCourseInfo");
    code.Get("weatherID_");
    code.Method("toString");
    code.Text(",");
    code.Eval({"ctrl"}, site.local);
    code.Method("GetPlayersState");
    code.Get("cp_");
    code.Method("getCarLabel");
    code.Op(30);
    code.U32(5);
    code.Call(2);
    code.Op(54);
    code.Land(no_car, code.Here());
}

constexpr std::string_view kArcadeControl = "gt7/menu/app/arcade/control.swift";
constexpr std::string_view kArcadeTop = "gt7/menu/app/arcade/events/TopRootEvent.swift";
const ArcadeSite kArcadeSites[] = {
    {kArcadeControl, "GetCourseInfo", 74, 7, 4, 24, MakeArcadeCourse, 2, 71},
    {kArcadeControl, "GetPlayersState", 46, 4, 2, 24, MakeArcadeCar, 2, 43},
    {kArcadeTop, "updateCourseInfo", 160, 9, 20, 16, MakeArcadeSave, 2, 0},
    {kArcadeTop, "updateCarInfo", 259, 15, 18, 16, MakeArcadeSave, 3, 0},
};

// FEAT-SGT-127: the preparation tour (SHADGT_PREPARE_SHADERS=1, GT7 1.71). A car change in a menu runs
// the next part. Every menu that shows a car (the dealership, Arcade, the garage) goes through the
// common SceneFaceEventProtocol.ExecChangeCarCommand. After the menu's own car command and before
// its completion signal, the part's loads are queued (PrepareParts):
//   cars [0, 300), then [300, 600), of DMSAccessor::CarDataAccessor::GetCarLabelListAll (587 in
//     1.71), each with its interior and (FEAT-SGT-129) a driver;
//   FEAT-SGT-129: on one car, the player's kinds of driver and the spare rims;
//   every course layout but the test ones, (FEAT-SGT-129) with its crowd;
//   FEAT-SGT-129: then, once, the reward screen, last since it replaces the scene.
// Each car: setDefaultCarParameter(Car(code), 1000 + n), "clearEntity rygt<n % 2>",
// "loadLodCarWithInterior _default<1000 + n> rygt<n % 2>", then "loadDefaultDriver 2000 false
// rygt<n % 2> false". That reads the race files and the interior, as a race builds the player's car,
// and a player sees the interior of any car he drives. Driver 2000 has head and body codes 4, as
// every driver of a race but the player's (journal 35l: character/f004, o004); mode false loads
// these race models, true also the high definition the race gives the player's (DIAG-SGT-128).
// Each layout: "clearEntity rygtc<n % 2>", then "loadCourseWithCrowd <nickname> rygtc<n % 2> 0 0",
// which opens the crowd files the race reads (DIAG-SGT-128), or "loadCourse" without the crowds.
// The extras, on the first car GT Auto has rims for (of the first 60 labels), each after a new load
// of that car: "loadDefaultDriver 2000 true", "loadSpecifiedDriver initialdriver" false and true (a
// race loads the player's driver in high definition: f005, o007, hm005, hs007), then
// "setCarWheelVariation <id> rygt<n % 2>" for each rim of GTGameSystem::GTAuto::MGTAutoBehavior().
// GetWheelItemList(&list, cp, UInt(NO_CODE32)), as the wheel shop's inventory asks it: 161 rims,
// once each though the list has one per colour; they opened 159 /carparts/race/ files.
// The reward screen: car and driver in slot 0, then the command file the scene alias names and its
// DEFAULT commands, as GT7RewardRootEvent.setSceneFace does.
// SHADGT_PREPARE_LEAVE_OUT leaves out drivers, crowds, wheels or reward (PrepareTour::Choices).
// The scene runs queued commands one at a time while its loader is busy, so when a load starts, the
// previous car or course is whole and still in memory. The load hooks have the capture scan then
// (ShaderCapture::ScanNowAndWait). Two entities: on 2026-11-21, eight stopped after about eight cars,
// where a scene's car slots likely ran out. A part leaves its last load in memory, for the capture's
// own scans while the part goes quiet; each part first clears every tour entity.
// A part is chosen by marker files in /APP_DATA, written when it is queued. The scene's queue drops
// what goes past about 1,024 commands: a car part queues 3 n + 5, the extras 3 n + 5, the courses
// 2 n + 7 (FEAT-SGT-321: the mirror's two). The script also writes how many loads it queued
// (kPrepareCountFile), so the host can tell a part that ran whole from one cut short by a car change,
// a stalled load or a closed game; the host then drops its marker, and the part runs again at a later
// car change. Layouts whose nickname begins with "test" are skipped: on 11-21, test1_L01 never
// finished loading.
// Measured on an RTX 4070 PC only: 323 cars with their interior in 5.5 min, 125 layouts in 11 min
// (without drivers or crowds), 161 rims in under 3 min (DIAG-SGT-128).
constexpr s32 kPrepareFirstSlot = 1000; // the menus use slots 0..3
constexpr s32 kPrepareDriverSlot = 2000;
constexpr s32 kPrepareExtrasSlot = 2998;
constexpr s32 kPrepareSlice = 300;
constexpr s32 kPrepareEntities = 2;
constexpr s32 kPrepareWheelsMax = 300;
constexpr s32 kPrepareWheelSearch = 60;
constexpr const char* kPrepareCountFile = "/APP_DATA/rygt_prepare.count";
constexpr const char* kPrepareRewardMarker = "/APP_DATA/rygt_prepare_reward.done";
// FEAT-SGT-322: while this file is there, the tour's code does nothing (the host writes it when the
// shader store says no tour, and until the store has said).
constexpr const char* kPrepareOffFile = "/APP_DATA/rygt_prepare.off";
constexpr const char* kPrepareDrivers[] = {"loadDefaultDriver 2000 true", "loadSpecifiedDriver initialdriver false",
                                           "loadSpecifiedDriver initialdriver true"};
static_assert(kPrepareDriverSlot == 2000 && kPrepareExtrasSlot == 2998, "the commands' text names them");

PrepareTour::Choices g_prepare_choices; // FEAT-SGT-129: read with the tour's switch (InstallGt7ScriptDump)

// FEAT-SGT-318: SHADGT_PREPARE_ONE_RUN (on unless 0): the whole tour, cars, extras and courses, runs
// at one car change. Its commands don't go into the scene's queue as the script makes them, past
// whose 1,023 the scene drops them: the host keeps them (PrepareQueuePush) and hands them to the
// queue a few at a time while the scene loads (PrepareFeedFrom). Off when the queue's hook can't go
// in (InstallPrepareTour); 0: a part per car change, as before.
bool g_prepare_one_run = false;
// FEAT-SGT-322: SHADGT_PREPARE_SHADERS=auto: the tour a fresh store runs by itself.
bool PrepareAuto() {
    const char* prepare = std::getenv("SHADGT_PREPARE_SHADERS");
    return prepare && prepare[0] == 'a';
}
// FEAT-SGT-324: the loads the one run left out, a pending store's tour having started them before.
std::atomic<u32> g_prepare_skipped{0};
// FEAT-SGT-324: the steps that failed in this game. Their pipelines and translations stay in memory,
// so drawing them again here writes nothing: they run again in the next game, not in this one.
struct FailedSteps {
    std::mutex mutex;
    std::vector<u32> steps;
    bool Has(u32 step) {
        std::scoped_lock lock{mutex};
        return std::find(steps.begin(), steps.end(), step) != steps.end();
    }
    void Add(u32 step) {
        std::scoped_lock lock{mutex};
        if (std::find(steps.begin(), steps.end(), step) == steps.end()) {
            steps.push_back(step);
        }
    }
};
FailedSteps g_failed_steps;
// FEAT-SGT-324: the end's check has had the steps that never ran made again once in this game.
bool g_prepare_rerun = false;
// FEAT-SGT-324: the scene's load commands the host hooks (the ones a part counts).
bool IsHookedLoad(std::string_view line) {
    return line.starts_with("loadLodCar ") || line.starts_with("loadLodCarWithInterior ") ||
           line.starts_with("loadInteriorWithLodCar ") || line.starts_with("loadCourse ") ||
           line.starts_with("loadCourseWithCrowd ") || line.starts_with("loadCar "); // FEAT-SGT-385
}
constexpr const char* kPrepareBeginCommand = "rygt_tour_begin"; // not scene commands: the host's marks
constexpr const char* kPrepareEndCommand = "rygt_tour_end";

enum class PreparePart : u8 { Cars, Extras, Courses, Showroom, All };

struct PreparePartInfo {
    PreparePart kind;
    s32 from; // a car part's first label
    const char* marker;
    const char* name;
};

// The parts, in their order. The extras come before the courses: a layout that never loads can't
// hold them back.
std::vector<PreparePartInfo> PrepareParts() {
    if (g_prepare_one_run) { // FEAT-SGT-318
        return {{PreparePart::All, 0, "/APP_DATA/rygt_prepare_all.done",
                 g_prepare_choices.showroom ? "cars, extras, courses and showroom" : "cars, extras and courses"}};
    }
    std::vector<PreparePartInfo> parts{
        {PreparePart::Cars, 0, "/APP_DATA/rygt_prepare_cars0.done", "cars"},
        {PreparePart::Cars, kPrepareSlice, "/APP_DATA/rygt_prepare_cars1.done", "cars"}};
    if (g_prepare_choices.drivers || g_prepare_choices.wheels) {
        parts.push_back({PreparePart::Extras, 0, "/APP_DATA/rygt_prepare_extras.done", "drivers and spare rims"});
    }
    parts.push_back({PreparePart::Courses, 0, "/APP_DATA/rygt_prepare_courses.done", "courses"});
    if (g_prepare_choices.showroom) { // FEAT-SGT-385
        parts.push_back({PreparePart::Showroom, 0, "/APP_DATA/rygt_prepare_showroom0.done", "showroom"});
        parts.push_back({PreparePart::Showroom, kPrepareSlice, "/APP_DATA/rygt_prepare_showroom1.done", "showroom"});
    }
    return parts;
}

// The tour's slots past ExecChangeCarCommand's own (kPrepareTourSites): one name per local.
struct PrepareFrame {
    u32 sf;
    u32 it, index, loads, cp, from, dp, wl, wit, item, prev, search, nick, rw, cit, tsf, scene; // locals
    u32 wait, service, host, holder; // FIX-SGT-386: locals
    u32 labels, car, code, exist, write, layouts, nickname, driver, gt_auto, uint, none, alias, // statics
        optional, conditional, proto, projects;
    u32 main, root, klass; // FIX-SGT-386: statics
};
constexpr u32 kPrepareLocals = 20;
constexpr u32 kPrepareStatics = 19;

PrepareFrame MakePrepareFrame(const ArcadeSite& site) {
    PrepareFrame f{};
    f.sf = site.local;
    const std::array locals{&f.it,   &f.index, &f.loads, &f.cp,     &f.from, &f.dp, &f.wl,  &f.wit,
                            &f.item, &f.prev,  &f.search, &f.nick, &f.rw,   &f.cit, &f.tsf, &f.scene,
                            &f.wait, &f.service, &f.host, &f.holder};
    const std::array statics{&f.labels,  &f.car,     &f.code, &f.exist, &f.write, &f.layouts,
                             &f.nickname, &f.driver, &f.gt_auto, &f.uint, &f.none, &f.alias,
                             &f.optional, &f.conditional, &f.proto, &f.projects, &f.main, &f.root, &f.klass};
    static_assert(locals.size() == kPrepareLocals && statics.size() == kPrepareStatics);
    u32 next = site.locals;
    for (u32* slot : locals) {
        *slot = next++;
    }
    next = site.statics;
    for (u32* slot : statics) {
        *slot = next++;
    }
    // FEAT-SGT-327: the tour's commands go to its own scene (PrepareTakeTourScene), in a local of
    // its own: the menu's `sf` stays the menu's (ExecChangeCarCommand signals its car change after).
    f.sf = f.scene;
    return f;
}

void PrepareCommand(AdhocCode& code, u32 sf, std::string_view text) {
    code.Eval({"sf"}, sf);
    code.Get("execCommand");
    code.Text(text);
    code.Call(1);
    code.Op(54);
}

// sf.execCommand(<what the caller pushes between Begin and End, `values` of them, as one text>)
void PrepareExecBegin(AdhocCode& code, const PrepareFrame& f) {
    code.Eval({"sf"}, f.sf);
    code.Get("execCommand");
}

void PrepareExecEnd(AdhocCode& code, u32 values) {
    code.Op(30); // STRING_PUSH
    code.U32(values);
    code.Call(1);
    code.Op(54);
}

// Pushes `entity` (" rygt" or " rygtc") and n % 2: two values for a STRING_PUSH.
void PrepareEntity(AdhocCode& code, const PrepareFrame& f, std::string_view entity) {
    code.Text(entity);
    code.Eval({"rygt_tour_n"}, f.loads);
    code.Int(kPrepareEntities);
    code.Binary("__mod__");
}

// sf.execCommand(before + entity + n % 2 + after)
void PrepareEntityCommand(AdhocCode& code, const PrepareFrame& f, std::string_view before, std::string_view entity,
                          std::string_view after = {}) {
    PrepareExecBegin(code, f);
    code.Text(before);
    PrepareEntity(code, f, entity);
    if (!after.empty()) {
        code.Text(after);
    }
    PrepareExecEnd(code, after.empty() ? 3 : 4);
}

void PrepareAddOne(AdhocCode& code, std::string_view name, u32 slot) {
    code.Eval({name}, slot);
    code.Int(1);
    code.Binary("__add__");
    code.Store(name, slot);
}

// pdistd::WriteFile(kPrepareCountFile, "" + n): how many loads the part queued.
void PrepareCount(AdhocCode& code, const PrepareFrame& f) {
    code.Eval({"pdistd", "WriteFile", "pdistd::WriteFile"}, f.write);
    code.Text(kPrepareCountFile);
    code.Eval({"rygt_tour_n"}, f.loads);
    code.Op(30); // STRING_PUSH 1: the number as text
    code.U32(1);
    code.Call(2);
    code.Op(54);
}

// FEAT-SGT-318: while the one run's code is made, n counts on from part to part (a car's slot is
// 1000 + n, and its loads come later: no two cars may share one), and the cars have no slice.
bool g_prepare_keep_n = false;
s32 g_prepare_car_slice = kPrepareSlice;

// Dims the screen, clears every tour entity (the last part left its last load), and n = 0.
void PrepareStart(AdhocCode& code, const PrepareFrame& f) {
    PrepareCommand(code, f.sf, "setScreenColorScaleTarget 1 0.5");
    for (const char* entity : {"rygt0", "rygt1", "rygtc0", "rygtc1"}) {
        PrepareCommand(code, f.sf, fmt::format("clearEntity {}", entity));
    }
    if (!g_prepare_keep_n) {
        code.Int(0);
        code.Store("rygt_tour_n", f.loads);
    }
}

// it = GetCarLabelListAll().iterator
void PrepareLabels(AdhocCode& code, const PrepareFrame& f) {
    code.Eval({"DMSAccessor", "CarDataAccessor", "GetCarLabelListAll",
               "DMSAccessor::CarDataAccessor::GetCarLabelListAll"},
              f.labels);
    code.Call(0);
    code.Get("iterator");
    code.Store("rygt_tour_in", f.it);
}

// cp = GTCarParameter::Car(GetCarCodeByLabel(it's label)), the iterator having fetched one
void PrepareCarOfLabel(AdhocCode& code, const PrepareFrame& f) {
    code.Eval({"GTCarParameter", "Car(UInt)", "GTCarParameter::Car(UInt)"}, f.car);
    code.Eval({"DMSAccessor", "CarDataAccessor", "GetCarCodeByLabel",
               "DMSAccessor::CarDataAccessor::GetCarCodeByLabel"},
              f.code);
    code.Eval({"rygt_tour_in"}, f.it);
    code.Op(8);
    code.Call(1);
    code.Call(1);
    code.Store("rygt_tour_cp", f.cp);
}

// sf.setDefaultCarParameter(cp, slot [+ n])
void PrepareSetCar(AdhocCode& code, const PrepareFrame& f, s32 slot, bool plus_n) {
    code.Eval({"sf"}, f.sf);
    code.Get("setDefaultCarParameter");
    code.Eval({"rygt_tour_cp"}, f.cp);
    code.Int(slot);
    if (plus_n) {
        code.Eval({"rygt_tour_n"}, f.loads);
        code.Binary("__add__");
    }
    code.Call(2);
    code.Op(54);
}

// dp = GTPilot::CarDriverParameter() with head and body codes 4; sf.setDefaultCarDriverParameter(dp, slot)
void PrepareDriver(AdhocCode& code, const PrepareFrame& f, s32 slot) {
    code.Eval({"GTPilot", "CarDriverParameter", "GTPilot::CarDriverParameter"}, f.driver);
    code.Call(0);
    code.Store("rygt_tour_dp", f.dp);
    for (const char* set : {"setHeadCode(Int)", "setBodyCode(Int)"}) {
        code.Eval({"rygt_tour_dp"}, f.dp);
        code.Get(set);
        code.Int(4);
        code.Call(1);
        code.Op(54);
    }
    code.Eval({"sf"}, f.sf);
    code.Get("setDefaultCarDriverParameter");
    code.Eval({"rygt_tour_dp"}, f.dp);
    code.Int(slot);
    code.Call(2);
    code.Op(54);
}

// "clearEntity rygt<n % 2>", then "loadLodCarWithInterior _default<slot [+ n]> rygt<n % 2>"
void PrepareLoadCar(AdhocCode& code, const PrepareFrame& f, s32 slot, bool plus_n) {
    PrepareEntityCommand(code, f, "clearEntity", " rygt");
    PrepareExecBegin(code, f);
    code.Text("loadLodCarWithInterior _default");
    code.Int(slot);
    if (plus_n) {
        code.Eval({"rygt_tour_n"}, f.loads);
        code.Binary("__add__");
    }
    PrepareEntity(code, f, " rygt");
    PrepareExecEnd(code, 4);
    // FEAT-SGT-334: with its lamps on, as a race's cars at night (the game's own car scenes send these
    // after a load): on 2026-12-05 a night race made its new pipelines only with AI cars on the grid,
    // and without them its keys were the day's.
    for (const char* lamp : {"setCarLampMode highbeam", "setCarHeadLightRadiusScale 1.0",
                             "setCarTailLampRadiusScale 1.0"}) {
        PrepareEntityCommand(code, f, lamp, " rygt");
    }
}

// Cars [from, from + 300), `from` being set by the part chooser.
void MakePrepareCars(AdhocCode& code, const PrepareFrame& f) {
    PrepareStart(code, f);
    if (g_prepare_choices.drivers) {
        PrepareDriver(code, f, kPrepareDriverSlot);
    }
    PrepareLabels(code, f);
    code.Int(0);
    code.Store("rygt_tour_i", f.index);
    const u32 loop = code.Here();
    code.Eval({"rygt_tour_in"}, f.it);
    code.Get("fetch_next");
    std::vector<size_t> done{code.Jump(15)};
    // i < from + slice; the labels before from are passed
    code.Eval({"rygt_tour_i"}, f.index);
    code.Eval({"rygt_tour_from"}, f.from);
    code.Int(g_prepare_car_slice);
    code.Binary("__add__");
    code.Binary("__lt__");
    done.push_back(code.Jump(15));
    code.Eval({"rygt_tour_i"}, f.index);
    code.Eval({"rygt_tour_from"}, f.from);
    code.Binary("__lt__");
    const size_t load = code.Jump(15);
    const size_t skip = code.Jump(13);
    code.Land(load, code.Here());
    PrepareCarOfLabel(code, f);
    PrepareSetCar(code, f, kPrepareFirstSlot, true);
    PrepareLoadCar(code, f, kPrepareFirstSlot, true);
    if (g_prepare_choices.drivers) {
        PrepareEntityCommand(code, f, "loadDefaultDriver 2000 false", " rygt", " false");
    }
    PrepareAddOne(code, "rygt_tour_n", f.loads);
    code.Land(skip, code.Here());
    PrepareAddOne(code, "rygt_tour_i", f.index);
    code.Land(code.Jump(13), loop);
    for (const size_t jump : done) {
        code.Land(jump, code.Here());
    }
    PrepareCount(code, f);
}

// FEAT-SGT-385: the showroom. Brand Central, the dealerships and the car purchase show a car on the
// stage BrandCentral_CarShowroom, which loads its full model (2026-12-07: "_default0 car0 true false
// mirror", then changeCar with the same text for the next car; both the car command's type 1, as
// loadCar). The cars part loads the race's LOD model only, so each car a player looked at there
// still compiled. Cars [from, from + slice), each in slot kPrepareFirstSlot + its label's index (the
// slot PrepareGiveCars gives it again in a new scene): "clearEntity rygt<n % 2>", then "loadCar
// _default<slot> rygt<n % 2> true false mirror", the showroom's own text.
constexpr const char* kPrepareStageCommands[] = {
    "setForceGraphicsConfigModeStageHQ true",
    "setEffectParameter enableRayTracingSpecular 1",
    "setEffectParameter rayTracingSpecularType 1",
    "setMirrorMode 1",
    "setMirrorRenderRate 16",
    "setCarLoadingAllParts true",
    "setCarBufferInfo 4",
    "setEffectParameter circular_defocus 1",
    "loadRunway floor.runway",
    "setMirrorMode true true 0 0 0 0 0 true",
    "enableScapesMode 1",
    "setWorldPassAsForwardPass 1",
    "enableShadowCastsOnlyOnNonWorld 1",
    "enableGlobalShadows 16",
    "setCarLoadingAllParts color",
    "setEffectParameter aaMode 3",
};
constexpr const char* kPrepareStageUndo[] = {
    "setForceGraphicsConfigModeStageHQ false",
    "setEffectParameter enableRayTracingSpecular 0",
    "setEffectParameter circular_defocus 0",
    "enableScapesMode 0",
    "setWorldPassAsForwardPass 0",
    "enableShadowCastsOnlyOnNonWorld 0",
    "setCarLoadingAllParts false",
};

void MakePrepareShowroom(AdhocCode& code, const PrepareFrame& f) {
    PrepareStart(code, f);
    // FEAT-SGT-385: Brand Central's stage, set up as the game sets it up before its car loads (its
    // scene commands, 2026-12-07). In the tour's plain scene the showroom pass made no new shaders
    // and Brand Central then made about 850. Its schedules (camera timelines) are left out; the
    // switches go back after the pass.
    for (const char* stage : kPrepareStageCommands) {
        PrepareCommand(code, f.sf, stage);
    }
    PrepareLabels(code, f);
    code.Int(0);
    code.Store("rygt_tour_i", f.index);
    const u32 loop = code.Here();
    code.Eval({"rygt_tour_in"}, f.it);
    code.Get("fetch_next");
    std::vector<size_t> done{code.Jump(15)};
    // i < from + slice; the labels before from are passed
    code.Eval({"rygt_tour_i"}, f.index);
    code.Eval({"rygt_tour_from"}, f.from);
    code.Int(g_prepare_car_slice);
    code.Binary("__add__");
    code.Binary("__lt__");
    done.push_back(code.Jump(15));
    code.Eval({"rygt_tour_i"}, f.index);
    code.Eval({"rygt_tour_from"}, f.from);
    code.Binary("__lt__");
    const size_t load = code.Jump(15);
    const size_t skip = code.Jump(13);
    code.Land(load, code.Here());
    // sf.setDefaultCarParameter(cp, first slot + i)
    PrepareCarOfLabel(code, f);
    code.Eval({"sf"}, f.sf);
    code.Get("setDefaultCarParameter");
    code.Eval({"rygt_tour_cp"}, f.cp);
    code.Int(kPrepareFirstSlot);
    code.Eval({"rygt_tour_i"}, f.index);
    code.Binary("__add__");
    code.Call(2);
    code.Op(54);
    PrepareEntityCommand(code, f, "clearEntity", " rygt");
    PrepareExecBegin(code, f);
    code.Text("loadCar _default");
    code.Int(kPrepareFirstSlot);
    code.Eval({"rygt_tour_i"}, f.index);
    code.Binary("__add__");
    PrepareEntity(code, f, " rygt");
    code.Text(" true false mirror");
    PrepareExecEnd(code, 5);
    PrepareAddOne(code, "rygt_tour_n", f.loads);
    code.Land(skip, code.Here());
    PrepareAddOne(code, "rygt_tour_i", f.index);
    code.Land(code.Jump(13), loop);
    for (const size_t jump : done) {
        code.Land(jump, code.Here());
    }
    for (const char* stage : kPrepareStageUndo) {
        PrepareCommand(code, f.sf, stage);
    }
    PrepareCount(code, f);
}

// wl = MGTAutoBehavior().GetWheelItemList(&wl, cp, UInt(NO_CODE32)), the list filled through the reference
void PrepareWheelList(AdhocCode& code, const PrepareFrame& f) {
    code.Eval({"GTGameSystem", "GTAuto", "MGTAutoBehavior", "GTGameSystem::GTAuto::MGTAutoBehavior"}, f.gt_auto);
    code.Call(0);
    code.Get("GetWheelItemList");
    code.Var(36, {"rygt_tour_wl"}, f.wl); // VAR_PUSH
    code.Eval({"rygt_tour_cp"}, f.cp);
    code.Eval({"UInt", "UInt"}, f.uint);
    code.Eval({"GTDataModelingSystem", "NoCode32", "NO_CODE32", "GTDataModelingSystem::NoCode32::NO_CODE32"}, f.none);
    code.Call(1);
    code.Call(3);
    code.Op(54);
}

// On one car: the player's kinds of driver, then each spare rim, the car loaded again for each.
size_t PrepareExtrasCar(AdhocCode& code, const PrepareFrame& f);
void MakePrepareExtrasLoads(AdhocCode& code, const PrepareFrame& f);

void MakePrepareExtras(AdhocCode& code, const PrepareFrame& f) {
    PrepareStart(code, f);
    const size_t empty = PrepareExtrasCar(code, f);
    PrepareSetCar(code, f, kPrepareExtrasSlot, false);
    MakePrepareExtrasLoads(code, f);
    code.Land(empty, code.Here());
    PrepareCount(code, f);
}

// The extras' car in cp (the first label's, or with wheels the first the wheel shop has rims for,
// its list in wl). Returns the jump taken when there are no labels.
size_t PrepareExtrasCar(AdhocCode& code, const PrepareFrame& f) {
    PrepareLabels(code, f);
    code.Eval({"rygt_tour_in"}, f.it);
    code.Get("fetch_next");
    const size_t empty = code.Jump(15);
    PrepareCarOfLabel(code, f);
    if (g_prepare_choices.wheels) {
        // the first car the wheel shop has rims for, of the first labels (a race car may have none)
        code.Int(0);
        code.Store("rygt_tour_search", f.search);
        const u32 search = code.Here();
        PrepareWheelList(code, f);
        code.Eval({"rygt_tour_wl"}, f.wl);
        code.Get("size");
        code.Int(0);
        code.Binary("__gt__");
        const size_t none = code.Jump(15);
        const size_t found = code.Jump(13);
        code.Land(none, code.Here());
        code.Eval({"rygt_tour_search"}, f.search);
        code.Int(kPrepareWheelSearch);
        code.Binary("__lt__");
        std::vector<size_t> give_up{code.Jump(15)};
        code.Eval({"rygt_tour_in"}, f.it);
        code.Get("fetch_next");
        give_up.push_back(code.Jump(15));
        PrepareCarOfLabel(code, f);
        PrepareAddOne(code, "rygt_tour_search", f.search);
        code.Land(code.Jump(13), search);
        for (const size_t jump : give_up) {
            code.Land(jump, code.Here());
        }
        code.Land(found, code.Here());
    }
    return empty;
}

// The extras' loads, the car set in kPrepareExtrasSlot.
void MakePrepareExtrasLoads(AdhocCode& code, const PrepareFrame& f) {
    if (g_prepare_choices.drivers) {
        PrepareDriver(code, f, kPrepareDriverSlot);
        for (const char* driver : kPrepareDrivers) {
            PrepareLoadCar(code, f, kPrepareExtrasSlot, false);
            PrepareEntityCommand(code, f, driver, " rygt", " false");
            PrepareAddOne(code, "rygt_tour_n", f.loads);
        }
    }
    if (g_prepare_choices.wheels) {
        const s32 most = (g_prepare_choices.drivers ? s32(std::size(kPrepareDrivers)) : 0) + kPrepareWheelsMax;
        if (g_prepare_keep_n) {
            // FEAT-SGT-318: n counts on from the cars: the rims stop at most past where the
            // extras began (rw is the reward's, free in this run)
            code.Eval({"rygt_tour_n"}, f.loads);
            code.Int(most - (g_prepare_choices.drivers ? s32(std::size(kPrepareDrivers)) : 0));
            code.Binary("__add__");
            code.Store("rygt_tour_rw", f.rw);
        }
        code.Int(0);
        code.Store("rygt_tour_prev", f.prev);
        code.Eval({"rygt_tour_wl"}, f.wl);
        code.Get("iterator");
        code.Store("rygt_tour_wit", f.wit);
        const u32 loop = code.Here();
        code.Eval({"rygt_tour_wit"}, f.wit);
        code.Get("fetch_next");
        std::vector<size_t> done{code.Jump(15)};
        code.Eval({"rygt_tour_n"}, f.loads);
        if (g_prepare_keep_n) {
            code.Eval({"rygt_tour_rw"}, f.rw);
        } else {
            code.Int(most);
        }
        code.Binary("__lt__");
        done.push_back(code.Jump(15));
        code.Eval({"rygt_tour_wit"}, f.wit);
        code.Op(8);
        code.Store("rygt_tour_item", f.item);
        // the list has each rim once per colour, one after the other: a rim is mounted once
        code.Eval({"rygt_tour_item"}, f.item);
        code.Get("ID_");
        code.Eval({"rygt_tour_prev"}, f.prev);
        code.Binary("__eq__");
        const size_t same = code.Jump(14); // JUMP_IF_TRUE
        code.Eval({"rygt_tour_item"}, f.item);
        code.Get("ID_");
        code.Store("rygt_tour_prev", f.prev);
        PrepareLoadCar(code, f, kPrepareExtrasSlot, false);
        // "setCarWheelVariation " + item.ID_ + " rygt" + n % 2, as SceneFaceEvent.SetCarWheel does
        PrepareExecBegin(code, f);
        code.Text("setCarWheelVariation ");
        code.Eval({"rygt_tour_item"}, f.item);
        code.Get("ID_");
        PrepareEntity(code, f, " rygt");
        PrepareExecEnd(code, 4);
        PrepareAddOne(code, "rygt_tour_n", f.loads);
        code.Land(same, code.Here());
        code.Land(code.Jump(13), loop);
        for (const size_t jump : done) {
            code.Land(jump, code.Here());
        }
    }
}

// FEAT-SGT-331: a car's load reads the car its scene was given (setDefaultCarParameter, a call on
// the scene, never a command the feed keeps). When the tour goes on in another scene (another app,
// a race in between) with car loads left, that scene has none of them: on 2026-12-05 its 620 car
// loads after a race loaded nothing, and each passed for having nothing left to build. So the
// tour's scene, taken while kPrepareParamsFile is there (the host keeps it while car loads are left,
// PrepareQueuePush), is given every car of the one run as MakePrepareAll gave them: the cars in
// slot kPrepareFirstSlot + n, the extras' car and driver. Nothing is pushed.
constexpr const char* kPrepareParamsFile = "/APP_DATA/rygt_prepare_params.todo";

void PrepareGiveCars(AdhocCode& code, const PrepareFrame& f) {
    if (g_prepare_choices.drivers) {
        PrepareDriver(code, f, kPrepareDriverSlot);
    }
    // for (n = 0; it.fetch_next(); ++n) setDefaultCarParameter(car of label, first slot + n)
    code.Int(0);
    code.Store("rygt_tour_n", f.loads);
    PrepareLabels(code, f);
    const u32 loop = code.Here();
    code.Eval({"rygt_tour_in"}, f.it);
    code.Get("fetch_next");
    const size_t done = code.Jump(15);
    PrepareCarOfLabel(code, f);
    PrepareSetCar(code, f, kPrepareFirstSlot, true);
    PrepareAddOne(code, "rygt_tour_n", f.loads);
    code.Land(code.Jump(13), loop);
    code.Land(done, code.Here());
    if (g_prepare_choices.drivers || g_prepare_choices.wheels) {
        const size_t empty = PrepareExtrasCar(code, f);
        PrepareSetCar(code, f, kPrepareExtrasSlot, false);
        code.Land(empty, code.Here());
    }
}

// FEAT-SGT-321: SHADGT_PREPARE_MIRROR (on unless 0): the courses part first turns the scene's mirror
// on, drawn every frame, and leaves it on for every layout. A race draws its mirror as a pass of its
// own, one sample per pixel where the main view has two (PS4 Pro mode): a GT7 race on 2026-12-04
// still made 116 such variants of known pixel shaders. A state command doesn't make the scene wait,
// as a load does, so it is set once, before the loads, and holds through them.
constexpr const char* kPrepareMirrorCommands[] = {"setMirrorMode true", "setMirrorRenderRate 1"};

bool PrepareMirror() {
    const char* mirror = std::getenv("SHADGT_PREPARE_MIRROR");
    return !(mirror && std::strcmp(mirror, "0") == 0);
}

// FEAT-SGT-330: the scene's state for the courses (the mirror), in a group of its own (from
// kPrepareStateMark): PlanSteps keeps the groups without a load, so a resumed tour still sets it,
// AdoptQueueLocked sets it again in a new scene, and a race in between has it set again after it.
// FEAT-SGT-334: no time of day: the scene's "setAstronomyDateTime specified" stayed for the races
// after it (on 2026-12-05 a race drew its track black and its buildings white, at the tour's time or
// at midday set back), and the night needed no pass of its own (a race's night pipelines came of
// its AI cars' lamps: see PrepareLoadCar). Nor weather: rain ("enableWeatherSystemStub 1",
// "setWeatherStubPrecipitation 1.0") broke a race the same way though the menus' values were set back
// before it, and a wet race made the dry one's keys.
constexpr const char* kPrepareStateMark = "clearEntity rygtstate";

void PrepareLayouts(AdhocCode& code, const PrepareFrame& f);

// Every layout but the test ones, each with its crowd.
void MakePrepareCourses(AdhocCode& code, const PrepareFrame& f) {
    PrepareStart(code, f);
    // FEAT-SGT-331: the mirror in a state group, so that a scene the tour goes on in
    // (AdoptQueueLocked) has it too.
    if (PrepareMirror()) { // FEAT-SGT-321
        PrepareCommand(code, f.sf, kPrepareStateMark);
        for (const char* command : kPrepareMirrorCommands) {
            PrepareCommand(code, f.sf, command);
        }
    }
    PrepareLayouts(code, f);
    PrepareCount(code, f);
}

// Each layout but the test ones, loaded with its crowd.
void PrepareLayouts(AdhocCode& code, const PrepareFrame& f) {
    code.Eval({"DMSAccessor", "CourseDataAccessor", "GetCourseLayoutIDListAll",
               "DMSAccessor::CourseDataAccessor::GetCourseLayoutIDListAll"},
              f.layouts);
    code.Call(0);
    code.Get("iterator");
    code.Store("rygt_tour_in", f.it);
    const u32 loop = code.Here();
    code.Eval({"rygt_tour_in"}, f.it);
    code.Get("fetch_next");
    const size_t done = code.Jump(15);
    code.Eval({"DMSAccessor", "CourseDataAccessor", "GetCourseLayoutNickName",
               "DMSAccessor::CourseDataAccessor::GetCourseLayoutNickName"},
              f.nickname);
    code.Eval({"rygt_tour_in"}, f.it);
    code.Op(8);
    code.Call(1);
    code.Store("rygt_tour_nick", f.nick);
    // if (nick.beginWith("test")) skip it
    code.Eval({"rygt_tour_nick"}, f.nick);
    code.Get("beginWith");
    code.Text("test");
    code.Call(1);
    const size_t load = code.Jump(15);
    const size_t skip = code.Jump(13);
    code.Land(load, code.Here());
    PrepareEntityCommand(code, f, "clearEntity", " rygtc");
    // "loadCourseWithCrowd " + nick + " rygtc" + n % 2 + " 0 0", or "loadCourse " + nick + " rygtc" + n % 2
    PrepareExecBegin(code, f);
    code.Text(g_prepare_choices.crowds ? "loadCourseWithCrowd " : "loadCourse ");
    code.Eval({"rygt_tour_nick"}, f.nick);
    PrepareEntity(code, f, " rygtc");
    if (g_prepare_choices.crowds) {
        code.Text(" 0 0");
    }
    PrepareExecEnd(code, g_prepare_choices.crowds ? 5 : 4);
    PrepareAddOne(code, "rygt_tour_n", f.loads);
    code.Land(skip, code.Here());
    code.Land(code.Jump(13), loop);
    code.Land(done, code.Here());
}

// As GT7RewardRootEvent.setSceneFace: car 0 and driver 0, then the command file the scene alias
// names, and the commands of its DEFAULT list (reward/control.swift GetDefaultCommand). The tour's
// entities go first: the courses' part left two layouts with their crowd. From a menu, this scene
// lacks what a race's reward screen also shows: the player's car with its livery, his driver in
// high definition, and its two characters (ma07s, mf05s).
void MakePrepareReward(AdhocCode& code, const PrepareFrame& f) {
    for (const char* entity : {"rygt0", "rygt1", "rygtc0", "rygtc1"}) {
        PrepareCommand(code, f.sf, fmt::format("clearEntity {}", entity));
    }
    PrepareLabels(code, f);
    code.Eval({"rygt_tour_in"}, f.it);
    code.Get("fetch_next");
    const size_t empty = code.Jump(15);
    PrepareCarOfLabel(code, f);
    PrepareSetCar(code, f, 0, false);
    PrepareDriver(code, f, 0);
    PrepareCommand(code, f.sf, "setCommandFileCompleteSignal 0 RYGTRW");
    // rw = CommonControls::SceneAliasControl().GetCommandFilePath("Reward_Sequence"): [path, command sets]
    code.Eval({"CommonControls", "SceneAliasControl", "CommonControls::SceneAliasControl"}, f.alias);
    code.Call(0);
    code.Get("GetCommandFilePath");
    code.Text("Reward_Sequence");
    code.Call(1);
    code.Store("rygt_tour_rw", f.rw);
    // sf.loadCommandFile(rw[0])
    code.Eval({"sf"}, f.sf);
    code.Get("loadCommandFile");
    code.Element(0, "rygt_tour_rw", f.rw);
    code.Call(1);
    code.Op(54);
    // for (c in rw[1]["DEFAULT"]) sf.execCommand(c)
    code.Element(1, "rygt_tour_rw", f.rw);
    code.Text("DEFAULT");
    code.Op(62); // ELEMENT_EVAL
    code.Get("iterator");
    code.Store("rygt_tour_cit", f.cit);
    const u32 loop = code.Here();
    code.Eval({"rygt_tour_cit"}, f.cit);
    code.Get("fetch_next");
    const size_t done = code.Jump(15);
    code.Eval({"sf"}, f.sf);
    code.Get("execCommand");
    code.Eval({"rygt_tour_cit"}, f.cit);
    code.Op(8);
    code.Call(1);
    code.Op(54);
    code.Land(code.Jump(13), loop);
    code.Land(done, code.Here());
    code.Land(empty, code.Here());
}

// FEAT-SGT-318: every car, the extras and every course, between the host's two marks (the host
// keeps what comes between them, PrepareQueuePush). n counts on through the three; the count file
// says the total.
void MakePrepareAll(AdhocCode& code, const PrepareFrame& f) {
    PrepareCommand(code, f.sf, kPrepareBeginCommand);
    code.Int(0);
    code.Store("rygt_tour_from", f.from);
    code.Int(0);
    code.Store("rygt_tour_n", f.loads);
    g_prepare_keep_n = true;
    g_prepare_car_slice = 1 << 20;
    MakePrepareCars(code, f);
    if (g_prepare_choices.drivers || g_prepare_choices.wheels) {
        MakePrepareExtras(code, f);
    }
    MakePrepareCourses(code, f);
    if (g_prepare_choices.showroom) { // FEAT-SGT-385: last, as the courses' mirror state holds through it
        MakePrepareShowroom(code, f);
    }
    g_prepare_keep_n = false;
    g_prepare_car_slice = kPrepareSlice;
    PrepareCommand(code, f.sf, kPrepareEndCommand);
}

// FEAT-SGT-327: the tour's own scene, so that no menu's scene is used and no menu stops it: the
// tour runs in the background, while the player goes on (GT7's shader preparation as a PC game's,
// its stutter aside). Only GT Auto's project has the thumbnail page a scene the player doesn't see
// needs (ThumbnailRenderRoot; the world map's and home's don't). So each app without a thumbnail
// renderer of its own, at the end of Projects::ServiceBase.Initialize (which every app's service
// runs), loads GT Auto's project as the game's photo mode loads its own
// (manager.loadProject("/" + PROJECT_ROOT_DIR + "/gtauto/gtauto")), and binds a
// CommonServices::ThumbnailRenderService of the tour's (not the game's shared one, which is left
// alone) to that project's page, pushed on the app's render context and stood by as GT Auto's is.
// The service and the render context are kept on the loaded project (kPrepareSceneHolder), and at
// the start of ServiceBase.Finalize the page is released, the service finalized and the project unloaded
// (MakeTourSceneRelease): GT Auto, and the livery editors (renderers of their own: never touched),
// load theirs as before. Each step is checked first; kPrepareSceneFile tells how far the last app got.
constexpr const char* kPrepareSceneFile = "/APP_DATA/rygt_prepare_scene.txt";
constexpr const char* kPrepareSceneTourFile = "/APP_DATA/rygt_prepare_scene_tour.txt";
constexpr const char* kPrepareSceneReleaseFile = "/APP_DATA/rygt_prepare_scene_release.txt";
constexpr const char* kPrepareSceneContextFile = "/APP_DATA/rygt_prepare_scene_context.txt";
constexpr const char* kPrepareSceneWaitFile = "/APP_DATA/rygt_prepare_scene_wait.txt"; // FEAT-SGT-333
constexpr const char* kPrepareSceneRaceAppFile = "/APP_DATA/rygt_prepare_scene_race_app.txt"; // FIX-SGT-360
// While the tour may run (from OnTourDecided, until it's done): unlike kPrepareOffFile,
// it stays while a part runs, so each app the player goes to meanwhile makes its scene.
constexpr const char* kPrepareSceneOnFile = "/APP_DATA/rygt_scene.on";
// The host's mark (not a scene command): the script pushes it into the tour's scene at each menu
// load, so the feed takes the scene of the app the player went to (PrepareQueuePush).
constexpr const char* kPrepareSceneCommand = "rygt_tour_scene";
// FIX-SGT-360: kPrepareSceneCommand from a race's app (kRaceProjects). GT7's race flag (GAME-002)
// rises at the event's entry, which for a License test (and maybe others) is a second after its
// app's Initialize: told only by the flag, the app took the scene as a menu's, the feed went on
// handing it loads, nothing was cleared, and the race's load hung (2026-12-06).
constexpr const char* kPrepareSceneRaceCommand = "rygt_tour_scene_race";
// FIX-SGT-360: the race apps' projects, by their names in main::__projects__.
constexpr const char* kRaceProjects[] = {
    "GT7RaceCircuitExperienceProject", "GT7RaceDriftTrialProject",       "GT7RaceGrandPrixProject",
    "GT7RaceLicenseProject",           "GT7RaceMachineLearningProject",  "GT7RaceMissionProject",
    "GT7RaceMissionSophyProject",      "GT7RaceOnlineDailyProject",      "GT7RaceOnlineDriftTrialProject",
    "GT7RaceOnlineLiveProject",        "GT7RaceOnlineLobbyProject",      "GT7RaceOnlineTimeTrialProject",
    "GT7RaceReplayProject",            "GT7RaceSingleProject",           "GT7RaceSplitScreenProject",
    "GT7RaceTimeTrialProject",         "GT7RaceTutorialProject",         "GT7RaceWeeklyTimeTrialProject",
};
// The project with the page, by its name in main::__projects__ and its folder.
constexpr const char* kPrepareSceneProject = "GTAutoProject";
constexpr const char* kPrepareSceneProjectPath = "/gtauto/gtauto";
// What the tour keeps on the loaded project: an array (defined once: a static stays, even through
// removeStatic and the project's unload) of its service, the render context and the app's service
// that made it (only its own Finalize releases it: a project opened over the app, photo mode's or an
// overlay's, finalizes its service too, while the app goes on); emptied at the release.
constexpr const char* kPrepareSceneHolder = "rygt_tour";
// Written once the scene stands by, removed at its release: GT Auto's project stays in
// main::__projects__ once unloaded, so this, not the registry, tells a live scene from a leftover.
constexpr const char* kPrepareSceneLiveFile = "/APP_DATA/rygt_scene.live";
// The release's mark (not a scene command): the feed stops handing commands to the scene's queue.
constexpr const char* kPrepareSceneGoneCommand = "rygt_tour_scene_gone";
// FEAT-SGT-331: PrepareTakeTourScene gave its scene the cars (kPrepareParamsFile), just before kPrepareSceneCommand.
constexpr const char* kPrepareCarsGivenCommand = "rygt_tour_cars_given";
// FEAT-SGT-333: a race's app, once the tour's scene has no load left running: the host clears the
// scene's cars, courses and stage, and keeps kPrepareSceneBusyFile until its queue has run them.
constexpr const char* kPrepareRaceClearCommand = "rygt_tour_race_clear";
constexpr const char* kPrepareSceneBusyFile = "/APP_DATA/rygt_scene.busy";
// FIX-SGT-406: the host gave up on those clears (10 s, some never ran): the race's app goes on.
constexpr const char* kPrepareSceneStuckFile = "/APP_DATA/rygt_scene.stuck";
// What a released scene's holder holds alone while its project stays loaded for the next app.
constexpr const char* kPrepareSceneKept = "kept";
// FEAT-SGT-327: there while a race's app runs (the host makes it at the app's kPrepareSceneCommand):
// the tour's scene is hidden then, so the race draws its own world.
constexpr const char* kPrepareSceneRaceFile = "/APP_DATA/rygt_scene.race";
// FEAT-SGT-327: there once the game pushed into a scene of its own (the host makes it): the tour's
// scene is made only after that. A scene made at the first app's start took GT7's listed culling
// block (0x1020000f00) before the race's world did: the race culled in course memory instead, and
// its first second after the menus drew stale culling (missing scenery).
constexpr const char* kPrepareSceneReadyFile = "/APP_DATA/rygt_scene.ready";

void PrepareMark(AdhocCode& code, u32 write, const char* file, std::string_view text) {
    code.Eval({"pdistd", "WriteFile", "pdistd::WriteFile"}, write);
    code.Text(file);
    code.Text(text);
    code.Call(2);
    code.Op(54);
}

// OptionalCast(ConditionalCast(<what the caller pushed first>, CommonServices::ThumbnailRenderServiceProtocol))
// != nil: the caller pushes OptionalCast, ConditionalCast and the service, then this.
void PrepareThumbnailProtocol(AdhocCode& code, u32 proto) {
    code.Eval({"CommonServices", "ThumbnailRenderServiceProtocol", "CommonServices::ThumbnailRenderServiceProtocol"},
              proto);
    code.Call(2);
    code.Call(1);
    code.Op(22); // nil
    code.Binary("__ne__");
}

// Pushes main::__projects__.defined(kPrepareSceneProject).
void PrepareSceneProjectDefined(AdhocCode& code, u32 projects) {
    code.Eval({"main", "__projects__", "main::__projects__"}, projects);
    code.Get("defined");
    code.Text(kPrepareSceneProject);
    code.Call(1);
}

// Pushes main::__projects__[kPrepareSceneProject].
void PrepareSceneProject(AdhocCode& code, u32 projects) {
    code.Eval({"main", "__projects__", "main::__projects__"}, projects);
    code.Text(kPrepareSceneProject);
    code.Op(62);
}

// Pushes pdistd::Exist(kPrepareSceneLiveFile).
void PrepareSceneLive(AdhocCode& code, u32 exist) {
    code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
    code.Text(kPrepareSceneLiveFile);
    code.Call(1);
}

// Projects::ServiceBase.Initialize(renderContext, project, sequenceContext, app, dm), at its end
// (the app is bound). Locals self 0, renderContext 1, project 2, sequenceContext 3; the service at
// 20, the loaded project at 21, its holder at 22. Statics from 1: Exist, WriteFile, the service's
// class, OptionalCast, ConditionalCast, the protocol, main, PROJECT_ROOT_DIR, __projects__.
void PrepareSceneLetGo(AdhocCode& code, u32 write, const char* file, u32 p, u32 holder, u32 scene);

// GT Auto takes the tour's scene over, a load of the tour's maybe still running in it: nothing is
// torn down (the scene freed under a load crashes), the feed is told (kPrepareSceneGoneCommand) and
// the scene hidden, as GT Auto's renders leave it. Locals: p (the project), scene (any).
// if (p.defined("alias_ThumbnailRenderRoot")) { scene = p.alias_ThumbnailRenderRoot;
//     if (scene.defined("alias_SceneFace")) { scene = scene.alias_SceneFace;
//         scene.execCommand(kPrepareSceneGoneCommand); scene.visible = false } }
void PrepareSceneHandOver(AdhocCode& code, u32 p, u32 scene) {
    std::vector<size_t> no_scene;
    code.Eval({"rygt_tour_p"}, p);
    code.Get("defined");
    code.Text("alias_ThumbnailRenderRoot");
    code.Call(1);
    no_scene.push_back(code.Jump(15));
    code.Eval({"rygt_tour_p"}, p);
    code.Get("alias_ThumbnailRenderRoot");
    code.Store("rygt_tour_scene", scene);
    code.Eval({"rygt_tour_scene"}, scene);
    code.Get("defined");
    code.Text("alias_SceneFace");
    code.Call(1);
    no_scene.push_back(code.Jump(15));
    code.Eval({"rygt_tour_scene"}, scene);
    code.Get("alias_SceneFace");
    code.Store("rygt_tour_scene", scene);
    code.Eval({"rygt_tour_scene"}, scene);
    code.Get("execCommand");
    code.Text(kPrepareSceneGoneCommand);
    code.Call(1);
    code.Op(54);
    code.Bool(false);
    code.Eval({"rygt_tour_scene"}, scene);
    code.Attr(3, "visible");
    code.Op(57);
    for (const size_t jump : no_scene) {
        code.Land(jump, code.Here());
    }
}

// FIX-SGT-386: where an app that started before the game had a scene keeps its service, render
// context and sequence context (3 long; emptied once used, or at that app's Finalize).
constexpr const char* kPrepareSceneWait = "rygt_tour_wait";

// if (!main.defined(kPrepareSceneWait)) main.defineStatic(kPrepareSceneWait, []);
// <name> = main.<kPrepareSceneWait>
void PrepareSceneWaitList(AdhocCode& code, u32 main, std::string_view name, u32 slot) {
    code.Eval({"main", "main"}, main);
    code.Get("defined");
    code.Text(kPrepareSceneWait);
    code.Call(1);
    const size_t defined = code.Jump(14);
    code.Eval({"main", "main"}, main);
    code.Get("defineStatic");
    code.Text(kPrepareSceneWait);
    code.Op(50);
    code.U32(0);
    code.Call(2);
    code.Op(54);
    code.Land(defined, code.Here());
    code.Eval({"main", "main"}, main);
    code.Get(kPrepareSceneWait);
    code.Store(name, slot);
}

// FIX-SGT-386: what MakeTourSceneLoad needs: statics exist, write, the service's class, main,
// PROJECT_ROOT_DIR, __projects__; locals service, host, holder; and code that pushes the app's
// service, its render context and its sequence context.
struct TourSceneInputs {
    u32 exist, write, klass, main, root, projects;
    u32 service, host, holder;
    std::function<void()> self, rc, seq;
};

// FEAT-SGT-390: the tour's page goes behind the menu's (page.display_priority =
// SequenceUtil::EnumPageLayer::Background, -10, before it's pushed, as standbyPage sets it; Main is
// 0, MainFront 10, PopupWindow 30, StatusPanel and Overlay 40, Dialog 50): the title or the menu
// stays on screen while the tour's scene draws its cars behind it (FEAT-SGT-384 keeps that scene
// from being culled); the page goes at the first app change after the tour (MakeTourSceneRelease).
constexpr s32 kTourPagePriority = -10;

// FEAT-SGT-384: GT7's menu render context (MENU::mRenderContextPS4, CUSA24769 v1.71) walks the scene
// faces listed this frame (RVA 0x18399b0) and clears bit 32 of the flags at +0x24c of any face a
// later face's rectangle covers; the face's draw (0x18af620) skips a face without it. Behind the
// title's page the tour's two faces are listed in the other order, its car scene's face counts as
// covered by its other one, and nothing of the tour's scene is drawn. While the tour's scene lives
// (from its first command to its release), the clear's mask (mov rcx, 0xfffffffeffffffff at
// 0x1839b61, its byte 4 at 0x1839b67) keeps bit 32 (0xff): one byte, written while the game runs,
// either value a whole instruction; 0xfe again at its release.
void SetTourFaceCull(bool keep_covered) {
    static constexpr Gt7Place kCullMask{0x1839b61, 0x16d3f41};
    static constexpr u8 kExpected171[] = {0x48, 0xb9, 0xff, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xff, 0xff,
                                          0x48, 0x21, 0x88, 0x4c, 0x02, 0x00, 0x00};
    // FEAT-GT7-821: the flags are at +0x240 in 1.73
    static constexpr u8 kExpected173[] = {0x48, 0xb9, 0xff, 0xff, 0xff, 0xff, 0xfe, 0xff, 0xff, 0xff,
                                          0x48, 0x21, 0x88, 0x40, 0x02, 0x00, 0x00};
    static u8* const mask_byte = []() -> u8* {
        const auto expected = Gt7Bytes(kExpected171, kExpected173);
        u8* at = reinterpret_cast<u8*>(GetModuleHandleA(nullptr)) + kCullMask;
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(at, &info, sizeof(info)) || info.State != MEM_COMMIT ||
            at + expected.size() > static_cast<u8*>(info.BaseAddress) + info.RegionSize ||
            std::memcmp(at, expected.data(), expected.size()) != 0) {
            return nullptr;
        }
        return at + 6;
    }();
    if (!mask_byte) {
        return;
    }
    const u8 value = keep_covered ? 0xff : 0xfe;
    if (*mask_byte == value) {
        return;
    }
    DWORD old_protect = 0, ignored = 0;
    if (!VirtualProtect(mask_byte, 1, PAGE_EXECUTE_READWRITE, &old_protect)) {
        return;
    }
    *reinterpret_cast<volatile u8*>(mask_byte) = value;
    VirtualProtect(mask_byte, 1, old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), mask_byte, 1);
    std::fprintf(stderr, "[prepare] FEAT-SGT-384: covered scene faces %s\n",
                 keep_covered ? "kept while the tour's scene lives" : "culled again");
}
void TourPageBehind(AdhocCode& code, const std::function<void()>& page) {
    code.Int(kTourPagePriority);
    page();
    code.Attr(3, "display_priority");
    code.Op(57);
}

// The tour's scene made in the app `in` names: GT Auto's project loaded (or, through `kept`, one
// kept loaded), the service made, initialized and stood by, and the tour moved in. Jumps to
// nothing go to `to_end`.
void MakeTourSceneLoad(AdhocCode& code, const TourSceneInputs& in, const std::vector<size_t>& kept,
                       std::vector<size_t>& to_end) {
    const u32 exist = in.exist, write = in.write, klass = in.klass, main = in.main, root = in.root;
    const u32 projects = in.projects, service = in.service, host = in.host, holder = in.holder;
    (void)exist;
    // host = main.manager.loadProject("/" + PROJECT_ROOT_DIR + kPrepareSceneProjectPath)
    code.Eval({"main", "main"}, main);
    code.Get("manager");
    code.Get("loadProject");
    code.Text("/");
    code.Eval({"main", "PROJECT_ROOT_DIR", "main::PROJECT_ROOT_DIR"}, root);
    code.Text(kPrepareSceneProjectPath);
    code.Op(30); // STRING_PUSH 3
    code.U32(3);
    code.Call(1);
    code.Store("rygt_tour_host", host);
    // if (host == nil) nothing
    code.Eval({"rygt_tour_host"}, host);
    code.Op(22);
    code.Binary("__eq__");
    const size_t loaded = code.Jump(15);
    PrepareMark(code, write, kPrepareSceneFile, "1 not loaded");
    to_end.push_back(code.Jump(13));
    code.Land(loaded, code.Here());
    for (const size_t jump : kept) {
        code.Land(jump, code.Here());
    }
    PrepareMark(code, write, kPrepareSceneFile, "2 project loaded");
    // if (!host.defined("ThumbnailRenderRoot") || !__projects__.defined(kPrepareSceneProject)):
    // it's unloaded again, nothing
    std::vector<size_t> to_unload;
    code.Eval({"rygt_tour_host"}, host);
    code.Get("defined");
    code.Text("ThumbnailRenderRoot");
    code.Call(1);
    to_unload.push_back(code.Jump(15));
    PrepareMark(code, write, kPrepareSceneFile, "2a page there");
    PrepareSceneProjectDefined(code, projects);
    to_unload.push_back(code.Jump(15));
    PrepareMark(code, write, kPrepareSceneFile, "3 project registered");
    // service = CommonServices::ThumbnailRenderService.new([binding_, bindDelegates_, bindData_])
    code.Eval({"CommonServices", "ThumbnailRenderService", "CommonServices::ThumbnailRenderService"}, klass);
    code.Get("new");
    code.Op(50);
    code.U32(3);
    for (const char* binding : {"binding_", "bindDelegates_", "bindData_"}) {
        in.self();
        code.Get(binding);
        code.Op(51);
    }
    code.Call(1);
    code.Store("rygt_tour_service", service);
    // if (!host.defined(kPrepareSceneHolder)) host.defineStatic(kPrepareSceneHolder, []);
    // holder = host.rygt_tour; holder.resize(0); holder.push(service), push(renderContext), push(self)
    code.Eval({"rygt_tour_host"}, host);
    code.Get("defined");
    code.Text(kPrepareSceneHolder);
    code.Call(1);
    const size_t has_holder = code.Jump(14);
    code.Eval({"rygt_tour_host"}, host);
    code.Get("defineStatic");
    code.Text(kPrepareSceneHolder);
    code.Op(50);
    code.U32(0);
    code.Call(2);
    code.Op(54);
    code.Land(has_holder, code.Here());
    code.Eval({"rygt_tour_host"}, host);
    code.Get(kPrepareSceneHolder);
    code.Store("rygt_tour_holder", holder);
    code.Eval({"rygt_tour_holder"}, holder);
    code.Get("resize");
    code.Int(0);
    code.Call(1);
    code.Op(54);
    for (const auto& push : {std::function<void()>{[&] { code.Eval({"rygt_tour_service"}, service); }}, in.rc,
                             in.self}) {
        code.Eval({"rygt_tour_holder"}, holder);
        code.Get("push");
        push();
        code.Call(1);
        code.Op(54);
    }
    PrepareMark(code, write, kPrepareSceneFile, "4 service made");
    // service.Initialize(renderContext, host, sequenceContext)
    code.Eval({"rygt_tour_service"}, service);
    code.Get("Initialize");
    in.rc();
    code.Eval({"rygt_tour_host"}, host);
    in.seq();
    code.Call(3);
    code.Op(54);
    PrepareMark(code, write, kPrepareSceneFile, "5 service initialized");
    TourPageBehind(code, [&] {
        code.Eval({"rygt_tour_host"}, host);
        code.Get("alias_ThumbnailRenderRoot");
    });
    // service.ThumnailRenderStandBy(renderContext); it's live
    code.Eval({"rygt_tour_service"}, service);
    code.Get("ThumnailRenderStandBy");
    in.rc();
    code.Call(1);
    code.Op(54);
    PrepareMark(code, write, kPrepareSceneLiveFile, "1");
    // Whether the page is in the render context now (standbyPage pushes it, unless the service
    // had no app or root event to stand by with): renderContext.getPageList().indexOf(root) < 0
    in.rc();
    code.Get("getPageList");
    code.Call(0);
    code.Get("indexOf");
    code.Eval({"rygt_tour_host"}, host);
    code.Get("alias_ThumbnailRenderRoot");
    code.Call(1);
    code.Int(0);
    code.Binary("__lt__");
    const size_t in_context = code.Jump(15);
    PrepareMark(code, write, kPrepareSceneFile, "6 stood by, but its page isn't in the context");
    const size_t stood_by = code.Jump(13);
    code.Land(in_context, code.Here());
    PrepareMark(code, write, kPrepareSceneFile, "6 stood by");
    code.Land(stood_by, code.Here());
    // The tour moves in at once, not at the next menu's scene load (PrepareTakeTourScene does the
    // same): if (root.defined("alias_SceneFace")) { scene = root.alias_SceneFace; scene.visible = true;
    // scene.execCommand(kPrepareSceneCommand) }
    code.Eval({"rygt_tour_host"}, host);
    code.Get("alias_ThumbnailRenderRoot");
    code.Store("rygt_tour_service", service);
    code.Eval({"rygt_tour_service"}, service);
    code.Get("defined");
    code.Text("alias_SceneFace");
    code.Call(1);
    to_end.push_back(code.Jump(15));
    code.Eval({"rygt_tour_service"}, service);
    code.Get("alias_SceneFace");
    code.Store("rygt_tour_service", service);
    code.Bool(true);
    code.Eval({"rygt_tour_service"}, service);
    code.Attr(3, "visible");
    code.Op(57);
    code.Eval({"rygt_tour_service"}, service);
    code.Get("execCommand");
    code.Text(kPrepareSceneCommand);
    code.Call(1);
    code.Op(54);
    PrepareMark(code, write, kPrepareSceneFile, "7 the tour moved in");
    to_end.push_back(code.Jump(13));
    for (const size_t jump : to_unload) {
        code.Land(jump, code.Here());
    }
    PrepareMark(code, write, kPrepareSceneFile, "no page there: unloaded");
    code.Eval({"main", "main"}, main);
    code.Get("manager");
    code.Get("unloadProject");
    code.Eval({"rygt_tour_host"}, host);
    code.Call(1);
    code.Op(54);
}

void MakeTourScene(AdhocCode& code, const ArcadeSite& site) {
    const u32 exist = site.statics, write = site.statics + 1, klass = site.statics + 2;
    const u32 optional = site.statics + 3, conditional = site.statics + 4, proto = site.statics + 5;
    const u32 main = site.statics + 6, root = site.statics + 7, projects = site.statics + 8;
    const u32 service = site.locals, host = site.locals + 1, holder = site.locals + 2;
    const u32 race = site.locals + 3; // FIX-SGT-360
    std::vector<size_t> to_end;
    // if (!pdistd::Exist(kPrepareSceneOnFile) && !pdistd::Exist(kPrepareSceneLiveFile)) nothing.
    // FEAT-SGT-327: a tour that ends within an app leaves its page live: the next app (a race) has
    // to close it all the same (the race was black), it just never makes a scene again.
    code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
    code.Text(kPrepareSceneOnFile);
    code.Call(1);
    const size_t tour_on = code.Jump(14); // JUMP_IF_TRUE
    PrepareSceneLive(code, exist);
    to_end.push_back(code.Jump(15));
    code.Land(tour_on, code.Here());
    // if (!pdistd::Exist(kPrepareSceneReadyFile) && !pdistd::Exist(kPrepareSceneLiveFile)) nothing:
    // no scene before the game's own (kPrepareSceneReadyFile)
    {
        code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
        code.Text(kPrepareSceneReadyFile);
        code.Call(1);
        const size_t ready = code.Jump(14); // JUMP_IF_TRUE
        PrepareSceneLive(code, exist);
        const size_t live = code.Jump(14);
        // FIX-SGT-386: the app's inputs are kept, and the world map's loadScene makes the scene once
        // the game's own has loaded (the world map's app is the first one, the title over it):
        // holder = main.rygt_tour_wait; holder.resize(0); holder.push(self), push(renderContext),
        // push(sequenceContext)
        PrepareSceneWaitList(code, main, "rygt_tour_holder", holder);
        code.Eval({"rygt_tour_holder"}, holder);
        code.Get("resize");
        code.Int(0);
        code.Call(1);
        code.Op(54);
        for (const auto& [name, slot] : {std::pair{"self", 0u}, std::pair{"renderContext", 1u},
                                          std::pair{"sequenceContext", 3u}}) {
            code.Eval({"rygt_tour_holder"}, holder);
            code.Get("push");
            code.Eval({name}, slot);
            code.Call(1);
            code.Op(54);
        }
        PrepareMark(code, write, kPrepareSceneFile,
                    "0 the game has no scene yet: made once the world map's has loaded");
        to_end.push_back(code.Jump(13));
        code.Land(ready, code.Here());
        code.Land(live, code.Here());
    }
    // FIX-SGT-360: whether this is a race's app, by its project, before GT7's race flag can tell:
    // rygt_tour_race = false; for (name : kRaceProjects) if (__projects__.defined(name) &&
    // __projects__[name] == project) rygt_tour_race = true
    {
        code.Bool(false);
        code.Store("rygt_tour_race", race);
        std::vector<size_t> is_race;
        for (const char* name : kRaceProjects) {
            code.Eval({"main", "__projects__", "main::__projects__"}, projects);
            code.Get("defined");
            code.Text(name);
            code.Call(1);
            const size_t undefined = code.Jump(15);
            code.Eval({"main", "__projects__", "main::__projects__"}, projects);
            code.Text(name);
            code.Op(62);
            code.Eval({"project"}, 2);
            code.Binary("__eq__");
            is_race.push_back(code.Jump(14)); // JUMP_IF_TRUE
            code.Land(undefined, code.Here());
        }
        const size_t not_race = code.Jump(13);
        for (const size_t jump : is_race) {
            code.Land(jump, code.Here());
        }
        code.Bool(true);
        code.Store("rygt_tour_race", race);
        PrepareMark(code, write, kPrepareSceneRaceAppFile, "a race's app (its project)");
        code.Land(not_race, code.Here());
    }
    // if (__projects__.defined(kPrepareSceneProject) && __projects__[...] == project): the app is GT
    // Auto's (its top menu has no renderer; it unloads the project when the player leaves): as one
    // with a renderer of its own, the tour's scene is handed over and none made
    std::vector<size_t> to_hand_over;
    PrepareSceneProjectDefined(code, projects);
    const size_t not_gt_auto = code.Jump(15);
    PrepareSceneProject(code, projects);
    code.Eval({"project"}, 2);
    code.Binary("__eq__");
    to_hand_over.push_back(code.Jump(14));
    code.Land(not_gt_auto, code.Here());
    // if (the app's service has a thumbnail renderer of its own: GT Auto, a livery editor) nothing
    code.Eval({"System", "OptionalCast", "System::OptionalCast"}, optional);
    code.Eval({"System", "ConditionalCast", "System::ConditionalCast"}, conditional);
    code.Eval({"self"}, 0);
    PrepareThumbnailProtocol(code, proto);
    const size_t no_renderer = code.Jump(15);
    for (const size_t jump : to_hand_over) {
        code.Land(jump, code.Here());
    }
    PrepareMark(code, write, kPrepareSceneFile, "0 the app has its own renderer, or is GT Auto's");
    // GT Auto's menu reuses a loaded GT Auto project (MenuSystem.standbyProject), the tour's too
    // (live, or kept loaded): it's GT Auto's from now on, and GT Auto unloads it.
    // if (__projects__.defined(kPrepareSceneProject)) { host = __projects__[...];
    //     if (host == project && host.defined(kPrepareSceneHolder)) { holder = host.rygt_tour;
    //         if (holder.size > 2 && pdistd::Exist(kPrepareSceneLiveFile)) let go; holder.resize(0) } }
    PrepareSceneProjectDefined(code, projects);
    to_end.push_back(code.Jump(15));
    PrepareSceneProject(code, projects);
    code.Store("rygt_tour_host", host);
    code.Eval({"rygt_tour_host"}, host);
    code.Eval({"project"}, 2);
    code.Binary("__eq__");
    to_end.push_back(code.Jump(15));
    code.Eval({"rygt_tour_host"}, host);
    code.Get("defined");
    code.Text(kPrepareSceneHolder);
    code.Call(1);
    to_end.push_back(code.Jump(15));
    code.Eval({"rygt_tour_host"}, host);
    code.Get(kPrepareSceneHolder);
    code.Store("rygt_tour_holder", holder);
    std::vector<size_t> no_let_go;
    code.Eval({"rygt_tour_holder"}, holder);
    code.Get("size");
    code.Int(2);
    code.Binary("__gt__");
    no_let_go.push_back(code.Jump(15));
    PrepareSceneLive(code, exist);
    no_let_go.push_back(code.Jump(15));
    PrepareMark(code, write, kPrepareSceneFile, "0 the app has its own renderer: the tour's scene handed over");
    PrepareSceneHandOver(code, host, service);
    PrepareMark(code, write, kPrepareSceneFile, "0 the app has its own renderer: the tour's scene handed over, done");
    for (const size_t jump : no_let_go) {
        code.Land(jump, code.Here());
    }
    code.Eval({"rygt_tour_holder"}, holder);
    code.Get("resize");
    code.Int(0);
    code.Call(1);
    code.Op(54);
    to_end.push_back(code.Jump(13));
    code.Land(no_renderer, code.Here());
    // if (GT Auto's project is registered): the tour's scene, live (an overlay's service, the app
    // going on): nothing; someone's: nothing; a released scene's leftover: loaded again.
    PrepareSceneProjectDefined(code, projects);
    const size_t unregistered = code.Jump(15);
    PrepareSceneLive(code, exist);
    const size_t not_live = code.Jump(15);
    PrepareMark(code, write, kPrepareSceneFile, "0 the tour's scene is live already");
    // How it stands with this app (kPrepareSceneContextFile): whether its render context is the one
    // the page was stood by on (holder[1]), and whether the page is still in that one.
    // host = __projects__[...]; if (host.defined(kPrepareSceneHolder) && host.rygt_tour.size > 2) {
    //     holder = host.rygt_tour; mark(holder[1] == renderContext);
    //     mark(holder[1].getPageList().indexOf(host.alias_ThumbnailRenderRoot) < 0) }
    PrepareSceneProject(code, projects);
    code.Store("rygt_tour_host", host);
    code.Eval({"rygt_tour_host"}, host);
    code.Get("defined");
    code.Text(kPrepareSceneHolder);
    code.Call(1);
    to_end.push_back(code.Jump(15));
    code.Eval({"rygt_tour_host"}, host);
    code.Get(kPrepareSceneHolder);
    code.Store("rygt_tour_holder", holder);
    code.Eval({"rygt_tour_holder"}, holder);
    code.Get("size");
    code.Int(2);
    code.Binary("__gt__");
    to_end.push_back(code.Jump(15));
    code.Element(1, "rygt_tour_holder", holder);
    code.Eval({"renderContext"}, 1);
    code.Binary("__eq__");
    const size_t other_context = code.Jump(15);
    PrepareMark(code, write, kPrepareSceneContextFile, "the same render context");
    const size_t same_context = code.Jump(13);
    code.Land(other_context, code.Here());
    PrepareMark(code, write, kPrepareSceneContextFile, "another render context");
    code.Land(same_context, code.Here());
    // host.alias_ThumbnailRenderRoot.alias_SceneFace.execCommand(kPrepareSceneCommand): the host
    // hears of this app at the tour's own scene (a race's: it lets go of its cars and courses).
    code.Eval({"rygt_tour_host"}, host);
    code.Get("alias_ThumbnailRenderRoot");
    code.Get("alias_SceneFace");
    code.Get("execCommand");
    // FIX-SGT-360: a race's app says so (rygt_tour_race ? kPrepareSceneRaceCommand : kPrepareSceneCommand)
    {
        code.Eval({"rygt_tour_race"}, race);
        const size_t menu_app = code.Jump(15);
        code.Text(kPrepareSceneRaceCommand);
        const size_t chosen = code.Jump(13);
        code.Land(menu_app, code.Here());
        code.Text(kPrepareSceneCommand);
        code.Land(chosen, code.Here());
    }
    code.Call(1);
    code.Op(54);
    // FEAT-SGT-333: in a race, the scene's work is over before it's hidden and its page closed: a
    // scene let go under a course load it still ran hung the race's load (2026-12-05), or crashed
    // the worker that frees it (FWRKR, as in FEAT-SGT-327). As the game's LoadStage drops a scene's
    // work and its WaitUnderSetup waits for it: if (pdistd::Exist(kPrepareSceneRaceFile)) {
    // scene.resetCommandQueue(); while (scene.isUnderSetup()) yield }
    {
        code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
        code.Text(kPrepareSceneRaceFile);
        code.Call(1);
        const size_t not_race = code.Jump(15);
        // FIX-SGT-407: only the queued commands go; the load in flight finishes. A course load cut
        // by scene.cancelCommandFile() left its slot so that the first clear after it never ended,
        // and the race's load waited for good (2026-12-07, twice, each a race started during the
        // tour's course loads; a race with no load in flight cleared in 1 s).
        code.Eval({"rygt_tour_host"}, host);
        code.Get("alias_ThumbnailRenderRoot");
        code.Get("alias_SceneFace");
        code.Method("resetCommandQueue");
        code.Op(54);
        PrepareMark(code, write, kPrepareSceneWaitFile, "a race: waiting for the scene's work to end");
        const u32 top = code.Here();
        code.Eval({"rygt_tour_host"}, host);
        code.Get("alias_ThumbnailRenderRoot");
        code.Get("alias_SceneFace");
        code.Method("isUnderSetup");
        const size_t done = code.Jump(15);
        code.YieldTick();
        code.Land(code.Jump(13), top);
        code.Land(done, code.Here());
        // Then what it loaded goes, its stage too, before the race loads its own: left there, the
        // race drew its course and cars with low detail (2026-12-05). scene.execCommand(
        // kPrepareRaceClearCommand); while (pdistd::Exist(kPrepareSceneBusyFile) ||
        // scene.isUnderSetup()) yield
        code.Eval({"rygt_tour_host"}, host);
        code.Get("alias_ThumbnailRenderRoot");
        code.Get("alias_SceneFace");
        code.Get("execCommand");
        code.Text(kPrepareRaceClearCommand);
        code.Call(1);
        code.Op(54);
        PrepareMark(code, write, kPrepareSceneWaitFile, "a race: waiting for the scene's clears");
        const u32 clearing = code.Here();
        code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
        code.Text(kPrepareSceneBusyFile);
        code.Call(1);
        const size_t cleared = code.Jump(15);
        code.YieldTick();
        code.Land(code.Jump(13), clearing);
        code.Land(cleared, code.Here());
        const u32 settling = code.Here();
        code.Eval({"rygt_tour_host"}, host);
        code.Get("alias_ThumbnailRenderRoot");
        code.Get("alias_SceneFace");
        code.Method("isUnderSetup");
        const size_t settled = code.Jump(15);
        // FIX-SGT-406: if (pdistd::Exist(kPrepareSceneStuckFile)) { scene.resetCommandQueue();
        // scene.cancelCommandFile(); and on }: a scene whose clears never ran (2026-12-07: 4 of 5
        // left, a race's app started during the tour's course loads) kept this loop, and the race's
        // load, waiting for good.
        code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
        code.Text(kPrepareSceneStuckFile);
        code.Call(1);
        const size_t not_stuck = code.Jump(15);
        for (const char* name : {"resetCommandQueue", "cancelCommandFile"}) {
            code.Eval({"rygt_tour_host"}, host);
            code.Get("alias_ThumbnailRenderRoot");
            code.Get("alias_SceneFace");
            code.Method(name);
            code.Op(54);
        }
        PrepareMark(code, write, kPrepareSceneWaitFile, "a race: the scene's clears never ran: dropped");
        const size_t gave_up = code.Jump(13);
        code.Land(not_stuck, code.Here());
        code.YieldTick();
        code.Land(code.Jump(13), settling);
        code.Land(settled, code.Here());
        PrepareMark(code, write, kPrepareSceneWaitFile, "a race: the scene's work is over");
        code.Land(gave_up, code.Here());
        code.Land(not_race, code.Here());
    }
    // scene.visible = !pdistd::Exist(kPrepareSceneRaceFile): hidden in a race, shown again after it
    code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
    code.Text(kPrepareSceneRaceFile);
    code.Call(1);
    const size_t not_race = code.Jump(15);
    code.Bool(false);
    const size_t set_visible = code.Jump(13);
    code.Land(not_race, code.Here());
    code.Bool(true);
    code.Land(set_visible, code.Here());
    code.Eval({"rygt_tour_host"}, host);
    code.Get("alias_ThumbnailRenderRoot");
    code.Get("alias_SceneFace");
    code.Attr(3, "visible");
    code.Op(57);
    // A hidden scene isn't enough: while its page is in the race's render context the race draws
    // its world but doesn't show it. if (pdistd::Exist(kPrepareSceneRaceFile) &&
    // holder[1].getPageList().indexOf(root) >= 0) holder[1].closePage(root), as MenuSystem.popPage
    // closes a page; the next menu's PrepareTakeTourScene pushes it again.
    {
        std::vector<size_t> keep_page;
        code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
        code.Text(kPrepareSceneRaceFile);
        code.Call(1);
        keep_page.push_back(code.Jump(15));
        code.Element(1, "rygt_tour_holder", holder);
        code.Get("getPageList");
        code.Call(0);
        code.Get("indexOf");
        code.Eval({"rygt_tour_host"}, host);
        code.Get("alias_ThumbnailRenderRoot");
        code.Call(1);
        code.Int(0);
        code.Binary("__ge__");
        keep_page.push_back(code.Jump(15));
        // scene.execCommand(kPrepareSceneGoneCommand) while its page is still in: a closed page's
        // scene pushes nothing
        code.Eval({"rygt_tour_host"}, host);
        code.Get("alias_ThumbnailRenderRoot");
        code.Get("alias_SceneFace");
        code.Get("execCommand");
        code.Text(kPrepareSceneGoneCommand);
        code.Call(1);
        code.Op(54);
        code.Element(1, "rygt_tour_holder", holder);
        code.Get("closePage");
        code.Eval({"rygt_tour_host"}, host);
        code.Get("alias_ThumbnailRenderRoot");
        code.Call(1);
        code.Op(54);
        PrepareMark(code, write, kPrepareSceneContextFile, "a race: its page closed in this context");
        // Its scene doesn't outlive that (a command pushed into its queue after the race throws in
        // the game): it's marked gone (the host hands it nothing more, and the live file goes) and
        // the project is kept as a release keeps it: the next menu makes the scene again in it.
        // FEAT-SGT-333: and the project goes: kept loaded through the race, with the scene's work
        // over and cleared, the race still drew its course and cars with low detail (2026-12-05;
        // with no tour, not). The next menu loads it again, as at the tour's start.
        // holder[0].Finalize(); holder.resize(0); main.manager.unloadProject(host)
        code.Element(0, "rygt_tour_holder", holder);
        code.Method("Finalize");
        code.Op(54);
        code.Eval({"rygt_tour_holder"}, holder);
        code.Get("resize");
        code.Int(0);
        code.Call(1);
        code.Op(54);
        code.Eval({"main", "main"}, main);
        code.Get("manager");
        code.Get("unloadProject");
        code.Eval({"rygt_tour_host"}, host);
        code.Call(1);
        code.Op(54);
        PrepareMark(code, write, kPrepareSceneReleaseFile, "a race: the scene let go, project unloaded");
        to_end.push_back(code.Jump(13));
        for (const size_t jump : keep_page) {
            code.Land(jump, code.Here());
        }
    }
    code.Element(1, "rygt_tour_holder", holder);
    code.Get("getPageList");
    code.Call(0);
    code.Get("indexOf");
    code.Eval({"rygt_tour_host"}, host);
    code.Get("alias_ThumbnailRenderRoot");
    code.Call(1);
    code.Int(0);
    code.Binary("__lt__");
    to_end.push_back(code.Jump(15));
    PrepareMark(code, write, kPrepareSceneContextFile, "its page isn't in the context it was stood by on");
    to_end.push_back(code.Jump(13));
    code.Land(not_live, code.Here());
    // FEAT-SGT-327: the tour is over (only a live page let this app in): no scene is made again.
    code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
    code.Text(kPrepareSceneOnFile);
    code.Call(1);
    to_end.push_back(code.Jump(15));
    // FIX-SGT-360: none in a race's app either: the race loads its own world now.
    // if (rygt_tour_race) nothing
    std::vector<size_t> race_app;
    code.Eval({"rygt_tour_race"}, race);
    race_app.push_back(code.Jump(14)); // JUMP_IF_TRUE
    PrepareSceneProject(code, projects);
    code.Store("rygt_tour_host", host);
    code.Eval({"rygt_tour_host"}, host);
    code.Get("defined");
    code.Text(kPrepareSceneHolder);
    code.Call(1);
    const size_t leftover = code.Jump(14);
    PrepareMark(code, write, kPrepareSceneFile, "0 GT Auto's project is someone's");
    to_end.push_back(code.Jump(13));
    code.Land(leftover, code.Here());
    // if (host.rygt_tour.size == 1) it's kept loaded (MakeTourSceneRelease): used again
    code.Eval({"rygt_tour_host"}, host);
    code.Get(kPrepareSceneHolder);
    code.Get("size");
    code.Int(1);
    code.Binary("__eq__");
    const size_t not_kept = code.Jump(15);
    PrepareMark(code, write, kPrepareSceneFile, "1 the tour's project, kept loaded: used again");
    const size_t kept = code.Jump(13);
    code.Land(not_kept, code.Here());
    PrepareMark(code, write, kPrepareSceneFile, "1 a released scene's leftover: loading again");
    const size_t to_load = code.Jump(13);
    code.Land(unregistered, code.Here());
    code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
    code.Text(kPrepareSceneOnFile);
    code.Call(1);
    to_end.push_back(code.Jump(15));
    code.Eval({"rygt_tour_race"}, race); // FIX-SGT-360
    const size_t menu_app = code.Jump(15);
    for (const size_t jump : race_app) {
        code.Land(jump, code.Here());
    }
    PrepareMark(code, write, kPrepareSceneFile, "0 a race's app: no scene made in it");
    to_end.push_back(code.Jump(13));
    code.Land(menu_app, code.Here());
    PrepareMark(code, write, kPrepareSceneFile, "1 loading the project");
    code.Land(to_load, code.Here());
    {
        const TourSceneInputs in{exist, write, klass, main, root, projects, service, host, holder,
                                 [&code] { code.Eval({"self"}, 0); },
                                 [&code] { code.Eval({"renderContext"}, 1); },
                                 [&code] { code.Eval({"sequenceContext"}, 3); }};
        MakeTourSceneLoad(code, in, {kept}, to_end);
    }
    for (const size_t jump : to_end) {
        code.Land(jump, code.Here());
    }
}

// The tour lets its live scene go: in the scene (p.alias_ThumbnailRenderRoot.alias_SceneFace, if
// there) kPrepareSceneGoneCommand, then as a thumbnail render ends; holder[0].ThumnailRenderRelease(
// holder[1]); holder[0].Finalize(); holder.resize(0). Locals: p (GT Auto's project), holder (the
// tour's, 3 long), scene (any). `file` gets the marks.
void PrepareSceneLetGo(AdhocCode& code, u32 write, const char* file, u32 p, u32 holder, u32 scene) {
    // if (p.defined("alias_ThumbnailRenderRoot") && root.defined("alias_SceneFace"))
    //     root.alias_SceneFace.execCommand(kPrepareSceneGoneCommand)
    std::vector<size_t> no_scene;
    code.Eval({"rygt_tour_p"}, p);
    code.Get("defined");
    code.Text("alias_ThumbnailRenderRoot");
    code.Call(1);
    no_scene.push_back(code.Jump(15));
    code.Eval({"rygt_tour_p"}, p);
    code.Get("alias_ThumbnailRenderRoot");
    code.Store("rygt_tour_scene", scene);
    code.Eval({"rygt_tour_scene"}, scene);
    code.Get("defined");
    code.Text("alias_SceneFace");
    code.Call(1);
    no_scene.push_back(code.Jump(15));
    code.Eval({"rygt_tour_scene"}, scene);
    code.Get("alias_SceneFace");
    code.Store("rygt_tour_scene", scene);
    code.Eval({"rygt_tour_scene"}, scene);
    code.Get("execCommand");
    code.Text(kPrepareSceneGoneCommand);
    code.Call(1);
    code.Op(54);
    // As a thumbnail render ends: scene.resetCommandQueue(); scene.cancelCommandFile(); scene.visible = false
    for (const char* name : {"resetCommandQueue", "cancelCommandFile"}) {
        code.Eval({"rygt_tour_scene"}, scene);
        code.Method(name);
        code.Op(54);
    }
    code.Bool(false);
    code.Eval({"rygt_tour_scene"}, scene);
    code.Attr(3, "visible");
    code.Op(57);
    for (const size_t jump : no_scene) {
        code.Land(jump, code.Here());
    }
    // holder[0].ThumnailRenderRelease(holder[1]); holder[0].Finalize(); holder.resize(0)
    code.Element(0, "rygt_tour_holder", holder);
    code.Get("ThumnailRenderRelease");
    code.Element(1, "rygt_tour_holder", holder);
    code.Call(1);
    code.Op(54);
    PrepareMark(code, write, file, "2 page released");
    code.Element(0, "rygt_tour_holder", holder);
    code.Method("Finalize");
    code.Op(54);
    PrepareMark(code, write, file, "3 service finalized");
    code.Eval({"rygt_tour_holder"}, holder);
    code.Get("resize");
    code.Int(0);
    code.Call(1);
    code.Op(54);
}

// Projects::ServiceBase.Finalize(), at its start: in the app the tour's live scene was made for,
// the feed is told (kPrepareSceneGoneCommand), the page released, the service finalized, the holder
// emptied, kPrepareSceneLiveFile removed and GT Auto's project unbound and unloaded, as the menu
// system unloads a project (MenuSystem.unloadProject). Locals self 0; p at 1, the holder at 2, the
// scene at 3. Statics from 2: OptionalCast, ConditionalCast, the protocol, __projects__, main,
// WriteFile, WidgetBind::unbindingProject, Exist, RemoveFile.
void MakeTourSceneRelease(AdhocCode& code, const ArcadeSite& site) {
    const u32 optional = site.statics, conditional = site.statics + 1, proto = site.statics + 2;
    const u32 projects = site.statics + 3, main = site.statics + 4, write = site.statics + 5;
    const u32 unbind = site.statics + 6, exist = site.statics + 7, remove = site.statics + 8;
    const u32 p = site.locals, holder = site.locals + 1, scene = site.locals + 2;
    std::vector<size_t> to_end;
    // FIX-SGT-386: an app ending with its inputs still kept (no scene made for it) lets them go:
    // if (main.defined(kPrepareSceneWait)) { holder = main.rygt_tour_wait;
    //     if (holder.size == 3 && holder[0] == self) holder.resize(0) }
    {
        std::vector<size_t> not_kept;
        code.Eval({"main", "main"}, main);
        code.Get("defined");
        code.Text(kPrepareSceneWait);
        code.Call(1);
        not_kept.push_back(code.Jump(15));
        code.Eval({"main", "main"}, main);
        code.Get(kPrepareSceneWait);
        code.Store("rygt_tour_holder", holder);
        code.Eval({"rygt_tour_holder"}, holder);
        code.Get("size");
        code.Int(3);
        code.Binary("__eq__");
        not_kept.push_back(code.Jump(15));
        code.Element(0, "rygt_tour_holder", holder);
        code.Eval({"self"}, 0);
        code.Binary("__eq__");
        not_kept.push_back(code.Jump(15));
        code.Eval({"rygt_tour_holder"}, holder);
        code.Get("resize");
        code.Int(0);
        code.Call(1);
        code.Op(54);
        for (const size_t jump : not_kept) {
            code.Land(jump, code.Here());
        }
    }
    // if (!pdistd::Exist(kPrepareSceneLiveFile)) nothing: no live scene of the tour's
    PrepareSceneLive(code, exist);
    to_end.push_back(code.Jump(15));
    // if (the app has a renderer of its own: the project, if loaded, is its own) nothing
    code.Eval({"System", "OptionalCast", "System::OptionalCast"}, optional);
    code.Eval({"System", "ConditionalCast", "System::ConditionalCast"}, conditional);
    code.Eval({"self"}, 0);
    PrepareThumbnailProtocol(code, proto);
    to_end.push_back(code.Jump(14));
    // if (!__projects__.defined(kPrepareSceneProject)) nothing; p = __projects__[...]
    PrepareSceneProjectDefined(code, projects);
    to_end.push_back(code.Jump(15));
    PrepareSceneProject(code, projects);
    code.Store("rygt_tour_p", p);
    // if (!p.defined(kPrepareSceneHolder)) nothing: not the tour's; holder = p.rygt_tour
    code.Eval({"rygt_tour_p"}, p);
    code.Get("defined");
    code.Text(kPrepareSceneHolder);
    code.Call(1);
    to_end.push_back(code.Jump(15));
    code.Eval({"rygt_tour_p"}, p);
    code.Get(kPrepareSceneHolder);
    code.Store("rygt_tour_holder", holder);
    // if (holder.size <= 2) nothing: emptied, or kept (a race let the scene go)
    code.Eval({"rygt_tour_holder"}, holder);
    code.Get("size");
    code.Int(2);
    code.Binary("__gt__");
    to_end.push_back(code.Jump(15));
    // if (holder[2] != self) nothing: another project's service closing over the app
    code.Element(2, "rygt_tour_holder", holder);
    code.Eval({"self"}, 0);
    code.Binary("__eq__");
    to_end.push_back(code.Jump(15));
    // While the tour may run, nothing is torn down: a scene released under a load it still runs (a
    // course's takes up to a minute) crashes the worker that frees it. The scene, its page and the
    // tour's service stay, live, and the next app finds them so (MakeTourScene: "live already").
    // if (pdistd::Exist(kPrepareSceneOnFile)) nothing
    code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
    code.Text(kPrepareSceneOnFile);
    code.Call(1);
    const size_t tour_on = code.Jump(15);
    PrepareMark(code, write, kPrepareSceneReleaseFile, "0 the tour goes on: its scene stays");
    to_end.push_back(code.Jump(13));
    code.Land(tour_on, code.Here());
    // FEAT-SGT-358: nor while the scene's work still runs (FEAT-SGT-333's case, after the tour):
    // let go under a load, the worker that frees it crashed (FWRKR). This runs in Finalize, where
    // the game doesn't wait a frame, so the scene stays as it does while the tour runs, and the
    // next app finds it live. if (p.defined("alias_ThumbnailRenderRoot") &&
    // p.alias_ThumbnailRenderRoot.defined("alias_SceneFace") &&
    // p.alias_ThumbnailRenderRoot.alias_SceneFace.isUnderSetup()) nothing
    {
        std::vector<size_t> idle;
        code.Eval({"rygt_tour_p"}, p);
        code.Get("defined");
        code.Text("alias_ThumbnailRenderRoot");
        code.Call(1);
        idle.push_back(code.Jump(15));
        code.Eval({"rygt_tour_p"}, p);
        code.Get("alias_ThumbnailRenderRoot");
        code.Get("defined");
        code.Text("alias_SceneFace");
        code.Call(1);
        idle.push_back(code.Jump(15));
        code.Eval({"rygt_tour_p"}, p);
        code.Get("alias_ThumbnailRenderRoot");
        code.Get("alias_SceneFace");
        code.Method("isUnderSetup");
        idle.push_back(code.Jump(15));
        PrepareMark(code, write, kPrepareSceneReleaseFile, "0 the scene's work runs: its scene stays");
        to_end.push_back(code.Jump(13));
        for (const size_t jump : idle) {
            code.Land(jump, code.Here());
        }
    }
    PrepareMark(code, write, kPrepareSceneReleaseFile, "1 releasing");
    PrepareSceneLetGo(code, write, kPrepareSceneReleaseFile, p, holder, scene);
    code.Eval({"pdistd", "RemoveFile", "pdistd::RemoveFile"}, remove);
    code.Text(kPrepareSceneLiveFile);
    code.Call(1);
    code.Op(54);
    // While the tour may run, the project stays loaded: unloading it under a load the scene still
    // runs crashes a worker that tears the scene down. The holder then holds kPrepareSceneKept, and
    // the next app's MakeTourScene uses the project again. Once the tour is over (no load left):
    // if (!pdistd::Exist(kPrepareSceneOnFile)) { main::WidgetBind::unbindingProject(p);
    // main.manager.unloadProject(p) } else holder.push(kPrepareSceneKept)
    code.Eval({"pdistd", "Exist", "pdistd::Exist"}, exist);
    code.Text(kPrepareSceneOnFile);
    code.Call(1);
    const size_t tour_over = code.Jump(15);
    code.Eval({"rygt_tour_holder"}, holder);
    code.Get("push");
    code.Text(kPrepareSceneKept);
    code.Call(1);
    code.Op(54);
    PrepareMark(code, write, kPrepareSceneReleaseFile, "4 project kept loaded");
    to_end.push_back(code.Jump(13));
    code.Land(tour_over, code.Here());
    code.Eval({"main", "WidgetBind", "unbindingProject", "main::WidgetBind::unbindingProject"}, unbind);
    code.Eval({"rygt_tour_p"}, p);
    code.Call(1);
    code.Op(54);
    code.Eval({"main", "main"}, main);
    code.Get("manager");
    code.Get("unloadProject");
    code.Eval({"rygt_tour_p"}, p);
    code.Call(1);
    code.Op(54);
    PrepareMark(code, write, kPrepareSceneReleaseFile, "4 project unloaded");
    for (const size_t jump : to_end) {
        code.Land(jump, code.Here());
    }
}

// At a menu's scene load: the tour's scene, or nothing (the tour never uses a menu's scene).
// Only with kPrepareSceneOnFile and kPrepareSceneLiveFile (GT Auto's project stays registered once
// unloaded, its statics with it): if (!__projects__.defined(kPrepareSceneProject)) nothing;
// p = __projects__[...]; if (!p.defined(kPrepareSceneHolder)) nothing (GT Auto's own);
// if (!p.defined("alias_ThumbnailRenderRoot")) nothing; r = p.alias_ThumbnailRenderRoot;
// if (!r.defined("alias_SceneFace")) nothing; scene = r.alias_SceneFace;
// scene.execCommand(kPrepareSceneCommand). The jumps to nothing go to `to_end`.
void PrepareTakeTourScene(AdhocCode& code, const PrepareFrame& f, std::vector<size_t>& to_end) {
    for (const char* file : {kPrepareSceneOnFile, kPrepareSceneLiveFile}) {
        code.Eval({"pdistd", "Exist", "pdistd::Exist"}, f.exist);
        code.Text(file);
        code.Call(1);
        to_end.push_back(code.Jump(15));
    }
    PrepareSceneProjectDefined(code, f.projects);
    to_end.push_back(code.Jump(15));
    PrepareSceneProject(code, f.projects);
    code.Store("rygt_tour_tsf", f.tsf);
    for (const char* name : {kPrepareSceneHolder, "alias_ThumbnailRenderRoot"}) {
        code.Eval({"rygt_tour_tsf"}, f.tsf);
        code.Get("defined");
        code.Text(name);
        code.Call(1);
        to_end.push_back(code.Jump(15));
    }
    // The render context the page was stood by on (the holder's second), in the scene's local for now
    code.Eval({"rygt_tour_tsf"}, f.tsf);
    code.Get(kPrepareSceneHolder);
    code.Store("rygt_tour_scene", f.sf);
    code.Element(1, "rygt_tour_scene", f.sf);
    code.Store("rygt_tour_scene", f.sf);
    code.Eval({"rygt_tour_tsf"}, f.tsf);
    code.Get("alias_ThumbnailRenderRoot");
    code.Store("rygt_tour_tsf", f.tsf);
    code.Eval({"rygt_tour_tsf"}, f.tsf);
    code.Get("defined");
    code.Text("alias_SceneFace");
    code.Call(1);
    to_end.push_back(code.Jump(15));
    // The app's first page start clears the context's pages (MenuSystem._start_page, clearPage), the
    // page stood by at the app's Initialize with them: if (rc.getPageList().indexOf(root) < 0)
    // rc.pushPage(root), as standbyPage pushes it.
    TourPageBehind(code, [&] { code.Eval({"rygt_tour_tsf"}, f.tsf); });
    code.Eval({"rygt_tour_scene"}, f.sf);
    code.Get("getPageList");
    code.Call(0);
    code.Get("indexOf");
    code.Eval({"rygt_tour_tsf"}, f.tsf);
    code.Call(1);
    code.Int(0);
    code.Binary("__lt__");
    const size_t in_context = code.Jump(15);
    code.Eval({"rygt_tour_scene"}, f.sf);
    code.Get("pushPage");
    code.Eval({"rygt_tour_tsf"}, f.tsf);
    code.Call(1);
    code.Op(54);
    PrepareMark(code, f.write, kPrepareSceneTourFile, "the tour's scene taken, its page pushed again");
    const size_t taken = code.Jump(13);
    code.Land(in_context, code.Here());
    PrepareMark(code, f.write, kPrepareSceneTourFile, "the tour's scene taken, its page in the context");
    code.Land(taken, code.Here());
    code.Eval({"rygt_tour_tsf"}, f.tsf);
    code.Get("alias_SceneFace");
    code.Store("rygt_tour_scene", f.sf);
    // scene.visible = true: the thumbnail scene runs its commands only while visible, which GT7's
    // thumbnail renders set for their length (and back to false at their end); the tour keeps it so
    // until its release (MakeTourSceneRelease).
    code.Bool(true);
    code.Eval({"rygt_tour_scene"}, f.sf);
    code.Attr(3, "visible");
    code.Op(57);
    // FEAT-SGT-331: if (pdistd::Exist(kPrepareParamsFile)) the cars of the one run, before the host
    // hands this scene the tour's next loads
    if (g_prepare_one_run) {
        code.Eval({"pdistd", "Exist", "pdistd::Exist"}, f.exist);
        code.Text(kPrepareParamsFile);
        code.Call(1);
        const size_t no_cars = code.Jump(15);
        PrepareGiveCars(code, f);
        PrepareMark(code, f.write, kPrepareSceneTourFile, "the tour's scene taken, its cars given again");
        PrepareCommand(code, f.sf, kPrepareCarsGivenCommand);
        code.Land(no_cars, code.Here());
    }
    PrepareCommand(code, f.sf, kPrepareSceneCommand);
}

// The part chooser: the first part whose marker is missing, `if (!pdistd::Exist(marker)) {
// pdistd::WriteFile(marker, "1"); part }`; once they are all there, the reward screen the same way.
void MakePrepareTour(AdhocCode& code, const ArcadeSite& site) {
    const PrepareFrame f = MakePrepareFrame(site);
    const auto parts = PrepareParts();
    std::vector<size_t> to_cars, to_extras, to_courses, to_showroom, to_all, to_reward, to_end;
    // FIX-SGT-386: the app that started before the game had a scene (the world map's, the title over
    // it) gets the tour's scene now, its own having loaded: if (pdistd::Exist(kPrepareSceneOnFile) &&
    // !pdistd::Exist(kPrepareSceneLiveFile) && pdistd::Exist(kPrepareSceneReadyFile) &&
    // !__projects__.defined(kPrepareSceneProject) && main.defined(kPrepareSceneWait)) {
    //     wait = main.rygt_tour_wait; if (wait.size == 3) { MakeTourSceneLoad(wait[0..2]);
    //     wait.resize(0) } }
    {
        std::vector<size_t> skip, made;
        const auto exist = [&](const char* file, u8 jump) {
            code.Eval({"pdistd", "Exist", "pdistd::Exist"}, f.exist);
            code.Text(file);
            code.Call(1);
            skip.push_back(code.Jump(jump));
        };
        exist(kPrepareSceneOnFile, 15);
        exist(kPrepareSceneLiveFile, 14);
        exist(kPrepareSceneReadyFile, 15);
        PrepareSceneProjectDefined(code, f.projects);
        skip.push_back(code.Jump(14));
        code.Eval({"main", "main"}, f.main);
        code.Get("defined");
        code.Text(kPrepareSceneWait);
        code.Call(1);
        skip.push_back(code.Jump(15));
        code.Eval({"main", "main"}, f.main);
        code.Get(kPrepareSceneWait);
        code.Store("rygt_tour_wait", f.wait);
        code.Eval({"rygt_tour_wait"}, f.wait);
        code.Get("size");
        code.Int(3);
        code.Binary("__eq__");
        skip.push_back(code.Jump(15));
        PrepareMark(code, f.write, kPrepareSceneFile, "1 the game's scene has loaded: the tour's made now");
        const TourSceneInputs in{f.exist, f.write, f.klass, f.main, f.root, f.projects, f.service, f.host, f.holder,
                                 [&] { code.Element(0, "rygt_tour_wait", f.wait); },
                                 [&] { code.Element(1, "rygt_tour_wait", f.wait); },
                                 [&] { code.Element(2, "rygt_tour_wait", f.wait); }};
        MakeTourSceneLoad(code, in, {}, made);
        for (const size_t jump : made) {
            code.Land(jump, code.Here());
        }
        code.Eval({"rygt_tour_wait"}, f.wait);
        code.Get("resize");
        code.Int(0);
        code.Call(1);
        code.Op(54);
        for (const size_t jump : skip) {
            code.Land(jump, code.Here());
        }
    }
    // FEAT-SGT-327: the tour's own scene, taken (and the feed told) even while a part runs.
    PrepareTakeTourScene(code, f, to_end);
    // FEAT-SGT-322: if (pdistd::Exist(kPrepareOffFile)) nothing
    code.Eval({"pdistd", "Exist", "pdistd::Exist"}, f.exist);
    code.Text(kPrepareOffFile);
    code.Call(1);
    to_end.push_back(code.Jump(14)); // JUMP_IF_TRUE
    const auto take = [&](const char* marker) {
        code.Eval({"pdistd", "Exist", "pdistd::Exist"}, f.exist);
        code.Text(marker);
        code.Call(1);
        const size_t next = code.Jump(14); // JUMP_IF_TRUE: taken, try the next one
        code.Eval({"pdistd", "WriteFile", "pdistd::WriteFile"}, f.write);
        code.Text(marker);
        code.Text("1");
        code.Call(2);
        code.Op(54);
        return next;
    };
    for (const auto& part : parts) {
        const size_t next = take(part.marker);
        switch (part.kind) {
        case PreparePart::Cars:
            code.Int(part.from);
            code.Store("rygt_tour_from", f.from);
            to_cars.push_back(code.Jump(13));
            break;
        case PreparePart::Extras:
            to_extras.push_back(code.Jump(13));
            break;
        case PreparePart::Courses:
            to_courses.push_back(code.Jump(13));
            break;
        case PreparePart::Showroom: // FEAT-SGT-385
            code.Int(part.from);
            code.Store("rygt_tour_from", f.from);
            to_showroom.push_back(code.Jump(13));
            break;
        case PreparePart::All:
            to_all.push_back(code.Jump(13));
            break;
        }
        code.Land(next, code.Here());
    }
    if (g_prepare_choices.reward) {
        const size_t next = take(kPrepareRewardMarker);
        to_reward.push_back(code.Jump(13));
        code.Land(next, code.Here());
    }
    to_end.push_back(code.Jump(13)); // all taken: nothing more
    const auto body = [&](const std::vector<size_t>& to, void (*make)(AdhocCode&, const PrepareFrame&)) {
        if (to.empty()) {
            return;
        }
        for (const size_t jump : to) {
            code.Land(jump, code.Here());
        }
        make(code, f);
        to_end.push_back(code.Jump(13));
    };
    body(to_cars, MakePrepareCars);
    body(to_extras, MakePrepareExtras);
    body(to_courses, MakePrepareCourses);
    body(to_showroom, MakePrepareShowroom);
    body(to_all, MakePrepareAll);
    body(to_reward, MakePrepareReward);
    for (const size_t jump : to_end) {
        code.Land(jump, code.Here());
    }
}

// ExecChangeCarCommand(changeCarCommand): sf = Widget(); ...; sf.execCommand(changeCarCommand);
// <here> sf.execCommand("sendSignal 0 CHANGE_CAR_COMPLATED"). Locals self, changeCarCommand,
// sf_306_19, sf; one static (System::OptionalCast).
// FEAT-SGT-322: the tour also starts without a car change, where a menu's scene has loaded:
// LoadStage(commandFilePath, cp, loadCompletedCB) of the menus with a stage (sf = Widget(); ...;
// sf.loadCommandFile(commandFilePath); <here> return), and the world map's MapFaceEvent.loadScene,
// the first menu after the start (sf = Widget(); ...; sf.loadCommandFile(path);
// waitLoadingScene(renderContext); <here> return), once its scene has loaded.
const ArcadeSite kPrepareTourSites[] = {
    {"gt7/menu/common_events/SceneFaceEvent.swift", "ExecChangeCarCommand", 33, 4, 1, 26, MakePrepareTour,
     3, 0, 12, kPrepareLocals, kPrepareStatics},
    {"gt7/menu/common_events/SceneFaceEvent.swift", "LoadStage", 113, 9, 3, 111, MakePrepareTour,
     6, 0, 12, kPrepareLocals, kPrepareStatics, 56},
    {"gt7/menu/app/mapview/events/MapFaceEvent.swift", "loadScene", 94, 8, 5, 92, MakePrepareTour,
     5, 0, 12, kPrepareLocals, kPrepareStatics, 56},
    // FEAT-SGT-327: Projects::ServiceBase.Initialize at its end, and Finalize at its start.
    {"gt7/menu/system/projects.swift", "Initialize", 130, 20, 1, 128, MakeTourScene, 0, 0, 12, 4, 9, 56},
    {"gt7/menu/system/projects.swift", "Finalize", 35, 1, 2, 0, MakeTourSceneRelease, 0, 0, 12, 3, 9, 38},
};

// FEAT-GT7-341: any button skips the cameras that show the grid before a race (the Power Pack's).
// GridIntroductionRootEvent.onKeyPress ends them on F1 in the game's debug build only:
//   <here> if (GetVersionBuild() == "debug" && keyEvent.keysym == 65470) { <skip> }
// The jump added goes past that check. The skip stays the game's own, with its exception for
// introductions of the type RollingLong. SHADGT_GT7_SKIP_GRID_SHOWCASE=0 turns it off.
void MakeGridSkip(AdhocCode& code, const ArcadeSite& site) {
    code.JumpToOriginal(13, site.after);
}

const ArcadeSite kGridSkipSites[] = {
    {"gt7/menu/component/race_common/events/GridIntroductionRootEvent.swift", "onKeyPress", 105, 10, 6, 57,
     MakeGridSkip, 0, 67, 0, 0, 0},
};

// Copies a script file, changing the symbol indices and jumps that the added code moves.
class ArcadeScriptPatch {
public:
    ArcadeScriptPatch(const std::vector<u8>& in, std::span<const ArcadeSite> sites)
        : in_{in}, sites_{sites} {}

    // False if the file isn't the one with Arcade or anything differs.
    bool Run(std::vector<u8>& out) {
        Varint();
        const u32 frames = Varint();
        out_.reserve(in_.size() + 16384);
        out_.insert(out_.end(), in_.begin(), in_.begin() + pos_);
        for (u32 i = 0; i < frames && ok_; ++i) {
            const size_t start = pos_;
            names_.clear();
            map_.clear();
            mapped_ = 0;
            root_ = RootSource();
            write_ = std::any_of(sites_.begin(), sites_.end(),
                                 [this](const ArcadeSite& s) { return s.root == root_; });
            seen_ = seen_ || write_;
            Frame({}, true);
            if (!ok_ || pos_ + 16 > in_.size()) {
                return false;
            }
            if (!write_) {
                out_.insert(out_.end(), in_.begin() + start, in_.begin() + pos_);
            }
            out_.insert(out_.end(), in_.begin() + pos_, in_.begin() + pos_ + 16);
            pos_ += 16;
        }
        if (!ok_ || placed_ != sites_.size()) {
            return false;
        }
        out.swap(out_);
        return true;
    }

    u32 Placed() const { return placed_; }
    // FEAT-SGT-322: whether the script holds a site's source file at all, so a site that didn't go
    // in is told too, not only one after another that did.
    bool Seen() const { return seen_; }

private:
    u8 U8() {
        if (pos_ >= in_.size()) {
            ok_ = false;
            return 0;
        }
        return in_[pos_++];
    }
    u32 U32() {
        if (pos_ + 4 > in_.size()) {
            ok_ = false;
            return 0;
        }
        u32 value;
        std::memcpy(&value, in_.data() + pos_, 4);
        pos_ += 4;
        return value;
    }
    u32 Varint() {
        u32 value = U8();
        if (value & 0x80) {
            int more = 0;
            u32 mask = 0x80;
            while (value & mask) {
                ++more;
                mask >>= 1;
            }
            value &= mask - 1;
            for (int i = 0; i < more; ++i) {
                value = (value << 8) | U8();
            }
        }
        return value;
    }
    void Out32(u32 value) {
        if (write_) {
            for (int i = 0; i < 4; ++i) {
                out_.push_back(static_cast<u8>(value >> (i * 8)));
            }
        }
    }
    u32 Copy32() {
        const u32 value = U32();
        Out32(value);
        return value;
    }
    void Copy(size_t size) {
        if (pos_ + size > in_.size()) {
            ok_ = false;
            return;
        }
        if (write_) {
            out_.insert(out_.end(), in_.begin() + pos_, in_.begin() + pos_ + size);
        }
        pos_ += size;
    }
    std::string_view RootSource() {
        const size_t start = pos_;
        std::string_view name;
        if (pos_ < in_.size() && in_[pos_] == 0) {
            ++pos_;
            const u32 size = Varint();
            if (pos_ + size <= in_.size()) {
                name = {reinterpret_cast<const char*>(in_.data() + pos_), size};
            }
        }
        pos_ = start;
        return name;
    }
    // A frame of the file numbers its symbols from 1, as each is first written in full.
    std::string_view Symbol() {
        if (pos_ < in_.size() && in_[pos_] != 0) {
            const u32 index = Varint();
            if (!write_) {
                return {};
            }
            if (index == 0 || index > map_.size()) {
                ok_ = false;
                return {};
            }
            WriteVarint(out_, map_[index - 1]);
            return names_[index - 1];
        }
        U8();
        const u32 size = Varint();
        if (pos_ + size > in_.size() || size > 4096) {
            ok_ = false;
            return {};
        }
        const std::string_view name{reinterpret_cast<const char*>(in_.data() + pos_), size};
        pos_ += size;
        if (write_) {
            map_.push_back(++mapped_);
            names_.push_back(name);
            out_.push_back(0);
            WriteVarint(out_, size);
            out_.insert(out_.end(), name.begin(), name.end());
        }
        return name;
    }
    std::string_view Symbols() {
        const u32 count = Copy32();
        if (count > 4096) {
            ok_ = false;
            return {};
        }
        std::string_view first;
        for (u32 i = 0; i < count && ok_; ++i) {
            const auto name = Symbol();
            if (i == 0) {
                first = name;
            }
        }
        return first;
    }
    void Frame(std::string_view method, bool root) {
        Symbol();
        Copy(1);
        for (int list = 0; list < 2; ++list) {
            const u32 count = Copy32();
            for (u32 i = 0; i < count && ok_; ++i) {
                Symbol();
                Copy32();
            }
        }
        Copy32();
        const u32 stack = U32();
        const u32 locals = U32();
        const u32 statics = U32();
        const u32 count = U32();
        if (!ok_ || count > 0x400000) {
            ok_ = false;
            return;
        }
        const ArcadeSite* site = nullptr;
        if (write_ && !root) {
            for (const auto& candidate : sites_) {
                if (candidate.root == root_ && candidate.method == method &&
                    candidate.count == count && candidate.locals == locals &&
                    candidate.statics == statics) {
                    site = &candidate;
                }
            }
        }
        // The frame's header comes first, so the added code is made now.
        AdhocCode code{site ? site->at : 0, 0};
        if (site) {
            site->make(code, *site);
            code.Finish();
        }
        Out32(stack + (site ? site->extra_stack : 0));
        Out32(locals + (site ? site->extra_locals : 0));
        Out32(statics + (site ? site->extra_statics : 0));
        Out32(count + code.Count());
        for (u32 i = 0; i < count && ok_; ++i) {
            if (site && i == site->at) {
                // Each site's first instruction is the one it names (at_op).
                if (pos_ + 5 > in_.size() || in_[pos_ + 4] != site->at_op) {
                    ok_ = false;
                    return;
                }
                out_.insert(out_.end(), code.Bytes().begin(), code.Bytes().end());
                mapped_ += code.Symbols();
                ++placed_;
            }
            Copy32();
            const u8 op = U8();
            if (write_) {
                out_.push_back(op);
            }
            const char* operands = op < kAdhocOperands.size() ? kAdhocOperands[op] : nullptr;
            if (!operands) {
                ok_ = false;
                return;
            }
            const bool jump = op == 13 || op == 14 || op == 15 || op == 70 || op == 63 || op == 64 ||
                              op == 32;
            std::string_view name;
            for (const char* operand = operands; *operand && ok_; ++operand) {
                switch (*operand) {
                case 's':
                    name = Symbol();
                    break;
                case 'S':
                    name = Symbols();
                    break;
                case 'i':
                    if (jump && site) {
                        const u32 target = U32();
                        Out32(target > site->at ? target + code.Count() : target);
                    } else {
                        Copy32();
                    }
                    break;
                case 'b':
                    Copy(1);
                    break;
                case 'h':
                    Copy(2);
                    break;
                case 'q':
                    Copy(8);
                    break;
                case 'F':
                    Frame(name, false);
                    break;
                default:
                    ok_ = false;
                    break;
                }
            }
        }
    }

    const std::vector<u8>& in_;
    std::span<const ArcadeSite> sites_;
    std::vector<u8> out_;
    size_t pos_{};
    bool ok_{true};
    bool write_{};
    std::string_view root_;
    std::vector<std::string_view> names_;
    std::vector<u32> map_;
    u32 mapped_{};
    u32 placed_{};
    bool seen_{};
};

// The game reads its scripts in small pieces through this stream: the first read takes the whole
// script, and the following ones are served from the copy, changed if it's the one with Arcade.
struct ScriptCopy {
    void* stream;
    std::vector<u8> data;
    size_t served;
    bool loaded;
};
bool g_arcade_memory = false;
bool g_grid_skip = false; // FEAT-GT7-341
bool g_prepare_tour = false; // FEAT-SGT-127: on once its load hooks are in (InstallPrepareTour)
std::vector<ScriptCopy> g_script_copies;

bool AnyScriptPatch() {
    return g_arcade_memory || g_grid_skip || g_prepare_tour;
}

void PS4_SYSV_ABI MakeScriptStreamHook(void** out, void* in, void* iv) {
    g_make_script_stream(out, in, iv);
    std::scoped_lock lock{g_script_dump_mutex};
    if (AnyScriptPatch()) {
        const auto copy = std::find_if(g_script_copies.begin(), g_script_copies.end(),
                                       [out](const auto& c) { return c.stream == *out; });
        if (copy != g_script_copies.end()) {
            g_script_copies.erase(copy);
        }
        g_script_copies.push_back({*out, {}, 0, false});
    }
    if (g_script_dump_folder.empty()) {
        return;
    }
    const auto entry = std::find_if(g_script_dumps.begin(), g_script_dumps.end(),
                                    [out](const auto& dump) { return dump.first == *out; });
    if (entry != g_script_dumps.end()) {
        std::fclose(entry->second);
        g_script_dumps.erase(entry);
    }
    const std::string path =
        fmt::format("{}\\{:05}.adc", g_script_dump_folder, ++g_script_dump_count);
    SYSTEMTIME now{};
    GetSystemTime(&now);
    std::fprintf(stderr, "[scripts] %02d:%02d:%02d.%03d UTC #%d\n", now.wHour, now.wMinute,
                 now.wSecond, now.wMilliseconds, g_script_dump_count);
    if (FILE* file = std::fopen(path.c_str(), "wb")) {
        g_script_dumps.emplace_back(*out, file);
    }
}

u64 ReadScriptCopy(ScriptCopy& copy, u8* to, u64 size) {
    if (!copy.loaded) {
        copy.loaded = true;
        static constexpr u64 kChunk = 1u << 20;
        std::vector<u8> data;
        for (;;) {
            const size_t have = data.size();
            data.resize(have + kChunk);
            const s32 got = static_cast<s32>(g_script_stream_read(copy.stream, data.data() + have, kChunk));
            data.resize(have + static_cast<size_t>(std::max(got, 0)));
            if (got <= 0) {
                break;
            }
        }
        if (g_arcade_memory) {
            ArcadeScriptPatch patch{data, kArcadeSites};
            std::vector<u8> changed;
            if (patch.Run(changed)) {
                std::fprintf(stderr,
                             "[patch] FIX-GT7-060 Arcade remembers its choices (%zu bytes added)\n",
                             changed.size() - data.size());
                data.swap(changed);
            } else if (patch.Placed() != 0) {
                std::fprintf(stderr, "[patch] FIX-GT7-060: Arcade's scripts differ, not applied\n");
            }
        }
        if (g_grid_skip) {
            ArcadeScriptPatch patch{data, kGridSkipSites};
            std::vector<u8> changed;
            if (patch.Run(changed)) {
                std::fprintf(stderr, "[patch] FEAT-GT7-341 any button skips the grid's introduction\n");
                data.swap(changed);
            } else if (patch.Seen()) {
                std::fprintf(stderr, "[patch] FEAT-GT7-341: the grid introduction's script differs, not applied\n");
            }
        }
        if (g_prepare_tour) {
            ArcadeScriptPatch patch{data, kPrepareTourSites};
            std::vector<u8> changed;
            if (patch.Run(changed)) {
                std::fprintf(stderr,
                             "[patch] FEAT-SGT-127 preparation tour added to the menus' car change "
                             "(%zu bytes added, %zu parts, FEAT-SGT-129: drivers %s, crowds %s, spare rims %s, "
                             "reward screen %s, FEAT-SGT-385: showroom %s): change car in a menu to run its next part\n",
                             changed.size() - data.size(), PrepareParts().size(),
                             g_prepare_choices.drivers ? "on" : "off", g_prepare_choices.crowds ? "on" : "off",
                             g_prepare_choices.wheels ? "on" : "off", g_prepare_choices.reward ? "on" : "off",
                             g_prepare_choices.showroom ? "on" : "off");
                data.swap(changed);
            } else if (patch.Placed() != 0 || patch.Seen()) {
                std::fprintf(stderr, "[patch] FEAT-SGT-127: the menus' car change or stage load differs, no "
                                     "preparation tour\n");
            }
        }
        copy.data.swap(data);
    }
    const u64 count = std::min<u64>(size, copy.data.size() - copy.served);
    if (to && count != 0) {
        std::memcpy(to, copy.data.data() + copy.served, static_cast<size_t>(count));
    }
    copy.served += static_cast<size_t>(count);
    return count;
}

u64 PS4_SYSV_ABI ScriptStreamReadHook(void* stream, u8* to, u64 size) {
    u64 read = 0;
    bool from_copy = false;
    if (AnyScriptPatch()) {
        std::scoped_lock lock{g_script_dump_mutex};
        const auto copy = std::find_if(g_script_copies.begin(), g_script_copies.end(),
                                       [stream](const auto& c) { return c.stream == stream; });
        if (copy != g_script_copies.end()) {
            read = ReadScriptCopy(*copy, to, size);
            from_copy = true;
        }
    }
    if (!from_copy) {
        read = g_script_stream_read(stream, to, size);
    }
    const s32 count = static_cast<s32>(read);
    if (count > 0 && to && !g_script_dump_folder.empty()) {
        std::scoped_lock lock{g_script_dump_mutex};
        const auto entry = std::find_if(g_script_dumps.begin(), g_script_dumps.end(),
                                        [stream](const auto& dump) { return dump.first == stream; });
        if (entry != g_script_dumps.end()) {
            std::fwrite(to, 1, static_cast<size_t>(count), entry->second);
            std::fflush(entry->second);
        }
    }
    return read;
}

void InstallGt7ScriptDump(u8* base) {
    const char* folder = std::getenv("SHADGT_DUMP_SCRIPTS");
    const bool dump = folder && folder[0];
    const char* memory = std::getenv("SHADGT_ARCADE_MEMORY");
    u8* const read = base + kGt7ScriptStreamRead + kTextRvaShift;
    constexpr size_t kMoved = sizeof(kGt7ScriptStreamReadStart);
    // Only GT7 has these bytes here: FIX-GT7-060 stays silent elsewhere.
    if (std::memcmp(read, kGt7ScriptStreamReadStart, kMoved) != 0) {
        if (dump) {
            std::fprintf(stderr, "[patch] DIAG-GT7-043: original bytes differ, not applied\n");
        }
        return;
    }
    g_arcade_memory = !(memory && memory[0] == '0');
    const char* grid_skip = std::getenv("SHADGT_GT7_SKIP_GRID_SHOWCASE"); // FEAT-GT7-341
    g_grid_skip = !(grid_skip && grid_skip[0] == '0');
    // FEAT-SGT-127: wanted with the preparation's capture; InstallPrepareTour keeps it only if its
    // load hooks go in. FEAT-SGT-322: SHADGT_PREPARE_SHADERS=auto, the hooks and the script's code go
    // in too, and the store decides later whether the tour runs (kPrepareOffFile).
    g_prepare_tour = Vulkan::ShaderCapture::Wanted();
    if (g_prepare_tour) { // FEAT-SGT-129
        const char* one_run = std::getenv("SHADGT_PREPARE_ONE_RUN"); // FEAT-SGT-318
        g_prepare_one_run = !(one_run && one_run[0] == '0');
        const char* leave = std::getenv("SHADGT_PREPARE_LEAVE_OUT");
        g_prepare_choices = PrepareTour::ParseLeaveOut(leave ? leave : "");
        if (g_prepare_choices.unknown != 0) {
            std::fprintf(stderr, "[patch] FEAT-SGT-129: SHADGT_PREPARE_LEAVE_OUT has %u word(s) it doesn't know; "
                         "it knows drivers, crowds, wheels, reward, showroom\n",
                         g_prepare_choices.unknown);
        }
        // FEAT-SGT-322: the tour a fresh store runs by itself has no reward screen, which would
        // take over whatever menu the player is in.
        if (PrepareAuto()) {
            g_prepare_choices.reward = false;
        }
    }
    if (!dump && !AnyScriptPatch()) {
        return;
    }
    u8* stubs = AllocNear(base);
    if (!stubs) {
        std::fprintf(stderr, "[patch] DIAG-GT7-043: no memory near the game's code for the hooks\n");
        g_arcade_memory = false;
        g_grid_skip = false;
        g_prepare_tour = false;
        return;
    }
    if (dump) {
        g_script_dump_folder = folder;
        CreateDirectoryA(folder, nullptr);
    }
    g_make_script_stream =
        reinterpret_cast<MakeScriptStreamFn>(base + kGt7MakeScriptStream + kTextRvaShift);
    if (!RedirectCall(base, stubs, kGt7MakeScriptStreamCall, kGt7MakeScriptStream,
                      reinterpret_cast<void*>(&MakeScriptStreamHook), "DIAG-GT7-043 script loads")) {
        return;
    }
    // The read's first instructions move to a trampoline; they don't depend on where they run.
    const u8 jump[6] = {0xff, 0x25, 0, 0, 0, 0}; // jmp qword ptr [rip]
    u8* const trampoline = stubs + 16;
    std::memcpy(trampoline, read, kMoved);
    std::memcpy(trampoline + kMoved, jump, 6);
    const u8* const resume = read + kMoved;
    std::memcpy(trampoline + kMoved + 6, &resume, 8);
    FlushInstructionCache(GetCurrentProcess(), trampoline, kMoved + 14);
    g_script_stream_read = reinterpret_cast<ScriptStreamReadFn>(trampoline);
    DWORD old_protect = 0;
    if (!VirtualProtect(read, kMoved, PAGE_EXECUTE_READWRITE, &old_protect)) {
        return;
    }
    const void* const hook = reinterpret_cast<void*>(&ScriptStreamReadHook);
    std::memcpy(read, jump, 6);
    std::memcpy(read + 6, &hook, 8);
    std::memset(read + 14, 0x90, kMoved - 14);
    DWORD ignored = 0;
    VirtualProtect(read, kMoved, old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), read, kMoved);
    std::fprintf(stderr, "[patch] DIAG-GT7-043 script reads applied\n");
}

// FEAT-SGT-127: the host's side of the preparation tour. Each tour load goes through a hook on the
// scene command's tail jump to the car command (eboot 1.71: loadLodCar 0x21c1457,
// loadLodCarWithInterior 0x21c146a, loadInteriorWithLodCar 0x21c147d, to 0x208d0d0) or on a course
// command's jump to their handler (loadCourse 0x21bd872 and, FEAT-SGT-129, loadCourseWithCrowd
// 0x21be3c5, to 0x21bd880, whose third argument says with or without the crowd). Before the load,
// the capture scans, and the load waits for that scan: the previous car or course is then whole and
// in memory.
// A part opens at a load that comes after a newer marker than the last part's, so the menus' own
// loads never open one. While it is open, nothing new is translated (ShaderCapture::
// HoldTranslations). It ends when no load has started for its quiet time (PrepareTour::
// QuietSeconds). It ran whole if every load the script queued started (the overlay says so, without a sound). A
// part cut short (a car change queued another, a load stalled, the game closed: the file
// rygt_prepare.running is left) has its marker dropped, and it runs again at a later car change.
// FEAT-SGT-129: a part that stopped short by itself twice is left as it is (PrepareTour::HowItEnds;
// the file <marker>.stopped remembers the first time), so a load that never finishes can't hold back
// the parts after it. The reward screen loads nothing the hooks see: a minute after its marker is
// written, the preparation is over.
constexpr Gt7Place kGt7LoadLodCarJump{0x21c1457, 0x1fb2ab7};
constexpr Gt7Place kGt7LoadLodCarWithInteriorJump{0x21c146a, 0x1fb2aca};
constexpr Gt7Place kGt7LoadInteriorWithLodCarJump{0x21c147d, 0x1fb2add};
constexpr Gt7Place kGt7CarCommand{0x208d0d0, 0x1e7c2d0}; // void (scene, args, model type, interior, x)
// FEAT-SGT-385: loadCar's tail jump (type 1, with interior: the showroom's model), to the same command.
constexpr Gt7Place kGt7LoadCarJump{0x21c143d, 0x1fb2a9d};
constexpr Gt7Place kGt7LoadCourseJump{0x21bd872, 0x1faeed2};
constexpr Gt7Place kGt7LoadCourseWithCrowdJump{0x21be3c5, 0x1fafa25};
constexpr Gt7Place kGt7LoadCourseHandler{0x21bd880, 0x1faeee0}; // void (scene, args, crowd)
constexpr double kPrepareRewardSeconds = 60.0;
// FEAT-SGT-318: MSceneFace.execCommand's call that queues a command (eboot 1.71 0xbbfcde, to
// 0x2179500): (queue, 0, text, 0, -1), the queue being the scene's (scene + 0x238) + 0x38 (as the
// caller computes it). The queue keeps its own copy of the text and drops what comes past 1,023
// waiting commands; its count of them is at queue + 0x20.
constexpr Gt7Place kGt7SceneQueueCall{0xbbfcde, 0xc3222e};
constexpr Gt7Place kGt7SceneQueuePush{0x2179500, 0x1f6a940};
constexpr u64 kGt7SceneQueueOwner = 0x238;
constexpr u64 kGt7SceneQueueOffset = 0x38;
constexpr u64 kGt7SceneQueueCount = 0x20;
// FEAT-SGT-323: commands the host keeps waiting in the scene's queue: about one load's (a car's
// clear, load and driver), so a menu's own commands wait for one load at most, not 160 commands.
// The host always keeps one load among them (FeedLocked), so the tour never runs dry.
constexpr u64 kPrepareFeedDepth = 4;
using QueuePushFn = void(PS4_SYSV_ABI*)(void*, u32, const char*, void*, s32);
QueuePushFn g_queue_push = nullptr;
// FEAT-SGT-325: MSceneFace's other command calls: another call of the same push (eboot 0xbbfbec,
// with a = 2), and one into the scene's second queue (0xbbfd53 to 0x21793b0: (owner + 0x70, 0,
// text, 0, -1)).
constexpr Gt7Place kGt7SceneQueueCallOther{0xbbfbec, 0xc3213c};
constexpr Gt7Place kGt7SceneQueueCallSecond{0xbbfd53, 0xc322a3};
constexpr Gt7Place kGt7SceneQueuePushSecond{0x21793b0, 0x1f6a7f0};
QueuePushFn g_queue_push_second = nullptr;
// FEAT-SGT-326: the scene's command runner and its calls (PrepareExecCommand).
constexpr Gt7Place kGt7SceneExec{0x208ad70, 0x1e79f70};
constexpr std::array<Gt7Place, 5> kGt7SceneExecCalls{{{0x208b38c, 0x1e7a58c},
                                                      {0x208c570, 0x1e7b770},
                                                      {0x2098402, 0x1e879e2},
                                                      {0x2098d5c, 0x1e88054},
                                                      {0x21dfce8, 0x1fd1d08}}};
using CarCommandFn = void(PS4_SYSV_ABI*)(void*, void*, u32, u8, u8);
using CourseCommandFn = void(PS4_SYSV_ABI*)(void*, void*, s32);
CarCommandFn g_car_command = nullptr;
CourseCommandFn g_course_command = nullptr;

struct PrepareMarker {
    std::filesystem::path path;
    std::filesystem::file_time_type written{};
    size_t part = 0; // in PrepareParts()
};

struct PrepareState {
    std::mutex mutex;
    PrepareTour::Slice slice;
    std::optional<PrepareMarker> marker;                   // the open part's
    std::filesystem::file_time_type last_marker_written{}; // the latest part's, open or closed
    std::optional<std::filesystem::file_time_type> reward_done; // the reward marker acted on, or found at start
    std::optional<double> reward_since;                         // when a newer reward marker was first seen
    const std::chrono::steady_clock::time_point epoch = std::chrono::steady_clock::now();
};
PrepareState g_prepare;

// FEAT-SGT-315: the tour's progress on screen (DrawPrepareProgress, ryty_entry.cpp): what runs and
// what to do next. Made under g_prepare.mutex (ShowPrepareStatus), read by the overlay each frame.
struct PrepareShown {
    std::mutex mutex;
    std::string title, detail;
    float fraction = -1.0f; // of the open part's loads; below 0 when not known
    bool paused = false;    // FEAT-SGT-330: the bar greyed (TourPausedInOwnRenderer)
};
PrepareShown g_prepare_shown;
std::string g_prepare_next = "change car in a menu to start the next part"; // under g_prepare.mutex
std::optional<u32> g_prepare_queued; // the open part's queued loads, under g_prepare.mutex

double PrepareNow() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_prepare.epoch).count();
}

// The game's /APP_DATA: under the savedata of this game, or beside GT7.exe (gts_photo_export.cpp).
std::vector<std::filesystem::path> PrepareFolders() {
    wchar_t exe[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return {};
    }
    const auto root = std::filesystem::path{exe}.parent_path();
    const std::string serial{Common::CurrentGameSerial()};
    return {root / L"user" / L"savedata" / serial / L"download0" / L"APP_DATA", root / L"download0" / L"APP_DATA"};
}

std::filesystem::path PrepareFile(const std::filesystem::path& folder, const char* game_path) {
    return folder / std::filesystem::path{game_path}.filename();
}

std::optional<PrepareMarker> NewestPrepareMarker() {
    std::optional<PrepareMarker> newest;
    const auto parts = PrepareParts();
    for (const auto& folder : PrepareFolders()) {
        for (size_t k = 0; k < parts.size(); ++k) {
            const auto path = PrepareFile(folder, parts[k].marker);
            std::error_code ec;
            const auto written = std::filesystem::last_write_time(path, ec);
            if (!ec && (!newest || written > newest->written)) {
                newest = PrepareMarker{path, written, k};
            }
        }
    }
    return newest;
}

std::optional<std::filesystem::file_time_type> RewardMarkerWritten() {
    std::optional<std::filesystem::file_time_type> newest;
    for (const auto& folder : PrepareFolders()) {
        std::error_code ec;
        const auto written = std::filesystem::last_write_time(PrepareFile(folder, kPrepareRewardMarker), ec);
        if (!ec && (!newest || written > *newest)) {
            newest = written;
        }
    }
    return newest;
}

std::optional<u32> ReadPrepareCount(const std::filesystem::path& folder) {
    std::FILE* f = _wfopen(PrepareFile(folder, kPrepareCountFile).c_str(), L"rb");
    if (!f) {
        return std::nullopt;
    }
    unsigned count = 0;
    const bool read = std::fscanf(f, "%u", &count) == 1;
    std::fclose(f);
    return read ? std::optional<u32>{count} : std::nullopt;
}

// FEAT-SGT-327: once this game's tour is over (done, or what it missed left for the next game),
// nothing is shown any more. Under g_prepare.mutex.
bool g_prepare_shown_off = false;

// FEAT-SGT-315: under g_prepare.mutex, at each event and every second (PrepareWatch).
// FEAT-SGT-327: one line for the player, and the bar; the details go to the log.
bool TourPausedInOwnRenderer(); // FEAT-SGT-330, with the feed below
bool TourInRace();              // FIX-SGT-360, below
bool TourHeldForPlace();        // FIX-SGT-426, below
// FEAT-SGT-388: the share of the tour's loads run, the last time a part ran (below 0: none ran yet,
// no bar).
float g_prepare_load_fraction = -1.0f; // under g_prepare.mutex

// FEAT-SGT-428: the time left, from the tour's own pace: each load waits until its builds are built
// (FEAT-SGT-391), so a load's time is its builds' time, and the builds of the loads to come are known
// only once they run. Seconds per load over the last kPaceLoads loads, counted only while the tour runs
// (not in a race, on a place's page or paused in GT Auto), times the loads left. Under g_prepare.mutex.
struct TourPace {
    static constexpr size_t kPaceLoads = 40;
    static constexpr size_t kPaceMinLoads = 5;
    std::chrono::steady_clock::time_point last{};
    double active = 0.0;                         // seconds the tour has run
    std::deque<std::pair<u32, double>> marks;   // (loads, active) at each new load
    std::optional<double> SecondsLeft(u32 loads, u32 total, bool running) {
        const auto now = std::chrono::steady_clock::now();
        if (last != std::chrono::steady_clock::time_point{} && running) {
            active += std::min(std::chrono::duration<double>(now - last).count(), 5.0); // a stall isn't pace
        }
        last = now;
        if (marks.empty() || loads > marks.back().first) {
            marks.emplace_back(loads, active);
            while (marks.size() > kPaceLoads + 1) {
                marks.pop_front();
            }
        } else if (loads < marks.back().first) {
            marks.clear(); // another part, or a new count
            marks.emplace_back(loads, active);
        }
        if (marks.size() <= kPaceMinLoads || loads >= total) {
            return std::nullopt;
        }
        const double per_load = (active - marks.front().second) / double(loads - marks.front().first);
        return per_load * double(total - loads);
    }
};
TourPace g_tour_pace;

std::string TimeLeftText(double seconds) {
    const auto minutes = static_cast<u64>(std::ceil(seconds / 60.0));
    if (minutes <= 1) {
        return "about a minute left";
    }
    if (minutes < 60) {
        return fmt::format("about {} min left", minutes);
    }
    return fmt::format("about {} h {} min left", minutes / 60, minutes % 60);
}

void ShowPrepareStatus() {
    auto& state = g_prepare;
    const auto parts = PrepareParts();
    std::string title, detail;
    float fraction = -1.0f;
    bool paused = false;
    // FEAT-SGT-388: the tour hands its loads out far faster than its pipelines compile (65,000
    // builds queued when its loads were at 100%, 2026-12-07): the bar is the loads' share, held
    // below 100% while builds the tour asked for are left, and says how many are left.
    const u64 builds_queued = Vulkan::g_tour_builds_queued.load(std::memory_order_relaxed);
    const u64 builds_done = std::min(builds_queued, Vulkan::g_tour_builds_done.load(std::memory_order_relaxed));
    const u64 builds_left = builds_queued - builds_done;
    if (!g_prepare_shown_off) {
        title = "Preparing Shaders";
        if (TourPausedInOwnRenderer()) { // FEAT-SGT-330
            detail = "Paused: leave GT Auto to resume";
            paused = true;
        }
        // FEAT-SGT-402: no count of shaders left: while a step runs every build in the menus is
        // counted with the tour's (the player's own menus' too), so the number wasn't the tour's.
    }
    if (!g_prepare_shown_off && state.slice.open && state.marker && state.marker->part < parts.size()) {
        if (!g_prepare_queued) {
            g_prepare_queued = ReadPrepareCount(state.marker->path.parent_path());
        }
        const u32 loads = state.slice.loads + g_prepare_skipped.load(); // FEAT-SGT-324: with earlier runs'
        if (g_prepare_queued && *g_prepare_queued != 0) {
            g_prepare_load_fraction = std::min(1.0f, float(loads) / float(*g_prepare_queued));
            // FEAT-SGT-428: the time left, shown once the pace is known
            const bool running = !paused && !TourInRace() && !TourHeldForPlace();
            if (const auto left = g_tour_pace.SecondsLeft(loads, *g_prepare_queued, running); left && !paused) {
                detail = TimeLeftText(*left);
            }
        }
    }
    if (!g_prepare_shown_off && g_prepare_load_fraction >= 0.0f) { // between parts: the loads' share stays
        // FEAT-SGT-389: with the build cap the loads go no faster than their builds compile, so
        // the loads' share is the progress; it stays below 100% while any build is left.
        fraction = builds_left != 0 ? std::min(g_prepare_load_fraction, 0.99f) : g_prepare_load_fraction;
    }
    std::scoped_lock lock{g_prepare_shown.mutex};
    if (fraction < 0.0f) {
        title.clear(); // not before the tour's first part runs (the splash, the first menus' loading)
    } else if (!title.empty()) {
        title += fmt::format("  {}%", static_cast<int>(fraction * 100.0f));
    }
    g_prepare_shown.title = std::move(title);
    g_prepare_shown.detail = std::move(detail);
    g_prepare_shown.fraction = fraction;
    g_prepare_shown.paused = paused;
}

void SetPrepareOff(bool off); // FEAT-SGT-322, with InstallPrepareTour
void SetPrepareSceneFile(const char* file, bool on); // FEAT-SGT-327
std::atomic<bool> g_game_scene_seen{false}; // FEAT-SGT-327: kPrepareSceneReadyFile made
void SetPrepareSceneOn(bool on) {
    SetPrepareSceneFile(kPrepareSceneOnFile, on);
    if (on && !g_game_scene_seen.load()) {
        SetPrepareSceneFile(kPrepareSceneReadyFile, false); // an earlier run's
    }
}

// The tour is done: its store says so, and the next apps make no scene for it (FEAT-SGT-327).
void ArmPrepareSafety(bool armed); // FEAT-SGT-332, with InstallPrepareTour
void NotePrepareDone() {
    Vulkan::ShaderCapture::NoteTourDone();
    SetPrepareSceneOn(false);
    ArmPrepareSafety(false); // FEAT-SGT-332: the tour is over, a crash after it isn't its
}

// FEAT-SGT-324: the one run's end is checked before its store says done: once no pipeline a draw
// asked for is still being built (for 5 s in a row), every step must have passed, and every file
// written for it read back as it was written. Under g_prepare.mutex.
struct PrepareVerify {
    std::optional<double> idle_since;
    std::optional<u32> stuck; // a load that never finished (twice): left out
};
std::optional<PrepareVerify> g_prepare_verify;
u64 g_prepare_failed_writes = 0; // when the part started
constexpr double kPrepareVerifyIdleSeconds = 5.0;

// FEAT-SGT-325: a running part waits through a race (paused: no translations held, nothing drawn
// counted as a step's) and goes on in the menus after it; one with commands left doesn't end for
// going quiet (the player went to another menu: the feed takes its queue), unless it stays still
// this long out of a race. Under g_prepare.mutex.
bool g_prepare_racing = false;
// FIX-SGT-360: a race's app has started (kPrepareSceneRaceCommand), and no menu's since; GT7's race
// flag may not be up yet (GAME-002 rises at the event's entry). The tour waits as in a race.
std::atomic<bool> g_tour_race_app{false};
// FEAT-SGT-387: the race flag is up for GT7's idle demo (NoteGt7Race): no race for the tour.
std::atomic<bool> g_idle_demo{false};
void NoteRaceAppSeen(); // FEAT-SGT-387, with NoteGt7Race
bool TourRaceFlag() {
    return Vulkan::RytyGtsInRace() && !g_idle_demo.load(std::memory_order_relaxed);
}
bool TourInRace() {
    return TourRaceFlag() || g_tour_race_app.load(std::memory_order_relaxed);
}
// FIX-SGT-426: the player is on a place's page of GT7's world map (its events, a race a press away):
// the tour's scene lets go of its cars and courses there, and is handed nothing more, until the page
// is left. A race started shortly after one of the tour's course loads hung its own load for good,
// whatever was done once the race's app had started: the tour's scene kept updated, left untouched
// until the race was ready, its clears skipped, a single course held, covered faces culled, idle
// builds dropped (2026-12-08). Cleared on this page, the tour holds nothing when the race comes.
// The world map's scene tells the page by its camera alone: the page and the race's results are apps
// of their own, and the world map comes back from a race already on the page, so no count of apps
// tells it. Cam_Region_Location (to the page) and Cam_Location_None (back from a race, on it) hold
// the tour; any other of its cameras (Cam_Start, Cam_Global_Region, Cam_Location_Region...) lets it
// go on.
// FIX-SGT-427: the page left for another menu (the top bar's) moves no camera: the menu's app ends the
// wait. Held, the first menu's app after the camera is the page's own (it starts after the world map
// clears its stage, up to 8 s after the camera); a race's app keeps the wait through its results and
// the world map's return, until the world map's next camera; any other menu's app lets the tour go on.
constexpr const char* kWorldMapCamera = "requestEntitySequence Cam_";
constexpr const char* kWorldMapToPlace = "requestEntitySequence Cam_Region_Location ";
constexpr const char* kWorldMapAtPlace = "requestEntitySequence Cam_Location_None ";
std::atomic<bool> g_tour_place_page{false};
bool g_place_app_due = false;  // FIX-SGT-427: the page's own app is still to start (under g_feed.mutex)
bool g_place_race_back = false; // FIX-SGT-427: a race from the page, the world map not back yet (same)
bool TourHeldForPlace() {
    return g_tour_place_page.load(std::memory_order_relaxed);
}
constexpr double kPrepareStallSeconds = 300.0;
bool TourFeedHasMore(); // with the feed below
bool TourHasOwnScenes(); // FEAT-SGT-327, with the feed below

// FEAT-SGT-324: each step of the one run (a load, numbered through the whole tour) passes once its
// load is over (the next one started) and all that was queued for it is made (TourStepIdle: its
// pipeline builds and shader writes, however late they run), with no file of it failed to be written
// and no translation of it refused (TakeTourFailures: charged to the step that drew it, not to the one
// running then). One that failed stays failed for the game (g_failed_steps); the store keeps the
// steps that haven't passed (missed), and each later game makes those again, until they pass.
// Under g_prepare.mutex.
struct PrepareSteps {
    std::vector<u8> passed;  // by step; those an earlier game passed start passed
    std::vector<u8> checked; // by step: its load ran and is over
    std::vector<u32> waiting; // load over, what it queued not all made yet
};
PrepareSteps g_prepare_steps;
std::optional<u32> PreviousTourStep(); // with the feed below
std::optional<u32> StartedTourStep();
u32 TourStepCount();
std::vector<u8> TourStepsPassedBefore();

// The steps below `upto` that haven't passed, but `except`.
std::vector<u32> MissedSteps(u32 upto, std::optional<u32> except = std::nullopt) {
    std::vector<u32> missed;
    for (u32 k = 0; k < upto; ++k) {
        if ((k >= g_prepare_steps.passed.size() || !g_prepare_steps.passed[k]) && k != except) {
            missed.push_back(k);
        }
    }
    return missed;
}

// What the store keeps while the tour runs: up to the last step that passed, and those before it
// that haven't (a game that stops here makes them, and the rest, in the next one).
void NoteTourSteps() {
    const auto& passed = g_prepare_steps.passed;
    u32 upto = static_cast<u32>(passed.size());
    while (upto > 0 && !passed[upto - 1]) {
        --upto;
    }
    Vulkan::ShaderCapture::NoteTourProgress(upto, static_cast<u32>(passed.size()), MissedSteps(upto));
}

void GrowTourSteps(u32 k) {
    auto& steps = g_prepare_steps;
    if (k >= steps.passed.size()) {
        steps.passed.resize(k + 1, 0);
        steps.checked.resize(k + 1, 0);
    }
}

// Step `k` failed (`why`): not passed, in this game.
void FailTourStep(u32 k, const char* why) {
    GrowTourSteps(k);
    g_prepare_steps.passed[k] = 0;
    if (!g_failed_steps.Has(k)) {
        g_failed_steps.Add(k);
        std::fprintf(stderr, "[prepare] FEAT-SGT-324: step %u failed (%s): it runs again in the next game\n", k,
                     why);
    }
}

// The failures charged since the last call, then the waiting steps whose work is all made pass.
// `end`: the tour's builds are over; a step still waiting is left missed. True when a step changed.
bool SettleTourSteps(bool end) {
    auto& steps = g_prepare_steps;
    const auto failures = Vulkan::ShaderCapture::TakeTourFailures();
    for (const u32 k : failures.steps) {
        FailTourStep(k, failures.refused ? "files not written or translations refused" : "files not written");
    }
    bool changed = !failures.steps.empty();
    std::erase_if(steps.waiting, [&](u32 k) {
        if (!Vulkan::ShaderCapture::TourStepIdle(k)) {
            if (end) {
                std::fprintf(stderr, "[prepare] FEAT-SGT-324: step %u: what it queued wasn't all made: missed\n", k);
                return true;
            }
            return false;
        }
        GrowTourSteps(k);
        if (!g_failed_steps.Has(k)) {
            steps.passed[k] = 1;
        }
        changed = true;
        return true;
    });
    if (changed) {
        NoteTourSteps();
    }
    return changed;
}

// Step `k`'s load is over: it waits for what it queued (SettleTourSteps).
void EndTourStep(u32 k) {
    auto& steps = g_prepare_steps;
    GrowTourSteps(k);
    if (!steps.checked[k]) {
        steps.checked[k] = 1;
        steps.waiting.push_back(k);
    }
}

// At each load of the one run but its first: the step before it is over.
void CheckTourStep() {
    if (const auto step = PreviousTourStep()) {
        EndTourStep(*step);
    }
    SettleTourSteps(false);
}

// Under g_prepare.mutex. `cut`: another part was queued meanwhile, this one can't have run whole.
void EndPrepareSlice(bool cut) {
    Vulkan::g_tour_step_retire.store(0, std::memory_order_relaxed); // FEAT-SGT-392: the trim as before
    auto& state = g_prepare;
    const PrepareMarker marker = *state.marker;
    const auto parts = PrepareParts();
    const char* name = parts[marker.part].name;
    const auto folder = marker.path.parent_path();
    const auto queued = cut ? std::nullopt : ReadPrepareCount(folder);
    const std::string of = queued ? std::to_string(*queued) : "?";
    auto stopped = marker.path;
    stopped.replace_extension(L".stopped");
    std::error_code ec;
    std::filesystem::remove(folder / L"rygt_prepare.running", ec);
    // FEAT-SGT-314: a recording part whose translations the SRT walker storage refused didn't
    // record all it drew: it runs again, best after a restart (the storage starts empty).
    const u64 refused = Vulkan::ShaderCapture::TakeTourRefusals();
    const u32 skipped = g_prepare_skipped.load(); // FEAT-SGT-324
    // FEAT-SGT-324: the one run's refusals are its steps' (CheckTourStep): it still ends whole.
    const bool stepped = parts[marker.part].kind == PreparePart::All;
    const bool whole = PrepareTour::RanWhole(state.slice.loads + skipped, queued) && (refused == 0 || stepped);
    const auto end = PrepareTour::HowItEnds(whole, cut, std::filesystem::exists(stopped, ec));
    if (refused != 0) {
        std::fprintf(stderr, "[prepare] FEAT-SGT-314: part %zu (%s): %llu translations refused for the "
                     "SRT walker storage, not recorded; restart the game before the next car change\n",
                     marker.part + 1, name, static_cast<unsigned long long>(refused));
    }
    if (end == PrepareTour::End::Again) {
        std::filesystem::remove(marker.path, ec);
        if (!cut) {
            if (std::FILE* f = _wfopen(stopped.c_str(), L"wb")) {
                std::fclose(f);
            }
        }
        std::fprintf(stderr, "[prepare] FEAT-SGT-127: part %zu (%s) stopped after %u loads of %s%s: it runs "
                     "again at a car change\n",
                     marker.part + 1, name, state.slice.loads, of.c_str(), cut ? " (another part was queued)" : "");
        g_prepare_next = refused != 0
                             ? fmt::format("part {} ({}) missed shaders: restart the game, then change car", marker.part + 1, name)
                             : fmt::format("part {} ({}) stopped short: change car to run it again", marker.part + 1, name);
    } else {
        std::filesystem::remove(stopped, ec);
        const bool last = marker.part + 1 == parts.size();
        const char* next = !last                    ? ": change car for the next part"
                           : g_prepare_choices.reward ? ": change car once more, for the reward screen"
                                                      : ": the preparation is over, close the game";
        if (end == PrepareTour::End::Done) {
            std::fprintf(stderr, "[prepare] FEAT-SGT-127: part %zu of %zu (%s) done, %u loads%s\n", marker.part + 1,
                         parts.size(), name, state.slice.loads, next);
        } else {
            std::fprintf(stderr, "[prepare] FEAT-SGT-129: part %zu of %zu (%s) stopped short again, after %u loads "
                         "of %s: left as it is%s\n",
                         marker.part + 1, parts.size(), name, state.slice.loads, of.c_str(), next);
        }
        g_prepare_next = fmt::format("part {} of {} ({}) {}{}", marker.part + 1, parts.size(), name,
                                     end == PrepareTour::End::Done ? "done" : "left as it is", next);
        if (last && !g_prepare_choices.reward) {
            // FEAT-SGT-324: done once what it drew is built and stored (PrepareWatch). One left as it
            // is (a load that never finished, twice) stays pending, past that load.
            // The load that never finished (twice) is left out; the rest is checked the same way.
            g_prepare_verify = PrepareVerify{};
            // FEAT-SGT-429: the tour's part is over: the box goes now. The check waits until no
            // pipeline is built for 5 s, which a menu can hold off for minutes, and the box sat at
            // 100% meanwhile. A check that has steps made again in this game shows it again
            // (FinishPrepareVerify).
            g_prepare_shown_off = true;
            if (end != PrepareTour::End::Done) {
                g_prepare_verify->stuck = StartedTourStep();
            }
        }
    }
    // FEAT-SGT-324: the one run's last load is over (but one that never finished); the menus' draws
    // from here are no step's.
    if (stepped) {
        if (const auto last = StartedTourStep();
            last && !(g_prepare_verify && g_prepare_verify->stuck == last)) {
            EndTourStep(*last);
        }
    }
    Vulkan::ShaderCapture::SetTourStep(std::nullopt);
    g_prepare_racing = false;
    state.slice.open = false;
    state.marker.reset();
    g_prepare_queued.reset();
    Vulkan::ShaderCapture::HoldTranslations(false);
    SetPrepareOff(!Vulkan::ShaderCapture::Enabled()); // FEAT-SGT-322: the next part may start
    ShowPrepareStatus();
}

bool GameCommandsWaiting(); // FEAT-SGT-323, with the feed below
u64 GamePushes();           // FEAT-SGT-327, with the feed below

void PrepareLoad(bool from_tour) {
    // FEAT-SGT-325: only the tour's own loads count, never a race's.
    if (!g_prepare_tour || !from_tour || TourRaceFlag()) { // FEAT-SGT-387: the idle demo's are
        return;
    }
    bool scan = false;
    {
        std::scoped_lock lock{g_prepare.mutex};
        auto& state = g_prepare;
        const auto newest = NewestPrepareMarker();
        if (state.slice.open && newest && newest->written != state.marker->written) {
            EndPrepareSlice(true);
        }
        if (!state.slice.open && (!newest || newest->written <= state.last_marker_written)) {
            return; // a menu's own load, or a load after the part ended
        }
        if (PrepareTour::NoteLoad(state.slice, PrepareNow())) {
            state.marker = newest;
            state.last_marker_written = newest->written;
            if (std::FILE* f = _wfopen((newest->path.parent_path() / L"rygt_prepare.running").c_str(), L"wb")) {
                std::fclose(f);
            }
            Vulkan::ShaderCapture::HoldTranslations(true);
            // FEAT-SGT-322: a menu that loads its scene meanwhile doesn't start the next part.
            SetPrepareOff(true);
            const auto store = Vulkan::ShaderCapture::CheckTourStore(); // FEAT-SGT-324
            g_prepare_failed_writes = store ? store->failed_writes : 0;
            g_prepare_verify.reset();
            g_prepare_steps = PrepareSteps{.passed = TourStepsPassedBefore()};
            g_prepare_steps.checked.assign(g_prepare_steps.passed.size(), 0);
            Vulkan::ShaderCapture::ForgetTourWrites();
            // What the one run's draws queue from here is its first step's (an earlier part's: none).
            const bool all = newest->part < PrepareParts().size() &&
                             PrepareParts()[newest->part].kind == PreparePart::All;
            Vulkan::ShaderCapture::SetTourStep(all ? StartedTourStep() : std::nullopt);
            g_prepare_queued.reset();
            std::fprintf(stderr, "[prepare] FEAT-SGT-127: part %zu of %zu (%s) started\n", newest->part + 1,
                         PrepareParts().size(), PrepareParts()[newest->part].name);
        } else {
            scan = true;
            // FEAT-SGT-315: a course part every load (about 125, 5 s or more apart), so a game
            // that stops during one says at which layout; a car part every 50.
            const auto parts = PrepareParts();
            const bool courses = state.marker && state.marker->part < parts.size() &&
                                 parts[state.marker->part].kind == PreparePart::Courses;
            const bool all = state.marker && state.marker->part < parts.size() &&
                             parts[state.marker->part].kind == PreparePart::All;
            if (all) {
                CheckTourStep(); // FEAT-SGT-324
                Vulkan::ShaderCapture::SetTourStep(StartedTourStep()); // what's drawn from here is its
            }
            if (courses || state.slice.loads % (all ? 25 : 50) == 0) {
                std::fprintf(stderr, "[prepare] FEAT-SGT-127: %u loads\n", state.slice.loads);
                std::fflush(stderr);
            }
        }
    }
    if (scan) {
        // The part's previous car or course, whole and in memory. FEAT-SGT-323: the wait ends when
        // a menu has commands of its own waiting behind this load, so the tour doesn't hold them.
        // FEAT-SGT-327: or as soon as the game pushes a command into any other scene's queue.
        // FEAT-SGT-385: asked for, never waited for: the scan runs at low priority, and while the
        // tour's builds took seven cores (2026-12-07) it never ended within its 5 s, which every
        // load then held the game's scene thread for ("Loading 5 s" after each car). The cars
        // alternate between two entities, so the previous one stays loaded through the next load.
        Vulkan::ShaderCapture::RequestScan();
    }
}

// FEAT-SGT-318: the one run's commands, kept by the host between its two marks and handed to the
// scene's queue a few at a time (at most kPrepareFeedDepth waiting).
struct PrepareFeed {
    std::mutex mutex;
    bool keeping = false;
    std::vector<std::string> lines;
    size_t next = 0;
    void* queue = nullptr; // the queue the script's commands went to; compared, never read
    // FEAT-SGT-323: the lines that are loads, and how many of them have started (the load hooks):
    // the tour's commands still waiting are those handed over past the last load that started.
    std::vector<size_t> load_lines;
    size_t loads_handed = 0, loads_started = 0;
    // FEAT-SGT-324: the tour's steps (its loads, numbered through the whole tour, those an earlier
    // game made included): each line's (-1: not a load), each handed load's, and by step, whether an
    // earlier game passed it.
    std::vector<s32> line_step;
    std::vector<u32> load_steps;
    std::vector<u8> passed_before;
    bool all_handed = false;
    u32 a = 0;             // the call's other values, given back as they were
    void* c = nullptr;
    s32 d = -1;
    // FEAT-SGT-325: when the tour last moved on (a load started, or it took a menu's queue), and its
    // loads that started in the queue it feeds now.
    double last_progress = 0.0;
    size_t queue_loads = 0;
    // The queues the game itself pushed a command into (PrepareQueuePush): whether it was seen to
    // run them (fewer waiting at a push than after the one before), and whether it pushed a car or
    // course load into them (their scene loads). Only one that is both is taken, at the game's own
    // push into it (so it's alive then): a scene's +0x238/+0x38 isn't a queue for every scene (a
    // push into it faults in the game), and the queue the script first gives may be run by a scene
    // that loads nothing (the world map's).
    struct QueueSeen {
        u64 after = 0; // waiting after the game's last push
        bool run = false;
        bool loads = false;
    };
    std::unordered_map<void*, QueueSeen> game_queues;
    u32 queues_logged = 0;
    u32 second_loads_logged = 0;
    std::unordered_set<void*> load_queues_logged; // the loading scenes' queues logged
    // FEAT-SGT-327: the queues of the tour's own scenes (kPrepareSceneCommand), one per app.
    std::unordered_set<void*> tour_queues;
    // FEAT-SGT-327: the game's own commands into any other queue: a menu at work, which the tour's
    // wait at each load gives way to (the menus' scenes no longer share the tour's queue).
    u64 game_pushes = 0;
    // FEAT-SGT-327: the scene of `queue` was released (kPrepareSceneGoneCommand): nothing more is
    // handed to it, and the next scene of the tour's is taken, even at the same address.
    bool queue_gone = false;
    double queue_logged = 0;
    // FEAT-SGT-327: during a race the tour's scene holds nothing: its entities were cleared once.
    bool race_cleared = false;
    // FEAT-SGT-331: car loads are left past a released scene (kPrepareParamsFile); the scene that was
    // given the cars (kPrepareCarsGivenCommand), the one the tour may go on in.
    bool need_cars = false;
    void* cars_given = nullptr;
    // FEAT-SGT-333: the scene clearing for a race (kPrepareRaceClearCommand), and since when.
    void* clearing = nullptr;
    double clearing_since = 0;
};
PrepareFeed g_feed;

void FeedLocked(void* queue);

u64 QueueWaiting(const void* queue) {
    return *reinterpret_cast<const volatile u64*>(static_cast<const u8*>(queue) + kGt7SceneQueueCount);
}

// Under g_feed.mutex.
bool QueueRunLocked(void* queue) {
    const auto it = g_feed.game_queues.find(queue);
    return it != g_feed.game_queues.end() && it->second.run;
}

// Under g_feed.mutex: run by the game, and its scene loads cars or courses.
bool QueueTakeableLocked(void* queue) {
    const auto it = g_feed.game_queues.find(queue);
    return it != g_feed.game_queues.end() && it->second.run && it->second.loads;
}

// FEAT-SGT-325: the player moves between menus while the tour runs; the scene whose queue the tour
// fed goes with its menu, and what was handed to it with it (and the queue the script first gave
// may be run by a scene that loads nothing). The tour takes the queue of a menu scene that loads a
// car or course (QueueTakeableLocked), at the game's own command into it, once it has been still
// this long, or a few seconds after it took its queue when no load of the tour started there yet.
constexpr double kPrepareAdoptSeconds = 20.0;
constexpr double kPrepareAdoptUnusedSeconds = 3.0;

// Where the group of commands holding line `i` starts (a clearEntity of a tour entity).
size_t TourGroupStart(const PrepareFeed& feed, size_t i) {
    while (i > 0 && !feed.lines[i].starts_with("clearEntity rygt")) {
        --i;
    }
    return i;
}

// Under g_feed.mutex: the tour goes on in `queue` (live: a menu's command just went into it). The
// last load that started is made again there (what followed it in the old scene may be lost), after
// the commands that set the tour up (those before its first load's group): the new scene has none
// of its entities.
void AdoptQueueLocked(void* queue) {
    auto& feed = g_feed;
    const auto first_load =
        std::find_if(feed.lines.begin(), feed.lines.end(), [](const auto& l) { return IsHookedLoad(l); });
    const size_t setup_end =
        first_load == feed.lines.end() ? 0 : TourGroupStart(feed, size_t(first_load - feed.lines.begin()));
    size_t from = feed.next;
    if (feed.loads_started != 0 && feed.loads_started - 1 < feed.load_lines.size()) {
        from = TourGroupStart(feed, feed.load_lines[feed.loads_started - 1]);
    } else if (!feed.load_lines.empty()) {
        from = TourGroupStart(feed, feed.load_lines.front());
    }
    from = std::max(from, setup_end);
    while (!feed.load_lines.empty() && feed.load_lines.back() >= from) {
        feed.load_lines.pop_back();
        feed.load_steps.pop_back();
    }
    feed.loads_handed = feed.load_lines.size();
    feed.loads_started = std::min(feed.loads_started, feed.loads_handed);
    // The setup again, just before `from` (its lines are no loads: the indexes before stay).
    std::vector<std::string> setup(feed.lines.begin(), feed.lines.begin() + setup_end);
    // FEAT-SGT-330: then the state of the pass `from` is in (the last state group before it).
    for (size_t i = from; i-- > setup_end;) {
        if (feed.lines[i] == kPrepareStateMark) {
            size_t end = i + 1;
            while (end < from && !feed.lines[end].starts_with("clearEntity rygt")) {
                ++end;
            }
            setup.insert(setup.end(), feed.lines.begin() + i, feed.lines.begin() + end);
            break;
        }
    }
    feed.lines.insert(feed.lines.begin() + from, setup.begin(), setup.end());
    feed.line_step.insert(feed.line_step.begin() + from, setup.size(), -1);
    std::fprintf(stderr, "[prepare] FEAT-SGT-325: the tour goes on in a menu's scene (queue %p, was %p), from "
                         "its load %zu (%zu setup commands first)\n",
                 queue, feed.queue, feed.loads_started + 1, setup.size());
    feed.queue = queue;
    feed.queue_gone = false;
    SetTourFaceCull(true); // FEAT-SGT-384
    feed.next = from;
    feed.all_handed = false;
    feed.last_progress = PrepareNow();
    feed.queue_loads = 0;
    FeedLocked(queue);
}

// Under g_feed.mutex: whether the tour should take another queue (see kPrepareAdoptSeconds).
bool TourStillLocked() {
    const auto& feed = g_feed;
    if (!feed.queue || feed.keeping ||
        (feed.next >= feed.lines.size() && feed.loads_started >= feed.loads_handed) || TourInRace() ||
        TourHeldForPlace()) { // FIX-SGT-426
        return false;
    }
    const double still = PrepareNow() - feed.last_progress;
    return still >= kPrepareAdoptSeconds || (feed.queue_loads == 0 && still >= kPrepareAdoptUnusedSeconds);
}

// FEAT-SGT-324: numbers the tour's steps (its loads, in order through the whole one run). A pending
// store's tour makes only what hasn't passed: the groups of commands (from one clearEntity of a tour
// entity to the next) whose steps all passed in an earlier game (below the store's `upto` and not
// among its `missed`), or failed in this one, are left out. The groups without a load (the clears and
// settings at a part's start) stay. A store whose tour had another number of steps runs it whole.
void PlanSteps(PrepareFeed& feed) {
    const u32 total = static_cast<u32>(
        std::count_if(feed.lines.begin(), feed.lines.end(), [](const auto& l) { return IsHookedLoad(l); }));
    auto resume = Vulkan::ShaderCapture::TourResume();
    if (resume.upto != 0 && resume.steps < total) {
        // FEAT-SGT-330: the store's tour was this one's first steps (the passes after the day's are
        // new): what it passed still counts, its steps after `upto` and the new ones are made.
        std::fprintf(stderr, "[prepare] FEAT-SGT-330: the store's tour had %u steps, this one %u: the new "
                             "ones come after them\n", resume.steps, total);
        resume.upto = std::min(resume.upto, resume.steps);
    } else if (resume.upto != 0 && resume.steps != total) {
        std::fprintf(stderr, "[prepare] FEAT-SGT-324: the store's tour had %u steps, this one %u: it runs "
                             "whole\n", resume.steps, total);
        resume = {};
    }
    const auto passed_before = [&](u32 step) {
        return step < resume.upto &&
               std::find(resume.missed.begin(), resume.missed.end(), step) == resume.missed.end();
    };
    std::vector<std::string> kept;
    std::vector<s32> kept_step;
    feed.passed_before.assign(total, 0);
    const size_t commands = feed.lines.size();
    u32 step = 0, skipped = 0, before = 0;
    for (size_t i = 0; i < feed.lines.size();) {
        size_t end = i + 1;
        while (end < feed.lines.size() && !feed.lines[end].starts_with("clearEntity rygt")) {
            ++end;
        }
        const u32 first = step;
        bool leave_out = true;
        for (size_t k = i; k < end; ++k) {
            if (IsHookedLoad(feed.lines[k])) {
                const bool passed = passed_before(step);
                feed.passed_before[step] = passed ? 1 : 0;
                before += passed ? 1 : 0;
                leave_out = leave_out && (passed || g_failed_steps.Has(step));
                ++step;
            }
        }
        if (step > first && leave_out) {
            skipped += step - first;
        } else {
            u32 numbered = first;
            for (size_t k = i; k < end; ++k) {
                kept_step.push_back(IsHookedLoad(feed.lines[k]) ? static_cast<s32>(numbered++) : -1);
                kept.push_back(std::move(feed.lines[k]));
            }
        }
        i = end;
    }
    // Every step passed before (a game that stopped before the end's check): nothing left to make.
    if (total != 0 && before == total) {
        std::fprintf(stderr, "[prepare] FEAT-SGT-324: all %u steps passed in an earlier game: the preparation "
                             "is done\n", total);
        NotePrepareDone();
    }
    if (skipped == total) {
        kept.clear(); // nothing to make in this game
        kept_step.clear();
    } else {
        // FEAT-SGT-327: the tour's last cars and courses would stay in its scene for the rest of the
        // game (races then popped in): once its last load is over, every tour entity is cleared,
        // then the stage, as a menu's scene service unloads its scene ("clearStage").
        for (const char* entity : {"clearEntity rygtc0", "clearEntity rygtc1", "clearEntity rygt0",
                                   "clearEntity rygt1", "clearStage"}) {
            kept.emplace_back(entity);
            kept_step.push_back(-1);
        }
    }
    feed.lines.swap(kept);
    feed.line_step.swap(kept_step);
    g_prepare_skipped = skipped;
    if (skipped != 0) {
        std::fprintf(stderr, "[prepare] FEAT-SGT-324: %u of %u steps passed before or failed in this game, the "
                             "tour makes the other %u (%zu of %zu commands)\n",
                     skipped, total, total - skipped, feed.lines.size(), commands);
    }
}

std::optional<u32> PreviousTourStep() {
    std::scoped_lock lock{g_feed.mutex};
    const auto& feed = g_feed;
    if (feed.loads_started < 2 || feed.loads_started - 2 >= feed.load_steps.size()) {
        return std::nullopt;
    }
    return feed.load_steps[feed.loads_started - 2];
}

// The step of the last load that started.
std::optional<u32> StartedTourStep() {
    std::scoped_lock lock{g_feed.mutex};
    const auto& feed = g_feed;
    if (feed.loads_started == 0 || feed.loads_started - 1 >= feed.load_steps.size()) {
        return std::nullopt;
    }
    return feed.load_steps[feed.loads_started - 1];
}

u32 TourStepCount() {
    std::scoped_lock lock{g_feed.mutex};
    return static_cast<u32>(g_feed.passed_before.size());
}

std::vector<u8> TourStepsPassedBefore() {
    std::scoped_lock lock{g_feed.mutex};
    return g_feed.passed_before;
}

// FEAT-SGT-389: the tour hands its loads out far faster than their pipelines compile: on 2026-12-07
// the build queue held 65,000 jobs when its loads were done, RAM ran out (121 MiB free, 550 MiB of
// commit left) and the GPU device was lost. Past SHADGT_PREPARE_BUILD_CAP queued builds (2000; 0:
// no cap) the tour hands nothing more until the queue is down to half of it; its time counts as
// busy, not quiet (WatchTourCap). The build queue's jobs are counted, whoever asked for them: the
// memory is the same.
u32 PrepareBuildCap() {
    static const u32 cap = [] {
        const char* env = std::getenv("SHADGT_PREPARE_BUILD_CAP");
        return env && *env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 2000u;
    }();
    return cap;
}
std::atomic<bool> g_tour_capped{false};
// FEAT-SGT-391: SHADGT_PREPARE_STEP_FLUSH (on unless 0): each of the tour's loads waits until the
// build queue is empty, so a step's pipelines are built before the next car or course comes. With the
// cap alone (FEAT-SGT-389) the queue stood at 2,000 jobs through the showroom pass: on 2026-12-07 the
// system's commit filled (51.8 of 52.5 GB, GT7 21 GB) and the GPU device was lost. A load is handed
// when the one before it starts, so the queue checked is the step before that one's.
bool PrepareStepFlush() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_PREPARE_STEP_FLUSH");
        return !(env && env[0] == '0');
    }();
    return on;
}
// FIX-SGT-397: the flush alone looked at the build queue when the load before started, before the
// car about to be cleared had drawn: on 2026-12-07 the first 50 cars went by in 15 s, and the
// dealerships then compiled 100 to 200 pipelines a car (4 s each for tessellated ones). A load is
// now handed only once the one handed before it has started (the car before that is loaded and
// drawn), the build queue is empty, and for SHADGT_PREPARE_STEP_SETTLE_MS (1500; 0: no wait) no
// step's build was asked for and no load started.
u32 PrepareStepSettleMs() {
    static const u32 ms = [] {
        const char* env = std::getenv("SHADGT_PREPARE_STEP_SETTLE_MS");
        return env && *env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 1500u;
    }();
    return ms;
}
std::atomic<double> g_step_activity{0.0}; // PrepareNow() of the last step build asked for or load started
// Only the steps' own builds count: in a cold game the menu's own draws keep the build queue busy
// for minutes (2026-12-07: the tour's first load never came).
void NoteStepActivity() {
    static std::atomic<u64> seen{0};
    const u64 queued = Vulkan::g_tour_builds_queued.load(std::memory_order_relaxed);
    const u64 done = Vulkan::g_tour_builds_done.load(std::memory_order_relaxed);
    (void)done;
    // FEAT-SGT-405: builds asked for, not builds finished: the next car loads while the last one's
    // compile (two cars overlap, one in each of the tour's slots).
    if (seen.exchange(queued, std::memory_order_relaxed) != queued) {
        g_step_activity.store(PrepareNow(), std::memory_order_relaxed);
    }
}
bool StepSettled() {
    const u32 settle = PrepareStepSettleMs();
    if (settle == 0) {
        return true;
    }
    NoteStepActivity();
    return PrepareNow() - g_step_activity.load(std::memory_order_relaxed) >= settle / 1000.0;
}
bool TourOverBuildCap() {
    const u32 jobs = Vulkan::g_build_jobs.load(std::memory_order_relaxed);
    const u32 cap = PrepareBuildCap();
    const bool capped = g_tour_capped.load(std::memory_order_relaxed);
    const bool over_cap = cap != 0 && jobs >= (capped ? cap / 2 : cap);
    if (PrepareStepFlush() && capped) {
        // FEAT-SGT-391, FIX-SGT-397: held until the step settles. FEAT-SGT-405: not until the build
        // queue is empty (the workers sat idle between cars, at 44% of the CPU): under half the cap.
        return over_cap || !StepSettled();
    }
    return over_cap;
}

// Under g_feed.mutex: the tour's own scene ran dry with commands left, none of its loads in flight
// (a race or the build cap kept the next one back): only a call from the game tops it up again.
bool TourRanDryLocked() {
    const auto& feed = g_feed;
    return !feed.tour_queues.empty() && feed.queue && !feed.queue_gone && feed.next < feed.lines.size() &&
           feed.loads_started >= feed.loads_handed && QueueWaiting(feed.queue) == 0;
}

// Under g_feed.mutex; `queue` is a live one (the game's call's own, or a loading scene's).
void FeedLocked(void* queue) {
    auto& feed = g_feed;
    const auto waiting = [&] {
        return *reinterpret_cast<const volatile u64*>(static_cast<const u8*>(queue) + kGt7SceneQueueCount);
    };
    // FEAT-SGT-325: nothing is handed over during a race; the tour goes on in the menus after it.
    // FEAT-SGT-327: nor to a released scene. FIX-SGT-360: nor in a race's app before the flag.
    if (TourInRace() || TourHeldForPlace() || (feed.queue_gone && queue == feed.queue)) { // FIX-SGT-426
        return;
    }
    // FEAT-SGT-389: nor while the build queue is over the cap.
    if (feed.next < feed.lines.size()) {
        const bool over = TourOverBuildCap();
        // FEAT-SGT-391: each step's own hold isn't logged when it ends (its start is, a few times)
        if (over != g_tour_capped.exchange(over, std::memory_order_relaxed) && (over || !PrepareStepFlush())) {
            std::fprintf(stderr, "[prepare] FEAT-SGT-389: %u builds queued: the tour %s\n",
                         Vulkan::g_build_jobs.load(std::memory_order_relaxed),
                         over ? "holds its next loads until half of them are built" : "goes on");
        }
        if (over) {
            return;
        }
    }
    // FEAT-SGT-323: past the depth only to hand over the next load, if none is waiting yet.
    while (feed.next < feed.lines.size() &&
           (waiting() < kPrepareFeedDepth || feed.loads_handed <= feed.loads_started)) {
        const std::string& line = feed.lines[feed.next];
        // FEAT-SGT-391: the next load waits (the frame tick goes on) until the load before has
        // started and the step has settled (FIX-SGT-397); FEAT-SGT-405: the build queue needn't be
        // empty, only under half the cap (TourOverBuildCap, above, once held).
        if (PrepareStepFlush() && IsHookedLoad(line) &&
            (feed.loads_handed > feed.loads_started || !StepSettled())) { // FEAT-SGT-405: no empty queue
            g_tour_capped.store(true, std::memory_order_relaxed);
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 4) {
                std::fprintf(stderr, "[prepare] FEAT-SGT-391: %u builds queued: the tour's next load waits until "
                                     "they are built\n",
                             Vulkan::g_build_jobs.load(std::memory_order_relaxed));
            }
            break;
        }
        g_queue_push(queue, feed.a, line.c_str(), feed.c, feed.d);
        if (IsHookedLoad(line)) {
            // FEAT-SGT-392: a new step: the pipelines no draw used since go (the pipeline trim).
            Vulkan::g_tour_step_retire.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                                             std::memory_order_relaxed);
            feed.load_lines.push_back(feed.next);
            feed.load_steps.push_back(static_cast<u32>(feed.line_step[feed.next]));
            ++feed.loads_handed;
        }
        ++feed.next;
    }
    if (!feed.lines.empty() && feed.next == feed.lines.size() && !feed.all_handed) {
        feed.all_handed = true;
        std::fprintf(stderr, "[prepare] FEAT-SGT-318: all %zu commands handed to the scene\n", feed.lines.size());
    }
}

// FEAT-SGT-330: under g_feed.mutex: the state group of the pass the feed is in (the last one handed).
std::vector<std::string> TourStateLocked() {
    const auto& feed = g_feed;
    for (size_t i = std::min(feed.next, feed.lines.size()); i-- > 0;) {
        if (feed.lines[i] == kPrepareStateMark) {
            size_t end = i + 1;
            while (end < feed.lines.size() && !feed.lines[end].starts_with("clearEntity rygt")) {
                ++end;
            }
            return {feed.lines.begin() + long(i), feed.lines.begin() + long(end)};
        }
    }
    return {};
}

// FEAT-SGT-327: under g_feed.mutex, at any push of the game's. The tour's scene stays through a
// race, and what it loaded (two courses with their crowds, two cars) would stay with it, beside the
// race's own: at the first push in a race its entities are cleared, after what was handed to it
// already (a load in flight ends first: the scene runs its queue in order). Its next group clears
// and loads again after the race. FEAT-SGT-331: its stage stays (no "clearStage", which the tour's
// end alone sends): after a race on 2026-12-05 that cleared it, the tour's next scene loaded its
// courses and drew none of them (no translation for 4 minutes), and the game crashed leaving GT
// Auto next.
void ClearTourForRaceLocked() {
    auto& feed = g_feed;
    if (!TourRaceFlag() && !TourHeldForPlace()) { // FEAT-SGT-387: the idle demo keeps them; FIX-SGT-426
        // FEAT-SGT-330: after the race, the tour sets its scene's state (the mirror) again.
        if (feed.race_cleared && feed.queue && !feed.queue_gone && feed.tour_queues.contains(feed.queue)) {
            for (const auto& line : TourStateLocked()) {
                g_queue_push(feed.queue, feed.a, line.c_str(), feed.c, feed.d);
            }
        }
        feed.race_cleared = false;
        return;
    }
    if (feed.race_cleared || !feed.queue || feed.queue_gone || feed.tour_queues.empty() ||
        !feed.tour_queues.contains(feed.queue)) {
        return;
    }
    feed.race_cleared = true;
    for (const char* entity : {"clearEntity rygtc0", "clearEntity rygtc1", "clearEntity rygt0", "clearEntity rygt1"}) {
        g_queue_push(feed.queue, feed.a, entity, feed.c, feed.d);
    }
    std::fprintf(stderr, "[prepare] FEAT-SGT-327: a race: the tour's scene lets go of its cars and courses "
                         "(queue %p, %llu waiting)\n",
                 feed.queue, static_cast<unsigned long long>(QueueWaiting(feed.queue)));
}

void PS4_SYSV_ABI PrepareQueuePush(void* queue, u32 a, const char* text, void* c, s32 d) {
    if (text) {
        std::scoped_lock lock{g_feed.mutex};
        auto& feed = g_feed;
        // FIX-SGT-426: the world map's camera goes to a place's page, or anywhere else.
        if (!(queue && feed.tour_queues.contains(queue)) &&
            std::strncmp(text, kWorldMapCamera, std::strlen(kWorldMapCamera)) == 0) {
            const bool to_place = std::strncmp(text, kWorldMapToPlace, std::strlen(kWorldMapToPlace)) == 0 ||
                                  std::strncmp(text, kWorldMapAtPlace, std::strlen(kWorldMapAtPlace)) == 0;
            if (to_place != g_tour_place_page.exchange(to_place, std::memory_order_relaxed)) {
                std::fprintf(stderr, "[prepare] FIX-SGT-426: %s (\"%.64s\")\n",
                             to_place ? "a place's page: the tour's scene lets go of its cars and courses, "
                                        "the tour waits"
                                      : "the world map elsewhere: the tour goes on",
                             text);
            }
            g_place_app_due = to_place; // FIX-SGT-427
            g_place_race_back = false;
        }
        ClearTourForRaceLocked();
        // FEAT-SGT-327: the script's mark at a menu's load: `queue` is the tour's own scene's, in the
        // app the player is in (live: the script pushes into it now). A tour with work left goes on
        // there; the menus' own scenes are never taken (the tour stays out of them).
        const bool race_app = std::strcmp(text, kPrepareSceneRaceCommand) == 0; // FIX-SGT-360
        if (race_app || std::strcmp(text, kPrepareSceneCommand) == 0) {
            if (TourHeldForPlace()) { // FIX-SGT-427
                if (race_app) {
                    g_place_race_back = true;
                } else if (g_place_app_due) {
                    g_place_app_due = false;
                    std::fprintf(stderr, "[prepare] FIX-SGT-427: the place's page's own app: the tour waits\n");
                } else if (!g_place_race_back) {
                    g_tour_place_page.store(false, std::memory_order_relaxed);
                    std::fprintf(stderr, "[prepare] FIX-SGT-427: another menu's app: the tour goes on\n");
                }
            }
            if (!race_app) {
                NoteRaceAppSeen(); // FEAT-SGT-387: a menu's app
            }
            if (race_app != g_tour_race_app.exchange(race_app, std::memory_order_relaxed) && race_app) {
                std::fprintf(stderr, "[prepare] FIX-SGT-360: a race's app (its project), GT7's race flag "
                                     "%s: the tour waits, its scene clears before the race loads\n",
                             Vulkan::RytyGtsInRace() ? "up" : "not up yet");
            }
            SetPrepareSceneFile(kPrepareSceneRaceFile, TourInRace());
            if (queue && feed.tour_queues.insert(queue).second) {
                std::fprintf(stderr, "[prepare] FEAT-SGT-327: the tour's own scene has queue %p\n", queue);
            }
            const bool more = feed.next < feed.lines.size() || feed.loads_started < feed.loads_handed;
            if (queue && feed.queue && !feed.keeping && (queue != feed.queue || feed.queue_gone) && more &&
                !TourInRace()) {
                // FEAT-SGT-331: with car loads left, only a scene given the cars: the app's own
                // start (MakeTourScene) moves the tour in without them; the tour's code at the
                // app's next stage load or car change (PrepareTakeTourScene) gives them, then says so.
                if (feed.need_cars && feed.cars_given != queue) {
                    std::fprintf(stderr, "[prepare] FEAT-SGT-331: scene of queue %p: the tour waits for its "
                                         "cars (the app's next stage load gives them)\n", queue);
                    return;
                }
                AdoptQueueLocked(queue);
                if (feed.need_cars) {
                    feed.need_cars = false;
                    SetPrepareSceneFile(kPrepareParamsFile, false);
                    std::fprintf(stderr, "[prepare] FEAT-SGT-331: the tour goes on with the cars given\n");
                }
            }
            return;
        }
        if (std::strcmp(text, kPrepareRaceClearCommand) == 0) { // FEAT-SGT-333
            if (queue) {
                for (const char* command : {"clearEntity rygtc0", "clearEntity rygtc1", "clearEntity rygt0",
                                            "clearEntity rygt1", "clearStage"}) {
                    g_queue_push(queue, a, command, c, d);
                }
                feed.clearing = queue;
                feed.clearing_since = PrepareNow();
                SetPrepareSceneFile(kPrepareSceneStuckFile, false); // FIX-SGT-406
                SetPrepareSceneFile(kPrepareSceneBusyFile, true);
                std::fprintf(stderr, "[prepare] FEAT-SGT-333: a race: the tour's scene clears its cars, courses and "
                                     "stage before it closes (queue %p)\n",
                             queue);
            }
            return;
        }
        if (std::strcmp(text, kPrepareCarsGivenCommand) == 0) { // FEAT-SGT-331
            feed.cars_given = queue;
            return;
        }
        if (std::strcmp(text, kPrepareSceneGoneCommand) == 0) {
            const bool tours = queue && queue == feed.queue;
            if (tours) {
                feed.queue_gone = true;
                SetTourFaceCull(false); // FEAT-SGT-384
            }
            // The script's pdistd::RemoveFile leaves the file there: the host removes it, so the next
            // app makes the tour's scene again.
            for (const auto& folder : PrepareFolders()) {
                std::error_code ec;
                std::filesystem::remove(PrepareFile(folder, kPrepareSceneLiveFile), ec);
            }
            std::fprintf(stderr, "[prepare] FEAT-SGT-327: the tour's scene of queue %p is released%s\n", queue,
                         tours ? ": the tour waits for the next one" : "");
            if (tours) {
                // FEAT-SGT-331: the next scene is given the cars again while car loads are left (from
                // the group of the last load that started: it is made again there).
                size_t from = feed.next;
                if (feed.loads_started != 0 && feed.loads_started - 1 < feed.load_lines.size()) {
                    from = TourGroupStart(feed, feed.load_lines[feed.loads_started - 1]);
                }
                const bool cars = std::any_of(feed.lines.begin() + long(std::min(from, feed.lines.size())),
                                              feed.lines.end(), [](const std::string& l) {
                                                  return IsHookedLoad(l) && !l.starts_with("loadCourse");
                                              });
                SetPrepareSceneFile(kPrepareParamsFile, cars);
                feed.need_cars = cars && g_prepare_one_run;
                feed.cars_given = nullptr;
                if (cars) {
                    std::fprintf(stderr, "[prepare] FEAT-SGT-331: car loads are left: the next scene is given "
                                         "the cars again\n");
                }
            }
            return;
        }
        if (std::strcmp(text, kPrepareBeginCommand) == 0) {
            SetPrepareSceneFile(kPrepareParamsFile, false); // FEAT-SGT-331: this run's code gave them
            feed.need_cars = false;
            feed.lines.clear();
            feed.next = 0;
            feed.load_lines.clear();
            feed.loads_handed = feed.loads_started = 0;
            feed.line_step.clear();
            feed.load_steps.clear();
            feed.passed_before.clear();
            feed.all_handed = false;
            feed.keeping = true;
            return;
        }
        if (feed.keeping) {
            if (std::strcmp(text, kPrepareEndCommand) != 0) {
                feed.lines.emplace_back(text);
                return;
            }
            feed.keeping = false;
            PlanSteps(feed); // FEAT-SGT-324
            feed.queue = queue;
            feed.queue_gone = false;
            SetTourFaceCull(true); // FEAT-SGT-384
            feed.a = a;
            feed.c = c;
            feed.d = d;
            feed.last_progress = PrepareNow(); // FEAT-SGT-325
            feed.queue_loads = 0;
            std::fprintf(stderr, "[prepare] FEAT-SGT-318: the tour made %zu commands, the host hands them to "
                                 "the scene\n", feed.lines.size());
            FeedLocked(queue);
            return;
        }
    }
    const u64 before = queue ? QueueWaiting(queue) : 0;
    g_queue_push(queue, a, text, c, d);
    std::scoped_lock lock{g_feed.mutex};
    auto& feed = g_feed;
    if (queue != feed.queue) {
        ++feed.game_pushes; // FEAT-SGT-327
        if (queue && !feed.tour_queues.contains(queue) && !g_game_scene_seen.exchange(true)) {
            SetPrepareSceneFile(kPrepareSceneReadyFile, true);
            std::fprintf(stderr, "[prepare] FEAT-SGT-327: the game's first scene (queue %p): the tour's "
                                 "scene may be made from now on (FIX-SGT-386: in this app once its scene "
                                 "has loaded)\n", queue);
        }
    }
    if (queue && (feed.game_queues.contains(queue) || feed.game_queues.size() < 256)) {
        // FEAT-SGT-325: a queue the game pushes into is run if it holds fewer commands than it did
        // after the last push: the game took some meanwhile.
        auto [seen, fresh] = feed.game_queues.try_emplace(queue);
        if (fresh && feed.queues_logged < 48) {
            ++feed.queues_logged;
            std::fprintf(stderr, "[prepare] FEAT-SGT-325: the game pushes into queue %p (%llu waiting, \"%.48s\"); "
                                 "the tour's is %p\n",
                         queue, static_cast<unsigned long long>(before), text ? text : "", feed.queue);
        }
        if (!fresh && !seen->second.run && before < seen->second.after) {
            seen->second.run = true;
            std::fprintf(stderr, "[prepare] FEAT-SGT-325: queue %p is run by the game (%llu waiting, were %llu)\n",
                         queue, static_cast<unsigned long long>(before),
                         static_cast<unsigned long long>(seen->second.after));
        }
        if (text && !seen->second.loads && IsHookedLoad(text)) {
            seen->second.loads = true;
            std::fprintf(stderr, "[prepare] FEAT-SGT-325: the game loads through queue %p (\"%.48s\")\n", queue,
                         text);
        }
        seen->second.after = QueueWaiting(queue);
    }
    if (feed.queue == queue) {
        FeedLocked(queue); // a command of the game's into the same queue: top it up meanwhile
    } else if (TourRanDryLocked()) {
        // FEAT-SGT-327: the tour's own scene ran dry, nothing of it in flight (a race kept the next
        // load back, and the game never pushes into that scene): topped up at a push of the game's.
        FeedLocked(feed.queue);
    } else if (feed.tour_queues.empty() && QueueTakeableLocked(queue) && TourStillLocked()) {
        // FEAT-SGT-325: the player went to a menu that loads. FEAT-SGT-327: only while no scene of
        // the tour's own was seen (a game whose script couldn't make one).
        AdoptQueueLocked(queue);
    }
}

// FEAT-SGT-325: the scene's second queue (owner + 0x70): only seen, for where the game's loads go.
void PS4_SYSV_ABI PrepareQueuePushSecond(void* queue, u32 a, const char* text, void* c, s32 d) {
    g_queue_push_second(queue, a, text, c, d);
    std::scoped_lock lock{g_feed.mutex};
    auto& feed = g_feed;
    ++feed.game_pushes; // FEAT-SGT-327
    if (text && IsHookedLoad(text) && feed.second_loads_logged < 16) {
        ++feed.second_loads_logged;
        std::fprintf(stderr, "[prepare] FEAT-SGT-325: the game loads through a scene's second queue %p (\"%.48s\")\n",
                     queue, text);
    }
}

// FEAT-SGT-325: the tour has commands left to hand over, or loads handed over that haven't started.
bool TourFeedHasMore() {
    std::scoped_lock lock{g_feed.mutex};
    const auto& feed = g_feed;
    return feed.queue && !feed.keeping &&
           (feed.next < feed.lines.size() || feed.loads_started < feed.loads_handed);
}

u64 GamePushes() {
    std::scoped_lock lock{g_feed.mutex};
    return g_feed.game_pushes;
}

// FEAT-SGT-327: every 10 s while the tour has work left, how its queue stands (the scene runs it:
// its waiting count goes down, and loads start).
void LogTourQueue() {
    std::scoped_lock lock{g_feed.mutex};
    auto& feed = g_feed;
    const double now = PrepareNow();
    const bool more = feed.next < feed.lines.size() || feed.loads_started < feed.loads_handed;
    if (!feed.queue || feed.keeping || !more || now - feed.queue_logged < 10.0) {
        return;
    }
    feed.queue_logged = now;
    std::fprintf(stderr, "[prepare] FEAT-SGT-327: the tour's queue %p%s: %llu waiting, %zu of %zu commands handed, "
                         "%zu of %zu loads started\n",
                 feed.queue, feed.queue_gone ? " (released)" : "",
                 static_cast<unsigned long long>(feed.queue_gone ? 0 : QueueWaiting(feed.queue)), feed.next,
                 feed.lines.size(), feed.loads_started, feed.loads_handed);
}

// FEAT-SGT-327: whether the tour has run in a scene of its own (it goes on only in those).
bool TourHasOwnScenes() {
    std::scoped_lock lock{g_feed.mutex};
    return !g_feed.tour_queues.empty();
}

// FEAT-SGT-330: the tour waits, its scene released, in an app with a renderer of its own (GT Auto
// and its livery editors: MakeTourScene makes none there, kPrepareSceneFile says so). It goes on
// in the next app.
bool TourPausedInOwnRenderer() {
    {
        std::scoped_lock lock{g_feed.mutex};
        const auto& feed = g_feed;
        if (!feed.queue || !feed.queue_gone || feed.keeping ||
            (feed.next >= feed.lines.size() && feed.loads_started >= feed.loads_handed)) {
            return false;
        }
    }
    for (const auto& folder : PrepareFolders()) {
        std::FILE* f = _wfopen(PrepareFile(folder, kPrepareSceneFile).c_str(), L"rb");
        if (!f) {
            continue;
        }
        char text[64] = {};
        std::fread(text, 1, sizeof(text) - 1, f);
        std::fclose(f);
        return std::string_view{text}.starts_with("0 the app has its own renderer");
    }
    return false;
}

// FEAT-SGT-323: whether the scene's queue holds more than the tour's own waiting commands: a menu's
// commands, which the tour's wait for the capture's scan then lets run.
bool GameCommandsWaiting() {
    std::scoped_lock lock{g_feed.mutex};
    const auto& feed = g_feed;
    if (!feed.queue || feed.keeping) {
        return false;
    }
    const size_t consumed = feed.loads_started == 0 ? 0 : feed.load_lines[feed.loads_started - 1] + 1;
    const u64 tour = feed.next > consumed ? feed.next - consumed : 0;
    const u64 waiting =
        *reinterpret_cast<const volatile u64*>(static_cast<const u8*>(feed.queue) + kGt7SceneQueueCount);
    return waiting > tour;
}

// FEAT-SGT-326: the scene command this thread runs (PrepareExecCommand), if any: a load's own.
thread_local const char* t_scene_command = nullptr;
bool g_exec_command_hooked = false;

// A load of one of the tour's entities ("loadLodCar rygt0 ...", "loadCourse rygtc1 ...").
bool IsTourLoadText(const char* text) {
    return text && IsHookedLoad(text) && std::strstr(text, " rygt") != nullptr;
}

// FEAT-SGT-326: the scene's command runner (eboot 0x208ad70: (scene, text, 0)), which calls the load
// commands' handlers on its own thread; its five calls go through here, to note the text it runs.
using ExecCommandFn = u64(PS4_SYSV_ABI*)(void*, const char*, u32, u64, u64, u64);
ExecCommandFn g_exec_command = nullptr;

u64 PS4_SYSV_ABI PrepareExecCommand(void* scene, const char* text, u32 flag, u64 x, u64 y, u64 z) {
    const char* const outer = t_scene_command;
    t_scene_command = text;
    const u64 result = g_exec_command(scene, text, flag, x, y, z);
    t_scene_command = outer;
    return result;
}

// At each load of a scene, before it: tops the tour's queue up, if the load is the tour's.
// FEAT-SGT-325: true when the load is the tour's (or no tour feeds a queue): the loads of the
// player's own menus, or of a race, aren't counted while a part runs.
// FEAT-SGT-326: the tour's load is told by the command that runs it (its entity's name), not by
// the loading scene's queue (scene + 0x238 + 0x38), which isn't one for every scene class (the
// world map's): a tour load a scene runs proves the queue the tour fed is alive, then.
bool PrepareFeedFrom(void* scene) {
    std::scoped_lock lock{g_feed.mutex};
    auto& feed = g_feed;
    if (!feed.queue || feed.keeping || !scene) {
        return !feed.queue || feed.keeping;
    }
    if (g_exec_command_hooked) {
        const char* text = t_scene_command;
        if (!IsTourLoadText(text)) {
            if (feed.load_queues_logged.size() < 32 && feed.load_queues_logged.insert(scene).second) {
                std::fprintf(stderr, "[prepare] FEAT-SGT-326: a load of scene %p isn't the tour's (\"%.48s\")\n",
                             scene, text ? text : "no command");
            }
            return false; // the menu's own load
        }
        if (feed.loads_started < feed.loads_handed) {
            ++feed.loads_started; // FEAT-SGT-323: loads start in the order they were handed over
            ++feed.queue_loads;   // FEAT-SGT-325
            feed.last_progress = PrepareNow();
            g_step_activity.store(feed.last_progress, std::memory_order_relaxed); // FIX-SGT-397
        }
        if (feed.loads_started <= 3 || feed.loads_started % 100 == 0) {
            std::fprintf(stderr, "[prepare] FEAT-SGT-326: the tour's load %zu runs in scene %p (\"%.48s\")\n",
                         feed.loads_started, scene, text);
        }
        FeedLocked(feed.queue);
        return true;
    }
    u8* owner = *reinterpret_cast<u8* const*>(static_cast<const u8*>(scene) + kGt7SceneQueueOwner);
    void* queue = owner ? owner + kGt7SceneQueueOffset : nullptr;
    if (queue != feed.queue) {
        if (feed.load_queues_logged.size() < 32 && feed.load_queues_logged.insert(queue).second) {
            std::fprintf(stderr, "[prepare] FEAT-SGT-318: a load of scene %p, whose queue %p isn't the tour's %p "
                                 "(%s)\n",
                         scene, queue, feed.queue,
                         !feed.game_queues.contains(queue) ? "the game pushed no commands into it"
                         : QueueRunLocked(queue)            ? "the game runs it"
                                                            : "the game pushes into it, not seen run yet");
        }
        // FEAT-SGT-325: a queue the game pushes into whose scene loads: the tour may take it, but
        // only at the game's own push into it (PrepareQueuePush), never from here: a scene's
        // queue found this way may be none, or gone at the next push.
        if (const auto seen = feed.game_queues.find(queue); seen != feed.game_queues.end() && !seen->second.loads) {
            seen->second.loads = true;
            std::fprintf(stderr, "[prepare] FEAT-SGT-325: the scene of queue %p loads a car or course\n", queue);
        }
        return false; // the menu's own load
    }
    if (feed.loads_started < feed.loads_handed) {
        ++feed.loads_started; // FEAT-SGT-323: loads start in the order they were handed over
        ++feed.queue_loads;   // FEAT-SGT-325
        feed.last_progress = PrepareNow();
        g_step_activity.store(feed.last_progress, std::memory_order_relaxed); // FIX-SGT-397
    }
    FeedLocked(queue);
    return true;
}

void PS4_SYSV_ABI PrepareCarCommand(void* scene, void* args, u32 type, u8 interior, u8 x) {
    PrepareLoad(PrepareFeedFrom(scene)); // FEAT-SGT-325
    g_car_command(scene, args, type, interior, x);
}

void PS4_SYSV_ABI PrepareCourseCommand(void* scene, void* args, s32 crowd) {
    PrepareLoad(PrepareFeedFrom(scene)); // FEAT-SGT-325
    g_course_command(scene, args, crowd);
}

// Under g_prepare.mutex, every second: the preparation is over a minute after a new reward marker.
void WatchPrepareReward() {
    auto& state = g_prepare;
    const auto written = RewardMarkerWritten();
    if (!written || written == state.reward_done) {
        state.reward_since.reset();
        return;
    }
    const double now = PrepareNow();
    if (!state.reward_since) {
        state.reward_since = now;
        std::fprintf(stderr, "[prepare] FEAT-SGT-129: the reward screen, the preparation's last step\n");
    } else if (now - *state.reward_since >= kPrepareRewardSeconds) {
        state.reward_done = written;
        state.reward_since.reset();
        std::fprintf(stderr, "[prepare] FEAT-SGT-129: the reward screen had a minute: the preparation is "
                             "over, close the game\n");
        g_prepare_next = "the preparation is over: close the game";
        g_prepare_shown_off = true; // FEAT-SGT-327
        NotePrepareDone(); // FEAT-SGT-322
    }
}

// FEAT-SGT-324: under g_prepare.mutex, every second while the one run's end is checked. True once
// its builds are over: then the read-back runs (out of the lock) and FinishPrepareVerify.
bool WatchPrepareVerify() {
    auto& verify = *g_prepare_verify;
    const auto store = Vulkan::ShaderCapture::CheckTourStore();
    if (!store) {
        std::fprintf(stderr, "[prepare] FEAT-SGT-324: the store can't be checked; the tour counts as done\n");
        NotePrepareDone();
        g_prepare_verify.reset();
        return false;
    }
    const double now = PrepareNow();
    if (store->building) {
        verify.idle_since.reset();
        g_prepare_next = "the tour ran: its last pipelines are being built";
        return false;
    }
    if (!verify.idle_since) {
        verify.idle_since = now;
    }
    if (now - *verify.idle_since < kPrepareVerifyIdleSeconds) {
        return false;
    }
    g_prepare_next = "the tour ran: what it stored is read back";
    return true;
}

// Under g_prepare.mutex, after the read-back.
void FinishPrepareVerify(const Vulkan::ShaderCapture::TourReadBack& back) {
    const auto stuck = g_prepare_verify->stuck;
    g_prepare_verify.reset();
    const auto store = Vulkan::ShaderCapture::CheckTourStore();
    const u64 failed =
        store ? store->failed_writes - std::min(store->failed_writes, g_prepare_failed_writes) : 0;
    // The steps' last failures, and those whose work is all made pass; one still waiting is missed.
    SettleTourSteps(true);
    // A file that doesn't read back as it was written fails its step.
    for (const u32 k : back.steps) {
        FailTourStep(k, "a file didn't read back as it was written");
    }
    // Then what the store holds must match what the tour was to make: every step passed (but a
    // load that never finished, twice). The missed ones are kept in the store for the next game to
    // make again. Those whose load never ran (its command dropped) are made again once in this game
    // too, at the next menu; those that failed only in the next game, their pipelines being in memory.
    auto& steps = g_prepare_steps;
    const u32 count = TourStepCount();
    steps.passed.resize(count, 0);
    steps.checked.resize(count, 0);
    const auto missed = MissedSteps(count, stuck);
    const auto never_ran = std::count_if(missed.begin(), missed.end(), [&](u32 k) {
        return !steps.checked[k] && !g_failed_steps.Has(k);
    });
    std::fprintf(stderr, "[prepare] FEAT-SGT-324: read back %llu files the tour wrote: %llu not as written\n",
                 static_cast<unsigned long long>(back.files), static_cast<unsigned long long>(back.bad));
    if (missed.empty()) {
        std::fprintf(stderr, "[prepare] FEAT-SGT-324: all %u steps passed%s, every file the tour wrote read back: "
                             "the preparation is done\n",
                     count, stuck ? " (but a load that never finished)" : "");
        g_prepare_next = "done: every pipeline the tour drew is built and stored";
        g_prepare_shown_off = true; // FEAT-SGT-327
        NotePrepareDone();
        return;
    }
    std::string list;
    for (size_t k = 0; k < missed.size() && k < 24; ++k) {
        list += fmt::format(" {}", missed[k]);
    }
    const bool rerun = never_ran != 0 && !g_prepare_rerun;
    std::fprintf(stderr, "[prepare] FEAT-SGT-324: %zu of %u steps missed (%lld never ran, %llu files failed, "
                         "%llu didn't read back):%s%s; the store keeps them for the next game%s\n",
                 missed.size(), count, static_cast<long long>(never_ran), static_cast<unsigned long long>(failed),
                 static_cast<unsigned long long>(back.bad), list.c_str(), missed.size() > 24 ? " ..." : "",
                 rerun ? ", and those that never ran run again at the next menu" : "");
    g_prepare_next = rerun ? fmt::format("{} of {} steps missed: some run again at the next menu, the rest "
                                         "in the next game", missed.size(), count)
                           : fmt::format("{} of {} steps missed: they run again in the next game",
                                         missed.size(), count);
    Vulkan::ShaderCapture::NoteTourProgress(count, count, missed);
    g_prepare_shown_off = !rerun; // FEAT-SGT-327: the rest is the next game's
    if (rerun) {
        g_prepare_rerun = true;
        // The one run's marker goes: the next menu that loads its scene runs it again; the steps
        // that passed, or failed in this game, are left out (PlanSteps).
        for (const auto& folder : PrepareFolders()) {
            std::error_code ec;
            std::filesystem::remove(PrepareFile(folder, PrepareParts().front().marker), ec);
        }
    }
}

// FEAT-SGT-325: under g_prepare.mutex, every second: a running part pauses for a race and goes on
// after it.
void WatchPrepareRace() {
    auto& state = g_prepare;
    // FIX-SGT-360: a race's app counts as a race until a menu's app says otherwise, or the race's
    // flag, once up, falls again (the race is over: its next app may start no scene of the tour's).
    static bool flag_was_up = false;
    const bool flag_up = Vulkan::RytyGtsInRace();
    if (flag_was_up && !flag_up) {
        g_tour_race_app.store(false, std::memory_order_relaxed);
    }
    flag_was_up = flag_up;
    const bool racing = state.slice.open && TourInRace();
    if (racing != g_prepare_racing) {
        g_prepare_racing = racing;
        Vulkan::ShaderCapture::HoldTranslations(!racing);
        Vulkan::ShaderCapture::SetTourStep(racing ? std::nullopt : StartedTourStep());
        std::fprintf(stderr, "[prepare] FEAT-SGT-325: %s\n",
                     racing ? "a race: the tour waits" : "back in the menus: the tour goes on");
    }
    if (racing) {
        state.slice.last = PrepareNow(); // the race's time doesn't count as quiet
    }
}

// FEAT-SGT-333: every second: once the scene clearing for a race has run its queue (or 10 s on),
// kPrepareSceneBusyFile goes and the race's app goes on.
void WatchTourRaceClear() {
    std::scoped_lock lock{g_feed.mutex};
    auto& feed = g_feed;
    if (!feed.clearing) {
        return;
    }
    const u64 waiting = QueueWaiting(feed.clearing);
    const double waited = PrepareNow() - feed.clearing_since;
    if (waiting != 0 && waited < 10.0) {
        return;
    }
    std::fprintf(stderr, "[prepare] FEAT-SGT-333: the tour's scene cleared for the race (%llu waiting, %.0f s)\n",
                 static_cast<unsigned long long>(waiting), waited);
    if (waiting != 0) {
        // FIX-SGT-406: its clears never ran: the race's app drops them and goes on. Which load was
        // the scene's last, for the log.
        const size_t last = feed.loads_started != 0 && feed.loads_started - 1 < feed.load_lines.size()
                                ? feed.load_lines[feed.loads_started - 1]
                                : feed.lines.size();
        std::fprintf(stderr, "[prepare] FIX-SGT-406: the scene's clears never ran (its last load: \"%.64s\"): "
                             "the race's app drops them\n",
                     last < feed.lines.size() ? feed.lines[last].c_str() : "none");
        SetPrepareSceneFile(kPrepareSceneStuckFile, true);
    }
    SetPrepareSceneFile(kPrepareSceneBusyFile, false);
    feed.clearing = nullptr;
}

// FEAT-SGT-389: every second: while the cap holds the tour, its time counts as progress (not quiet:
// the part doesn't end, and no other queue is taken for standing still).
void WatchTourCap() {
    if (!g_tour_capped.load(std::memory_order_relaxed)) {
        return;
    }
    std::scoped_lock lock{g_feed.mutex};
    g_feed.last_progress = PrepareNow();
}

void PrepareWatch() {
    Common::SetCurrentThreadName("shadGT:PrepareTour");
    for (;;) {
        Sleep(1000);
        bool read_back = false;
        {
            std::scoped_lock lock{g_prepare.mutex};
            WatchPrepareRace(); // FEAT-SGT-325
            const double now = PrepareNow();
            if (g_tour_capped.load(std::memory_order_relaxed) && g_prepare.slice.open) {
                g_prepare.slice.last = now; // FEAT-SGT-389: the cap's hold isn't quiet
            }
            if (PrepareTour::WentQuiet(g_prepare.slice, now) &&
                (!TourFeedHasMore() ||
                 // FEAT-SGT-327: a tour with scenes of its own waits for the next app that has one,
                 // however long the player stays in menus without one.
                 (!TourHasOwnScenes() && now - g_prepare.slice.last >= kPrepareStallSeconds))) {
                EndPrepareSlice(false);
            }
            if (g_prepare_choices.reward) {
                WatchPrepareReward();
            }
            if (!g_prepare_steps.waiting.empty()) {
                SettleTourSteps(false); // FEAT-SGT-324
            }
            if (g_prepare_verify) {
                read_back = WatchPrepareVerify(); // FEAT-SGT-324
            }
            ShowPrepareStatus(); // FEAT-SGT-315
        }
        LogTourQueue(); // FEAT-SGT-327
        WatchTourRaceClear(); // FEAT-SGT-333
        WatchTourCap();       // FEAT-SGT-389
        if (read_back) {
            // FEAT-SGT-324: the disk is read out of the lock (the loads' hooks take it).
            const auto back = Vulkan::ShaderCapture::ReadBackTourWrites();
            std::scoped_lock lock{g_prepare.mutex};
            if (g_prepare_verify) {
                FinishPrepareVerify(back);
            }
            ShowPrepareStatus();
        }
    }
}

// DIAG-SGT-320: SHADGT_LOG_SCENE_COMMANDS=<file> writes each scene command's argument text with the
// handler that read it, once per distinct pair (20,000 at most), to learn the commands' syntax from
// the game's own use, its command files included. Each handler hands its argument text to a shared
// setup (eboot 1.71 0x3028e20), which copies it into a string with one call (at 0x3028e29, to
// 0xbc8d40: (string*, const char*)); that call is redirected here. The handler is the setup's return
// address, four words above this call's own on the stack; the log names it by its GT7.exe address,
// as the command list does. Only the text is read.
constexpr Gt7Place kGt7ArgsCopyCall{0x3028e29, 0x31494d9};
constexpr Gt7Place kGt7ArgsCopy{0xbc8d40, 0xc3b1e0};
constexpr size_t kSceneCommandLogMax = 20000;
using ArgsCopyFn = void(PS4_SYSV_ABI*)(void*, const char*);
ArgsCopyFn g_args_copy = nullptr;
FILE* g_scene_command_log = nullptr;
std::mutex g_scene_command_mutex;
std::unordered_set<u64> g_scene_command_seen;
u64 g_scene_command_base = 0;

__attribute__((noinline)) void PS4_SYSV_ABI SceneArgsCopyHook(void* str, const char* text) {
    // Above our return address, the setup's three pushes (rbp, rbx, rax), then its own return
    // address, into the handler.
    void* const* back = static_cast<void* const*>(_AddressOfReturnAddress());
    const u64 handler = reinterpret_cast<u64>(back[4]) - g_scene_command_base + 0x140000000ull;
    if (text) {
        const std::string_view args{text, strnlen(text, 512)};
        const u64 key = std::hash<std::string_view>{}(args) ^ (handler * 0x9e3779b97f4a7c15ull);
        std::scoped_lock lock{g_scene_command_mutex};
        if (g_scene_command_seen.size() < kSceneCommandLogMax && g_scene_command_seen.insert(key).second) {
            std::fprintf(g_scene_command_log, "%#llx\t%.*s\n", static_cast<unsigned long long>(handler),
                         static_cast<int>(args.size()), args.data());
            std::fflush(g_scene_command_log);
        }
    }
    g_args_copy(str, text);
}

void InstallSceneCommandLog(u8* base) {
    const char* path = std::getenv("SHADGT_LOG_SCENE_COMMANDS");
    if (!path || !path[0] || !Common::IsGt7()) {
        return;
    }
    g_scene_command_log = std::fopen(path, "ab");
    if (!g_scene_command_log) {
        std::fprintf(stderr, "[patch] DIAG-SGT-320: can't open %s\n", path);
        return;
    }
    g_scene_command_base = reinterpret_cast<u64>(base);
    g_args_copy = reinterpret_cast<ArgsCopyFn>(base + kGt7ArgsCopy + kTextRvaShift);
    u8* stub = AllocNear(base);
    if (!stub || !RedirectCall(base, stub, kGt7ArgsCopyCall, kGt7ArgsCopy,
                               reinterpret_cast<void*>(&SceneArgsCopyHook),
                               "DIAG-SGT-320 scene command log")) {
        std::fclose(g_scene_command_log);
        g_scene_command_log = nullptr;
    }
}

// After InstallGt7ScriptDump, before the game reads its scripts: the tour stays on only if every
// load hook went in, or it would run with no scan and no hold. Without the crowd's hook, the courses
// load without their crowd.
// FEAT-SGT-322: writes or removes kPrepareOffFile in the game's /APP_DATA (made if it isn't there).
void SetPrepareOff(bool off) {
    const auto folders = PrepareFolders();
    for (size_t k = 0; k < folders.size(); ++k) {
        std::error_code ec;
        const auto path = PrepareFile(folders[k], kPrepareOffFile);
        if (!off) {
            std::filesystem::remove(path, ec);
            continue;
        }
        if (k == 0) {
            std::filesystem::create_directories(folders[k], ec);
        }
        if (std::filesystem::exists(folders[k], ec)) {
            if (std::FILE* f = _wfopen(path.c_str(), L"wb")) {
                std::fclose(f);
            }
        }
    }
}

// FEAT-SGT-327: writes or removes kPrepareSceneOnFile: whether each app makes the tour's scene.
void SetPrepareSceneFile(const char* file, bool on) {
    const auto folders = PrepareFolders();
    for (size_t k = 0; k < folders.size(); ++k) {
        std::error_code ec;
        const auto path = PrepareFile(folders[k], file);
        if (!on) {
            std::filesystem::remove(path, ec);
            continue;
        }
        if (k == 0) {
            std::filesystem::create_directories(folders[k], ec);
        }
        if (std::filesystem::exists(folders[k], ec)) {
            if (std::FILE* f = _wfopen(path.c_str(), L"wb")) {
                std::fclose(f);
            }
        }
    }
}

// FEAT-SGT-322: the markers, counts and stops of an earlier tour, which a fresh store runs again.
void ForgetPrepareMarkers() {
    for (const auto& folder : PrepareFolders()) {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator{folder, ec}) {
            const auto name = entry.path().filename().wstring();
            if (name.starts_with(L"rygt_prepare") && name != L"rygt_prepare.off") {
                std::filesystem::remove(entry.path(), ec);
            }
        }
    }
    std::fprintf(stderr, "[prepare] FEAT-SGT-322: a fresh shader store: the tour runs from the start\n");
}

// FEAT-SGT-332: the preparation's safety check. A GPU crash in a game the tour runs in (the device
// lost, or a fault in the GPU driver's own code: RytyPrepareGpuCrash) counts; at the third in a
// row the tour stops for good, and every later game says so in its log, for the player who finds
// shaders still compiling in races. A game the tour ran in that ends with its window closed, or the
// tour done, sets the count back to 0; other crashes leave it as it is. The file is the host's alone
// (not "rygt_prepare*": a fresh store doesn't forget it): the count, or "failed".
constexpr const wchar_t* kPrepareSafetyFile = L"rygt_safety.txt";
constexpr u32 kPrepareSafetyCrashes = 3;
std::atomic<bool> g_prepare_armed{false};     // the tour runs in this game
std::atomic<bool> g_prepare_gpu_crashed{false}; // and a GPU crash was counted

// The count of GPU crashes in a row; nullopt once the check has fired.
std::optional<u32> ReadPrepareSafety() {
    for (const auto& folder : PrepareFolders()) {
        if (std::FILE* f = _wfopen((folder / kPrepareSafetyFile).c_str(), L"rb")) {
            char word[16] = {};
            const int read = std::fscanf(f, "%15s", word);
            std::fclose(f);
            if (read == 1 && std::strcmp(word, "failed") == 0) {
                return std::nullopt;
            }
            return read == 1 ? static_cast<u32>(std::strtoul(word, nullptr, 10)) : 0u;
        }
    }
    return 0u;
}

void WritePrepareSafety(const std::string& text) {
    const auto folders = PrepareFolders();
    if (folders.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(folders[0], ec);
    if (std::FILE* f = _wfopen((folders[0] / kPrepareSafetyFile).c_str(), L"wb")) {
        std::fprintf(f, "%s\n", text.c_str());
        std::fclose(f);
    }
}

// At the game's start, before the tour's hooks: false once the safety check has fired.
bool PrepareSafetyAllows() {
    const auto crashes = ReadPrepareSafety();
    if (crashes && *crashes < kPrepareSafetyCrashes) {
        if (*crashes != 0) {
            std::fprintf(stderr, "[prepare] FEAT-SGT-332: the shader preparation had %u GPU crash(es) in a row; "
                                 "at %u it stops for good\n",
                         *crashes, kPrepareSafetyCrashes);
        }
        return true;
    }
    if (crashes) {
        WritePrepareSafety("failed");
    }
    std::fprintf(stderr, "[prepare] FEAT-SGT-332: the shader preparation failed: the safety check fired after %u "
                         "GPU crashes in a row while it ran; it stays off (shaders compile in races). Delete %ls "
                         "in the game's APP_DATA to try it again\n",
                 kPrepareSafetyCrashes, kPrepareSafetyFile);
    return false;
}

// The tour runs in this game (the store allowed it), or no more (done, the window closed): then
// the count goes back to 0, unless this game's GPU crash was counted.
void ArmPrepareSafety(bool armed) {
    if (g_prepare_armed.exchange(armed) == armed || armed || g_prepare_gpu_crashed) {
        return;
    }
    if (const auto crashes = ReadPrepareSafety(); crashes && *crashes != 0) {
        WritePrepareSafety("0");
    }
}

void InstallPrepareTour(u8* base) {
    if (!g_prepare_tour) {
        return;
    }
    g_prepare_tour = false;
    if (!PrepareSafetyAllows()) { // FEAT-SGT-332
        return;
    }
    u8* stub = AllocNear(base);
    if (!stub) {
        std::fprintf(stderr, "[patch] FEAT-SGT-127: no memory near the game's code, no preparation tour\n");
        return;
    }
    g_car_command = reinterpret_cast<CarCommandFn>(base + kGt7CarCommand + kTextRvaShift);
    g_course_command = reinterpret_cast<CourseCommandFn>(base + kGt7LoadCourseHandler + kTextRvaShift);
    const void* car = reinterpret_cast<void*>(&PrepareCarCommand);
    const void* course = reinterpret_cast<void*>(&PrepareCourseCommand);
    // One 16-byte trampoline each, in the same page.
    const bool hooked =
        RedirectCall(base, stub, kGt7LoadLodCarJump, kGt7CarCommand, const_cast<void*>(car),
                     "FEAT-SGT-127 loadLodCar") &&
        RedirectCall(base, stub + 16, kGt7LoadLodCarWithInteriorJump, kGt7CarCommand, const_cast<void*>(car),
                     "FEAT-SGT-127 loadLodCarWithInterior") &&
        RedirectCall(base, stub + 32, kGt7LoadInteriorWithLodCarJump, kGt7CarCommand, const_cast<void*>(car),
                     "FEAT-SGT-127 loadInteriorWithLodCar") &&
        RedirectCall(base, stub + 48, kGt7LoadCourseJump, kGt7LoadCourseHandler, const_cast<void*>(course),
                     "FEAT-SGT-127 loadCourse");
    if (!hooked) {
        std::fprintf(stderr, "[patch] FEAT-SGT-127: the scene's load commands differ, no preparation tour\n");
        return;
    }
    // FEAT-SGT-318: the one run needs the queue's hook; without it, a part per car change.
    if (g_prepare_one_run) {
        g_queue_push = reinterpret_cast<QueuePushFn>(base + kGt7SceneQueuePush + kTextRvaShift);
        if (!RedirectCall(base, stub + 80, kGt7SceneQueueCall, kGt7SceneQueuePush,
                          reinterpret_cast<void*>(&PrepareQueuePush), "FEAT-SGT-318 scene queue")) {
            g_prepare_one_run = false;
            std::fprintf(stderr, "[patch] FEAT-SGT-318: the scene's queue differs, a part per car change\n");
        } else {
            // FEAT-SGT-325: the scene's other command calls, seen too: the same push (a = 2), and
            // the one into the scene's second queue (owner + 0x70, only noted).
            RedirectCall(base, stub + 96, kGt7SceneQueueCallOther, kGt7SceneQueuePush,
                         reinterpret_cast<void*>(&PrepareQueuePush), "FEAT-SGT-325 scene queue (other call)");
            g_queue_push_second = reinterpret_cast<QueuePushFn>(base + kGt7SceneQueuePushSecond + kTextRvaShift);
            RedirectCall(base, stub + 112, kGt7SceneQueueCallSecond, kGt7SceneQueuePushSecond,
                         reinterpret_cast<void*>(&PrepareQueuePushSecond), "FEAT-SGT-325 scene's second queue");
            // FEAT-SGT-326: the tour's loads are told by the command that runs them: all five calls
            // of the runner, or none (then by the loading scene's queue, as before).
            g_exec_command = reinterpret_cast<ExecCommandFn>(base + kGt7SceneExec + kTextRvaShift);
            bool all = true;
            for (const u64 call : kGt7SceneExecCalls) {
                const u8* at = base + call + kTextRvaShift;
                s32 rel = 0;
                std::memcpy(&rel, at + 1, 4);
                all = all && at[0] == 0xe8 && at + 5 + rel == base + kGt7SceneExec + kTextRvaShift;
            }
            if (all) {
                for (size_t i = 0; i < kGt7SceneExecCalls.size(); ++i) {
                    RedirectCall(base, stub + 128 + 16 * i, kGt7SceneExecCalls[i], kGt7SceneExec,
                                 reinterpret_cast<void*>(&PrepareExecCommand), "FEAT-SGT-326 scene command runner");
                }
                g_exec_command_hooked = true;
            } else {
                std::fprintf(stderr, "[patch] FEAT-SGT-326: the scene's command runner differs: the tour's loads "
                                     "are told by their scene's queue\n");
            }
        }
    }
    // FEAT-SGT-385: the showroom's loads; without the hook, no showroom pass.
    if (g_prepare_choices.showroom &&
        !RedirectCall(base, stub + 224, kGt7LoadCarJump, kGt7CarCommand, const_cast<void*>(car),
                      "FEAT-SGT-385 loadCar")) {
        g_prepare_choices.showroom = false;
        std::fprintf(stderr, "[patch] FEAT-SGT-385: no showroom pass\n");
    }
    if (g_prepare_choices.crowds &&
        !RedirectCall(base, stub + 64, kGt7LoadCourseWithCrowdJump, kGt7LoadCourseHandler, const_cast<void*>(course),
                      "FEAT-SGT-129 loadCourseWithCrowd")) {
        g_prepare_choices.crowds = false;
        std::fprintf(stderr, "[patch] FEAT-SGT-129: the courses load without their crowd\n");
    }
    // A part the last game left open (closed or crashed in it) runs again.
    for (const auto& folder : PrepareFolders()) {
        std::error_code ec;
        if (std::filesystem::exists(folder / L"rygt_prepare.running", ec)) {
            std::filesystem::remove(folder / L"rygt_prepare.running", ec);
            if (const auto newest = NewestPrepareMarker()) {
                std::filesystem::remove(newest->path, ec);
                std::fprintf(stderr, "[patch] FEAT-SGT-127: part %zu (%s) did not finish last time, it runs "
                             "again\n", newest->part + 1, PrepareParts()[newest->part].name);
            }
        }
    }
    g_prepare.reward_done = RewardMarkerWritten(); // a reward screen of an earlier game: not acted on
    // FEAT-SGT-322: off until the shader store has decided; then on, or left off. A fresh store
    // starts the tour over: the markers of an earlier store's tour go.
    SetPrepareOff(true);
    SetPrepareSceneOn(false); // FEAT-SGT-327: until the store decides
    SetPrepareSceneFile(kPrepareSceneStuckFile, false); // FIX-SGT-406: an earlier game's
    SetPrepareSceneFile(kPrepareSceneBusyFile, false); // FEAT-SGT-333: an earlier game's
    for (const auto& folder : PrepareFolders()) {
        std::error_code ec; // and no scene of an earlier game's is live
        std::filesystem::remove(PrepareFile(folder, kPrepareSceneLiveFile), ec);
    }
    Vulkan::ShaderCapture::OnTourDecided([](bool allowed, bool fresh) {
        std::scoped_lock lock{g_prepare.mutex};
        // FEAT-SGT-324: a pending store's tour runs again, the steps it didn't pass (PlanSteps),
        // whatever markers an earlier run left.
        if (fresh || (allowed && PrepareAuto())) {
            ForgetPrepareMarkers();
            g_prepare.reward_done.reset();
        }
        SetPrepareOff(!allowed);
        SetPrepareSceneOn(allowed);
        ArmPrepareSafety(allowed); // FEAT-SGT-332
    });
    g_prepare_tour = true;
    std::thread(PrepareWatch).detach();
}

// GAME-002: GT7 can raise the race flag (RytyGtsInRace, FIX-110) as GT Sport does, so that both
// games run the same race code instead of GT7 staying in the menus' code for ever. GT Sport raises
// it when the game loads a race_* project script (GTS-003). GT7's races are script applications too
// (gt7/menu/app/race_single, race_grand_prix, race_replay...), but it loads its whole script package
// at boot, so a load hook cannot tell which one runs. The flag comes from the game's own state
// instead: the Organizer's per-frame "org_race" module (GTFramework::Organizer::Impl::initialize's
// $_7, eboot 0x1e9a5d0 in version 1.71; GT Sport has the same module) does its work only when its
// gate is open: G = [[Impl+0x2558]+0x18], G+0x74 set and G+0x77 clear. Read on a PS4 Pro at 80 Hz
// (2026-11-14), the gate opens at the entry of an event and stays open for the whole session
// (pre-race screen, race, replay), and is closed at the menus. The module's entry is hooked: the
// gate is read on the game's own thread, each frame it runs. Whether the module runs at the menus
// was not observed, so the flag also falls when the module has not run for fifteen seconds (one
// second fell during the stalls of a race's loading and countdown, five during a long track load). Another version of the game
// (other bytes at the entry) keeps today's behaviour, with one line.
//
// Only g_in_race is raised: g_race_session and g_project_hooks stay GT Sport's (the first drives
// writes at GT Sport addresses, the second would make GT7's menus wait for their pipelines, see
// FIX-GT7-140). In GT7's usual configuration (keep going, native renderer) the one thing the flag
// changes is Rasterizer::SelectsPipelinesAhead(), which shadgt7 always had on: about 31 ms a
// frame becomes 22 on a hand-played Dragon Trail race (RTX 4070 only; shadgt7 itself: 17.5).
//
// On by default, SHADGT_GT7_RACE_SIGNAL=0 turns it off. At 2,500-3,000 draws a frame (no compile
// frames, same race, RTX 4070 only): 29.6 ms a frame without, 23.0 with, 22.5 with GAME-003 too.
// The two defects that kept it off were not its own: the title screen's device loss was
// FIX-GT7-187 (FillImage), and the scenery flicker showed without the signal too and went with
// GT7's GPU occlusion culling (GAME-003).
// FEAT-GT7-316: update 1.73 (eboot 0x1cb66c0) keeps the race's context P as it is; the module's
// Impl holds R and the pause manager a little further on.
struct Gt7RaceSite {
    u64 org_race;
    u32 holder; ///< Impl+holder: R
    u32 pause;  ///< Impl+pause: GTFramework::PauseManager
};
constexpr Gt7RaceSite kGt7RaceSites[] = {
    {0x1e9a5d0, 0x2558, 0x33620}, // 1.71
    {0x1cb66c0, 0x2560, 0x33b18}, // 1.73
};
const Gt7RaceSite* g_gt7_race_site = &kGt7RaceSites[0];
constexpr u8 kGt7OrgRaceStart[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                   0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18};
using OrgRaceFn = void(PS4_SYSV_ABI*)(void*);
OrgRaceFn g_gt7_org_race = nullptr;
std::atomic<bool> g_gt7_race_hook_installed{false};
std::atomic<u64> g_gt7_org_race_ms{0};
std::atomic<u64> g_gt7_org_race_calls{0}; // FEAT-GT7-300
std::atomic<bool> g_gt7_race_on_track{false}; // FEAT-GT7-300: GAME-006's race, pauses included
std::atomic<bool> g_gt7_race_before_start{false}; // FIX-GT7-339

// GAME-006: the race runs, from its start countdown (3-2-1, or a rolling start's start) to its
// finish: the time the player drives. Both games keep it in the race's context P (the race
// object R's [R+0x18]), which their Organizer's per-frame module org_race reads: a byte set when
// the start is requested and the countdown begins (GT Sport P+0xae, GT7 P+0xb8: onStartRequest,
// GT Sport 0x1409c8510 / GT7 0x141f43620 in Ghidra), a byte set when the start time is reached
// (GT Sport P+0x69, which its endSession logs as "in Race" against "Immediate"; GT7 P+0x75), both
// cleared by the race's finish block. Read from the code (Ghidra, GT7 1.71 and GT Sport 1.69) and
// seen in play (11-16, both games, SHADGT_RACE_TRACE=1): the pre-race screen runs a session of
// race type 3 (DEMO), left out; the race starts at its countdown; the pause menu (offline) stops
// it and Continue resumes it; Retry ends the session and the next countdown starts it again; the
// finish (results board) ends it. GT Sport's replays and results never request a start, so they
// are never "running" (only the countdown-to-finish time is). The renderer's play state follows
// it (PERF-GTS-494); SHADGT_RACE_START_SIGNAL=0 leaves the play state to the frame-time measure.
std::atomic<bool> g_race_running{false};
std::atomic<bool> g_gt7_race_paused{false}; // FIX-GT7-281: offline pause with the race HUD.
/// FEAT-GT7-317: an offline race from its countdown to its finish, its pause menu included.
std::atomic<bool> g_gt7_offline_race{false};
std::atomic<bool> g_gt7_replay_ready{false}; // FIX-GT7-292: loaded replay outside a live start.
std::atomic<bool> g_race_signal{false}; ///< GAME-006: a hook reads the start bytes
/// FIX-SGT-241: for how many of the race module's frames in a row the race has been running.
std::atomic<u32> g_race_running_frames{0};
std::atomic<u64> g_race_signal_ms{0};
// FIX-GTS-531: a GT Sport replay plays (see GtsOrgRaceHook), and for how many of the race module's
// frames in a row its time has been running.
std::atomic<bool> g_replay_playing{false};
GtsReplayPlay::Counter g_replay_frames; ///< the hook's thread only

// FIX-GTS-531: SHADGT_REPLAY_PLAY=0 leaves a playing replay out of play, as before.
bool ReplayPlayOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_REPLAY_PLAY");
        return !(env && env[0] == '0');
    }();
    return on;
}

bool RaceStartSignalOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RACE_START_SIGNAL");
        return !(env && env[0] == '0');
    }();
    return on;
}

// GAME-006: a hook that reads the race's state is in, from its install (before the race module
// first runs: GT Sport's race flag rises with the race project, before org_race's first call, and
// the renderer must already know that the race is not running yet). The flag falls when the
// module stops running for fifteen seconds (the menus).
void StartRaceSignal() {
    if (g_race_signal.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    std::thread([] {
        for (;;) {
            Sleep(250);
            const u64 last = g_race_signal_ms.load(std::memory_order_relaxed);
            if (last != 0 && GetTickCount64() - last > 5000 &&
                g_race_running.exchange(false, std::memory_order_relaxed)) {
                std::fprintf(stderr, "[patch] GAME-006: the race module has not run for five "
                                     "seconds: race not running\n");
            }
            if (last != 0 && GetTickCount64() - last > 5000) {
                g_gt7_race_paused.store(false, std::memory_order_relaxed);
                g_gt7_replay_ready.store(false, std::memory_order_relaxed);
                g_replay_playing.store(false, std::memory_order_relaxed); // FIX-GTS-531
            }
        }
    }).detach();
}

void NoteRaceRunning(bool running, const char* game) {
    g_race_signal_ms.store(GetTickCount64(), std::memory_order_relaxed);
    const bool was = g_race_running.exchange(running, std::memory_order_relaxed);
    // FIX-SGT-241: counted in the module's own frames, so the count means the same at any frame
    // rate. Only this thread writes it.
    const u32 frames = g_race_running_frames.load(std::memory_order_relaxed);
    g_race_running_frames.store(!running ? 0u : !was ? 1u : std::min<u32>(frames + 1, 1u << 20),
                                std::memory_order_relaxed);
    if (was == running) {
        return;
    }
    SYSTEMTIME now;
    GetLocalTime(&now);
    std::fprintf(stderr, "[patch] GAME-006 %02d:%02d:%02d.%03d %s race %s\n", now.wHour,
                 now.wMinute, now.wSecond, now.wMilliseconds, game,
                 running ? "starts (countdown or start)" : "not running (pre-race, finish, menus)");
}

// GAME-006: a pointer the game keeps, used only once its memory is known readable (checked again
// only when the pointer changes, so a frame costs nothing).
struct ReadCheck {
    const u8* ptr = nullptr;
    bool ok = false;
};
const u8* Readable(const u8* p, size_t size, ReadCheck& check) {
    if (!p) return nullptr;
    if (p != check.ptr) {
        check.ptr = p;
        check.ok = ReadableRange(p, size);
    }
    return check.ok ? p : nullptr;
}

// GAME-006: the race's state as the hook reads it, written to stderr when any field changes (at
// most 400 lines, SHADGT_RACE_TRACE=1): what tells the pre-race screen, the race, the pause and a
// retry apart.
struct RaceTrace {
    int gate = -1, requested = -1, started = -1, phase = -1, type = -1, number = -1;
    int paused = -1, grid_wait = -1, demo = -1;
    int frozen = -1; ///< FIX-GTS-531 (GT Sport): the race's time stands still
    int ready = -1;  ///< PERF-GT7-260 (GT7): the session's scene can be shown
    bool operator==(const RaceTrace&) const = default;
};
// SHADGT_RACE_TRACE=1: the trace below (off by default).
bool RaceTraceOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RACE_TRACE");
        return env && env[0] == '1';
    }();
    return on;
}

void NoteRaceTrace(const char* game, const RaceTrace& t, bool running) {
    if (!RaceTraceOn()) return;
    static RaceTrace last;
    static std::atomic<u32> lines{};
    if (t == last || lines.load(std::memory_order_relaxed) >= 400) return;
    last = t;
    lines.fetch_add(1, std::memory_order_relaxed);
    SYSTEMTIME now;
    GetLocalTime(&now);
    std::fprintf(stderr,
                 "[patch] GAME-006 trace %02d:%02d:%02d.%03d %s: gate %d requested %d started %d "
                 "phase %d type %d race %d paused %d grid wait %d demo %d frozen %d ready %d -> %s\n",
                 now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, game, t.gate, t.requested,
                 t.started, t.phase, t.type, t.number, t.paused, t.grid_wait, t.demo, t.frozen,
                 t.ready, running ? "running" : "not running");
}

// PERF-GT7-260: a GT7 session waits for its scene. The race's context P keeps a byte the game
// sets when the scene can be shown (P+0xca; its race code logs "render ready ON" as it sets it,
// PS4 address 0x1ee71c0, GT7 1.71), and the session's phase (P+0x118) is 0 from the session's
// start until the frame after that. Read by GT7's race module hook, each frame it runs.
std::atomic<bool> g_gt7_render_wait{false};
std::atomic<u64> g_gt7_render_wait_since_ms{0};
std::atomic<u32> g_gt7_shape_pump_rounds{0};

void NoteGt7RenderWait(bool waiting) {
    if (g_gt7_render_wait.load(std::memory_order_relaxed) == waiting) {
        return;
    }
    const u64 tick = GetTickCount64();
    const u64 since = g_gt7_render_wait_since_ms.exchange(tick, std::memory_order_relaxed);
    g_gt7_render_wait.store(waiting, std::memory_order_relaxed);
    SYSTEMTIME now;
    GetLocalTime(&now);
    if (waiting) {
        g_gt7_shape_pump_rounds.store(0, std::memory_order_relaxed);
        std::fprintf(stderr, "[patch] PERF-GT7-260 %02d:%02d:%02d.%03d GT7's session waits for "
                             "its scene\n", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    } else {
        std::fprintf(stderr, "[patch] PERF-GT7-260 %02d:%02d:%02d.%03d GT7's scene is ready after "
                             "%llu ms, %u extra loader rounds\n", now.wHour, now.wMinute,
                     now.wSecond, now.wMilliseconds, static_cast<unsigned long long>(tick - since),
                     g_gt7_shape_pump_rounds.load(std::memory_order_relaxed));
    }
}

bool Gt7RenderWaitNow() {
    if (!g_gt7_render_wait.load(std::memory_order_relaxed)) {
        return false;
    }
    const u64 now = GetTickCount64();
    return Native::RenderWaitNow(true, now - g_gt7_org_race_ms.load(std::memory_order_relaxed),
                                 now - g_gt7_render_wait_since_ms.load(std::memory_order_relaxed));
}

// PERF-GT7-260 (gt7_shape_pump.h): the course update's one call of the shape loaders' pump
// (shape_streaming::ShapeStreamingWork, GT7 1.71, PS4 addresses: the update is 0x26980c0, its
// call of the pump at 0x269874e, the pump 0x2698fb0). The work W keeps its four loaders' active
// flags at W+0x170..0x173, their pointers at W+0x178 + 0x18 * n, and the count of requests not
// started yet at W+0xd8; a loader L keeps its file stream at L+0x48, which a read in flight takes
// away and its last step, on a worker thread, gives back, and a busy flag at L+0x28 from the
// read's start until the pump has finished it. The pump starts one chunk on each loader
// that has its stream. The update holds the work's own lock around the call and the workers take
// another one, so running the pump again here is what the next frame's update would do.
constexpr Gt7Place kGt7ShapePumpCall{0x269874e, 0x23f16ce};
constexpr Gt7Place kGt7ShapePump{0x2698fb0, 0x23f1f30};
using ShapePumpFn = void(PS4_SYSV_ABI*)(void*);
ShapePumpFn g_gt7_shape_pump = nullptr;
u32 g_gt7_shape_pump_budget_ms = 0;

// What the pump would find: a loader it can serve (active, with its stream), and a loader whose
// read is not finished (its busy flag at L+0x28, which the pump clears once the read is done).
struct Gt7ShapeLoaders {
    bool has_stream = false;
    bool in_flight = false;
};
Gt7ShapeLoaders ReadGt7ShapeLoaders(const u8* work) {
    Gt7ShapeLoaders loaders;
    for (u32 n = 0; n < 4; ++n) {
        const u8* const loader = *reinterpret_cast<u8* const*>(work + 0x178 + 0x18 * n);
        if (work[0x170 + n] == 0 || !loader) {
            continue;
        }
        loaders.has_stream |= *reinterpret_cast<const u64*>(loader + 0x48) != 0;
        loaders.in_flight |= loader[0x28] != 0;
    }
    return loaders;
}

void PS4_SYSV_ABI Gt7ShapePumpHook(void* self) {
    g_gt7_shape_pump(self);
    if (!Gt7RenderWaitNow()) {
        return;
    }
    const u8* const work = static_cast<const u8*>(self);
    const auto begin = std::chrono::steady_clock::now();
    u32 rounds = 0;
    for (;;) {
        u32 active = 0, pending = 0;
        std::memcpy(&active, work + 0x170, sizeof(active));
        std::memcpy(&pending, work + 0xd8, sizeof(pending));
        const Gt7ShapeLoaders loaders = ReadGt7ShapeLoaders(work);
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - begin);
        if (!Native::ShapePumpAgain(active, pending, loaders.in_flight,
                                    static_cast<u64>(elapsed.count()), g_gt7_shape_pump_budget_ms)) {
            break;
        }
        // The workers finish the reads: this thread only waits for a loader to come free.
        SwitchToThread();
        if (ReadGt7ShapeLoaders(work).has_stream) {
            g_gt7_shape_pump(self);
            ++rounds;
        }
    }
    if (rounds != 0) {
        g_gt7_shape_pump_rounds.fetch_add(rounds, std::memory_order_relaxed);
    }
}

void InstallGt7ShapePump(u8* base) {
    if (!Common::IsGt7()) {
        return;
    }
    g_gt7_shape_pump_budget_ms = Native::ShapePumpBudgetMs(std::getenv("SHADGT_GT7_SHAPE_PUMP_MS"));
    if (g_gt7_shape_pump_budget_ms == 0) {
        std::fprintf(stderr, "[patch] PERF-GT7-260: off (SHADGT_GT7_SHAPE_PUMP_MS=0)\n");
        return;
    }
    if (!g_gt7_race_hook_installed.load(std::memory_order_relaxed) || !RaceStartSignalOn()) {
        std::fprintf(stderr, "[patch] PERF-GT7-260: not applied, it needs GT7's race module hook "
                             "(GAME-002 and GAME-006)\n");
        return;
    }
    u8* const stub = AllocNear(base);
    if (!stub) {
        std::fprintf(stderr, "[patch] PERF-GT7-260: no memory near the game's code for the hook\n");
        return;
    }
    g_gt7_shape_pump = reinterpret_cast<ShapePumpFn>(base + kGt7ShapePump + kTextRvaShift);
    RedirectCall(base, stub, kGt7ShapePumpCall, kGt7ShapePump,
                 reinterpret_cast<void*>(&Gt7ShapePumpHook), "PERF-GT7-260 (shape loaders' pump)");
}

std::atomic<bool> g_gt7_race_session_entered{false}; // FIX-GT7-274
// FEAT-SGT-387: GT7's idle demo (the race it plays by itself after a while at the menus) runs its
// race in the menu's own app: the race flag rises with no race's app started (seen 2026-12-07: no
// kPrepareSceneRaceAppFile written, no app's mark at all). Every race the player starts goes through
// a race's app first (kRaceProjects), whose script writes kPrepareSceneRaceAppFile at its start. So a
// flag that rises with that file no newer than at the last menu's app or the last race's end is the
// demo: the tour goes on through it (its scene keeps its cars and courses, the capture scans).
// g_idle_demo is with the tour's race state (TourInRace).
std::atomic<s64> g_race_app_seen{std::numeric_limits<s64>::min()}; // the file's time then

s64 RaceAppWritten() {
    s64 newest = std::numeric_limits<s64>::min();
    for (const auto& folder : PrepareFolders()) {
        std::error_code ec;
        const auto written = std::filesystem::last_write_time(PrepareFile(folder, kPrepareSceneRaceAppFile), ec);
        if (!ec) newest = std::max<s64>(newest, written.time_since_epoch().count());
    }
    return newest;
}

// A menu's app started, or a race ended: a race's app written before now doesn't make the next
// rise a race.
void NoteRaceAppSeen() {
    g_race_app_seen.store(RaceAppWritten(), std::memory_order_relaxed);
}

void NoteGt7Race(bool race, const char* why) {
    if (!race) {
        g_gt7_race_session_entered.store(false, std::memory_order_release);
    }
    if (g_in_race.exchange(race) == race) {
        return;
    }
    Vulkan::RacePreload::Race(race); // PERF-GT7-810
    if (race) {
        const bool demo = !g_tour_race_app.load(std::memory_order_relaxed) &&
                          RaceAppWritten() <= g_race_app_seen.load(std::memory_order_relaxed);
        g_idle_demo.store(demo, std::memory_order_relaxed);
        if (demo) {
            std::fprintf(stderr, "[patch] FEAT-SGT-387: no race's app started since the menus: the "
                                 "idle demo (the tour goes on)\n");
        }
    } else {
        g_idle_demo.store(false, std::memory_order_relaxed);
        NoteRaceAppSeen();
    }
    SYSTEMTIME now;
    GetLocalTime(&now);
    std::fprintf(stderr, "[patch] GAME-002 %02d:%02d:%02d.%03d GT7 %s (%s)\n", now.wHour,
                 now.wMinute, now.wSecond, now.wMilliseconds,
                 race ? "in a race: the race code runs" : "at the menus", why);
}

void PS4_SYSV_ABI Gt7OrgRaceHook(void* self) {
    // As the module reads it: Impl = [self+8], G = [[Impl+0x2558]+0x18].
    const u8* const impl = *reinterpret_cast<u8* const*>(static_cast<u8*>(self) + 8);
    const u8* const holder = *reinterpret_cast<u8* const*>(impl + g_gt7_race_site->holder);
    const u8* const gate = *reinterpret_cast<u8* const*>(holder + 0x18);
    const bool open = gate[0x74] != 0 && gate[0x77] == 0;
    g_gt7_org_race_ms.store(GetTickCount64(), std::memory_order_relaxed);
    g_gt7_org_race_calls.fetch_add(1, std::memory_order_relaxed);
    NoteGt7Race(open, open ? "org_race's gate is open" : "org_race's gate is closed");
    Gt7Mirror::RaceFrame();
    // GAME-006: G is the race's context P; +0xb8 the start requested (countdown), +0x75 started,
    // +0x118 the session phase (0 open, 1 start requested, 2 finished, 3 none), +0x11c the race
    // number. The race's parameter ([[R+0x30]], R = holder): race type at +0 (3 = DEMO, the
    // pre-race screen's session), grid wait at +0x40. The pause menu:
    // GTFramework::PauseManager [Impl+0x33620], paused at +0x18; offline only ([R+0x5a0] null,
    // online the menu does not stop the race). Read in the code (Ghidra), seen in play.
    if (RaceStartSignalOn()) {
        static ReadCheck holder_check, param_holder_check, param_check, pause_check;
        RaceTrace t;
        t.gate = open;
        t.requested = gate[0xb8];
        t.started = gate[0x75];
        t.phase = gate[0x118];
        t.number = int(*reinterpret_cast<const u32*>(gate + 0x11c));
        t.ready = gate[0xca];
        bool online = false;
        if (const u8* r = Readable(holder, 0x5a8, holder_check)) {
            online = *reinterpret_cast<const u64*>(r + 0x5a0) != 0;
            if (const u8* ph = Readable(*reinterpret_cast<u8* const*>(r + 0x30), 8,
                                        param_holder_check)) {
                if (const u8* param = Readable(*reinterpret_cast<u8* const*>(ph), 0x44, param_check)) {
                    t.type = *reinterpret_cast<const s32*>(param);
                    t.grid_wait = *reinterpret_cast<const s32*>(param + 0x40);
                }
            }
        }
        // The field alone is checked: Impl spans more than one memory region (a check over
        // Impl..Impl+0x33628 failed in play and the pause was never read).
        static ReadCheck impl_check;
        if (const u8* field = Readable(impl + g_gt7_race_site->pause, 8, impl_check)) {
            if (const u8* pm = Readable(*reinterpret_cast<u8* const*>(field), 0x28, pause_check)) {
                t.paused = pm[0x18];
            }
        }
        const bool paused = t.paused > 0 && !online;
        const bool running = open && (t.requested != 0 || t.started != 0) && t.type != 3 && !paused;
        g_gt7_race_on_track.store(open && (t.requested != 0 || t.started != 0) && t.type != 3,
                                  std::memory_order_relaxed);
        // FIX-GT7-339: phase 2 is a finished race, whose other cars may still be on their last lap.
        g_gt7_race_before_start.store(!t.requested && !t.started && t.phase != 2, std::memory_order_relaxed);
        g_gt7_race_paused.store(open && paused && t.type != 3 && (t.requested || t.started),
                                std::memory_order_relaxed);
        g_gt7_offline_race.store(open && (t.requested || t.started) && t.type != 3 && !online,
                                  std::memory_order_relaxed);
        // FIX-GT7-292: the automatic result replay and the player both reach
        // phase 3 with a loaded scene. The latter can retain the demo race type.
        g_gt7_replay_ready.store(open && t.phase == 3 && t.ready == 1 && !t.requested && !t.started,
                                 std::memory_order_relaxed);
        NoteRaceTrace("GT7", t, running);
        NoteRaceRunning(running, "GT7");
        if (open && (t.phase != 3 || t.ready != 0)) {
            g_gt7_race_session_entered.store(true, std::memory_order_release); // FIX-GT7-274
        }
        NoteGt7RenderWait(open && t.phase == 0 && t.ready == 0); // PERF-GT7-260
    }
    g_gt7_org_race(self);
}

void InstallGt7RaceSignal(u8* base) {
    constexpr size_t kMoved = sizeof(kGt7OrgRaceStart);
    u8* entry = nullptr;
    for (const Gt7RaceSite& site : kGt7RaceSites) {
        // The prologue is a common one: the load of R (mov rax, [r14 + holder]) is checked too.
        u8* const at = base + site.org_race + kTextRvaShift;
        u8 load[7] = {0x49, 0x8b, 0x86};
        std::memcpy(load + 3, &site.holder, 4);
        const size_t load_at = site.org_race == kGt7RaceSites[0].org_race ? 0x6b : 0x6c;
        if (ReadableRange(at, load_at + sizeof(load)) &&
            std::memcmp(at, kGt7OrgRaceStart, kMoved) == 0 &&
            std::memcmp(at + load_at, load, sizeof(load)) == 0) {
            entry = at;
            g_gt7_race_site = &site;
            break;
        }
    }
    const bool gt7_entry = entry != nullptr;
    const char* env = std::getenv("SHADGT_GT7_RACE_SIGNAL");
    if (env && env[0] == '0') {
        if (gt7_entry) {
            std::fprintf(stderr, "[patch] GAME-002: off (SHADGT_GT7_RACE_SIGNAL=0), GT7 never "
                                 "raises the race flag\n");
        }
        return;
    }
    if (!gt7_entry) {
        // GT Sport (silent), or a GT7 version this address is not for.
        char name[MAX_PATH]{};
        GetModuleFileNameA(nullptr, name, sizeof(name));
        if (std::string_view{name}.ends_with("GT7.exe") || std::string_view{name}.ends_with("Gran Turismo 7.exe")) { // FEAT-RT-082
            std::fprintf(stderr, "[patch] GAME-002: org_race is not where 1.71 or 1.73 has it, GT7 "
                                 "never raises the race flag\n");
        }
        return;
    }
    u8* const stubs = AllocNear(base);
    if (!stubs) {
        std::fprintf(stderr, "[patch] GAME-002: no memory near the game's code for the hook\n");
        return;
    }
    // The entry's first instructions move to a trampoline; they don't depend on where they run.
    const u8 jump[6] = {0xff, 0x25, 0, 0, 0, 0}; // jmp qword ptr [rip]
    std::memcpy(stubs, entry, kMoved);
    std::memcpy(stubs + kMoved, jump, 6);
    const u8* const resume = entry + kMoved;
    std::memcpy(stubs + kMoved + 6, &resume, 8);
    FlushInstructionCache(GetCurrentProcess(), stubs, kMoved + 14);
    g_gt7_org_race = reinterpret_cast<OrgRaceFn>(stubs);
    DWORD old_protect = 0;
    if (!VirtualProtect(entry, kMoved, PAGE_EXECUTE_READWRITE, &old_protect)) {
        return;
    }
    const void* const hook = reinterpret_cast<void*>(&Gt7OrgRaceHook);
    std::memcpy(entry, jump, 6);
    std::memcpy(entry + 6, &hook, 8);
    std::memset(entry + 14, 0x90, kMoved - 14);
    DWORD ignored = 0;
    VirtualProtect(entry, kMoved, old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), entry, kMoved);
    g_gt7_race_hook_installed.store(true, std::memory_order_relaxed);
    NoteRaceAppSeen(); // FEAT-SGT-387: a race's app from an earlier game makes no race
    // The flag falls when the module stops running.
    std::thread([] {
        for (;;) {
            Sleep(250);
            const u64 last = g_gt7_org_race_ms.load(std::memory_order_relaxed);
            // FEAT-SGT-337: 15 s, not 5: a long track load stopped the module for over five seconds
            // (2026-12-05), the flag fell mid-load, and the tour came back in the race's load.
            // Back at the menus the gate closes first (the usual way the flag falls).
            if (last != 0 && GetTickCount64() - last > 15000) {
                NoteGt7Race(false, "org_race has not run for fifteen seconds");
            }
        }
    }).detach();
    std::fprintf(stderr, "[patch] GAME-002 GT7 race signal applied (org_race's gate)\n");
    if (RaceStartSignalOn()) StartRaceSignal(); // GAME-006
}

#include "ryty_gpu/race_rate_frames.inl" // FEAT-GT7-317, FEAT-GTS-536
#include "ryty_gpu/gt7_race_rate.inl"

// FIX-GTS-531: a GT Sport replay never requests a start, so GAME-006 never counted it as running
// and the renderer kept it out of play (FIX-GTS-516): each draw waited for its new pipeline
// without a deadline. Once a replay's cars move it asks for some 2,000 pipelines at once, made
// from the driver's cache files or built when the caches lack them (a first replay, a new car or
// circuit, a new driver), and each was waited for one draw at a time: the replay stopped for
// 8-17 s at 0-20 fps under Proton (Tokyo Expressway, 20 cars, 12-04). A replay plays in the
// race's own session (P+0x68 open, phase 3: no live session; not the pre-race screen's race
// type 3) with no start requested or made, while the race's clock runs: Impl+0x7438, set each
// frame by the race's update when no view's time scale is above 0 or the replay is paused
// (0x140648a1e, GT Sport 1.69), is 1 through the replay's loading and its opening shots (some
// 15 s drawn before the start, which waited for a few one-off pictures only: 51 ms in 13 s),
// 0 once the clock runs (seen in play, 12-04). The rule and its count are in gts_replay_play.h.
void NoteReplayPlaying(const RaceTrace& t) {
    const bool time_runs =
        ReplayPlayOn() && GtsReplayPlay::TimeRuns({.gate = t.gate,
                                                   .requested = t.requested,
                                                   .started = t.started,
                                                   .phase = t.phase,
                                                   .type = t.type,
                                                   .paused = t.paused,
                                                   .frozen = t.frozen});
    const bool playing = g_replay_frames.Note(time_runs);
    if (g_replay_playing.exchange(playing, std::memory_order_relaxed) == playing) {
        return;
    }
    SYSTEMTIME now;
    GetLocalTime(&now);
    std::fprintf(stderr, "[patch] FIX-GTS-531 %02d:%02d:%02d.%03d GT Sport replay %s\n", now.wHour,
                 now.wMinute, now.wSecond, now.wMilliseconds,
                 playing ? "plays: in play" : "stopped or loading");
}

// GAME-006 (GT Sport): org_race's std::function body is a lambda that loads Impl = [self+8] and
// jumps to the module (0x14060f510: mov rdi, [rdi+8]; jmp 0x1406486a0 in Ghidra). Its first five
// bytes become a jump to a stub that jumps to GtsOrgRaceHook, which reads R = [Impl+0x25b0],
// P = [R+0x18] as the module does and calls the module itself. Applied only where every byte
// checked is GT Sport's.
constexpr u64 kGtsOrgRaceLambda = 0x5ff510;
constexpr u64 kGtsOrgRaceBody = 0x6386a0;
constexpr u8 kGtsOrgRaceLambdaBytes[] = {0x48, 0x8b, 0x7f, 0x08, 0xe9, 0x87, 0x91, 0x03, 0x00};
constexpr u8 kGtsOrgRaceBodyStart[] = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89,
                                       0xfb, 0x48, 0x8d, 0x0d, 0x10, 0x14, 0x44, 0x00};
using GtsOrgRaceBodyFn = u64(PS4_SYSV_ABI*)(void*);
GtsOrgRaceBodyFn g_gts_org_race_body = nullptr;
bool g_gts_race_hook_installed = false;
// FEAT-GTS-536: the module's frames, and whether an offline race is on the track, from its countdown to its finish, its
// pause menu included.
std::atomic<u64> g_gts_org_race_calls{0};
std::atomic<bool> g_gts_offline_race{false};

u64 PS4_SYSV_ABI GtsOrgRaceHook(void* self) {
    u8* const impl = *reinterpret_cast<u8* const*>(static_cast<u8*>(self) + 8);
    const u8* const race = impl ? *reinterpret_cast<u8* const*>(impl + 0x25b0) : nullptr;
    const u8* const context = race ? *reinterpret_cast<u8* const*>(race + 0x18) : nullptr;
    // As the module's gate: in a session (P+0x68) and not ended (P+0x6b). P+0xae start requested,
    // P+0x69 started, P+0x108 phase, P+0x10c race number; the race's parameter [P]: race type
    // at +4 (3 = DEMO, the pre-race screen's session), grid wait in bits 1-7 of +0x20; P+0x7eb
    // the race's pause (the pause menu, offline only); Impl+0x82e50 the script's demo mode (for
    // the trace). Read in the code (Ghidra), seen in play.
    static ReadCheck context_check, param_check;
    RaceTrace t;
    bool running = false, offline = false;
    if (const u8* p = Readable(context, 0x7f0, context_check)) {
        t.gate = p[0x68] != 0 && p[0x6b] == 0;
        t.requested = p[0xae];
        t.started = p[0x69];
        t.phase = int(*reinterpret_cast<const u32*>(p + 0x108));
        t.number = int(*reinterpret_cast<const u32*>(p + 0x10c));
        t.paused = p[0x7eb];
        if (const u8* param = Readable(*reinterpret_cast<u8* const*>(p), 0x24, param_check)) {
            t.type = param[4];
            t.grid_wait = (param[0x20] >> 1) & 0x7f;
        }
        if (RaceTraceOn()) t.demo = impl[0x82e50]; // the script's demo mode, for the trace only
        running = t.gate && (t.requested != 0 || t.started != 0) && t.type != 3 && t.paused == 0;
        static ReadCheck frozen_check;
        if (const u8* f = Readable(impl + 0x7438, 1, frozen_check)) t.frozen = f[0];
        // FEAT-GTS-536: R+0x730 the online race, null offline. With Impl+0x8d530 set the race takes as many steps
        // as the time asks for, in a loop of its own (0x6311d0 in the eboot).
        static ReadCheck online_check, steps_check;
        const u8* const online = Readable(race + 0x730, 8, online_check);
        const u8* const own_steps = Readable(impl + 0x8d530, 8, steps_check);
        offline = t.gate && (t.requested != 0 || t.started != 0) && t.type != 3 && online && own_steps &&
                  *reinterpret_cast<const u64*>(online) == 0 && *reinterpret_cast<const u64*>(own_steps) == 0;
    }
    g_gts_offline_race.store(offline, std::memory_order_relaxed);
    g_gts_org_race_calls.fetch_add(1, std::memory_order_relaxed);
    NoteRaceTrace("GT Sport", t, running);
    NoteRaceRunning(running, "GT Sport");
    NoteReplayPlaying(t);
    return g_gts_org_race_body(impl);
}

void InstallGtsRaceStartSignal(u8* base) {
    u8* const lambda = base + kGtsOrgRaceLambda + kTextRvaShift;
    u8* const body = base + kGtsOrgRaceBody + kTextRvaShift;
    if (!ReadableRange(lambda, sizeof(kGtsOrgRaceLambdaBytes)) ||
        std::memcmp(lambda, kGtsOrgRaceLambdaBytes, sizeof(kGtsOrgRaceLambdaBytes)) != 0 ||
        !ReadableRange(body, sizeof(kGtsOrgRaceBodyStart)) ||
        std::memcmp(body, kGtsOrgRaceBodyStart, sizeof(kGtsOrgRaceBodyStart)) != 0) {
        return; // GT7 (its own hook reads the bytes), or another GT Sport version
    }
    if (!RaceStartSignalOn()) {
        std::fprintf(stderr, "[patch] GAME-006: off (SHADGT_RACE_START_SIGNAL=0)\n");
        return;
    }
    u8* const stub = AllocNear(base);
    if (!stub) {
        std::fprintf(stderr, "[patch] GAME-006: no memory near the game's code for the hook\n");
        return;
    }
    g_gts_org_race_body = reinterpret_cast<GtsOrgRaceBodyFn>(body);
    const u8 jump[6] = {0xff, 0x25, 0, 0, 0, 0}; // jmp qword ptr [rip]
    const void* const hook = reinterpret_cast<void*>(&GtsOrgRaceHook);
    std::memcpy(stub, jump, 6);
    std::memcpy(stub + 6, &hook, 8);
    FlushInstructionCache(GetCurrentProcess(), stub, 14);
    const s64 rel = s64(stub) - s64(lambda + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        std::fprintf(stderr, "[patch] GAME-006: the hook's stub is out of reach\n");
        return;
    }
    DWORD old_protect = 0;
    if (!VirtualProtect(lambda, sizeof(kGtsOrgRaceLambdaBytes), PAGE_EXECUTE_READWRITE,
                        &old_protect)) {
        return;
    }
    const s32 rel32 = s32(rel);
    u8 patch[sizeof(kGtsOrgRaceLambdaBytes)] = {0xe9};
    std::memcpy(patch + 1, &rel32, 4);
    std::memset(patch + 5, 0x90, sizeof(patch) - 5);
    std::memcpy(lambda, patch, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(lambda, sizeof(kGtsOrgRaceLambdaBytes), old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), lambda, sizeof(kGtsOrgRaceLambdaBytes));
    StartRaceSignal();
    g_gts_race_hook_installed = true;
    std::fprintf(stderr, "[patch] GAME-006 GT Sport race start signal applied (org_race)\n");
}

#include "ryty_gpu/gts_race_rate.inl" // FEAT-GTS-536

// GAME-003: GT7 culls its scenery with the code GT Sport uses. GT7 has two implementations of
// PDIEXT::OcclusionCulling: OcclusionCullingCS, compute shaders whose answers (each object's
// visibility state) the game's CPU reads back to choose what it draws, and OcclusionCullingPS4,
// on the CPU, the only one GTSport.exe has. eboot 0x363f2b0, called twice by the factory that
// makes the object, is the only reader of the command-line option occlusionculling_mode: absent or
// "cs" returns 1 (compute), "cpu" returns 0 (CPU). With the compute one, the game's scenery list
// changed for one frame now and then on the merged renderer (groups of scenery gone or other ones
// drawn, up to 2-3 times a second), and the states it reads lie in a range the renderer holds in a
// region and writes back (Nsight capture of 2026-11-15 17:31: every write-back recorded, the bad
// frame's included); the renderer's fault was not found. With occlusionculling_mode=cpu, ten
// sessions in a row without it. The "mov eax, 1" becomes "mov eax, 0": the same choice in the
// game's code, whatever its command line says, so GT7 culls like GT Sport and its CPU no longer
// reads visibility answers from the GPU. Other versions (other bytes) keep the game's own choice,
// with one line. SHADGT_GT7_OCCLUSION=gpu: the game's own choice. Played on an RTX 4070 and a
// Ryzen 7 8700G (16 threads) only; the cost on CPUs with fewer threads is not measured.
// GAME-007: off by default again. The flicker was the renderer's: a buffer memo revalidated in
// listed in-place memory read GT7's depth pyramid from a copy its writer no longer updated
// (FIX-GTS-520). With that fixed, the compute culling shows no drops, cold or warm, and takes
// 18 ms of GPU time a frame where the CPU culling's frames took 38-48 ms on the same replay.
// SHADGT_GT7_OCCLUSION=cpu applies GAME-003.
// FEAT-GT7-300: on by default for a headset. There the recorder's time per draw is the limit, not the
// GPU's, and the answers read back from the GPU cost a wait each: 36 pictures a second became 41.
constexpr Gt7Place kGt7OcclusionMode{0x363f2b0, 0x37d1360};
constexpr u8 kGt7OcclusionModeCode[] = {
    0x55, 0x48, 0x89, 0xe5, 0x53, 0x48, 0x83, 0xec, 0x28, 0x48, 0x8b, 0x1d,
    0x20, 0xfa, 0xf2, 0x01, 0x48, 0x8d, 0x3d, 0xff, 0xd9, 0xbe, 0x00, 0x48,
    0x8d, 0x75, 0xd0, 0xba, 0x20, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x03, 0x48,
    0x89, 0x45, 0xf0, 0xe8, 0x64, 0xb6, 0xd3, 0xff, 0x85, 0xc0, 0x75, 0x1c,
    0xb8, 0x01, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x0b, 0x48, 0x3b, 0x4d, 0xf0,
    0x75, 0x07, 0x48, 0x83, 0xc4, 0x28, 0x5b, 0x5d, 0xc3, 0xe8, 0xa6, 0x96,
    0x71, 0x00, 0x0f, 0x0b, 0xb8, 0x63, 0x73, 0x00, 0x00, 0x33, 0x45, 0xd0,
    0x0f, 0xb6, 0x4d, 0xd2, 0x66, 0x09, 0xc1, 0x74, 0xd3, 0x31, 0xc0, 0x81,
    0x7d, 0xd0, 0x63, 0x70, 0x75, 0x00, 0x75, 0xc8, 0xeb, 0xcb};
constexpr u8 kGt7OcclusionModeCode173[] = { // FEAT-GT7-821: only the distances differ
    0x55, 0x48, 0x89, 0xe5, 0x53, 0x48, 0x83, 0xec, 0x28, 0x48, 0x8b, 0x1d,
    0x80, 0x98, 0x1c, 0x02, 0x48, 0x8d, 0x3d, 0x66, 0x4c, 0xce, 0x00, 0x48,
    0x8d, 0x75, 0xd0, 0xba, 0x20, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x03, 0x48,
    0x89, 0x45, 0xf0, 0xe8, 0x64, 0xe9, 0xcc, 0xff, 0x85, 0xc0, 0x75, 0x1c,
    0xb8, 0x01, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x0b, 0x48, 0x3b, 0x4d, 0xf0,
    0x75, 0x07, 0x48, 0x83, 0xc4, 0x28, 0x5b, 0x5d, 0xc3, 0xe8, 0x06, 0x6f,
    0x7f, 0x00, 0x0f, 0x0b, 0xb8, 0x63, 0x73, 0x00, 0x00, 0x33, 0x45, 0xd0,
    0x0f, 0xb6, 0x4d, 0xd2, 0x66, 0x09, 0xc1, 0x74, 0xd3, 0x31, 0xc0, 0x81,
    0x7d, 0xd0, 0x63, 0x70, 0x75, 0x00, 0x75, 0xc8, 0xeb, 0xcb};
constexpr u64 kGt7OcclusionModeOne = 0x31; // the 1 of "mov eax, 1"

void InstallGt7CpuOcclusion(u8* base) {
    const u64 rva = kGt7OcclusionMode + kTextRvaShift;
    const u8* const code = base + rva;
    const auto expected = Gt7Bytes(kGt7OcclusionModeCode, kGt7OcclusionModeCode173);
    if (!ReadableRange(code, expected.size()) ||
        std::memcmp(code, expected.data(), expected.size()) != 0) {
        // GT Sport, or a GT7 version this address is not for.
        char name[MAX_PATH]{};
        GetModuleFileNameA(nullptr, name, sizeof(name));
        if (std::string_view{name}.ends_with("GT7.exe") || std::string_view{name}.ends_with("Gran Turismo 7.exe")) { // FEAT-RT-082
            std::fprintf(stderr, "[patch] GAME-003: the occlusion choice is not where version 1.71 "
                                 "or 1.73 has it, GT7 picks its occlusion culling itself\n");
        }
        return;
    }
    const char* env = std::getenv("SHADGT_GT7_OCCLUSION");
    if (!(env ? std::string_view{env} == "cpu" : Vulkan::RytyVr::Requested())) {
        std::fprintf(stderr, "[patch] GAME-003: off (GAME-007 default, SHADGT_GT7_OCCLUSION=cpu "
                             "turns it on), GT7 picks its occlusion culling itself\n");
        return;
    }
    Apply(base, Patch{rva + kGt7OcclusionModeOne, {0x01}, {0x00},
                      "GAME-003 GT7 culls its scenery on the CPU, as GT Sport does"});
}

// GAME-008: GT7's job thread Job#0 never sleeps. Its idle loop (eboot 0x333cfe0 in version 1.71)
// checks six job queues and a flag, runs a PAUSE and goes round again: on a PS4 it has its core to
// itself, here it kept one core at 98-100% in menus and races alike (sampled: 57% of its time in
// that loop, most of the rest polling a fence label). The loop's back edge (`je` at 0x333d08a,
// taken when no queue has work) now goes through a stub that calls Gt7JobIdle first: after
// SHADGT_GT7_JOB_IDLE_US of idling without a break (500), the thread sleeps
// SHADGT_GT7_JOB_SLEEP_US (250) on a high-resolution timer per pass, until work comes. Any work
// (a pass more than 50 us after the last) starts the count again. SHADGT_GT7_JOB_IDLE_US=0: off.
constexpr Gt7Place kGt7JobIdleBackEdge{0x333d085, 0x345d2d5}; // cmp byte [r14+0x1a],0 ; je loop head
constexpr u8 kGt7JobIdleBackEdgeCode[] = {0x41, 0x80, 0x7e, 0x1a, 0x00, 0x0f, 0x84, 0x50, 0xff,
                                          0xff, 0xff};
constexpr Gt7Place kGt7JobIdleResume{0x333cfe2, 0x345d232}; // the loop head after its PAUSE
// push rax..r11 (volatile), pushfq; align; save xmm0-5; mov rax,<hook>; call rax; restore;
// pause; jmp qword [rip] (the resume address follows the stub).
constexpr u8 kGt7JobIdleStub[] = {
    0x50, 0x51, 0x52, 0x56, 0x57, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, 0x9c, 0x49,
    0x89, 0xe3, 0x48, 0x83, 0xe4, 0xf0, 0x48, 0x81, 0xec, 0x90, 0x00, 0x00, 0x00, 0x4c, 0x89,
    0x9c, 0x24, 0x80, 0x00, 0x00, 0x00, 0xf3, 0x0f, 0x7f, 0x44, 0x24, 0x20, 0xf3, 0x0f, 0x7f,
    0x4c, 0x24, 0x30, 0xf3, 0x0f, 0x7f, 0x54, 0x24, 0x40, 0xf3, 0x0f, 0x7f, 0x5c, 0x24, 0x50,
    0xf3, 0x0f, 0x7f, 0x64, 0x24, 0x60, 0xf3, 0x0f, 0x7f, 0x6c, 0x24, 0x70, 0x48, 0xb8, 0x88,
    0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0xff, 0xd0, 0xf3, 0x0f, 0x6f, 0x44, 0x24, 0x20,
    0xf3, 0x0f, 0x6f, 0x4c, 0x24, 0x30, 0xf3, 0x0f, 0x6f, 0x54, 0x24, 0x40, 0xf3, 0x0f, 0x6f,
    0x5c, 0x24, 0x50, 0xf3, 0x0f, 0x6f, 0x64, 0x24, 0x60, 0xf3, 0x0f, 0x6f, 0x6c, 0x24, 0x70,
    0x48, 0x8b, 0xa4, 0x24, 0x80, 0x00, 0x00, 0x00, 0x9d, 0x41, 0x5b, 0x41, 0x5a, 0x41, 0x59,
    0x41, 0x58, 0x5f, 0x5e, 0x5a, 0x59, 0x58, 0xf3, 0x90, 0xff, 0x25, 0x00, 0x00, 0x00, 0x00};
constexpr size_t kGt7JobIdleStubHook = 74; // the imm64 of `mov rax, <hook>`

s64 g_job_idle_ticks = 0;  // continuous idling before a sleep, in QueryPerformanceCounter ticks
s64 g_job_break_ticks = 0; // a pass this long after the last one found work in between
s64 g_job_sleep_100ns = 0; // one sleep, in 100 ns units (negative: relative)

void Gt7JobIdle() {
    thread_local s64 last = 0, idle_from = 0;
    thread_local HANDLE timer = nullptr;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart - last > g_job_break_ticks) {
        idle_from = now.QuadPart;
    }
    last = now.QuadPart;
    if (now.QuadPart - idle_from < g_job_idle_ticks) {
        return;
    }
    if (!timer) {
        timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_ALL_ACCESS);
    }
    LARGE_INTEGER due;
    due.QuadPart = -g_job_sleep_100ns;
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, INFINITE);
    } else {
        SwitchToThread();
    }
    QueryPerformanceCounter(&now);
    last = now.QuadPart; // still idle: the next pass sleeps again
}

void InstallGt7JobIdle(u8* base) {
    u8* const edge = base + kGt7JobIdleBackEdge + kTextRvaShift;
    if (!ReadableRange(edge, sizeof(kGt7JobIdleBackEdgeCode)) ||
        std::memcmp(edge, kGt7JobIdleBackEdgeCode, sizeof(kGt7JobIdleBackEdgeCode)) != 0) {
        return; // GT Sport, or another GT7 version
    }
    const auto read_us = [](const char* name, long long fallback) {
        const char* env = std::getenv(name);
        if (!env || !*env) return fallback;
        char* end = nullptr;
        const long long value = std::strtoll(env, &end, 10);
        return end != env && value >= 0 ? value : fallback;
    };
    const long long idle_us = read_us("SHADGT_GT7_JOB_IDLE_US", 500);
    const long long sleep_us = std::max(10LL, read_us("SHADGT_GT7_JOB_SLEEP_US", 250));
    if (idle_us == 0) {
        std::fprintf(stderr, "[patch] GAME-008: off (SHADGT_GT7_JOB_IDLE_US=0), Job#0 spins\n");
        return;
    }
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    g_job_idle_ticks = frequency.QuadPart * idle_us / 1000000;
    g_job_break_ticks = frequency.QuadPart * 50 / 1000000;
    g_job_sleep_100ns = sleep_us * 10;
    u8* const stub = AllocNear(base);
    if (!stub) {
        std::fprintf(stderr, "[patch] GAME-008: no memory near the game's code, not applied\n");
        return;
    }
    std::memcpy(stub, kGt7JobIdleStub, sizeof(kGt7JobIdleStub));
    const void* const hook = reinterpret_cast<void*>(&Gt7JobIdle);
    std::memcpy(stub + kGt7JobIdleStubHook, &hook, 8);
    const u8* const resume = base + kGt7JobIdleResume + kTextRvaShift;
    std::memcpy(stub + sizeof(kGt7JobIdleStub), &resume, 8);
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof(kGt7JobIdleStub) + 8);
    // Only the je's rel32 changes: the loop's other entries (18 branches to 0x333cfe2) stay as
    // they are.
    u8* const rel = edge + 7;
    const s64 offset = reinterpret_cast<s64>(stub) - reinterpret_cast<s64>(rel + 4);
    if (offset < INT32_MIN || offset > INT32_MAX) {
        std::fprintf(stderr, "[patch] GAME-008: stub out of reach, not applied\n");
        return;
    }
    const s32 rel32 = static_cast<s32>(offset);
    DWORD old_protect = 0;
    if (!VirtualProtect(rel, 4, PAGE_EXECUTE_READWRITE, &old_protect)) {
        return;
    }
    std::memcpy(rel, &rel32, 4);
    DWORD ignored = 0;
    VirtualProtect(rel, 4, old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), edge, sizeof(kGt7JobIdleBackEdgeCode));
    std::fprintf(stderr,
                 "[patch] GAME-008: GT7 Job#0's idle loop sleeps %lld us after %lld us idle\n",
                 sleep_us, idle_us);
}

// FIX-GT7-320: a ticket that can only give a Brand Central invitation crashed the game while a valid
// invitation was held. The draw (eboot 0x3d92ed0 in 1.73, 0x3b4c6d0 in 1.71) offers the held
// invitations that are missing from the game's list, which is none, so it found nothing to give. The
// ticket code then shares that prize's chance among the ticket's other prizes and divides by their
// number: 0. Now the draw offers the listed invitations that are not held; with none held it is the
// same draw as before. If all are held, the divisor is at least 1 and the game goes on to its own
// last prize. Tickets with other prizes share the chance as before.
struct Gt7TicketSite {
    const char* version;
    u64 draw;  // the loops that collect the invitations to draw from
    u64 share; // the division
    const char* draw_original;
    const char* draw_replacement;
};
constexpr Gt7TicketSite kGt7TicketSites[] = {
    {"1.71", 0x3b4c739, 0x3b4cf2f,
     "4939dc0f841c0100004c8d6d904d85ff741e498b4610418b0c2431d2488b40"
     "103908741748ffc24883c0104939d775f04c89ef4c89e6e80c994efc4983c4",
     "4c8d6d904d85ff7433498b46104c8b6010418b0c24488b45b84839d8740a39"
     "0874114883c010ebf14c89ef4c89e6e814994efc4983c41049ffcf75d5eb40"},
    {"1.73", 0x3d92f39, 0x3d9372f,
     "4939dc0f841c0100004c8d6d904d85ff741e498b4610418b0c2431d2488b40"
     "103908741748ffc24883c0104939d775f04c89ef4c89e6e85c312afc4983c4",
     "4c8d6d904d85ff7433498b46104c8b6010418b0c24488b45b84839d8740a39"
     "0874114883c010ebf14c89ef4c89e6e864312afc4983c41049ffcf75d5eb40"},
};
// The replaced draw, for reading: r14+0x10 the list (count +8, entries of 16 bytes +0x10), r15 its
// count, rbp-0x48 to rbx the held ones (16 bytes each), rbp-0x70 the vector drawn from.
//   for (entry : list) if (none of held has entry.id) candidates.push_back(entry.id);
constexpr const char* kGt7TicketShareOriginal =
    "31f601fabf300000004401d283792c00400f9fc601c6418b466401d699f7fe";
// The same sum in fewer bytes, then `cmp esi, 1; adc esi, 0`: 0 becomes 1.
constexpr const char* kGt7TicketShareReplacement =
    "8d341001fe4401d66a305f83792c0183deff83fe0183d600418b466499f7fe";

void InstallGt7InvitationTicketFix(u8* base) {
    for (const Gt7TicketSite& site : kGt7TicketSites) {
        const std::vector<u8> draw = ParseHex(site.draw_original);
        const std::vector<u8> share = ParseHex(kGt7TicketShareOriginal);
        const u8* const draw_code = base + site.draw + kTextRvaShift;
        const u8* const share_code = base + site.share + kTextRvaShift;
        // GT Sport, or the other GT7 version.
        if (!ReadableRange(draw_code, draw.size()) || !ReadableRange(share_code, share.size()) ||
            std::memcmp(draw_code, draw.data(), draw.size()) != 0 ||
            std::memcmp(share_code, share.data(), share.size()) != 0) {
            continue;
        }
        const std::string name = std::string{"FIX-GT7-320 "} + site.version + " invitation ticket";
        Apply(base, Patch{site.draw + kTextRvaShift, draw, ParseHex(site.draw_replacement),
                          name + " (draw)"});
        Apply(base, Patch{site.share + kTextRvaShift, share, ParseHex(kGt7TicketShareReplacement),
                          name + " (no other prize)"});
        return;
    }
}

void InstallMiscHooks(u8* base) {
#ifndef NDEBUG
    const char* diag = Common::DiagEnv("SHADGT_ENV_DIAG");
#else
    constexpr const char* diag = nullptr;
#endif
    const char* scale = std::getenv("SHADGT_ENV_SCALE");
    if (!(diag && diag[0] == '1') && !scale && !std::getenv("SHADGT_ENV_SET")) {
        return;
    }
    std::fill(std::begin(g_misc_scale), std::end(g_misc_scale), 1.0f);
    if (scale) {
        std::string list{scale};
        for (size_t start = 0; start < list.size();) {
            const size_t end = std::min(list.find(',', start), list.size());
            const std::string item = list.substr(start, end - start);
            const size_t eq = item.find('=');
            for (size_t i = 0; eq != std::string::npos && i < std::size(kMiscFields); ++i) {
                if (item.compare(0, eq, kMiscFields[i].name) == 0 &&
                    std::strlen(kMiscFields[i].name) == eq) {
                    g_misc_scale[i] = std::strtof(item.c_str() + eq + 1, nullptr);
                    g_misc_any_scale = true;
                    std::fprintf(stderr, "[env] scaling %s by %g\n", kMiscFields[i].name,
                                 g_misc_scale[i]);
                }
            }
            start = end + 1;
        }
    }
    u8* stubs = AllocNear(base);
    if (!stubs) {
        std::fprintf(stderr, "[env] no memory near the game's code for hook stubs\n");
        return;
    }
    g_misc_ctor = reinterpret_cast<MiscCtorFn>(base + kMiscCtor + kTextRvaShift);
    void* hooks[] = {reinterpret_cast<void*>(&MiscCtorHook<0>),
                     reinterpret_cast<void*>(&MiscCtorHook<1>),
                     reinterpret_cast<void*>(&MiscCtorHook<2>)};
    for (size_t i = 0; i < std::size(kMiscCtorCalls); ++i) {
        u8* call = base + kMiscCtorCalls[i] + kTextRvaShift;
        s32 rel = 0;
        std::memcpy(&rel, call + 1, 4);
        if (call[0] != 0xe8 || call + 5 + rel != base + kMiscCtor + kTextRvaShift) {
            std::fprintf(stderr, "[env] call at %#llx is not the Misc constructor, not hooked\n",
                         static_cast<unsigned long long>(kMiscCtorCalls[i]));
            continue;
        }
        u8* stub = stubs + i * 16;
        const u8 jump[6] = {0xff, 0x25, 0, 0, 0, 0}; // jmp qword ptr [rip]
        std::memcpy(stub, jump, 6);
        std::memcpy(stub + 6, &hooks[i], 8);
        const s32 new_rel = static_cast<s32>(stub - (call + 5));
        DWORD old_protect = 0;
        VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &old_protect);
        std::memcpy(call + 1, &new_rel, 4);
        DWORD ignored = 0;
        VirtualProtect(call, 5, old_protect, &ignored);
        FlushInstructionCache(GetCurrentProcess(), call, 5);
    }
    FlushInstructionCache(GetCurrentProcess(), stubs, 0x1000);
    std::fprintf(stderr, "[env] DIAG-097 Misc constructor hooks installed\n");
}

} // namespace

namespace Vulkan {
// FEAT-SGT-332: the window was closed (ryty_entry.cpp): the game ends as the player wanted, not in
// a crash; the safety check's count goes back to 0.
void RytyPrepareCleanExit() {
    ArmPrepareSafety(false);
}

// FEAT-SGT-385: whether the tour still has loads to hand or running, for the pipeline cache (its
// idle builds aren't dropped meanwhile): read under the feed's lock at most every 50 ms, else the
// last answer.
bool RytyPrepareTourBusy() {
    static std::atomic<bool> busy{false};
    static std::atomic<s64> checked{0};
    const s64 now = std::chrono::steady_clock::now().time_since_epoch().count();
    s64 last = checked.load(std::memory_order_relaxed);
    if (now - last < std::chrono::nanoseconds{std::chrono::milliseconds{50}}.count() ||
        !checked.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
        return busy.load(std::memory_order_relaxed);
    }
    std::unique_lock lock{g_feed.mutex, std::try_to_lock};
    if (lock.owns_lock()) {
        const auto& feed = g_feed;
        busy.store(feed.queue && !feed.queue_gone &&
                       (feed.next < feed.lines.size() || feed.loads_started < feed.loads_handed),
                   std::memory_order_relaxed);
    }
    return busy.load(std::memory_order_relaxed);
}

// FEAT-SGT-332: a GPU crash (Instance::LogDeviceFault; the fault handler, for a fault in the GPU
// driver's code), once per game: counted if the tour runs in this game.
void RytyPrepareGpuCrash(const char* what) {
    if (!g_prepare_armed || g_prepare_gpu_crashed.exchange(true)) {
        return;
    }
    const auto crashes = ReadPrepareSafety();
    if (!crashes) {
        return;
    }
    const u32 count = *crashes + 1;
    WritePrepareSafety(std::to_string(count));
    std::fprintf(stderr, "[prepare] FEAT-SGT-332: a GPU crash (%s) while the shader preparation ran: %u of %u in "
                         "a row%s\n",
                 what, count, kPrepareSafetyCrashes,
                 count >= kPrepareSafetyCrashes ? "; the safety check stops it from the next game" : "");
    std::fflush(stderr);
}

// FEAT-SGT-389: at each frame the game submits (on its own thread, as its pushes are): a tour the
// build cap held, whose scene ran dry, is topped up once the queue is down to half the cap. Without
// it, only the game's next push into a scene would (a player standing still in a menu: never).
void RytyPrepareFrameTick() {
    NoteStepActivity(); // FIX-SGT-397: a step's builds asked for at any frame
    if (!g_tour_capped.load(std::memory_order_relaxed) || TourOverBuildCap()) {
        return;
    }
    std::unique_lock lock{g_feed.mutex, std::try_to_lock};
    if (!lock.owns_lock() || !TourRanDryLocked()) {
        return;
    }
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 4) {
        std::fprintf(stderr, "[prepare] FEAT-SGT-389: the tour goes on from a frame of the game's (%u builds "
                             "queued)\n", Vulkan::g_build_jobs.load(std::memory_order_relaxed));
    }
    FeedLocked(g_feed.queue);
}

// FEAT-SGT-315: the preparation tour's progress, for the overlay (DrawPrepareProgress). False when
// no tour runs in this game, or before its first status.
bool RytyPrepareStatus(std::string& title, std::string& detail, float& fraction, bool& paused) {
    if (!g_prepare_tour || !Vulkan::ShaderCapture::Enabled()) { // FEAT-SGT-322: not while the store says no
        return false;
    }
    // FEAT-SGT-325: not in a race; it shows again in the menus. FIX-SGT-426: nor while the tour waits
    // on a place's page of the world map.
    if (TourInRace() || TourHeldForPlace()) {
        return false;
    }
    std::unique_lock lock{g_prepare_shown.mutex, std::try_to_lock};
    if (!lock.owns_lock()) {
        return !title.empty(); // the caller's last copy
    }
    if (g_prepare_shown.title.empty()) {
        return false;
    }
    title = g_prepare_shown.title;
    detail = g_prepare_shown.detail;
    fraction = g_prepare_shown.fraction;
    paused = g_prepare_shown.paused;
    return true;
}
} // namespace Vulkan

#ifndef NDEBUG
// DIAG-106: the game's text-entry routine (eboot 0xf34700, this, pad slot) opens the keyboard
// dialog or the inline keyboard. It refuses when the slot is above 3, a keyboard is already open
// ([this+0xf4]) or the slot's user id (pad table 0x31a6bc0, 0x550 bytes per slot, +0x40) is -1.
// Its two calls are logged with those values and the result.
constexpr u64 kOpenTextEntry = 0xf34700;
constexpr u64 kOpenTextEntryCalls[] = {0xe8be5e, 0xfbff0d};
constexpr u64 kPadTable = 0x31a6bc0;
using OpenTextEntryFn = s32(PS4_SYSV_ABI*)(u8*, s32);
OpenTextEntryFn g_open_text_entry = nullptr;
u8* g_game_base = nullptr;

s32 PS4_SYSV_ABI OpenTextEntryHook(u8* self, s32 slot) {
    const u8* table = g_game_base + kPadTable + kTextRvaShift;
    s32 users[4];
    for (int i = 0; i < 4; ++i) {
        std::memcpy(&users[i], table + i * 0x550 + 0x40, 4);
    }
    s32 open_state = 0;
    std::memcpy(&open_state, self + 0xf4, 4);
    const s32 result = g_open_text_entry(self, slot);
    std::fprintf(stderr,
                 "[ime] text entry: slot %d, users %d %d %d %d, open state %d, dialog mode %d -> %d\n",
                 slot, users[0], users[1], users[2], users[3], open_state, self[0x108], result);
    return result;
}

void InstallTextEntryDiag(u8* base) {
    g_game_base = base;
    u8* stubs = AllocNear(base);
    if (!stubs) {
        return;
    }
    g_open_text_entry = reinterpret_cast<OpenTextEntryFn>(base + kOpenTextEntry + kTextRvaShift);
    for (size_t i = 0; i < std::size(kOpenTextEntryCalls); ++i) {
        RedirectCall(base, stubs + i * 16, kOpenTextEntryCalls[i], kOpenTextEntry,
                     reinterpret_cast<void*>(&OpenTextEntryHook), "DIAG-106 text entry");
    }
}

#endif

// GTS-006: custom decals offline. <exe dir>\decals\*.svg are copied to /APP_CACHE/decals (the
// game's <exe dir>\temp0\decals) as "<id>_<name>.svg"; the patched GRIM script lists them as the
// user's decals and copies each into the decal cache under that id. The id is a hash of the file
// name, so a decal keeps its id (and liveries that use it keep working) across runs.
void SyncDecals() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir{exe};
    dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
    const std::wstring src = dir + L"decals\\";
    // The game's /temp0 is temp0\<serial> (one folder for both games).
    const std::string serial{Common::CurrentGameSerial()};
    const std::wstring temp0 = dir + L"temp0\\" + std::wstring(serial.begin(), serial.end());
    const std::wstring dst = temp0 + L"\\decals\\";
    CreateDirectoryW(src.c_str(), nullptr);
    CreateDirectoryW((dir + L"temp0").c_str(), nullptr);
    CreateDirectoryW(temp0.c_str(), nullptr);
    CreateDirectoryW(dst.c_str(), nullptr);
    WIN32_FIND_DATAW found{};
    HANDLE find = FindFirstFileW((dst + L"*.svg").c_str(), &found);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            DeleteFileW((dst + found.cFileName).c_str());
        } while (FindNextFileW(find, &found));
        FindClose(find);
    }
    find = FindFirstFileW((src + L"*.svg").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    int count = 0;
    do {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }
        const std::wstring file{found.cFileName};
        u32 hash = 2166136261u;
        std::string title;
        for (wchar_t c : file.substr(0, file.size() - 4)) {
            const wchar_t lower = towlower(c);
            hash = (hash ^ static_cast<u32>(lower)) * 16777619u;
            title += (c < 128 && (iswalnum(c) || c == L' ' || c == L'-' || c == L'_'))
                         ? static_cast<char>(c) : '_';
        }
        const u32 id = 2000000000u + hash % 100000000u;
        const std::string name = std::to_string(id) + "_" + title + ".svg";
        if (CopyFileW((src + file).c_str(), (dst + std::wstring(name.begin(), name.end())).c_str(),
                      FALSE)) {
            ++count;
        }
    } while (FindNextFileW(find, &found));
    FindClose(find);
    std::fprintf(stderr, "[patch] GTS-006 %d custom decal(s) from decals\\\n", count);
}

// GTS-007: wet-road reflections off. In the rain GT Sport renders the scene a second time into a
// 1024x512 reflection of the wet track (ReflectSetting.enableIfWet of the course settings, checked
// at eboot 0xab27d2): ~24% of a Tokyo rain frame's draws. Ignoring "wet" leaves the pass out
// (Tokyo rain, 3 races each: 40.6 fps vs 31.1). Off when GPU.wet_reflections is false in
// user\custom_configs\<serial>.json (the launcher's option) or SHADGT_WET_REFLECTIONS=0.
bool WetReflectionsWanted() {
    if (const char* env = std::getenv("SHADGT_WET_REFLECTIONS")) {
        return env[0] != '0';
    }
    // FIX-230: Unicode and long-path safe.
    const std::string text = Common::RytyReadGameConfig();
    if (text.empty()) {
        return true;
    }
    const size_t key = text.find("\"wet_reflections\"");
    if (key == std::string::npos) {
        return true;
    }
    const size_t value = text.find_first_not_of(" \t\r\n:", key + 17);
    return value == std::string::npos || text.compare(value, 5, "false") != 0;
}

// GTS-008: rear-view mirror at half rate. The frame render (eboot 0x10ff... ) renders the back
// mirror in a block it skips when the mirror object is null or the scene's mirror-off flag
// ([r13+0x5a8]) is set: "cmp byte ptr [r13+0x5a8], 0; jne skip" at eboot 0x110011a. The cmp becomes
// a call to a stub that also skips every other time, so the mirror is redrawn every second frame
// (its picture is kept in between). GPU.mirror_half_rate=true (launcher) or SHADGT_MIRROR_HALF=1.
bool ConfigFlag(const char* key, bool fallback) {
    // FIX-230: Unicode and long-path safe.
    const std::string text = Common::RytyReadGameConfig();
    if (text.empty()) {
        return fallback;
    }
    const std::string quoted = std::string{"\""} + key + "\"";
    const size_t at = text.find(quoted);
    if (at == std::string::npos) {
        return fallback;
    }
    const size_t value = text.find_first_not_of(" \t\r\n:", at + quoted.size());
    if (value == std::string::npos) {
        return fallback;
    }
    return text.compare(value, 4, "true") == 0;
}

// Disable the two motion-blur inputs while retaining the game's normal effect graph.
// CUSA03220 v1.69: EffectParameter.motionblur.enable (+0x264) and
// fixmotionblur.enable (+0x288) are read when scheduling the post-process jobs.
// The combined scene-motion-blur/depth-of-field job must still run for defocus.
void InstallMotionBlurOption(u8* base) {
    if (!ConfigFlag("disable_motion_blur", false)) return;
    const Patch patches[] = {
        {0x1146c00, {0x80, 0xb8, 0x64, 0x02, 0x00, 0x00, 0x00, 0x0f, 0x95, 0xc1},
         {0xb9, 0x00, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90, 0x90, 0x90},
         "motion blur: scene effect disabled"},
        {0x1146c1b, {0x8a, 0x90, 0x88, 0x02, 0x00, 0x00},
         {0xb2, 0x00, 0x90, 0x90, 0x90, 0x90}, "motion blur: fixed effect disabled"},
    };
    // Check both sites before changing either; other executable versions stay untouched.
    for (const auto& patch : patches) {
        MEMORY_BASIC_INFORMATION info{};
        const auto* target = base + patch.rva;
        if (!VirtualQuery(target, &info, sizeof(info)) || info.State != MEM_COMMIT ||
            reinterpret_cast<uintptr_t>(target) + patch.original.size() >
                reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
            std::memcmp(target, patch.original.data(), patch.original.size()) != 0) {
            std::fprintf(stderr, "[patch] motion blur: unsupported executable; option not applied\n");
            return;
        }
    }
    for (const auto& patch : patches) {
        if (!Apply(base, patch)) return;
    }
}

// A setting of the GT Sport config as written (a string without its quotes, a number), or "".
static std::string ConfigValue(const char* key) {
    // FIX-230: Unicode and long-path safe.
    const std::string text = Common::RytyReadGameConfig();
    if (text.empty()) {
        return {};
    }
    const std::string quoted = std::string{"\""} + key + "\"";
    const size_t at = text.find(quoted);
    if (at == std::string::npos) {
        return {};
    }
    const size_t value = text.find_first_not_of(" \t\r\n:", at + quoted.size());
    if (value == std::string::npos) {
        return {};
    }
    if (text[value] == '"') {
        const size_t end = text.find('"', value + 1);
        return end == std::string::npos ? std::string{} : text.substr(value + 1, end - value - 1);
    }
    const size_t end = text.find_first_of(",}\r\n", value);
    return text.substr(value, end == std::string::npos ? std::string::npos : end - value);
}

// GTS-009: the camera's aspect ratio for a screen wider (or narrower) than 16:9, from
// GPU.aspect_ratio: "auto" (the shape of the game's window or screen, from the display settings),
// "21:9", "32:9", another width:height or a number. 0 when the game's own 16:9 applies.
// SHADGT_ASPECT overrides it.
namespace Vulkan {
float RytyDisplayAspect() {
    static const float aspect = [] {
        // GFX-GT7-433: the headset's views have a shape of their own; the monitor's must not reach the game.
        if (RytyVr::Requested()) {
            return 0.0f;
        }
        std::string value = ConfigValue("aspect_ratio");
        if (const char* env = std::getenv("SHADGT_ASPECT")) {
            value = env;
        }
        double ratio = 0.0;
        if (value == "auto") {
            const bool full = ConfigValue("full_screen") == "true";
            const bool exclusive = ConfigValue("full_screen_mode") == "Fullscreen";
            double width = std::atof(ConfigValue("window_width").c_str());
            double height = std::atof(ConfigValue("window_height").c_str());
            if (full && !exclusive) { // borderless: the desktop's resolution
                width = GetSystemMetrics(SM_CXSCREEN);
                height = GetSystemMetrics(SM_CYSCREEN);
            }
            ratio = height > 0.0 ? width / height : 0.0;
        } else if (const size_t colon = value.find(':'); colon != std::string::npos) {
            const double height = std::atof(value.substr(colon + 1).c_str());
            ratio = height > 0.0 ? std::atof(value.substr(0, colon).c_str()) / height : 0.0;
        } else {
            ratio = std::atof(value.c_str());
        }
        if (!(ratio > 0.5 && ratio < 6.0) || std::abs(ratio - 16.0 / 9.0) < 0.01) {
            return 0.0f;
        }
        return static_cast<float>(ratio);
    }();
    return aspect;
}

// WIDE-001: a genuine wide picture. With a camera wider than 16:9 (GTS-009), the high-resolution
// UI (ui_hires) and the native renderer, the scene is allocated at the screen's shape instead of
// 16:9, the race picture is composed at the window's full size, and the HUD and menus are drawn
// 16:9 in its middle (nothing is stretched). Opt-in: GPU.wide_scene=true or SHADGT_WIDE_SCENE=1
// turns it on; off, a wider screen keeps GTS-009's 16:9 picture.
// FEAT-SGT-203: also a screen taller than 16:9 (16:10, 4:3), see RytyTallScreen.
bool RytyWideScene() {
    static const bool wide = [] {
        if (RytyDisplayAspect() <= 16.0f / 9.0f + 0.01f && !RytyTallScreen()) {
            return false; // only wider screens, or taller ones (FEAT-SGT-203)
        }
        if (const char* env = std::getenv("SHADGT_WIDE_SCENE")) {
            return env[0] == '1';
        }
        return ConfigFlag("wide_scene", false) && ConfigFlag("ui_hires", false) &&
               ConfigFlag("native_renderer", false);
    }();
    return wide;
}

// FEAT-SGT-203: GT Sport on a screen taller than 16:9 (16:10, 4:3) with WIDE-001's picture: the
// race picture fills the screen (its camera at the screen's shape, GTS-009 and WIDE-002/004),
// while the menus and the race HUD keep their 16:9 shape between bands at the top and bottom
// (UiHires::UiRect centres the game's picture both ways). The scene stays allocated at 16:9
// unless FEAT-SGT-210 (RYGT_TALL_SCENE=1) allocates it at the screen's shape; the race HUD's
// pieces go to the top and bottom edges
// (FEAT-SGT-209, RytyHudSpread) instead of the sides.
// The game keeps its vertical field of view, so the race view loses a little at the sides.
// Not GT7 (its taller screens go through its own path). RYGT_TALL_SCREEN=0 keeps GTS-009's
// stretched picture. Decided once; WIDE-001's own switches (SHADGT_WIDE_SCENE, GPU.wide_scene,
// ui_hires, native_renderer) still apply.
bool RytyTallScreen() {
    static const bool tall = [] {
        const float aspect = RytyDisplayAspect();
        if (Common::IsGt7() || aspect <= 0.0f || aspect >= 16.0f / 9.0f - 0.01f) {
            return false;
        }
        const char* env = std::getenv("RYGT_TALL_SCREEN");
        return !(env && env[0] == '0');
    }();
    return tall;
}

// WIDE-002/004: the game's 3D views widened to the screen's shape (their 16:9 constants patched).
// GPU.wide_views=false or SHADGT_WIDE_VIEWS=0 leaves them at 16:9.
bool RytyWideViews() {
    static constinit Common::ReadOnce<bool> views_once;
    const bool views = views_once([] {
        if (!RytyWideScene()) return false;
        if (const char* env = std::getenv("SHADGT_WIDE_VIEWS")) return env[0] == '1';
        return ConfigFlag("wide_views", true);
    });
    return views;
}

// WIDE-005: the race HUD's left and right parts moved out to the screen's edges.
// GPU.wide_hud_spread=false or SHADGT_WIDE_HUD_SPREAD=0 keeps the HUD 16:9 in the middle.
// FEAT-SGT-209: on a taller screen its top pieces move up to the top edge and its bottom row down
// to the bottom edge instead (HudTall); RYGT_TALL_HUD_EDGES=0 keeps it whole in the middle band
// there (FEAT-SGT-203's HUD), as the two switches above also do.
bool RytyHudSpread() {
    static const bool spread = [] {
        if (!RytyWideScene()) return false;
        if (const char* tall = std::getenv("RYGT_TALL_HUD_EDGES");
            RytyTallScreen() && tall && tall[0] == '0') {
            return false;
        }
        if (const char* env = std::getenv("SHADGT_WIDE_HUD_SPREAD")) return env[0] == '1';
        return ConfigFlag("wide_hud_spread", true);
    }();
    return spread;
}

// FEAT-SGT-210: on a screen taller than 16:9 (FEAT-SGT-203), the scene allocated at the screen's
// shape like WIDE-001 does on wider ones: the width kept, the height grown (1920x1200 at 16:10,
// 1920x1440 at 4:3, or GPU.wide_scene_height), instead of the 16:9 scene enlarged by 11% in
// height. The menus and the HUD stay 16:9 between bands as with FEAT-SGT-203. Opt-in while it has
// not been played: RYGT_TALL_SCENE=1. GPU.wide_scene_alloc=false keeps the 16:9 scene. Not yet with
// PS4 Pro mode, DLSS, FSR or XeSS (their scene sizes are their own): those keep the 16:9 scene, and
// the log says why.
bool RytyTallNativeScene() {
    static const bool native = [] {
        const char* env = std::getenv("RYGT_TALL_SCENE");
        if (!RytyTallScreen() || !RytyWideScene() || !(env && env[0] == '1' && env[1] == '\0') ||
            !ConfigFlag("wide_scene_alloc", true)) {
            return false;
        }
        // An upscaler is on when its override says 1, or with no override when the profile asks for
        // it (XeSS is chosen under fsr_enabled, GPU.fsr_upscaler).
        const auto upscaler = [](const char* override_name, const char* config_name) {
            if (const char* value = std::getenv(override_name); value && (value[0] == '0' || value[0] == '1')) {
                return value[0] == '1';
            }
            return ConfigFlag(config_name, false);
        };
        const char* refused = nullptr;
        if (Ryty::GetProMode() != Ryty::ProMode::Base) {
            refused = "PS4 Pro mode";
        } else if (upscaler("SHADGT_DLSS_TEMPORAL", "dlss_enabled")) {
            refused = "DLSS";
        } else if (upscaler("SHADGT_FSR_TEMPORAL", "fsr_enabled")) {
            refused = "FSR or XeSS";
        }
        if (refused) {
            std::fprintf(stderr, "[patch] FEAT-SGT-210: not with %s yet; the scene stays 16:9 "
                                 "(FEAT-SGT-203)\n", refused);
            return false;
        }
        return true;
    }();
    return native;
}

// The scene's size when it is not the game's own 1920x1080: the launcher's scene render scale
// (SHADGT_SCENE_WIDTH/HEIGHT, always 16:9), widened to the screen's shape with WIDE-001.
// {0, 0} when the game's own size applies.
RytySceneExtent RytySceneSize() {
    static const RytySceneExtent size = [] {
        RytySceneExtent result{};
        // FEAT-GT7-194: GT7 keeps its 1080p targets and scales its own scene viewports
        // (InstallGt7SceneScale), so no target here is the scene's size.
        if (Common::IsGt7()) {
            return result;
        }
        const auto& dlss = RytyUpscale::DlssLayout();
        if (dlss.Wide() && RytyWideScene()) return RytySceneExtent{dlss.scene.width, dlss.scene.height};
        const char* viewport = std::getenv("SHADGT_EXPERIMENTAL_SCENE_VIEWPORT");
        if (viewport && std::strcmp(viewport, "1") == 0) {
            const char* w = std::getenv("SHADGT_SCENE_WIDTH");
            const char* h = std::getenv("SHADGT_SCENE_HEIGHT");
            result.width = w ? u32(std::strtoul(w, nullptr, 10)) : 960u;
            result.height = h ? u32(std::strtoul(h, nullptr, 10)) : 540u;
        }
        // GPU.wide_scene_alloc=false keeps the scene's allocation 16:9 (the wide picture is then
        // composed from it at a lower horizontal resolution); for tests.
        // FEAT-SGT-203: on a taller screen only with FEAT-SGT-210 (RytyTallNativeScene): there the
        // width is kept and the height grows (the wider screens' rule keeps the height).
        const bool tall = RytyTallScreen();
        if (RytyWideScene() && (!tall || RytyTallNativeScene()) &&
            ConfigFlag("wide_scene_alloc", true)) {
            if (!result.width || !result.height) {
                result = {1920, 1080};
            }
            // GPU.wide_scene_height (e.g. 1440 for 5120x1440 on a 32:9 screen) sets the height.
            const u32 wanted = u32(std::atoi(ConfigValue("wide_scene_height").c_str()));
            const double aspect = RytyDisplayAspect();
            const auto [width, height] =
                WideScene::Size({result.width, result.height}, aspect, wanted, tall);
            std::fprintf(stderr, "[patch] %s scene %ux%u (was %ux%u), camera aspect %.3f\n",
                         tall ? "FEAT-SGT-210 taller" : "WIDE-001", width, height, result.width,
                         result.height, aspect);
            result = {width, height};
        }
        if (result.width < 320 || result.width > 7680 || result.height < 180 ||
            result.height > 2160 || (result.width == 1920 && result.height == 1080)) {
            return RytySceneExtent{};
        }
        return result;
    }();
    return size;
}
} // namespace Vulkan

// GTS-009: the race camera's view is set up with a 16:9 aspect
// (eboot 0x5e717f: mov dword [rbx+0x8d464], 1.7777778f); the wider aspect widens its view.
static void InstallWideCamera(u8* base) {
    const float aspect = Vulkan::RytyDisplayAspect();
    if (aspect <= 0.0f) {
        return;
    }
    const float original = 16.0f / 9.0f;
    std::vector<u8> from(4), to(4);
    std::memcpy(from.data(), &original, 4);
    std::memcpy(to.data(), &aspect, 4);
    if (Apply(base, Patch{0x5f7185, from, to, fmt::format("GTS-009 camera aspect {:.3f}", aspect)})) {
        std::fprintf(stderr,
                     !Vulkan::RytyWideScene() ? "[patch] GTS-009: picture stretched to the window\n"
                     : Vulkan::RytyTallScreen()
                         ? "[patch] GTS-009: taller screen (FEAT-SGT-203), HUD and menus 16:9 "
                           "between bands\n"
                         : "[patch] GTS-009: wide picture (WIDE-001), HUD and menus 16:9\n");
    }
    if (!Vulkan::RytyWideScene()) {
        return;
    }
    // WIDE-002: the 16:9 that the patch above does not reach.
    // - The camera code sets the active view's aspect to 16:9 every frame (GTSport.exe 0x85fb6b:
    //   movss xmm0, [0x141ddf260]; movss [r13+0x2c], xmm0), which it then copies into the global
    //   the camera's FOV code reads (0x8708d6 -> [0x142b84100]).
    // - Render views are constructed with a 16:9 projection aspect (aspect, 0, 0, near 0.1 at
    //   view+0x5c, from the vectors at 0x141db2890, 0x141def5a0, 0x141def5c0, 0x141def5e0;
    //   constructors around 0x8cf170), which the FOV code divides by (0x892e83).
    // GPU.wide_views=false or SHADGT_WIDE_VIEWS=0 leaves them at 16:9.
    if (!Vulkan::RytyWideViews()) {
        return;
    }
    for (const u64 rva : {0x1ddf260ull, 0x1db2890ull, 0x1def5a0ull, 0x1def5c0ull, 0x1def5e0ull}) {
        Apply(base, Patch{rva, from, to, fmt::format("WIDE-002 view aspect {:.3f}", aspect)});
    }
    // WIDE-004: the race renderer's own 16:9 (the camera's aspect, view[23], is ignored there):
    // 0x141dddd14 (0x641ab4, 0x641ef4), 0x141dddd40 (0x6455c5, 0x6457f5), 0x141dddd4c (0x647336,
    // 0x647574), 0x141dddeac (0x6a231d) and the frame setup's 0x141decd78 (0x199c4c4:
    // width = tan(fov / 2) * 16 / 9). Each constant is read only there.
    for (const u64 rva : {0x1dddd14ull, 0x1dddd40ull, 0x1dddd4cull, 0x1dddeacull, 0x1decd78ull}) {
        Apply(base, Patch{rva, from, to, fmt::format("WIDE-004 render aspect {:.3f}", aspect)});
    }
    // WIDE-013: checked here, written when a race project loads (SetRaceViewDefaults).
    if (std::memcmp(base + 0x1dee04c, from.data(), 4) == 0 &&
        std::memcmp(base + 0x1dee0cc, from.data(), 4) == 0) {
        g_wide_base = base;
        g_wide_aspect = aspect;
    }
    // Views with an aspect set by the game's scripts (flag [r12+0x4f0], value [r12+0x4f4], set to
    // 16:9 by the setter at 0x8593f0) take it instead (0x86015f: vmovss xmm0, [r12+0x4f4]). That
    // load reads the patched constant at 0x141ddf260 instead (vmovss xmm0, [rip+...]; nop).
    Apply(base, Patch{0x86015f, {0xc4, 0xc1, 0x7a, 0x10, 0x84, 0x24, 0xf4, 0x04, 0x00, 0x00},
                      {0xc5, 0xfa, 0x10, 0x05, 0xf9, 0xf0, 0x57, 0x01, 0x66, 0x90},
                      "WIDE-002 scripted view aspect"});
}

// DLSS-GT7-005: the game's own 4K interface images with temporal DLSS. GT7 (CUSA24769 v1.71) keeps
// a flag ([0x1462fda71]) that says its output is high resolution: set, the interface loads its
// /4k/ images and draws its maps larger (513x326 for 308x196); clear, it rewrites /4k/ paths to
// /2k/. The temporal DLSS path draws the HUD at twice the game's size (NativeRenderer::HudScale),
// where the 2k images were merely magnified: icons, gauges and maps came out soft beside a build
// that selects the 4K ones (measured on 2026-11-14: bottom HUD detail 11.7 -> 15.8). The flag is
// forced where the game computes it (its first value and the one after a display change, keeping
// the latter's comparison) and set now. The idea and the three addresses are Gabarsolon's, from
// RyGT-Team/shadgt7 PR 42 (InstallHdUiAssetsGt7); rewritten here on this file's Apply.
// Only where temporal DLSS is asked for and can run, decided as ryty_upscale.h's TemporalWanted
// and TemporalRequested decide it, from the settings file (the renderer's settings are not loaded
// yet): NVIDIA DLSS chosen, Streamline's sl.dlss.dll there and not switched off, no frame
// generation, not the PS4 Pro mode on a 4K TV (the game picks its own images there). What cannot
// be known here is whether Streamline will start: a GPU that falls back from DLSS gets the 4K
// images minified. SHADGT_DLSS_TEMPORAL_UI_4K=0 leaves the game's flag alone, =1 forces it whatever
// the upscaler. Costs texture memory and loading, neither measured; menus draw the 4K images
// into the 1080p picture, minified, as does a GPU without 32768-wide viewports in a race.
void InstallUi4kImagesGt7(u8* base) {
    const char* own = std::getenv("SHADGT_DLSS_TEMPORAL_UI_4K");
    if (own && own[0] == '0') {
        return;
    }
    if (!(own && own[0] == '1')) {
        const char* env = std::getenv("SHADGT_DLSS_TEMPORAL");
        const char* streamline = std::getenv("SHADGT_DLSS_STREAMLINE");
        const bool plugin =
            !(streamline && streamline[0] == '0') &&
            GetFileAttributesW((Common::RytyExeDirW() + L"dlss\\sl.dlss.dll").c_str()) !=
                INVALID_FILE_ATTRIBUTES;
        const bool temporal = env && (env[0] == '0' || env[0] == '1')
                                  ? env[0] == '1'
                                  : ConfigFlag("dlss_enabled", false) && plugin &&
                                        !ConfigFlag("dlssg_enabled", false) &&
                                        !ConfigFlag("framegen_enabled", false);
        const char* neo = std::getenv("SHADGT_NEO");
        const char* tv = std::getenv("SHADGT_NEO_TV");
        const bool pro_4k =
            neo && neo[0] == '1' && neo[1] == '\0' && !(tv && std::string_view{tv} == "1080");
        if (!temporal || pro_4k) {
            return;
        }
    }
    // FEAT-GT7-821: the flag's distance from its first writer, 1.73's and 1.71's
    const u8 far_1 = Gt7Is173() ? 0xdd : 0xed, far_2 = Gt7Is173() ? 0x48 : 0x1d;
    const u8 far_3 = Gt7Is173() ? 0x10 : 0xae, far_4 = Gt7Is173() ? 0x05 : 0x04;
    const Patch patches[] = {
        {Gt7Place{0x181bc7c, 0x16b638c}, {0x20, 0xd0, 0x88, 0x05, far_1, far_2, far_3, far_4},
         {0xb0, 0x01, 0x88, 0x05, far_1, far_2, far_3, far_4},
         "DLSS-GT7-005 4K interface images (1/2)"},
        {Gt7Place{0x18f3751, 0x1792bb1}, {0x20, 0xca, 0x40, 0x38, 0xd6, 0x0f, 0x85, 0xc2, 0x02, 0x00, 0x00},
         {0xb2, 0x01, 0x40, 0x38, 0xd6, 0x0f, 0x85, 0xc2, 0x02, 0x00, 0x00},
         "DLSS-GT7-005 4K interface images (2/2)"},
    };
    const u64 flag_rva = Gt7Place{0x62fda71, 0x67bac71};
    // Both writers and the flag are checked before anything changes: another executable must not
    // get half of this.
    for (const Patch& patch : patches) {
        if (!ReadableRange(base + patch.rva, patch.original.size()) ||
            std::memcmp(base + patch.rva, patch.original.data(), patch.original.size()) != 0) {
            std::fprintf(stderr,
                         "[patch] DLSS-GT7-005 4K interface images: the bytes at %#llx differ, "
                         "not applied\n",
                         static_cast<unsigned long long>(patch.rva));
            return;
        }
    }
    if (!ReadableRange(base + flag_rva, 1) || base[flag_rva] > 1) {
        std::fprintf(stderr, "[patch] DLSS-GT7-005 4K interface images: the flag is unreadable or "
                             "not a flag, not applied\n");
        return;
    }
    for (const Patch& patch : patches) {
        if (!Apply(base, patch)) {
            return;
        }
    }
    DWORD old_protect = 0;
    if (VirtualProtect(base + flag_rva, 1, PAGE_READWRITE, &old_protect)) {
        base[flag_rva] = 1;
        DWORD ignored = 0;
        VirtualProtect(base + flag_rva, 1, old_protect, &ignored);
        std::fprintf(stderr, "[patch] DLSS-GT7-005: the game's 4K interface images are selected\n");
    }
}

void InstallMirrorHalfRate(u8* base) {
    bool wanted = ConfigFlag("mirror_half_rate", false);
    if (const char* env = std::getenv("SHADGT_MIRROR_HALF")) {
        wanted = env[0] == '1';
    }
    if (!wanted) {
        return;
    }
    bool temporal = ConfigFlag("dlss_enabled", false);
    if (const char* overrideMode = std::getenv("SHADGT_DLSS_TEMPORAL")) {
        temporal = std::strcmp(overrideMode, "1") == 0;
    }
    // FSR-200: temporal FSR reconstructs from the same scene, so it needs the same continuity.
    bool fsrTemporal = ConfigFlag("fsr_enabled", false) && ConfigFlag("fsr3_enabled", true) &&
                       ConfigFlag("fsr_temporal", true);
    if (const char* overrideMode = std::getenv("SHADGT_FSR_TEMPORAL")) {
        fsrTemporal = overrideMode[0] == '1';
    }
    if (temporal || fsrTemporal) {
        std::fprintf(stderr, "[patch] GTS-008: half-rate mirror disabled for temporal %s motion continuity\n",
                     temporal ? "DLSS" : "FSR");
        return;
    }
    constexpr u64 kSite = 0x111011a; // RVA of "cmp byte ptr [r13+0x5a8], 0"
    static const u8 kOriginal[] = {0x41, 0x80, 0xbd, 0xa8, 0x05, 0x00, 0x00, 0x00};
    u8* site = base + kSite;
    if (std::memcmp(site, kOriginal, sizeof(kOriginal)) != 0) {
        std::fprintf(stderr, "[patch] GTS-008: original bytes differ, not applied\n");
        return;
    }
    u8* stub = AllocNear(base);
    if (!stub) {
        std::fprintf(stderr, "[patch] GTS-008: no memory near the game's code\n");
        return;
    }
    // cmp byte [r13+0x5a8],0 ; jne skip ; xor byte [rip+toggle],1 ; ret ; skip: ret ; toggle: 0
    const u8 code[] = {0x41, 0x80, 0xbd, 0xa8, 0x05, 0x00, 0x00, 0x00, // +0  cmp
                       0x75, 0x08,                                     // +8  jne +18
                       0x80, 0x35, 0x02, 0x00, 0x00, 0x00, 0x01,       // +10 xor [rip+2],1
                       0xc3,                                           // +17 ret (ZF from xor)
                       0xc3,                                           // +18 ret (ZF=0: skip)
                       0x00};                                          // +19 toggle
    std::memcpy(stub, code, sizeof(code));
    u8 call[8] = {0xe8, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const s32 rel = static_cast<s32>(reinterpret_cast<s64>(stub) - reinterpret_cast<s64>(site + 5));
    std::memcpy(call + 1, &rel, 4);
    Apply(base, Patch{kSite, {std::begin(kOriginal), std::end(kOriginal)},
                      {std::begin(call), std::end(call)}, "GTS-008 rear-view mirror at half rate"});
}

namespace {
using TelemetryUpdateFn = void(PS4_SYSV_ABI*)(void*, void*);
TelemetryUpdateFn g_telemetry_update{};
void PS4_SYSV_ABI TelemetryUpdateHook(void* service, void* context) {
    g_telemetry_update(service, context);
    const auto* packet = static_cast<const u8*>(service) + 0x1dc;
    Vulkan::RytyDlssG::PublishTelemetry(packet);
    Input::TriggerFeedback::Publish(packet);
    Input::TelemetryHaptics::Publish(packet);
}
void InstallTriggerTelemetry(u8* base) {
    // CUSA03220 v1.69: SimulatorInterface::update virtual slot, converter RVA.
    // Validate both the slot and packet-builder magic before touching the table.
    auto* slot = reinterpret_cast<TelemetryUpdateFn*>(base + 0x2858390);
    auto original = reinterpret_cast<TelemetryUpdateFn>(base + 0x68cf20);
    const u8 magic[] = {0xc7, 0x87, 0xdc, 0x01, 0, 0, 0x30, 0x53, 0x37, 0x47};
    if (*slot != original || std::memcmp(base + 0x68cf53, magic, sizeof(magic)) != 0) return;
    // FEAT-GTS-436: always installed: telemetry haptics need it too (their launcher sliders turn
    // them off), and SHADGT_ADAPTIVE_TRIGGERS=0 still releases the triggers in the input bridge.
    DWORD protection;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) return;
    g_telemetry_update = original;
    *slot = &TelemetryUpdateHook;
    DWORD ignored;
    VirtualProtect(slot, sizeof(*slot), protection, &ignored);
}

// GT7 (CUSA24769 v1.71, v1.73): the same Simulator Interface packet (magic, layout and the service's
// +0x1dc offset as GT Sport's), from GT7's own SimulatorInterface::update; on while the launcher's
// trigger strength slider is above 0%. xacidr4inx's trigger feedback, ported.
TelemetryUpdateFn g_telemetry_update_gt7{};
void PS4_SYSV_ABI TelemetryUpdateHookGt7(void* service, void* context) {
    RytyRig::BeforeUpdate(); // FEAT-GT7-793
    g_telemetry_update_gt7(service, context);
    const auto* packet = static_cast<const u8*>(service) + 0x1dc;
    RytyRig::Publish(packet);
    // FIX-GT7-197: DLSS frame generation runs only while this packet says the car is on track;
    // without it, GT7 kept frame generation suspended in races (RyGT #122).
    Vulkan::RytyDlssG::PublishTelemetry(packet);
    Input::TriggerFeedback::Publish(packet);
    Input::TelemetryHaptics::Publish(packet);
    static const bool log = [] {
        const char* env = std::getenv("SHADGT_ADAPTIVE_TRIGGERS_LOG");
        return env && env[0] == '1';
    }();
    static u64 calls = 0;
    if (log && ++calls % 30 == 1) {
        float speed = 0;
        std::memcpy(&speed, packet + 0x4c, sizeof(speed));
        u32 id = 0;
        u16 flags = 0;
        float omega = 0, radius = 0;
        std::memcpy(&id, packet + 0x70, sizeof(id));
        std::memcpy(&flags, packet + 0x8e, sizeof(flags));
        std::memcpy(&omega, packet + 0xa4, sizeof(omega));
        std::memcpy(&radius, packet + 0xb4, sizeof(radius));
        // Wheel speed against car speed: lock (below 1) and spin (above 1), the worst wheel.
        float lock = 0, spin = 0;
        for (int i = 0; i < 4 && speed > 1; ++i) {
            float w = 0, r = 0;
            std::memcpy(&w, packet + 0xa4 + 4 * i, sizeof(w));
            std::memcpy(&r, packet + 0xb4 + 4 * i, sizeof(r));
            const float ratio = std::abs(w) * r / speed;
            lock = std::max(lock, 1 - ratio);
            spin = std::max(spin, ratio - 1);
        }
        std::fprintf(stderr, "[triggers] GT7 telemetry #%llu: packet %u flags %#x speed %.1f m/s "
                     "throttle %u brake %u wheel0 %.1f rad/s r %.3f lock %.3f spin %.3f\n",
                     static_cast<unsigned long long>(calls), id, flags, speed, packet[0x91],
                     packet[0x92], omega, radius, lock, spin);
    }
}
void InstallTriggerTelemetryGt7(u8* base) {
    // Converter RVAs: the virtual slot and the update function; its packet-magic store is at
    // +0x43. FIX-GT7-296: v1.73 moved both, so the hook (and with it the DualSense telemetry
    // haptics, adaptive triggers and in-race DLSS frame generation) never installed there.
    struct Site {
        u64 slot, update;
    };
    static constexpr Site kSites[] = {{0x53efcb0, 0x1d10f10},  // v1.71
                                      {0x57ebb60, 0x1b2bd00}}; // v1.73
    const u8 magic[] = {0xc7, 0x87, 0xdc, 0x01, 0, 0, 0x30, 0x53, 0x37, 0x47};
    // FIX-GT7-030: this runs for every title: another executable may have no readable page there.
    const auto readable = [](const u8* address, size_t size) {
        MEMORY_BASIC_INFORMATION info{};
        constexpr DWORD ReadAccess = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                     PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                     PAGE_EXECUTE_WRITECOPY;
        return VirtualQuery(address, &info, sizeof(info)) != 0 && info.State == MEM_COMMIT &&
               (info.Protect & ReadAccess) != 0 && (info.Protect & PAGE_GUARD) == 0 &&
               address + size <= static_cast<const u8*>(info.BaseAddress) + info.RegionSize;
    };
    TelemetryUpdateFn* slot = nullptr;
    TelemetryUpdateFn original{};
    for (const Site& site : kSites) {
        auto* candidate = reinterpret_cast<TelemetryUpdateFn*>(base + site.slot);
        auto update = reinterpret_cast<TelemetryUpdateFn>(base + site.update);
        if (readable(base + site.slot, sizeof(*candidate)) && *candidate == update &&
            readable(base + site.update + 0x43, sizeof(magic)) &&
            std::memcmp(base + site.update + 0x43, magic, sizeof(magic)) == 0) {
            slot = candidate;
            original = update;
            break;
        }
    }
    if (!slot) return;
    // FEAT-GTS-436: always installed, for the telemetry haptics and the adaptive triggers; the
    // launcher's sliders scale or silence each effect while the game runs, and
    // SHADGT_ADAPTIVE_TRIGGERS=0 still releases the triggers in the input bridge.
    DWORD protection;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) return;
    g_telemetry_update_gt7 = original;
    *slot = &TelemetryUpdateHookGt7;
    DWORD ignored;
    VirtualProtect(slot, sizeof(*slot), protection, &ignored);
    std::fprintf(stderr, "[triggers] GT7 adaptive triggers on (telemetry hook installed)\n");
}

} // namespace

namespace {
// DIAG-161: GT Sport's fatal-error routine (eboot 0x1796f70: source file, line, message) throws the
// error that ends the game: a script's System.ErrorAbort, a failed native assert. The game shows
// the message nowhere and then shuts down as if the player quit (a player's window closed right
// after the boot screen with nothing in the logs). Its entry now prints the message to stderr
// first. The message is the game's string: an 8-byte header, then the text inline (capacity under
// 16) or a pointer to it, the size at +0x18 and the capacity at +0x20.
constexpr u64 kFatalError = 0x1796f70;
constexpr u8 kFatalErrorPrologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                      0x56, 0x41, 0x55, 0x41, 0x54, 0x53};

void PS4_SYSV_ABI FatalErrorHook(const char* file, s32 line, const u8* message) {
    static std::atomic<u32> reported{0};
    if (reported++ >= 20) {
        return;
    }
    char where[256] = "?";
    if (file) {
        for (size_t i = 0; i + 1 < sizeof(where) && Core::RytyMemory::GuardedCopy(where + i, file + i, 1); ++i) {
            if (where[i] == 0) {
                break;
            }
            where[i + 1] = 0;
        }
    }
    char text[2048] = "";
    u64 header[5] = {};
    if (message && Core::RytyMemory::GuardedCopy(header, message, sizeof(header))) {
        const u64 size = std::min<u64>(header[3], sizeof(text) - 1);
        const char* data = header[4] >= 0x10 ? reinterpret_cast<const char*>(header[1])
                                             : reinterpret_cast<const char*>(message + 8);
        if (size != 0 && Core::RytyMemory::GuardedCopy(text, data, size)) {
            text[size] = 0;
        }
    }
    std::fprintf(stderr, "[game] fatal error at %s(%d): %s\n", where, line, text);
    std::fflush(stderr);
}

void InstallFatalErrorDiag(u8* base) {
    u8* entry = base + kFatalError + kTextRvaShift;
    if (std::memcmp(entry, kFatalErrorPrologue, sizeof(kFatalErrorPrologue)) != 0) {
        std::fprintf(stderr, "[patch] DIAG-161: original bytes differ, not applied\n");
        return;
    }
    u8* stub = AllocNear(base);
    if (!stub) {
        std::fprintf(stderr, "[patch] DIAG-161: no memory near the game's code\n");
        return;
    }
    // Saves the argument registers, calls the hook with the stack aligned, restores them, runs the
    // 13 prologue bytes the jump replaced and jumps back after them.
    std::vector<u8> code = {0x57, 0x56, 0x52, 0x51, 0x41, 0x50, 0x41, 0x51, // push rdi..r9
                            0x48, 0x83, 0xec, 0x08,                         // sub rsp, 8
                            0x48, 0xb8};                                    // mov rax, imm64
    const u64 hook = reinterpret_cast<u64>(&FatalErrorHook);
    code.insert(code.end(), reinterpret_cast<const u8*>(&hook), reinterpret_cast<const u8*>(&hook) + 8);
    code.insert(code.end(), {0xff, 0xd0,                                    // call rax
                             0x48, 0x83, 0xc4, 0x08,                        // add rsp, 8
                             0x41, 0x59, 0x41, 0x58, 0x59, 0x5a, 0x5e, 0x5f}); // pop r9..rdi
    code.insert(code.end(), std::begin(kFatalErrorPrologue), std::end(kFatalErrorPrologue));
    code.insert(code.end(), {0xff, 0x25, 0, 0, 0, 0});                      // jmp [rip]
    const u64 back = reinterpret_cast<u64>(entry + sizeof(kFatalErrorPrologue));
    code.insert(code.end(), reinterpret_cast<const u8*>(&back), reinterpret_cast<const u8*>(&back) + 8);
    std::memcpy(stub, code.data(), code.size());
    FlushInstructionCache(GetCurrentProcess(), stub, code.size());
    u8 jump[sizeof(kFatalErrorPrologue)];
    std::memset(jump, 0x90, sizeof(jump));
    jump[0] = 0xe9;
    const s32 rel = static_cast<s32>(stub - (entry + 5));
    std::memcpy(jump + 1, &rel, 4);
    DWORD old_protect = 0;
    if (!VirtualProtect(entry, sizeof(jump), PAGE_EXECUTE_READWRITE, &old_protect)) {
        return;
    }
    std::memcpy(entry, jump, sizeof(jump));
    DWORD ignored = 0;
    VirtualProtect(entry, sizeof(jump), old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(jump));
    std::fprintf(stderr, "[patch] DIAG-161 fatal-error message applied at %#llx\n",
                 static_cast<unsigned long long>(kFatalError));
}
} // namespace

// GTS-009 (UI-HIRES): the game's 4K UI images. The UI resolution flag ([0x143056f29], "4K output
// and not the override at [0x143056f2b]") is set at its two writers instead, so the menus and the
// HUD load their _4K packs (twice the image detail) while the game renders at 1080 Pro. Drawn at
// the window size by UI-HIRES, they are sharp at 1440 and above. With GPU.ui_hires or
// SHADGT_UI_4K_IMAGES=1 (=0 off).
void InstallUi4kImages(u8* base) {
    bool wanted = ConfigFlag("ui_hires", false);
    if (const char* env = std::getenv("SHADGT_UI_4K_IMAGES")) {
        wanted = env[0] == '1';
    }
    if (!wanted) {
        return;
    }
    // and al, dl -> mov al, 1; and cl, dl -> mov cl, 1
    Apply(base, Patch{0xe548e2, {0x20, 0xd0}, {0xb0, 0x01}, "GTS-009 4K UI images (1/2)"});
    Apply(base, Patch{0xf387b2, {0x20, 0xd1}, {0xb1, 0x01}, "GTS-009 4K UI images (2/2)"});
}

// The page handoff closes the keyboard even when no dialog was opened.
// Calling the original close in state zero waits 300 yields before cleanup.
using OskCloseFn = void(PS4_SYSV_ABI*)(u64);
OskCloseFn g_osk_close{};

void PS4_SYSV_ABI CloseOskIfActive(u64 keyboard) {
    u32 state{};
    if (Core::RytyMemory::GuardedCopy(&state,
            reinterpret_cast<const void*>(keyboard + 0xf4), sizeof(state)) && state == 0) {
        return;
    }
    // Preserve active, pending and error-state shutdown, including unreadable state.
    g_osk_close(keyboard);
}

void InstallIdleKeyboardClose(u8* base) {
    Native::NearCode code{base};
    constexpr std::array<u8, 6> prologue{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    g_osk_close = reinterpret_cast<OskCloseFn>(Native::HookEntry(
        code, base, 0xf345a0, prologue, reinterpret_cast<void*>(&CloseOskIfActive),
        "idle keyboard close"));
}

// Menu CPU snapshots are unsafe during every native race session, including
// attract replays which can reuse scripts without updating the project hint.
using SnapshotSessionFn = void(PS4_SYSV_ABI*)(u64, u64, s32, u64);
Native::MenuSnapshotSession g_snapshot_session;
SnapshotSessionFn g_snapshot_start{}, g_snapshot_end{};
bool g_snapshot_session_ready = false; // Installed before game threads start.
void PS4_SYSV_ABI SnapshotStart(u64 result, u64 self, s32 argc, u64 argv) {
    g_snapshot_session.Begin();
    g_snapshot_start(result, self, argc, argv);
}
void PS4_SYSV_ABI SnapshotEnd(u64 result, u64 self, s32 argc, u64 argv) {
    const auto token = g_snapshot_session.Ending();
    g_snapshot_end(result, self, argc, argv);
    g_snapshot_session.End(token);
}
void InstallMenuSnapshotSessionGuard(u8* base) {
    Native::NearCode code{base};
    constexpr u8 prologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    g_snapshot_start = reinterpret_cast<SnapshotSessionFn>(Native::HookEntry(
        code, base, 0x3e1900, prologue, reinterpret_cast<void*>(&SnapshotStart), "menu snapshot session start"));
    g_snapshot_end = reinterpret_cast<SnapshotSessionFn>(Native::HookEntry(
        code, base, 0x3e1b00, prologue, reinterpret_cast<void*>(&SnapshotEnd), "menu snapshot session end"));
    g_snapshot_session_ready = g_snapshot_start && g_snapshot_end;
}

// The icon capture script calls Begin before scheduling any image/mask work and
// End in its cleanup. End alone is not completion: the PNG save runs on a job.
// Keep every producer required until that job has returned with terminal state 12.
// Unknown/aborted captures retain the previous conservative menu policy.
using IconCaptureFn = void(PS4_SYSV_ABI*)(u64);
Native::MenuCaptureCompileGuard g_capture_compiles;
IconCaptureFn g_icon_begin{}, g_icon_end{}, g_icon_save{};
bool g_scoped_menu_compiles = false; // Set before game threads start.
u64 g_icon_capture_vtable{};
u64 g_icon_owner_vtable{};
std::mutex g_icon_lifecycle_mutex;

bool RetainIconCapture(u64 owner) {
    u64 vtable{};
    u32 strong{};
    if (!owner || !Core::RytyMemory::GuardedCopy(&vtable, reinterpret_cast<void*>(owner), sizeof(vtable)) ||
        vtable != g_icon_owner_vtable ||
        !Core::RytyMemory::GuardedCopy(&strong, reinterpret_cast<void*>(owner + 8), sizeof(strong)) ||
        strong == 0 || strong >= (1u << 30)) return false;
    // The controller owns this shared block throughout its Begin callback.
    std::atomic_ref<u32>{*reinterpret_cast<u32*>(owner + 8)}.fetch_add(1, std::memory_order_seq_cst);
    return true;
}

void ReleaseIconCapture(u64 owner) {
    // Matches the verified game's shared-owner release sequence. The retained
    // strong reference keeps both the object and this control block alive.
    const auto* vtable = *reinterpret_cast<const u64* const*>(owner);
    if (std::atomic_ref<u32>{*reinterpret_cast<u32*>(owner + 8)}.fetch_sub(1, std::memory_order_seq_cst) == 1) {
        reinterpret_cast<IconCaptureFn>(vtable[0])(owner);
        if (std::atomic_ref<u32>{*reinterpret_cast<u32*>(owner + 12)}.fetch_sub(1, std::memory_order_seq_cst) == 1)
            reinterpret_cast<IconCaptureFn>(vtable[1])(owner);
    }
}

void PS4_SYSV_ABI IconCaptureBegin(u64 controller) {
    // End and a replacing Begin must not drop the controller's shared owner
    // between copying the pair and taking our reference. Save completion does
    // not acquire this mutex, so a waiting End cannot block the save worker.
    std::scoped_lock lifecycle_lock{g_icon_lifecycle_mutex};
    const bool tracked = g_capture_compiles.Begin(reinterpret_cast<void*>(controller));
    g_icon_begin(controller);
    std::array<u64, 2> capture{};
    u64 vtable{};
    bool pinned = false;
    if (tracked && Core::RytyMemory::GuardedCopy(capture.data(),
            reinterpret_cast<void*>(controller + 0x2950), sizeof(capture)) && capture[0] &&
        Core::RytyMemory::GuardedCopy(&vtable, reinterpret_cast<void*>(capture[0]), sizeof(vtable)) &&
        vtable == g_icon_capture_vtable) {
        pinned = RetainIconCapture(capture[1]);
    }
    if (tracked && !g_capture_compiles.Attach(reinterpret_cast<void*>(controller),
            pinned ? reinterpret_cast<void*>(capture[0]) : nullptr,
            pinned ? reinterpret_cast<void*>(capture[1]) : nullptr) && pinned) {
        ReleaseIconCapture(capture[1]);
    }
#ifndef NDEBUG
    std::fprintf(stderr, "[capture-compile] begin controller=%llx object=%llx retained=%d\n",
                 controller, capture[0], pinned);
#endif
}

void PS4_SYSV_ABI IconCaptureSave(u64 object) {
    const auto token = g_capture_compiles.StartSave(reinterpret_cast<void*>(object));
    g_icon_save(object);
    // A tracked Begin retained an engine owner. Even an early/cancelled End
    // cannot destroy it underneath this final read. Early worker returns do
    // not write state 12 and must keep the conservative policy.
    u32 state{};
    const bool saved = token && Core::RytyMemory::GuardedCopy(&state,
        reinterpret_cast<void*>(object + 0x3f8), sizeof(state)) && state == 12;
    g_capture_compiles.CompleteSave(reinterpret_cast<void*>(object), token, saved);
#ifndef NDEBUG
    std::fprintf(stderr, "[capture-compile] save object=%llx generation=%llu state=%u\n", object, token, state);
#endif
}

void PS4_SYSV_ABI IconCaptureEnd(u64 controller) {
    std::scoped_lock lifecycle_lock{g_icon_lifecycle_mutex};
    // The game can observe state 12 just before the save wrapper publishes its
    // completion. Keep its owner alive until that publication; never wait forever
    // if this is an interrupted capture or an unsupported scheduling path.
    const bool saved = g_capture_compiles.WaitForSave(reinterpret_cast<void*>(controller),
                                                     std::chrono::milliseconds{250});
    std::array<u64, 2> capture{};
    if (!Core::RytyMemory::GuardedCopy(capture.data(),
            reinterpret_cast<void*>(controller + 0x2950), sizeof(capture)) || !capture[0] || !capture[1])
        g_capture_compiles.Attach(nullptr, nullptr); // Uncertain owner: retain the pin and wait policy.
    g_icon_end(controller);
    if (g_capture_compiles.End(reinterpret_cast<void*>(controller), reinterpret_cast<void*>(capture[0]),
                              reinterpret_cast<void*>(capture[1])))
        ReleaseIconCapture(capture[1]);
#ifndef NDEBUG
    std::fprintf(stderr, "[capture-compile] end controller=%llx saved=%d continuing=%d\n",
                 controller, saved, g_capture_compiles.CanContinue());
#else
    (void)saved;
#endif
}

void InstallScopedMenuCompiles(u8* base) {
    const char* enabled = std::getenv("SHADGT_CAPTURE_SCOPED_MENUS");
    if (enabled && std::strcmp(enabled, "0") == 0) return;
    // Verify implementation-specific fields and virtual entries, not just the
    // common function prologue. Unsupported game versions retain menu waits.
    const auto matches = [&](u64 rva, std::span<const u8> expected) {
        std::array<u8, 64> actual{};
        return expected.size() <= actual.size() &&
               Core::RytyMemory::GuardedCopy(actual.data(), base + rva, expected.size()) &&
               std::equal(expected.begin(), expected.end(), actual.begin());
    };
    constexpr u8 begin_field[]{0x48,0x8d,0xb7,0x6c,0x29,0,0};
    constexpr u8 end_field[]{0xc7,0x87,0x68,0x29,0,0,3,0,0,0};
    constexpr u8 save_field[]{0x48,0x8b,0x87,0x80,3,0,0,0x48,0x3b,0x87,0x88,3,0,0};
    constexpr u8 terminal[]{0x41,0xc7,0x84,0x24,0xf8,3,0,0,12,0,0,0};
    constexpr u8 prologue[]{0x55,0x48,0x89,0xe5,0x41,0x57};
    u64 save_entry{};
    std::array<u64, 2> owner_entries{};
    if (!matches(0x5652b0, prologue) || !matches(0x5651e0, prologue) ||
        !matches(0x56c7e0, prologue) || !matches(0x5652cb, begin_field) ||
        !matches(0x565202, end_field) || !matches(0x56c802, save_field) ||
        !matches(0x56d69e, terminal) ||
        !Core::RytyMemory::GuardedCopy(&save_entry, base + 0x28443d0 + 0x40, sizeof(save_entry)) ||
        save_entry != reinterpret_cast<u64>(base + 0x56c400) ||
        !Core::RytyMemory::GuardedCopy(owner_entries.data(), base + 0x2844398, sizeof(owner_entries)) ||
        owner_entries[0] != reinterpret_cast<u64>(base + 0x56e4b0) ||
        owner_entries[1] != reinterpret_cast<u64>(base + 0x56e4c0)) {
        g_capture_compiles.ConfigureReady(false);
        std::fprintf(stderr, "[capture-compile] unsupported capture implementation; retaining menu waits\n");
        return;
    }
    Native::NearCode code{base};
    g_icon_begin = reinterpret_cast<IconCaptureFn>(Native::HookEntry(code, base, 0x5552b0,
        prologue, reinterpret_cast<void*>(&IconCaptureBegin), "icon capture compile begin"));
    g_icon_end = reinterpret_cast<IconCaptureFn>(Native::HookEntry(code, base, 0x5551e0,
        prologue, reinterpret_cast<void*>(&IconCaptureEnd), "icon capture compile end"));
    g_icon_save = reinterpret_cast<IconCaptureFn>(Native::HookEntry(code, base, 0x55c7e0,
        prologue, reinterpret_cast<void*>(&IconCaptureSave), "icon capture save completion"));
    g_icon_capture_vtable = reinterpret_cast<u64>(base + 0x28443d0);
    g_icon_owner_vtable = reinterpret_cast<u64>(base + 0x2844398);
    g_scoped_menu_compiles = g_icon_begin && g_icon_end && g_icon_save;
    g_capture_compiles.ConfigureReady(g_scoped_menu_compiles);
    std::fprintf(stderr, "[capture-compile] scoped menu compiles %s\n",
                 g_scoped_menu_compiles ? "ready" : "unavailable; retaining menu waits");
}

// FIX-SGT-049: while GT Sport renders a photo, every draw and dispatch waits for its pipeline
// (Native::MenuCompileMustWait): with cold shaders some were skipped and the first photo was
// saved black, or with its channels mixed up. The game counts each photo in at its takePhoto
// command and out once the picture is encoded or its files are written, in two places:
// - A replay's photo mode, the framework's command (0x621860): lock inc [framework + 0x82e1c]
//   at 0x621d16, lock dec at 0x624df0 in the notification that encodes the JPEG XR; the script's
//   isUnderPhotoRendering reads the same count. The framework object is the first word of the
//   handle the game stores at 0x2bf5e48 when it starts (0x606ba1).
// - The Scapes editor, its stage's own command (0x6a2f80): three lock inc [stage + 0xc18] at
//   0x6a3256/64/72 (picture, preview, data), one lock dec per file written at 0x6a42ca. That
//   command is reached through a table filled at start, so its entry is hooked to learn the
//   stage, [[this] + 8], kept while photo mode lasts (the stage goes with the editor).
// Anything in doubt reads "no photo": other code bytes leave that watch off, a count out of range
// is not a photo, and a race never reads them (photos are taken in the photo project, out of
// races). A count the game never brings back keeps the editor waiting for new pipelines, as every
// menu did before the scoped capture guard, until photo mode ends (Scapes) or for good (replay
// photo mode); races are not affected. SHADGT_PHOTO_PIPELINE_WAIT=0: off.
std::atomic<const u8*> g_photo_handle_slot{nullptr};
using StagePhotoFn = void(PS4_SYSV_ABI*)(u64, u64);
StagePhotoFn g_stage_take_photo{};

void PS4_SYSV_ABI StageTakePhoto(u64 self, u64 args) {
    u64 owner = 0, stage = 0;
    if (self &&
        Core::RytyMemory::GuardedCopy(&owner, reinterpret_cast<const void*>(self), sizeof(owner)) &&
        owner &&
        Core::RytyMemory::GuardedCopy(&stage, reinterpret_cast<const void*>(owner + 8), sizeof(stage)) &&
        stage && g_photo_stage.exchange(stage, std::memory_order_relaxed) != stage) {
#ifdef SHADGT_DIAGNOSTICS
        std::fprintf(stderr, "[patch] FIX-SGT-049 Scapes photo: stage %llx\n",
                     static_cast<unsigned long long>(stage));
#endif
    }
    g_stage_take_photo(self, args);
}

void InstallPhotoCaptureWatch(u8* base) {
    const char* enabled = std::getenv("SHADGT_PHOTO_PIPELINE_WAIT");
    const bool gts = Common::CurrentGameSerial() == "CUSA03220";
    if (enabled && enabled[0] == '0') {
        if (gts) std::fprintf(stderr, "[patch] FIX-SGT-049 photo capture wait off (SHADGT_PHOTO_PIPELINE_WAIT=0)\n");
        return;
    }
    const auto matches = [&](u64 rva, std::span<const u8> expected) {
        std::array<u8, 16> actual{};
        return expected.size() <= actual.size() &&
               Core::RytyMemory::GuardedCopy(actual.data(), base + rva, expected.size()) &&
               std::equal(expected.begin(), expected.end(), actual.begin());
    };
    constexpr u8 store_handle[]{0x4c, 0x89, 0x35, 0xa0, 0xf2, 0x5e, 0x02}; // mov [rip+..], r14
    constexpr u8 count_in[]{0xf0, 0xff, 0x80, 0x1c, 0x2e, 0x08, 0x00};      // lock inc [rax+0x82e1c]
    constexpr u8 count_out[]{0xf0, 0xff, 0x88, 0x1c, 0x2e, 0x08, 0x00};     // lock dec [rax+0x82e1c]
    if (matches(0x606ba1, store_handle) && matches(0x621d16, count_in) &&
        matches(0x624df0, count_out)) {
        g_photo_handle_slot.store(base + 0x606ba8 + 0x25ef2a0, std::memory_order_release); // 0x2bf5e48
    }
    constexpr u8 prologue[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    constexpr u8 stage_owner[]{0x48, 0x8b, 0x07, 0x48, 0x8b, 0x48, 0x08};  // mov rax,[rdi]; mov rcx,[rax+8]
    constexpr u8 stage_in[]{0xf0, 0xff, 0x80, 0x18, 0x0c, 0x00, 0x00};     // lock inc [rax+0xc18]
    constexpr u8 stage_out[]{0xf0, 0xff, 0x88, 0x18, 0x0c, 0x00, 0x00};    // lock dec [rax+0xc18]
    if (matches(0x6a2f80, prologue) && matches(0x6a2fa3, stage_owner) &&
        matches(0x6a3256, stage_in) && matches(0x6a3264, stage_in) &&
        matches(0x6a3272, stage_in) && matches(0x6a42ca, stage_out)) {
        Native::NearCode code{base};
        g_stage_take_photo = reinterpret_cast<StagePhotoFn>(Native::HookEntry(
            code, base, 0x6a2f80 - Native::kEbootToExe, prologue,
            reinterpret_cast<void*>(&StageTakePhoto), "Scapes photo command"));
    }
    const bool replay = g_photo_handle_slot.load(std::memory_order_relaxed) != nullptr;
    const bool scapes = g_stage_take_photo != nullptr;
    if (gts || replay || scapes) {
        std::fprintf(stderr, "[patch] FIX-SGT-049 photo capture wait: replay photo mode %s, Scapes %s\n",
                     replay ? "ready" : "off (unknown code)", scapes ? "ready" : "off (unknown code)");
    }
}

// Diagnostic comparison: keep output/UI at 1080p while the allocator experiment
// supplies 540p scene targets. This scoped helper already supports separate scene
// scale inputs; its default 1:1 scale otherwise expands scene logical viewports.
using SceneViewportFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64,
                                         float, float, float, float, float, float, u64, u64);
SceneViewportFn g_scene_viewport{};
void PS4_SYSV_ABI MatchExperimentalSceneViewport(
    u64 self, u64 output, u64 auxiliary, u64 scene, u64 depth, u64 motion,
    float x, float y, float width, float height, float scene_x, float scene_y,
    u64 extra_a, u64 extra_b) {
    static const u32 scene_width = Vulkan::RytySceneSize().width;   // WIDE-001
    static const u32 scene_height = Vulkan::RytySceneSize().height;
    u32 output_extent{}, scene_extent{};
    // These are verified color-target hint fields, not guessed ImageInfo offsets.
    if (output && scene && scene_x == 1.0f && scene_y == 1.0f &&
        Core::RytyMemory::GuardedCopy(&output_extent,
            reinterpret_cast<const void*>(output + 0x44), sizeof(output_extent)) &&
        Core::RytyMemory::GuardedCopy(&scene_extent,
            reinterpret_cast<const void*>(scene + 0x44), sizeof(scene_extent)) &&
        output_extent == 0x04380780 && scene_width >= 320 && scene_width <= 7680 &&
        scene_height >= 180 && scene_height <= 2160 &&
        scene_extent == ((scene_height << 16) | scene_width)) {
        scene_x = float(scene_width) / 1920.f;
        scene_y = float(scene_height) / 1080.f;
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            std::fprintf(stderr, "[resolution] scene viewport %ux%u; game composition 1920x1080\n", scene_width, scene_height);
        }
    }
    g_scene_viewport(self, output, auxiliary, scene, depth, motion,
                     x, y, width, height, scene_x, scene_y, extra_a, extra_b);
}
// GTSport's history builder scales its region dimensions but keeps the output
// origin in 1080p coordinates. Scale those local X/Y values before history writes
// and copy UVs are generated; leave the output object's UI placement unchanged.
void InstallSceneHistoryOrigins(u8* base) {
    const u32 width = Vulkan::RytySceneSize().width; // WIDE-001
    const u32 height = Vulkan::RytySceneSize().height;
    if (width < 320 || width > 7680 || height < 180 || height > 2160 ||
        (width == 1920 && height == 1080)) return;
    const std::array<u8, 6> original_x{0x48,0x8b,0x03,0x48,0x89,0xdf};
    const std::array<u8, 8> original_y{0x48,0x89,0x84,0x24,0xb0,0,0,0};
    constexpr u64 x_rva = Native::kEbootToExe + 0x197f3bc;
    constexpr u64 y_rva = Native::kEbootToExe + 0x197f3cc;
    if (std::memcmp(base + x_rva, original_x.data(), original_x.size()) ||
        std::memcmp(base + y_rva, original_y.data(), original_y.size())) {
        std::fprintf(stderr, "[resolution] history origin signatures differ; not applied\n");
        return;
    }
    Native::NearCode origin_code{base};
    const auto prepare = [&](u64 rva, std::span<const u8> original, float scale, bool y) {
        auto bytes = Native::SceneHistoryOriginCode((height << 16) | width, scale, y);
        bytes.insert(bytes.end(), original.begin(), original.end());
        bytes.insert(bytes.end(), {0xff,0x25,0,0,0,0});
        const u64 back = reinterpret_cast<u64>(base + rva + original.size());
        const auto* address = reinterpret_cast<const u8*>(&back);
        bytes.insert(bytes.end(), address, address + 8);
        u8* stub = origin_code.Alloc(bytes.size());
        if (!stub) return std::vector<u8>{};
        std::memcpy(stub, bytes.data(), bytes.size());
        FlushInstructionCache(GetCurrentProcess(), stub, bytes.size());
        const s64 distance = stub - (base + rva + 5);
        if (distance != s32(distance)) return std::vector<u8>{};
        std::vector<u8> jump(original.size(), 0x90); jump[0] = 0xe9;
        const s32 relative = s32(distance); std::memcpy(jump.data() + 1, &relative, 4);
        return jump;
    };
    const auto x = prepare(x_rva, original_x, float(width) / 1920.f, false);
    const auto y = prepare(y_rva, original_y, float(height) / 1080.f, true);
    if (x.empty() || y.empty()) return;
    if (!Apply(base, {x_rva, {original_x.begin(),original_x.end()}, x, "scene history X origin"})) return;
    if (!Apply(base, {y_rva, {original_y.begin(),original_y.end()}, y, "scene history Y origin"}))
        Apply(base, {x_rva, x, {original_x.begin(),original_x.end()}, "restore history X origin"});
}
// FEAT-GT7-194: GT7's scene render scale. GT7 has its own: a render settings object made once
// (exe 0x27a2990, kept at 0x6415300) whose float at +0x28 (1.0, never changed by the game) the
// scene passes read (exe 0x1eef329, 0x20aad4f, 0x371a6e9) and hand to the scene viewport setup
// (0x27128c0, GT Sport's 0x18d2cb0 with more arguments) as its X and Y scale. The scene is then
// drawn into that part of the 1080p targets and the game's own passes (TAA, history, the
// composition) read it from there, so the targets keep their size and nothing else is patched.
// One scale for both axes: SHADGT_SCENE_HEIGHT / 1080 (the width must be 16:9 of it).
namespace Gt7SceneScale {
constexpr Gt7Place kSettingsMake{0x27a2990, 0x25006f0}; // exe RVA
constexpr Gt7Place kSettingsSlot{0x6415300, 0x68cc460}; // exe RVA of the pointer the maker stores
constexpr u8 kMakePrologue[]{0x55, 0x48, 0x89, 0xe5, 0x53, 0x50}; // push rbp; mov rbp,rsp; push rbx; push rax
constexpr u8 kMakeStore[]{0x48, 0x89, 0x1d, 0x37, 0x29, 0xc7, 0x03}; // 0x27a29c2: mov [rip+..], rbx
constexpr u8 kMakeStore173[]{0x48, 0x89, 0x1d, 0x37, 0xbd, 0x3c, 0x04}; // FEAT-GT7-821: 0x2500722
constexpr u8 kScaleRead[]{0xc5, 0xfa, 0x10, 0x40, 0x28};                // vmovss xmm0, [rax+0x28]
using MakeFn = void(PS4_SYSV_ABI*)();
MakeFn g_make{};
u8* g_base{};
float g_scale = 1.0f;

void PS4_SYSV_ABI Make() {
    g_make();
    u64 settings{};
    if (Core::RytyMemory::GuardedCopy(&settings, g_base + kSettingsSlot, sizeof(settings)) &&
        settings) {
        float original{};
        auto* field = reinterpret_cast<float*>(settings + 0x28);
        if (Core::RytyMemory::GuardedCopy(&original, field, sizeof(original)) && original == 1.0f) {
            *field = g_scale;
            std::fprintf(stderr, "[patch] FEAT-GT7-194 scene render scale %.4f set\n", g_scale);
            return;
        }
        std::fprintf(stderr, "[patch] FEAT-GT7-194 scene scale field is %f, not 1; left as it is\n",
                     original);
    }
}

void Install(u8* base) {
    const char* enabled = std::getenv("SHADGT_EXPERIMENTAL_SCENE_VIEWPORT");
    if (!enabled || std::strcmp(enabled, "1") != 0) {
        return;
    }
    const char* w = std::getenv("SHADGT_SCENE_WIDTH");
    const char* h = std::getenv("SHADGT_SCENE_HEIGHT");
    const u32 width = w ? u32(std::strtoul(w, nullptr, 10)) : 960u;
    const u32 height = h ? u32(std::strtoul(h, nullptr, 10)) : 540u;
    if (height < 180 || height >= 1080 || width < 320 || width >= 1920 ||
        std::abs(s64(width) * 9 - s64(height) * 16) > 16 * 9) {
        std::fprintf(stderr, "[patch] FEAT-GT7-194: scene %ux%u is not a 16:9 size from 320x180 to "
                             "below 1920x1080; GT7 renders its scene at 1920x1080\n", width, height);
        return;
    }
    const auto matches = [&](u64 rva, std::span<const u8> expected) {
        return std::memcmp(base + rva, expected.data(), expected.size()) == 0;
    };
    if (!matches(kSettingsMake, kMakePrologue) ||
        !matches(Gt7Place{0x27a29c2, 0x2500722}, Gt7Bytes(kMakeStore, kMakeStore173)) ||
        !matches(Gt7Place{0x1eef329, 0x1d0b603}, kScaleRead) ||
        !matches(Gt7Place{0x20aad4f, 0x1e9a02f}, kScaleRead) ||
        !matches(Gt7Place{0x371a6e9, 0x38a8779}, kScaleRead)) {
        std::fprintf(stderr, "[patch] FEAT-GT7-194: render settings code differs (another GT7 "
                             "version); scene render scale not applied\n");
        return;
    }
    g_base = base;
    g_scale = float(height) / 1080.0f;
    Native::NearCode code{base};
    g_make = reinterpret_cast<MakeFn>(Native::HookEntry(
        code, base, kSettingsMake - Native::kEbootToExe, kMakePrologue,
        reinterpret_cast<void*>(&Make), "FEAT-GT7-194 render settings"));
    if (g_make) {
        std::fprintf(stderr, "[patch] FEAT-GT7-194 GT7 scene %ux%u (scale %.4f), output and UI "
                             "1920x1080\n", u32(std::lround(1920 * g_scale)), height, g_scale);
    }
}
} // namespace Gt7SceneScale

void InstallExperimentalSceneViewport(u8* base) {
    if (Common::IsGt7()) {
        Gt7SceneScale::Install(base); // FEAT-GT7-194; GT Sport's sites below are not GT7's
        return;
    }
    const char* enabled = std::getenv("SHADGT_EXPERIMENTAL_SCENE_VIEWPORT");
    if ((!enabled || std::strcmp(enabled, "1") != 0) && !Vulkan::RytyWideScene()) return;
    if (Vulkan::RytySceneSize().width == 0) return;
    InstallSceneHistoryOrigins(base);
    Native::NearCode code{base};
    constexpr std::array<u8, 6> original{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    g_scene_viewport = reinterpret_cast<SceneViewportFn>(Native::HookEntry(
        code, base, 0x18d2cb0, original,
        reinterpret_cast<void*>(&MatchExperimentalSceneViewport), "experimental scene viewport scale"));
}

// GTS 1.69 registers a 1080p display on a Pro 1080p TV, but normally allocates a UHD flip
// buffer. The True wide viewport uses the 1080p display extent to identify its scene draws.
// Select the visible dimensions for the flip buffer too. The game selects its Pro effects
// separately, before this pair of conditional moves.
static void SetWidePro1080Flip(u8* base) {
    const char* setting = std::getenv("RYGT_GTS_WIDE_PRO_FLIP");
    if (Ryty::GetProMode() != Ryty::ProMode::Neo1080 || (setting && setting[0] == '0')) {
        return;
    }
    const std::vector<u8> original{
        0xb8, 0x00, 0x0f, 0x00, 0x00,       // mov eax, 3840
        0x41, 0xbf, 0x80, 0x07, 0x00, 0x00, // mov r15d, 1920
        0x41, 0xbc, 0x38, 0x04, 0x00, 0x00, // mov r12d, 1080
        0x44, 0x0f, 0x44, 0xf8,             // cmovz r15d, eax
        0xb8, 0x70, 0x08, 0x00, 0x00,       // mov eax, 2160
        0x44, 0x0f, 0x44, 0xe0,             // cmovz r12d, eax
    };
    auto replacement = original;
    constexpr u32 width = 1920, height = 1080;
    std::memcpy(replacement.data() + 1, &width, sizeof(width));
    std::memcpy(replacement.data() + 22, &height, sizeof(height));
    Apply(base, Patch{0x1c6dee0, original, replacement, "True wide Pro TV 1080p flip 1920x1080"});
}

// WIDE-001: the scene allocated at the screen's shape. The same three sites the launcher's scene
// render scale patches (RenderResolution.cs), from the game's bytes or from the launcher's.
static void InstallWideSceneAllocation(u8* base) {
    if (!Vulkan::RytyWideScene() ||
        (Vulkan::RytyTallScreen() && !Vulkan::RytyTallNativeScene()) || // FEAT-SGT-203/210
        (!Vulkan::RytyUpscale::DlssLayout().Wide() && !ConfigFlag("wide_scene_alloc", true))) {
        return;
    }
    const auto [width, height] = Vulkan::RytySceneSize();
    if (!width || !height) {
        return;
    }
    const auto le = [](u32 value) {
        std::array<u8, 4> bytes{};
        std::memcpy(bytes.data(), &value, 4);
        return bytes;
    };
    const auto current = [&](u64 rva, size_t size) {
        return std::vector<u8>(base + rva, base + rva + size);
    };
    // mov rcx, (height << 32) | width
    auto size_from = current(0x1988ad3, 10);
    if (size_from[0] != 0x48 || size_from[1] != 0xb9) {
        std::fprintf(stderr, "[patch] WIDE-001: scene size site differs; not applied\n");
        return;
    }
    std::vector<u8> size_to{0x48, 0xb9};
    for (const u8 b : le(width)) size_to.push_back(b);
    for (const u8 b : le(height)) size_to.push_back(b);
    // mov ecx, [rip+...] (the game) or mov ecx, imm32; nop (the launcher) -> mov ecx, imm32; nop
    const auto one = [&](u64 rva, std::array<u8, 6> original, u32 value) {
        auto from = current(rva, 6);
        const bool game = std::equal(from.begin(), from.end(), original.begin());
        const bool launcher = from[0] == 0xb9 && from[5] == 0x90;
        if (!game && !launcher) {
            return std::optional<Patch>{};
        }
        std::vector<u8> to{0xb9};
        for (const u8 b : le(value)) to.push_back(b);
        to.push_back(0x90);
        return std::optional<Patch>{Patch{rva, from, to, fmt::format("WIDE-001 scene {}", value)}};
    };
    const auto w = one(0x1988ab0, {0x8b, 0x0d, 0x72, 0xea, 0x23, 0x01}, width);
    const auto h = one(0x1988ab9, {0x8b, 0x0d, 0x6d, 0xea, 0x23, 0x01}, height);
    if (!w || !h) {
        std::fprintf(stderr, "[patch] WIDE-001: scene width/height sites differ; not applied\n");
        return;
    }
    if (size_from != size_to) {
        Apply(base, Patch{0x1988ad3, size_from, size_to,
                          fmt::format("WIDE-001 scene allocation {}x{}", width, height)});
    }
    if (w->original != w->replacement) Apply(base, *w);
    if (h->original != h->replacement) Apply(base, *h);
    SetWidePro1080Flip(base);
}

static void ApplyEnvironmentPatches(u8* base) {
    char buffer[4096];
    const DWORD length = GetEnvironmentVariableA("SHADGT_PATCH", buffer, sizeof(buffer));
    if (length == 0 || length >= sizeof(buffer)) {
        return;
    }
    std::string list{buffer, length};
    size_t start = 0;
    while (start < list.size()) {
        const size_t end = std::min(list.find(',', start), list.size());
        const std::string item = list.substr(start, end - start);
        const size_t a = item.find(':');
        const size_t b = item.find(':', a + 1);
        if (a != std::string::npos && b != std::string::npos) {
            Patch patch{std::strtoull(item.substr(0, a).c_str(), nullptr, 16),
                        ParseHex(item.substr(a + 1, b - a - 1)), ParseHex(item.substr(b + 1)),
                        "SHADGT_PATCH " + item.substr(0, a)};
            Apply(base, patch);
        }
        start = end + 1;
    }
}
void InstallPhotoExport(); // GTS-010, gts_photo_export.cpp
void InstallFileShareDelete(); // GTS-014, gts_file_share.cpp
void InstallReadRetry(); // FIX-GT7-905, gts_file_share.cpp

// GTS-012: a retail build. pdiext::MProductInformation::GetVersionBuild (eboot 0x10c5500) looks up
// "VersionBuild" in the game's product information, and in this build it says "debug". The
// scripts compare it with "debug" to switch on developer features: the Scapes spot page showed its
// debug layer (red "WWWWWWWWWW" Meta ID / Regist ID fields and "* 0"), and Photo mode has ten such
// checks too. The lookup's key becomes its default "no-build" (lea rdi points at that string), so
// the lookup misses and returns "no-build", which is not "debug". SHADGT_DEBUG_BUILD=1 keeps "debug".
void InstallRetailBuild(u8* base) {
    if (const char* env = std::getenv("SHADGT_DEBUG_BUILD"); env && env[0] == '1') {
        return;
    }
    // lea rdi, [rip+0xdd6595] ("VersionBuild") -> lea rdi, [rip+0xdd65a2] ("no-build")
    Apply(base, Patch{0x10c552d, {0x48, 0x8d, 0x3d, 0x95, 0x65, 0xdd, 0x00},
                      {0x48, 0x8d, 0x3d, 0xa2, 0x65, 0xdd, 0x00}, "GTS-012 retail build (VersionBuild)"});
    // FIX-GT7-300, 1.73: the lookup is inlined in five places, so the value itself ("debug", eboot 0x5cfc750,
    // 32 bytes before the next field) becomes "release", as 1.71's eboot ships it. Without this
    // 1.73 shows the in-race "Detailed Settings (Debug Only)" and sky debug menus, the reward
    // debug toasts and the placeholder text in the Cafe menu books.
    Apply(base, Patch{0x5d0c750, {0x64, 0x65, 0x62, 0x75, 0x67, 0x00, 0x00, 0x00},
                      {0x72, 0x65, 0x6c, 0x65, 0x61, 0x73, 0x65, 0x00},
                      "GTS-012 retail build (1.73 VersionBuild)"});
}

// FEAT-GT7-301, 1.73 only, opt-in: the game's Settings > Debug tab (add tickets, cars and so on),
// which 1.71 showed with the patch's former "Debug Settings" group (eboot 0x157b9b0 -> xor eax,
// eax; ret). The Adhoc bindings IsDebugSettingEnable (eboot 0x252ca0) and IsDebugSettingAvailable
// (0x267d40) answer true; with the retail build (GTS-012) the in-race debug menus stay hidden.
// SHADGT_DEBUG_SETTINGS=1: on.
void InstallDebugSettingsTab(u8* base) {
    if (const char* env = std::getenv("SHADGT_DEBUG_SETTINGS"); !(env && env[0] == '1')) {
        return;
    }
    // Checked up to the call: push rbp; mov rbp, rsp; push rbx; push rax; mov rbx, rdi;
    // mov rdi, [rsi]; call <impl>. The first 6 bytes become *out = 1; mov al, 1; ret.
    const auto patch = [base](u64 rva, std::vector<u8> call, const char* name) {
        std::vector<u8> original{0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89, 0xfb, 0x48, 0x8b, 0x3e};
        original.insert(original.end(), call.begin(), call.end());
        std::vector<u8> yes = original;
        const u8 head[] = {0xc6, 0x07, 0x01, 0xb0, 0x01, 0xc3};
        std::copy(std::begin(head), std::end(head), yes.begin());
        Apply(base, Patch{rva, original, yes, name});
    };
    patch(0x262ca0, {0xe8, 0x2f, 0xb7, 0x6e, 0x03}, "1.73 Settings debug tab (IsDebugSettingEnable)");
    patch(0x277d40, {0xe8, 0x7f, 0x7d, 0x68, 0x03}, "1.73 Settings debug tab (IsDebugSettingAvailable)");
}

// FEAT-GT7-311: GT7 1.73 starts straight to the menus. Two checks in the boot script's native code,
// each applied only where the bytes match (1.71 and other builds are untouched):
// - The opening-movie option (eboot 0x2da5630: mov rax, [rax+0x18]; mov al, [rax+0x1c];
//   mov [rbx], al) decides both the PlayStation Studios clip and the opening movie. It now always
//   reads off (xor eax, eax; mov [rbx], al; nop). The short SIE logo still shows while the game
//   loads, and Options > opening movie shows Off.
// - A new save's first-start Music Rally flag (eboot 0x2db9cac: and ebx, 0x20; shr ebx, 5) now
//   reads as done (and ebx, 0), so a new save goes from the display settings and the start menu
//   to the World Map. Finishing the rally only clears this flag, so the save stays valid; a save
//   made with it reaches the Music Rally once if the switch is later turned off.
// SHADGT_GT7_SKIP_INTRO=0: off.
void InstallGt7SkipIntro(u8* base) {
    if (const char* env = std::getenv("SHADGT_GT7_SKIP_INTRO"); env && env[0] == '0') {
        return;
    }
    Apply(base, Patch{0x2db5630, {0x48, 0x8b, 0x40, 0x18, 0x8a, 0x40, 0x1c, 0x88, 0x03},
                      {0x48, 0x8b, 0x40, 0x18, 0x31, 0xc0, 0x88, 0x03, 0x90},
                      "FEAT-GT7-311 1.73 skip the opening movies"});
    Apply(base, Patch{0x2dc9cac, {0x83, 0xe3, 0x20, 0xc1, 0xeb, 0x05, 0x89, 0xd8},
                      {0x83, 0xe3, 0x00, 0xc1, 0xeb, 0x05, 0x89, 0xd8},
                      "FEAT-GT7-311 1.73 skip the first-start Music Rally"});
}

// FEAT-GT7-322: GT7 without spectators. The course set-up (eboot 1.71 0x2394460, 1.73 0x20bd980)
// loads the crowd's models and positions only when its caller asks for them: test r14d, r14d;
// je past the load. That je is now always taken, which is the game's own way of loading a course
// with no crowd: the crowd object stays empty, and everything that updates or draws it checks for
// that first. Nothing of it is loaded, animated, culled or drawn. Read when a track loads, so it
// takes effect from the next one. Crowds a menu scene loads by itself (Crowd2Component) stay.
// SHADGT_GT7_NO_SPECTATORS=1 (the Graphics page's "Spectators: Off"): on.
void InstallGt7NoSpectators(u8* base) {
    if (!Common::IsGt7()) return;
    if (const char* env = std::getenv("SHADGT_GT7_NO_SPECTATORS"); !(env && env[0] == '1')) {
        return;
    }
    // From the test r14d, r14d up to the arguments of the load; the same bytes in both versions.
    const std::vector<u8> original{0x45, 0x85, 0xf6, 0x74, 0x5a, 0x80, 0xbd, 0xf0, 0xfe, 0xff, 0xff, 0x00,
                                   0x74, 0x51, 0x48, 0x8b, 0x3b, 0x8a, 0x4d, 0x40, 0x8a, 0x45, 0x38};
    std::vector<u8> skip = original;
    skip[3] = 0xeb; // je -> jmp
    for (const u32 rva : {0x23a4553u /* 1.71 */, 0x20cda73u /* 1.73 */}) {
        if (ReadableRange(base + rva, original.size()) &&
            std::memcmp(base + rva, original.data(), original.size()) == 0) {
            Apply(base, Patch{rva, original, skip, "FEAT-GT7-322 no spectators"});
            return;
        }
    }
    std::fprintf(stderr, "[patch] GT7 no spectators: unsupported executable, not applied\n");
}

// FEAT-GT7-349: GT7's units of measurement, chosen by the player. The game keeps seven numbers (speed,
// power, torque, fuel use, temperature, size, weight) that every page and the HUD ask for the value and its
// label. Only the game's language sets them (eboot 1.71 0x33ab400, 1.73 0x34d0490), at the end of the
// function that takes a new language. That last jump now goes to a stub: the game's own function first,
// then the chosen units over it. The scripts' own setters (MUnit::SetUnitOf...) leave a chosen unit alone.
// Units that are not chosen stay as the language has them.
// SHADGT_GT7_UNITS=speed:mph;power:kw;... (the Display page's Units).
struct Gt7UnitChoice {
    std::string_view kind, name;
    u8 field, value; ///< the number's place among the seven, and what it becomes
};
constexpr Gt7UnitChoice kGt7UnitChoices[] = {
    {"speed", "kmh", 0, 0},      {"speed", "mph", 0, 1},      {"power", "ps", 1, 0},
    {"power", "hp", 1, 1},       {"power", "kw", 1, 2},       {"torque", "kgfm", 2, 0},
    {"torque", "ftlb", 2, 1},    {"torque", "nm", 2, 2},      {"fuel", "kml", 3, 0},
    {"fuel", "mpg_us", 3, 1},    {"fuel", "mpg_uk", 3, 2},    {"fuel", "l100km", 3, 3},
    {"temperature", "c", 4, 1},  {"temperature", "f", 4, 2},  {"size", "mm", 5, 0},
    {"size", "in", 5, 1},        {"weight", "kg", 6, 0},      {"weight", "lbs", 6, 1},
};

void InstallGt7Units(u8* base) {
    const char* env = std::getenv("SHADGT_GT7_UNITS");
    if (!env || !env[0] || !Common::IsGt7()) return;
    std::array<int, 7> chosen;
    chosen.fill(-1);
    bool any = false;
    for (std::string_view rest{env}; !rest.empty();) {
        const std::string_view entry = rest.substr(0, rest.find(';'));
        rest.remove_prefix(std::min(rest.size(), entry.size() + 1));
        const size_t colon = entry.find(':');
        const auto* const found = std::ranges::find_if(kGt7UnitChoices, [&](const Gt7UnitChoice& unit) {
            return colon != entry.npos && entry.substr(0, colon) == unit.kind && entry.substr(colon + 1) == unit.name;
        });
        if (found == std::end(kGt7UnitChoices)) {
            std::fprintf(stderr, "[patch] FEAT-GT7-349: unknown unit \"%.*s\"\n", static_cast<int>(entry.size()),
                         entry.data());
            continue;
        }
        chosen[found->field] = found->value;
        any = true;
    }
    if (!any) return;

    const bool v173 = Gt7Is173();
    const u32 language_jump = v173 ? 0x34e05a4 : 0x33bb514; // jmp to the function below
    const u32 by_language = v173 ? 0x34e0490 : 0x33bb400;   // void(int language): sets all seven
    const u32 units = v173 ? 0x5d67298 : 0x5963668;         // the seven numbers
    const u32 setters = v173 ? 0x1902ec0 : 0x1a61bb0;       // four setters, 16 bytes each
    const u32 hp_labels = v173 ? 0x5919000 : 0x54f6310;     // const char*[27], one a language
    const auto relative = [](u64 to, u64 after) {
        std::array<u8, 4> bytes;
        const s32 distance = static_cast<s32>(static_cast<s64>(to) - static_cast<s64>(after));
        std::memcpy(bytes.data(), &distance, 4);
        return bytes;
    };
    const auto append = [](std::vector<u8>& code, const auto& bytes) {
        code.insert(code.end(), std::begin(bytes), std::end(bytes));
    };

    // The setters: mov rax, [rsi]; mov eax, [rax]; mov [unit], eax; ret. In this order.
    constexpr u8 kSetterFields[] = {1, 4, 2, 0};
    std::vector<Patch> patches;
    for (u32 i = 0; i < std::size(kSetterFields); ++i) {
        const u8 field = kSetterFields[i];
        const u32 rva = setters + 16 * i;
        std::vector<u8> original{0x48, 0x8b, 0x06, 0x8b, 0x00, 0x89, 0x05};
        append(original, relative(units + 4 * field, rva + 11));
        original.push_back(0xc3);
        if (chosen[field] < 0) continue;
        std::vector<u8> kept = original;
        std::fill(kept.begin() + 5, kept.begin() + 11, u8{0x90});
        patches.push_back({rva, original, kept, "FEAT-GT7-349 a script's unit setter"});
    }
    std::vector<u8> jump{0xe9};
    append(jump, relative(by_language, language_jump + 5));
    constexpr u8 kByLanguage[] = {0x83, 0xff, 0x01, 0x75, 0x22, 0xc5, 0xf8, 0x57, 0xc0};
    const auto matches = [&](u32 rva, std::span<const u8> bytes) {
        return ReadableRange(base + rva, bytes.size()) && std::memcmp(base + rva, bytes.data(), bytes.size()) == 0;
    };
    if (!matches(language_jump, jump) || !matches(by_language, kByLanguage) ||
        !std::ranges::all_of(patches, [&](const Patch& patch) { return matches(patch.rva, patch.original); })) {
        std::fprintf(stderr, "[patch] FEAT-GT7-349 units: unsupported executable, not applied\n");
        return;
    }

    u8* const stub = AllocNear(base);
    if (!stub) {
        std::fprintf(stderr, "[patch] FEAT-GT7-349: no memory near the game's code, not applied\n");
        return;
    }
    const auto address = [](const u8* at) { return reinterpret_cast<u64>(at); };
    std::vector<u8> code{0x48, 0x83, 0xec, 0x08, 0xe8}; // sub rsp, 8; call by_language
    append(code, relative(address(base + by_language), address(stub) + code.size() + 4));
    append(code, std::array<u8, 4>{0x48, 0x83, 0xc4, 0x08}); // add rsp, 8
    for (u32 field = 0; field < chosen.size(); ++field) {
        if (chosen[field] < 0) continue;
        append(code, std::array<u8, 2>{0xc7, 0x05}); // mov dword [unit], value
        append(code, relative(address(base + units + 4 * field), address(stub) + code.size() + 8));
        append(code, std::array<u8, 4>{static_cast<u8>(chosen[field]), 0, 0, 0});
    }
    code.push_back(0xc3);
    std::memcpy(stub, code.data(), code.size());
    DWORD previous = 0;
    if (!VirtualProtect(stub, 0x1000, PAGE_EXECUTE_READ, &previous)) {
        std::fprintf(stderr, "[patch] FEAT-GT7-349: stub not executable, not applied\n");
        VirtualFree(stub, 0, MEM_RELEASE);
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), stub, code.size());
    std::vector<u8> to_stub{0xe9};
    append(to_stub, relative(address(stub), address(base + language_jump + 5)));
    if (!Apply(base, Patch{language_jump, jump, to_stub, "FEAT-GT7-349 the chosen units"})) return;
    for (const Patch& patch : patches) Apply(base, patch);

    // The game has no label for HP in four of its languages, whose own unit is another: the first one's.
    if (chosen[1] == 1 && ReadableRange(base + hp_labels, 27 * 8)) {
        const auto label = [&](u32 language) {
            std::vector<u8> bytes(8);
            std::memcpy(bytes.data(), base + hp_labels + 8 * language, 8);
            return bytes;
        };
        for (u32 language = 20; language < 24; ++language) {
            const char* text = nullptr;
            std::memcpy(&text, label(language).data(), 8);
            if (!ReadableRange(text, 1) || text[0] != '\0') continue;
            Apply(base, Patch{hp_labels + 8 * language, label(language), label(0), "FEAT-GT7-349 the label HP"});
        }
    }
}

// PERF-GT7-113: GT7's file cipher. The game decrypts what it reads (ChaCha20: 20 rounds, a 32-bit
// block counter in state word 12, 16 state words at +8 of the cipher object) one 64-byte block at
// a time and XORs the keystream one byte at a time: while a race loads its file thread (FexpR)
// spends ~65% of its time there (1.44 s frame after Enter on Monza: ~0.9 s of it). The same
// cipher here makes 8 blocks at once (AVX2, or 4 with SSE) and XORs 8 bytes at a time, with the
// same output and the same counter left in the object. Hooked where the default and the custom
// seek paths join (the three instructions moved to the stub are position independent), so a
// cipher object with its own block-step method still runs the game's code. Applied only when the
// function's bytes are the expected ones and the self-test passes. SHADGT_FAST_CIPHER=0: off.
// SHADGT_FAST_CIPHER_VERIFY=<n>: the first n calls also run the game's own code on a copy of the
// data and compare. SHADGT_DIAG_CIPHER=1: calls, MB and time a second on stderr.
namespace Gt7Cipher {

constexpr Gt7Place kXor{0x3326e10, 0x3446eb0};         // void xor(Cipher* self, u8* data, s64 size, u64 offset)
constexpr Gt7Place kLoop{0x3326f4b, 0x3446feb};        // keystream merge and the byte loop
constexpr Gt7Place kJoin{0x3326e50, 0x3446ef0};        // the block computation, after the seek
constexpr Gt7Place kResume{0x3326e5f, 0x3446eff};      // after the three loads moved to the stub
constexpr Gt7Place kEpilogue{0x3327092, 0x3447132};    // stack check and return
constexpr Gt7Place kDefaultSeek{0x2bec400, 0x294ba40}; // vtable +0x8 that the code inlines
constexpr Gt7Place kDefaultNext{0x2bec410, 0x294ba50}; // vtable +0x10 that the code inlines

constexpr u8 kEntryBytes[] = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83,
    0xec, 0x48, 0x4c, 0x8b, 0x35, 0xb8, 0x7e, 0x24, 0x02, 0x4c, 0x8d, 0x0d, 0xd1, 0x55, 0x8c,
    0xff, 0x49, 0x8b, 0x06, 0x48, 0x89, 0x45, 0xd0, 0x48, 0x89, 0xc8, 0x4c, 0x8b, 0x07, 0x48,
    0xc1, 0xe8, 0x06, 0x4d, 0x8b, 0x40, 0x08, 0x4d, 0x39, 0xc8, 0x0f, 0x85, 0xa1, 0x02, 0x00,
    0x00, 0x89, 0x47, 0x38, 0xc5, 0xfa, 0x6f, 0x47, 0x08, 0xc5, 0xfa, 0x6f, 0x4f, 0x18, 0xc5,
    0xfa, 0x6f, 0x57, 0x28, 0xc5, 0xfa, 0x6f, 0x5f, 0x38, 0xc5, 0x7a, 0x6f, 0x0d, 0xa4, 0xb4,
    0xc1, 0x00, 0xc5, 0x79, 0x6f, 0x15, 0x4c, 0x53, 0xc2, 0x00};
constexpr u8 kLoopBytes[] = {
    0xc5, 0xd9, 0xfe, 0xc0, 0x48, 0x85, 0xd2, 0xc5, 0xc9, 0xfe, 0xc9, 0xc5, 0xd1, 0xfe, 0xd2,
    0xc5, 0xc1, 0xfe, 0xdb, 0xc5, 0xfa, 0x7f, 0x45, 0x90, 0xc5, 0xfa, 0x7f, 0x4d, 0xa0, 0xc5,
    0xfa, 0x7f, 0x55, 0xb0, 0xc5, 0xfa, 0x7f, 0x5d, 0xc0, 0x0f, 0x8e, 0x1a, 0x01, 0x00, 0x00,
    0x48, 0x01, 0xf2, 0x83, 0xe1, 0x3f, 0x4c, 0x8d, 0x3d, 0x8b, 0x54, 0x8c, 0xff, 0x8a, 0x44,
    0x0d, 0x90, 0x30, 0x06, 0x48, 0x83, 0xf9, 0x3f, 0x0f, 0x83, 0x15, 0x01, 0x00, 0x00, 0x48,
    0xff, 0xc1, 0x48, 0xff, 0xc6, 0x48, 0x39, 0xd6, 0x72, 0xe5, 0xe9, 0xed, 0x00, 0x00, 0x00};
constexpr u8 kTailBytes[] = {
    0x49, 0x8b, 0x06, 0x48, 0x3b, 0x45, 0xd0, 0x75, 0x4c, 0x48, 0x83, 0xc4, 0x48, 0x5b, 0x41,
    0x5c, 0x41, 0x5d, 0x41, 0x5e, 0x41, 0x5f, 0x5d, 0xc3, 0x48, 0x8b, 0x07, 0x48, 0x8b, 0x40,
    0x10, 0x4c, 0x39, 0xf8, 0x75, 0x5b, 0xff, 0x47, 0x38, 0xc5, 0xfa, 0x6f, 0x47, 0x08, 0xc5,
    0xfa, 0x6f, 0x4f, 0x18, 0xc5, 0xfa, 0x6f, 0x57, 0x28, 0xc5, 0xfa, 0x6f, 0x5f, 0x38, 0xb8,
    0x0a, 0x00, 0x00, 0x00, 0xc5, 0xf9, 0x6f, 0xfb, 0xc5, 0xf9, 0x6f, 0xea, 0xc5, 0xf9, 0x6f,
    0xf1, 0xc5, 0xf9, 0x6f, 0xe0, 0xe9, 0xbe, 0xfe, 0xff, 0xff, 0xe8, 0xb4, 0x18, 0xa3, 0x00,
    0x0f, 0x0b};
// FEAT-GT7-821: the same code in 1.73; only the distances differ.
constexpr u8 kEntryBytes173[] = {
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83,
    0xec, 0x48, 0x4c, 0x8b, 0x35, 0x28, 0x3d, 0x55, 0x02, 0x4c, 0x8d, 0x0d, 0x71, 0x4b, 0x50,
    0xff, 0x49, 0x8b, 0x06, 0x48, 0x89, 0x45, 0xd0, 0x48, 0x89, 0xc8, 0x4c, 0x8b, 0x07, 0x48,
    0xc1, 0xe8, 0x06, 0x4d, 0x8b, 0x40, 0x08, 0x4d, 0x39, 0xc8, 0x0f, 0x85, 0xa1, 0x02, 0x00,
    0x00, 0x89, 0x47, 0x38, 0xc5, 0xfa, 0x6f, 0x47, 0x08, 0xc5, 0xfa, 0x6f, 0x4f, 0x18, 0xc5,
    0xfa, 0x6f, 0x57, 0x28, 0xc5, 0xfa, 0x6f, 0x5f, 0x38, 0xc5, 0x7a, 0x6f, 0x0d, 0x04, 0x93,
    0xd6, 0x00, 0xc5, 0x79, 0x6f, 0x15, 0x0c, 0x51, 0xd7, 0x00};
constexpr u8 kLoopBytes173[] = {
    0xc5, 0xd9, 0xfe, 0xc0, 0x48, 0x85, 0xd2, 0xc5, 0xc9, 0xfe, 0xc9, 0xc5, 0xd1, 0xfe, 0xd2,
    0xc5, 0xc1, 0xfe, 0xdb, 0xc5, 0xfa, 0x7f, 0x45, 0x90, 0xc5, 0xfa, 0x7f, 0x4d, 0xa0, 0xc5,
    0xfa, 0x7f, 0x55, 0xb0, 0xc5, 0xfa, 0x7f, 0x5d, 0xc0, 0x0f, 0x8e, 0x1a, 0x01, 0x00, 0x00,
    0x48, 0x01, 0xf2, 0x83, 0xe1, 0x3f, 0x4c, 0x8d, 0x3d, 0x2b, 0x4a, 0x50, 0xff, 0x8a, 0x44,
    0x0d, 0x90, 0x30, 0x06, 0x48, 0x83, 0xf9, 0x3f, 0x0f, 0x83, 0x15, 0x01, 0x00, 0x00, 0x48,
    0xff, 0xc1, 0x48, 0xff, 0xc6, 0x48, 0x39, 0xd6, 0x72, 0xe5, 0xe9, 0xed, 0x00, 0x00, 0x00};
constexpr u8 kTailBytes173[] = {
    0x49, 0x8b, 0x06, 0x48, 0x3b, 0x45, 0xd0, 0x75, 0x4c, 0x48, 0x83, 0xc4, 0x48, 0x5b, 0x41,
    0x5c, 0x41, 0x5d, 0x41, 0x5e, 0x41, 0x5f, 0x5d, 0xc3, 0x48, 0x8b, 0x07, 0x48, 0x8b, 0x40,
    0x10, 0x4c, 0x39, 0xf8, 0x75, 0x5b, 0xff, 0x47, 0x38, 0xc5, 0xfa, 0x6f, 0x47, 0x08, 0xc5,
    0xfa, 0x6f, 0x4f, 0x18, 0xc5, 0xfa, 0x6f, 0x57, 0x28, 0xc5, 0xfa, 0x6f, 0x5f, 0x38, 0xb8,
    0x0a, 0x00, 0x00, 0x00, 0xc5, 0xf9, 0x6f, 0xfb, 0xc5, 0xf9, 0x6f, 0xea, 0xc5, 0xf9, 0x6f,
    0xf1, 0xc5, 0xf9, 0x6f, 0xe0, 0xe9, 0xbe, 0xfe, 0xff, 0xff, 0xe8, 0x24, 0x11, 0xb8, 0x00,
    0x0f, 0x0b};

using XorFn = void(PS4_SYSV_ABI*)(void*, u8*, s64, u64);
XorFn g_original = nullptr;
u64 g_default_seek = 0;
bool g_avx2 = false;
bool g_stats = false;
std::atomic<s64> g_verify_left{0};
std::atomic<u64> g_verify_same{0}, g_verify_differ{0}, g_verify_ns_original{0},
    g_verify_ns_fast{0}, g_verify_bytes{0};
thread_local bool t_in_original = false;
std::atomic<u64> g_calls{0}, g_bytes{0}, g_ns{0}, g_last_report{0};

#define RYGT_CHACHA_QR(a, b, c, d)                                                                 \
    a += b;                                                                                        \
    d ^= a;                                                                                        \
    d = (d << 16) | (d >> 16);                                                                     \
    c += d;                                                                                        \
    b ^= c;                                                                                        \
    b = (b << 12) | (b >> 20);                                                                     \
    a += b;                                                                                        \
    d ^= a;                                                                                        \
    d = (d << 8) | (d >> 24);                                                                      \
    c += d;                                                                                        \
    b ^= c;                                                                                        \
    b = (b << 7) | (b >> 25);

#define RYGT_CHACHA_ROUNDS(x)                                                                      \
    for (int round = 0; round < 10; ++round) {                                                     \
        RYGT_CHACHA_QR(x[0], x[4], x[8], x[12])                                                    \
        RYGT_CHACHA_QR(x[1], x[5], x[9], x[13])                                                    \
        RYGT_CHACHA_QR(x[2], x[6], x[10], x[14])                                                   \
        RYGT_CHACHA_QR(x[3], x[7], x[11], x[15])                                                   \
        RYGT_CHACHA_QR(x[0], x[5], x[10], x[15])                                                   \
        RYGT_CHACHA_QR(x[1], x[6], x[11], x[12])                                                   \
        RYGT_CHACHA_QR(x[2], x[7], x[8], x[13])                                                    \
        RYGT_CHACHA_QR(x[3], x[4], x[9], x[14])                                                    \
    }

// One block: the 16 words of the object with `counter` in word 12.
void Block(const u32* state, u32 counter, u8* out) {
    u32 s[16];
    std::memcpy(s, state, sizeof(s));
    s[12] = counter;
    u32 x[16];
    std::memcpy(x, s, sizeof(x));
    RYGT_CHACHA_ROUNDS(x)
    for (int j = 0; j < 16; ++j) {
        x[j] += s[j];
    }
    std::memcpy(out, x, 64);
}

// N blocks with counters counter..counter+N-1 (32-bit wrap, like the game), one vector lane each.
template <int N>
[[gnu::always_inline]] inline void Blocks(const u32* state, u32 counter, u8* out) {
    typedef u32 V __attribute__((vector_size(N * 4)));
    V s[16], x[16];
    for (int j = 0; j < 16; ++j) {
        for (int lane = 0; lane < N; ++lane) {
            s[j][lane] = state[j];
        }
    }
    for (int lane = 0; lane < N; ++lane) {
        s[12][lane] = counter + static_cast<u32>(lane);
    }
    for (int j = 0; j < 16; ++j) {
        x[j] = s[j];
    }
    RYGT_CHACHA_ROUNDS(x)
    u32 words[16][N];
    for (int j = 0; j < 16; ++j) {
        x[j] += s[j];
        std::memcpy(words[j], &x[j], sizeof(words[j]));
    }
    u32* out32 = reinterpret_cast<u32*>(out);
    for (int lane = 0; lane < N; ++lane) {
        for (int j = 0; j < 16; ++j) {
            out32[lane * 16 + j] = words[j][lane];
        }
    }
}

[[gnu::always_inline]] inline void XorBytes(u8* data, const u8* key, size_t size) {
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        u64 a, b;
        std::memcpy(&a, data + i, 8);
        std::memcpy(&b, key + i, 8);
        a ^= b;
        std::memcpy(data + i, &a, 8);
    }
    for (; i < size; ++i) {
        data[i] ^= key[i];
    }
}

// Whole groups of 8 (AVX2) or 4 blocks from `p`; returns the counter after them.
__attribute__((target("avx2"))) u32 Wide8(const u32* state, u32 counter, u8*& p, u8* end) {
    alignas(64) u8 key[512];
    while (end - p >= 512) {
        Blocks<8>(state, counter, key);
        XorBytes(p, key, 512);
        counter += 8;
        p += 512;
    }
    return counter;
}

u32 Wide4(const u32* state, u32 counter, u8*& p, u8* end) {
    alignas(64) u8 key[256];
    while (end - p >= 256) {
        Blocks<4>(state, counter, key);
        XorBytes(p, key, 256);
        counter += 4;
        p += 256;
    }
    return counter;
}

// The game's function from its join point: word 12 already holds the block of `offset`.
void Fast(u8* self, u8* data, s64 size, u64 offset) {
    if (size <= 0) {
        return;
    }
    u32* state = reinterpret_cast<u32*>(self + 8);
    u32 counter = state[12];
    alignas(64) u8 key[64];
    u8* p = data;
    u8* const end = data + size;
    if (const u32 pos = static_cast<u32>(offset & 63)) {
        Block(state, counter, key);
        const size_t n = std::min<size_t>(64 - pos, static_cast<size_t>(end - p));
        XorBytes(p, key + pos, n);
        p += n;
        if (pos + n == 64) {
            ++counter;
        }
    }
    counter = g_avx2 ? Wide8(state, counter, p, end) : Wide4(state, counter, p, end);
    while (end - p >= 64) {
        Block(state, counter, key);
        XorBytes(p, key, 64);
        ++counter;
        p += 64;
    }
    if (p < end) {
        Block(state, counter, key);
        XorBytes(p, key, static_cast<size_t>(end - p));
    }
    state[12] = counter;
}

u64 NowNs() {
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return static_cast<u64>(static_cast<double>(now.QuadPart) * 1e9 /
                            static_cast<double>(frequency.QuadPart));
}

void Report() {
    const u64 now = NowNs();
    u64 last = g_last_report.load(std::memory_order_relaxed);
    if (last == 0) {
        g_last_report.compare_exchange_strong(last, now);
        return;
    }
    if (now - last < 1000000000ULL || !g_last_report.compare_exchange_strong(last, now)) {
        return;
    }
    const u64 calls = g_calls.exchange(0), bytes = g_bytes.exchange(0), ns = g_ns.exchange(0);
    if (calls) {
        std::fprintf(stderr, "[cipher] PERF-GT7-113: %llu calls, %.1f MB, %.1f ms (%.0f MB/s)\n",
                     static_cast<unsigned long long>(calls), bytes / 1048576.0, ns / 1e6,
                     ns ? bytes / 1048576.0 / (ns / 1e9) : 0.0);
    }
}

// Called by the stub; false: run the game's own code (the stub's fallback).
bool PS4_SYSV_ABI Hook(u8* self, u8* data, s64 size, u64 offset) {
    if (t_in_original) {
        return false;
    }
    if (g_verify_left.load(std::memory_order_relaxed) > 0 && size > 0 &&
        *reinterpret_cast<const u64*>(*reinterpret_cast<const u64*>(self) + 8) ==
            g_default_seek &&
        g_verify_left.fetch_sub(1) > 0) {
        u32* state = reinterpret_cast<u32*>(self + 8);
        const u32 counter = state[12];
        std::vector<u8> copy(data, data + size);
        const u64 t0 = NowNs();
        t_in_original = true;
        g_original(self, copy.data(), size, offset);
        t_in_original = false;
        const u64 t1 = NowNs();
        const u32 counter_after = state[12];
        state[12] = counter;
        Fast(self, data, size, offset);
        const u64 t2 = NowNs();
        g_verify_ns_original += t1 - t0;
        g_verify_ns_fast += t2 - t1;
        g_verify_bytes += static_cast<u64>(size);
        const bool same = std::memcmp(copy.data(), data, static_cast<size_t>(size)) == 0 &&
                          state[12] == counter_after;
        if (same) {
            ++g_verify_same;
        } else {
            if (++g_verify_differ <= 10) {
                std::fprintf(stderr,
                             "[cipher] PERF-GT7-113: differs from the game's code (size %lld, "
                             "offset %#llx, counter %u vs %u)\n",
                             static_cast<long long>(size), static_cast<unsigned long long>(offset),
                             state[12], counter_after);
            }
            std::memcpy(data, copy.data(), static_cast<size_t>(size)); // the game's result
            state[12] = counter_after;
        }
        if (g_verify_left.load(std::memory_order_relaxed) <= 0) {
            static std::atomic<bool> told{false};
            if (!told.exchange(true)) {
                std::fprintf(stderr,
                             "[cipher] PERF-GT7-113: verified %llu calls (%.1f MB): %llu same, "
                             "%llu different; game's code %.1f ms, this one %.1f ms\n",
                             static_cast<unsigned long long>(g_verify_same + g_verify_differ),
                             g_verify_bytes / 1048576.0,
                             static_cast<unsigned long long>(g_verify_same.load()),
                             static_cast<unsigned long long>(g_verify_differ.load()),
                             g_verify_ns_original / 1e6, g_verify_ns_fast / 1e6);
            }
        }
        return true;
    }
    if (!g_stats) {
        Fast(self, data, size, offset);
        return true;
    }
    const u64 t0 = NowNs();
    Fast(self, data, size, offset);
    g_ns += NowNs() - t0;
    ++g_calls;
    g_bytes += size > 0 ? static_cast<u64>(size) : 0;
    Report();
    return true;
}

bool SelfTest() {
    // RFC 8439 2.3.2: key 00..1f, nonce 00000009 0000004a 00000000, block count 1.
    const u32 rfc[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574, 0x03020100, 0x07060504,
                         0x0b0a0908, 0x0f0e0d0c, 0x13121110, 0x17161514, 0x1b1a1918, 0x1f1e1d1c,
                         0x00000001, 0x09000000, 0x4a000000, 0x00000000};
    const u8 expected[16] = {0x10, 0xf1, 0xe7, 0xe4, 0xd1, 0x3b, 0x59, 0x15,
                             0x50, 0x0f, 0xdd, 0x1f, 0xa3, 0x20, 0x71, 0xc4};
    u8 out[64];
    Block(rfc, 1, out);
    if (std::memcmp(out, expected, sizeof(expected)) != 0) {
        return false;
    }
    // The wide paths against single blocks, across a counter wrap.
    u32 state[16];
    for (int j = 0; j < 16; ++j) {
        state[j] = 0x9e3779b9u * static_cast<u32>(j + 1);
    }
    alignas(64) u8 one[64 * 8], wide[64 * 8];
    const u32 start = 0xfffffffdu;
    for (u32 b = 0; b < 8; ++b) {
        Block(state, start + b, one + b * 64);
    }
    u8 data[64 * 8 + 37];
    for (size_t i = 0; i < sizeof(data); ++i) {
        data[i] = static_cast<u8>(i * 7);
    }
    std::memcpy(wide, data, sizeof(wide));
    u8* p = wide;
    const u32 next = g_avx2 ? Wide8(state, start, p, wide + 512) : Wide4(state, start, p, wide + 512);
    if (p != wide + 512 || next != start + 8u) {
        return false;
    }
    for (size_t i = 0; i < 512; ++i) {
        if (wide[i] != static_cast<u8>(data[i] ^ one[i])) {
            return false;
        }
    }
    // Fast() from an unaligned offset: byte by byte like the game.
    u8 object[8 + 64] = {};
    std::memcpy(object + 8, state, 64);
    const u64 offset = 64ull * 5 + 13;
    reinterpret_cast<u32*>(object + 8)[12] = static_cast<u32>(offset >> 6);
    u8 fast[sizeof(data)];
    std::memcpy(fast, data, sizeof(data));
    Fast(object, fast, sizeof(fast), offset);
    u32 counter = static_cast<u32>(offset >> 6);
    u8 key[64];
    Block(state, counter, key);
    u32 pos = static_cast<u32>(offset & 63);
    for (size_t i = 0; i < sizeof(data); ++i) {
        if (fast[i] != static_cast<u8>(data[i] ^ key[pos])) {
            return false;
        }
        if (pos == 63) {
            ++counter;
            Block(state, counter, key);
            pos = 0;
        } else {
            ++pos;
        }
    }
    return reinterpret_cast<u32*>(object + 8)[12] == counter;
}

void Install(u8* base) {
    const char* env = std::getenv("SHADGT_FAST_CIPHER");
    const bool asked = env && env[0];
    if (asked && env[0] == '0') {
        return;
    }
    u8* const entry = base + kXor + kTextRvaShift;
    const auto same = [&](u64 place, std::span<const u8> bytes) {
        return std::memcmp(base + place + kTextRvaShift, bytes.data(), bytes.size()) == 0;
    };
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(entry, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        !same(kXor, Gt7Bytes(kEntryBytes, kEntryBytes173)) ||
        !same(kLoop, Gt7Bytes(kLoopBytes, kLoopBytes173)) ||
        !same(kEpilogue, Gt7Bytes(kTailBytes, kTailBytes173))) {
        if (asked) {
            std::fprintf(stderr, "[patch] PERF-GT7-113: original bytes differ, not applied\n");
        }
        return;
    }
    int regs[4] = {};
    __cpuidex(regs, 7, 0);
    g_avx2 = (regs[1] & (1 << 5)) != 0;
    if (const char* wide = std::getenv("SHADGT_FAST_CIPHER_SSE"); wide && wide[0] == '1') {
        g_avx2 = false;
    }
    if (!SelfTest()) {
        std::fprintf(stderr, "[patch] PERF-GT7-113: self-test failed, not applied\n");
        return;
    }
    u8* stub = AllocNear(base);
    if (!stub) {
        std::fprintf(stderr, "[patch] PERF-GT7-113: no memory for the stub, not applied\n");
        return;
    }
    g_original = reinterpret_cast<XorFn>(entry);
    g_default_seek = reinterpret_cast<u64>(base + kDefaultSeek + kTextRvaShift);
    const u64 default_next = reinterpret_cast<u64>(base + kDefaultNext + kTextRvaShift);
    const u64 hook = reinterpret_cast<u64>(&Hook);
    const u64 epilogue = reinterpret_cast<u64>(base + kEpilogue + kTextRvaShift);
    const u64 resume = reinterpret_cast<u64>(base + kResume + kTextRvaShift);
    std::vector<u8> code;
    const auto bytes = [&](std::initializer_list<u8> list) { code.insert(code.end(), list); };
    const auto imm64 = [&](u64 value) {
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<u8>(value >> (8 * i)));
    };
    bytes({0x4c, 0x8b, 0x17});       // mov r10, [rdi]          (vtable)
    bytes({0x4d, 0x8b, 0x52, 0x10}); // mov r10, [r10 + 0x10]   (block step)
    bytes({0x49, 0xbb});             // mov r11, default step
    imm64(default_next);
    bytes({0x4d, 0x39, 0xda}); // cmp r10, r11
    bytes({0x75, 0x00});       // jne fallback (patched below)
    const size_t jne_at = code.size() - 1;
    bytes({0x57, 0x56, 0x52, 0x51}); // push rdi, rsi, rdx, rcx (rsp stays 16-aligned)
    bytes({0x49, 0xbb});             // mov r11, Hook
    imm64(hook);
    bytes({0x41, 0xff, 0xd3});       // call r11
    bytes({0x59, 0x5a, 0x5e, 0x5f}); // pop rcx, rdx, rsi, rdi
    bytes({0x84, 0xc0});             // test al, al
    bytes({0x74, 0x00});             // jz fallback (patched below)
    const size_t jz_at = code.size() - 1;
    bytes({0x49, 0xbb}); // mov r11, epilogue
    imm64(epilogue);
    bytes({0x41, 0xff, 0xe3}); // jmp r11
    const size_t fallback = code.size();
    bytes({0xc5, 0xfa, 0x6f, 0x47, 0x08}); // vmovdqu xmm0, [rdi + 0x08]  (moved from the game)
    bytes({0xc5, 0xfa, 0x6f, 0x4f, 0x18}); // vmovdqu xmm1, [rdi + 0x18]
    bytes({0xc5, 0xfa, 0x6f, 0x57, 0x28}); // vmovdqu xmm2, [rdi + 0x28]
    bytes({0x49, 0xbb});                   // mov r11, resume
    imm64(resume);
    bytes({0x41, 0xff, 0xe3}); // jmp r11
    code[jne_at] = static_cast<u8>(fallback - (jne_at + 1));
    code[jz_at] = static_cast<u8>(fallback - (jz_at + 1));
    std::memcpy(stub, code.data(), code.size());
    FlushInstructionCache(GetCurrentProcess(), stub, code.size());

    u8* const join = base + kJoin + kTextRvaShift;
    u8 jump[15] = {0xff, 0x25, 0, 0, 0, 0}; // jmp [rip]; address; int3
    std::memcpy(jump + 6, &stub, 8);
    jump[14] = 0xcc;
    DWORD old_protect = 0;
    if (!VirtualProtect(join, sizeof(jump), PAGE_EXECUTE_READWRITE, &old_protect)) {
        return;
    }
    std::memcpy(join, jump, sizeof(jump));
    DWORD ignored = 0;
    VirtualProtect(join, sizeof(jump), old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), join, sizeof(jump));
    if (const char* verify = std::getenv("SHADGT_FAST_CIPHER_VERIFY"); verify && verify[0]) {
        g_verify_left = std::strtoll(verify, nullptr, 0);
    }
    if (const char* stats = std::getenv("SHADGT_DIAG_CIPHER"); stats && stats[0] == '1') {
        g_stats = true;
    }
    std::fprintf(stderr, "[patch] PERF-GT7-113 fast file cipher applied (%s)\n",
                 g_avx2 ? "AVX2, 8 blocks" : "SSE, 4 blocks");
}

} // namespace Gt7Cipher

void RytySetGt7HdrStatusCompatibility(bool available) {
    Gt7HdrStatus::g_available.store(available, std::memory_order_relaxed);
}

// NEO-GT7-014: GT7's graphics presets, option by option. GT7 fills its preset in one function
// (GT7.exe+0x1bcc7c0: GT7_PS4, GT7_PS4Pro_4K for a Pro on a TV above 1080p, GT7_PS4Pro_2K for a
// Pro on a 1080p TV) and copies it into GTRender::GraphicsConfig (+0x1bccba0, called from
// +0x1bcc4bd and +0x173149c). That copy is hooked: with SHADGT_NEO_EXTRAS set, five values the Pro
// presets differ on are forced in whichever preset the game picked, each on or off on its own:
//   blur        motion blur in races (race effect flags 0x08, motion blur off, and 0x10, a
//               second blur off, cleared; off: both set, as in the PS4 and Pro 4K presets)
//   replays60   replays and photo mode at 60 fps (frame divisor 1 for modes 1, 3 and 6; off: 2)
//   replayblur  the second blur in replays and photo mode (flag 0x10 cleared in modes 1, 2, 3
//               and 6; off: set)
//   garage60    the high-quality garage scenes (mode 5) at 60 fps (divisor 1; off: 2)
//   lod         level of detail kept 1.3 times farther (the preset's detail scale 1.3; off: 1.0)
// SHADGT_NEO_EXTRAS=blur,lod turns those two on and the three others off; "all" and "none" too
// (gt7_preset_options.h). Unset: the game's presets as they are (the Pro 1080p one has all five,
// the others none). Preset layout (0x350 bytes, read from +0x1bcc7c0 and +0x1bccba0): +0x18
// detail scale (float), mode m at 0x48 + 0x60 m with its frame divisor at +0 (u32) and effect
// flags at +0x50 (u64), preset number at +0x348. Modes: 0 race, 1 and 3 replay, 2 replay
// variant, 4 garage, 5 high-quality garage, 6 photo, 7 Scapes. Every option on costs GPU time;
// checked in play on an RTX 4070 only, with GT7.exe 01.00 (the one this file's RVAs are from).
namespace Gt7Presets {

using namespace Gt7PresetOptions;

constexpr u64 kPresetCopy = 0x1bccba0; // GT7.exe RVA (the PE's own, no kTextRvaShift)
// mov eax, [rsi + 0x348]; xor edx, edx; mov [rdi + 0x4a4], eax: 14 bytes that don't depend on
// where they run, then xor eax, eax at +0xe. They hold the offsets of the preset's number and of
// its copy in the config, and appear once in GT7.exe 01.00.
constexpr u8 kPresetCopyStart[14] = {0x8b, 0x86, 0x48, 0x03, 0x00, 0x00, 0x31,
                                     0xd2, 0x89, 0x87, 0xa4, 0x04, 0x00, 0x00};

using PresetCopyFn = void(PS4_SYSV_ABI*)(u8*, u8*);
PresetCopyFn g_copy = nullptr;
u32 g_on = 0;

u8* Mode(u8* preset, int mode) {
    return preset + 0x48 + 0x60 * mode;
}

void SetFlag(u8* preset, int mode, u64 flags, bool set) {
    u64 value = 0;
    std::memcpy(&value, Mode(preset, mode) + 0x50, 8);
    value = set ? (value | flags) : (value & ~flags);
    std::memcpy(Mode(preset, mode) + 0x50, &value, 8);
}

void SetDivisor(u8* preset, int mode, u32 divisor) {
    std::memcpy(Mode(preset, mode), &divisor, 4);
}

const char* OnOff(u32 bit) {
    return (g_on & bit) ? "on" : "off";
}

void PS4_SYSV_ABI PresetCopyHook(u8* config, u8* preset) {
    SetFlag(preset, 0, 0x18, (g_on & Blur) == 0);
    for (const int mode : {1, 3, 6}) {
        SetDivisor(preset, mode, (g_on & Replays60) ? 1 : 2);
    }
    for (const int mode : {1, 2, 3, 6}) {
        SetFlag(preset, mode, 0x10, (g_on & ReplayBlur) == 0);
    }
    SetDivisor(preset, 5, (g_on & Garage60) ? 1 : 2);
    const float scale = (g_on & Lod) ? 1.3f : 1.0f;
    std::memcpy(preset + 0x18, &scale, 4);
    s32 number = 0;
    std::memcpy(&number, preset + 0x348, 4);
    std::fprintf(stderr,
                 "[patch] NEO-GT7-014: preset %d: blur %s, replays60 %s, replayblur %s, "
                 "garage60 %s, lod %s\n",
                 number, OnOff(Blur), OnOff(Replays60), OnOff(ReplayBlur), OnOff(Garage60),
                 OnOff(Lod));
    g_copy(config, preset);
}

// The game's code (.elf0) as [begin, end), when all of it is committed and readable; else empty.
std::pair<u8*, u8*> GameCode(u8* base) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (u32 i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if (std::memcmp(section->Name, ".elf0", 6) != 0) {
            continue;
        }
        u8* const begin = base + section->VirtualAddress;
        u8* const end = begin + section->Misc.VirtualSize;
        for (u8* at = begin; at < end;) {
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(at, &info, sizeof(info)) || info.State != MEM_COMMIT ||
                (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
                return {};
            }
            at = reinterpret_cast<u8*>(info.BaseAddress) + info.RegionSize;
        }
        return {begin, end};
    }
    return {};
}

// The copy at its RVA in GT7.exe 01.00; in another version, the one place in the game's code
// (.elf0) that starts a function (16-byte aligned) with these 14 bytes. None or several, or no
// readable .elf0 (another program): null.
u8* FindPresetCopy(u8* base) {
    const auto [begin, end] = GameCode(base);
    if (!begin || end - begin < static_cast<std::ptrdiff_t>(sizeof(kPresetCopyStart))) {
        return nullptr;
    }
    u8* const known = base + kPresetCopy;
    if (known >= begin && known + sizeof(kPresetCopyStart) <= end &&
        std::memcmp(known, kPresetCopyStart, sizeof(kPresetCopyStart)) == 0) {
        return known;
    }
    u8* found = nullptr;
    for (u8* at = begin; at + sizeof(kPresetCopyStart) <= end; at += 16) {
        if (std::memcmp(at, kPresetCopyStart, sizeof(kPresetCopyStart)) == 0) {
            if (found) {
                return nullptr;
            }
            found = at;
        }
    }
    return found;
}

void Install(u8* base) {
    if (!Common::IsGt7()) {
        return; // NEO-GTS-506: GT Sport's options are GtsProOptions'
    }
    const char* env = std::getenv("SHADGT_NEO_EXTRAS");
    if (!env || !*env) {
        return;
    }
    const u32 on = Parse(env, [](std::string_view item) {
        std::fprintf(stderr, "[patch] NEO-GT7-014: unknown option '%.*s' in SHADGT_NEO_EXTRAS, "
                             "ignored\n",
                     static_cast<int>(item.size()), item.data());
    });
    u8* const copy = FindPresetCopy(base);
    if (!copy) {
        std::fprintf(stderr, "[patch] NEO-GT7-014: preset copy not found (another GT7 version), "
                             "SHADGT_NEO_EXTRAS not applied\n");
        return;
    }
    if (copy != base + kPresetCopy) {
        std::fprintf(stderr, "[patch] NEO-GT7-014: preset copy found at GT7.exe+%#llx\n",
                     static_cast<unsigned long long>(copy - base));
    }
    u8* const trampoline = AllocNear(base);
    if (!trampoline) {
        std::fprintf(stderr, "[patch] NEO-GT7-014: no memory near the game's code for the hook\n");
        return;
    }
    // The copy's first instructions move to the trampoline, then jump back after them.
    const u8 jump[6] = {0xff, 0x25, 0, 0, 0, 0}; // jmp qword ptr [rip]
    std::memcpy(trampoline, copy, sizeof(kPresetCopyStart));
    std::memcpy(trampoline + sizeof(kPresetCopyStart), jump, 6);
    const u8* const resume = copy + sizeof(kPresetCopyStart);
    std::memcpy(trampoline + sizeof(kPresetCopyStart) + 6, &resume, 8);
    FlushInstructionCache(GetCurrentProcess(), trampoline, sizeof(kPresetCopyStart) + 14);
    g_on = on;
    g_copy = reinterpret_cast<PresetCopyFn>(trampoline);
    DWORD old_protect = 0;
    if (!VirtualProtect(copy, sizeof(kPresetCopyStart), PAGE_EXECUTE_READWRITE, &old_protect)) {
        std::fprintf(stderr, "[patch] NEO-GT7-014: code not writable (error %lu), not applied\n",
                     GetLastError());
        return;
    }
    const void* const hook = reinterpret_cast<void*>(&PresetCopyHook);
    std::memcpy(copy, jump, 6);
    std::memcpy(copy + 6, &hook, 8);
    DWORD ignored = 0;
    VirtualProtect(copy, sizeof(kPresetCopyStart), old_protect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), copy, sizeof(kPresetCopyStart));
    std::fprintf(stderr, "[patch] NEO-GT7-014 preset options applied (SHADGT_NEO_EXTRAS=%s)\n", env);
}

} // namespace Gt7Presets

// NEO-GTS-506: GT Sport's PS4 Pro options, one by one, with GT7's names (SHADGT_NEO_EXTRAS,
// gt7_preset_options.h). GT Sport has no preset table: each option is its own test of the Pro
// byte (0x1431c9572, set by the video init 0x141c6de30) and of the 4K byte (0x1431c9571, TV taller
// than 1080). Read in Ghidra (GT Sport 1.69, RECHERCHE-OPTIONS-PRO-GTSPORT.md):
// - blur: the race cameras' motion blur, which a Pro on a 1080p TV turns on (0x140862250..
//   0x1408625c1 sets EffectParameter.motionblur.enable, +0x264, the field the launcher's
//   "disable motion blur" option reads);
// - replays60: 60 fps instead of 30 in the reduced-rate view (the replays, by the press of the
//   time: not proven in the code), flag at 0x140861b59, applied at 0x1406452ea;
// - lod: a view scale of 1.3 instead of 1.0 (+0x138, GT7's level-of-detail factor), chosen at
//   0x14110fd51.
// GT7's replayblur and garage60 have no GT Sport counterpart found. Unset or empty: the game's own
// rules (a Pro on a 1080p TV has the three, on a 4K TV none). Set: the listed options on, the
// others off, in the base mode and either Pro mode; the Pro mode's other differences stay (a Pro
// with "none" is not a base PS4). Still left to the game: VR for blur only (replays60 and lod are
// forced in VR too, which the emulator never reports), and the cameras whose own flags ask for
// blur or 60 fps on any PS4. Forced on outside a Pro 1080p, blur enters code only that mode ran:
// +0x264 and two fields with no reader found (+0x1d45/+0x1d46); whether the blur pass needs more
// is to be seen in the game. Not measured: the GPU cost of an option forced on a base PS4 (rule: no
// frame over 50 ms, never under 30 fps).
namespace GtsProOptions {

using namespace Gt7PresetOptions;

struct Site {
    u64 rva;
    std::vector<u8> original;
    std::vector<u8> on;  ///< empty: left as it is when the option is on
    std::vector<u8> off; ///< empty: left as it is when the option is off
    const char* what;
};

void Install(u8* base) {
    if (Common::IsGt7()) {
        return;
    }
    const char* env = std::getenv("SHADGT_NEO_EXTRAS");
    if (!env || !*env) {
        return; // as GT7: empty is unset
    }
    const uint32_t options = Parse(env, [](std::string_view unknown) {
        std::fprintf(stderr, "[patch] NEO-GTS-506: unknown option '%.*s' in SHADGT_NEO_EXTRAS, "
                             "ignored\n",
                     static_cast<int>(unknown.size()), unknown.data());
    });
    const std::vector<u8> nop6{0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    const Site sites[] = {
        // blur: the 4K test no longer skips the forcing (jz -> two nops), the Pro test reads 1
        // (mov dl,[Pro] -> mov dl,1); off: the jump to the Pro block goes (jnz -> six nops).
        {0x862261, {0x74, 0x15}, {0x90, 0x90}, {}, "blur: also on a 4K TV"},
        {0x86226a, {0x8a, 0x15, 0x02, 0x73, 0x96, 0x02}, {0xb2, 0x01, 0x90, 0x90, 0x90, 0x90}, {},
         "blur: as on a Pro"},
        {0x862272, {0x0f, 0x85, 0x23, 0x03, 0x00, 0x00}, {}, nop6, "blur: off on a Pro"},
        // replays60: the 4K test jumps to the Pro test (jz -> jmp), which answers 1 (setnz al ->
        // mov al,1); off: it answers 0 (xor al,al).
        {0x861b44, {0x74, 0x13}, {0xeb, 0x13}, {}, "replays60: also on a 4K TV"},
        {0x861b60, {0x0f, 0x95, 0xc0}, {0xb0, 0x01, 0x90}, {0x30, 0xc0, 0x90}, "replays60"},
        // lod: the 4K test falls through (jz -> six nops) to the Pro test, which always jumps to the
        // 1.3 (jnz -> jmp 0x141110fe4); off: the Pro test never jumps (1.0).
        {0x110fd62, {0x0f, 0x84, 0xea, 0x0c, 0x00, 0x00}, nop6, {}, "lod: also on a 4K TV"},
        {0x110fd6f, {0x0f, 0x85, 0x6f, 0x12, 0x00, 0x00}, {0xe9, 0x70, 0x12, 0x00, 0x00, 0x90},
         nop6, "lod"},
    };
    const auto wanted = [&](const Site& site) {
        const std::string_view what{site.what};
        const uint32_t bit = what.starts_with("blur") ? Blur
                             : what.starts_with("replays60") ? Replays60
                                                             : Lod;
        return (options & bit) != 0;
    };
    // Every site checked before any is changed: another executable version stays untouched.
    for (const Site& site : sites) {
        MEMORY_BASIC_INFORMATION info{};
        const u8* target = base + site.rva;
        if (!VirtualQuery(target, &info, sizeof(info)) || info.State != MEM_COMMIT ||
            reinterpret_cast<uintptr_t>(target) + site.original.size() >
                reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
            std::memcmp(target, site.original.data(), site.original.size()) != 0) {
            std::fprintf(stderr, "[patch] NEO-GTS-506: %s: bytes differ (another GT Sport "
                                 "version), SHADGT_NEO_EXTRAS not applied\n",
                         site.what);
            return;
        }
    }
    for (const Site& site : sites) {
        const std::vector<u8>& bytes = wanted(site) ? site.on : site.off;
        if (bytes.empty()) {
            continue;
        }
        if (!Apply(base, Patch{site.rva, site.original, bytes,
                               std::string{"NEO-GTS-506 "} + site.what +
                                   (wanted(site) ? " on" : " off")})) {
            // The code stays valid either way; the options are then partly the game's own.
            std::fprintf(stderr, "[patch] NEO-GTS-506: stopped at %s, the remaining options are "
                                 "the game's own\n",
                         site.what);
            return;
        }
    }
    // The launcher's "disable motion blur" (InstallMotionBlurOption) wins over blur: it patches
    // the reader of the same field.
    const bool blur_disabled = ConfigFlag("disable_motion_blur", false);
    std::fprintf(stderr, "[patch] NEO-GTS-506 GT Sport Pro options: blur %s, replays60 %s, lod %s "
                         "(SHADGT_NEO_EXTRAS=%s)\n",
                 options & Blur ? (blur_disabled ? "on but disabled by disable_motion_blur" : "on")
                                : "off",
                 options & Replays60 ? "on" : "off", options & Lod ? "on" : "off", env);
}

} // namespace GtsProOptions

// NEO-GTS-532: GT Sport's own Pro output option (its first-start question and the Screen setting:
// prioritise quality or frame rate) switched the output the launcher chose. On a "1080p TV" its
// quality choice (GameOptionLocal::Pro2K_OutputMode, "4K_Downsample") turns the 4K byte on after
// the save loads: 3200x1800 checkerboard pictures brought down to 1080p, and the game's 4K rules,
// such as replays at 30 fps (a frame every two vblanks, seen in play 12-04). The launcher's Pro
// mode is the TV now: the option's one setter (0x1418454b0 in Ghidra, GT Sport 1.69: it asks the
// flip thread to switch the output, applied at 0x141c6e9c0) returns at once, so the output stays
// the one the video port gave at start (ryty_pro_mode.h). Not in the base mode (the setter does
// nothing there). SHADGT_NEO_OUTPUT_LOCK=0: the game's option switches the output, as on a PS4 Pro.
void InstallGtsProOutputLock(u8* base) {
    if (Common::IsGt7() || Ryty::GetProMode() == Ryty::ProMode::Base) {
        return;
    }
    const char* env = std::getenv("SHADGT_NEO_OUTPUT_LOCK");
    if (env && env[0] == '0') {
        std::fprintf(stderr, "[patch] NEO-GTS-532: off (SHADGT_NEO_OUTPUT_LOCK=0), the game's "
                             "Pro output option applies\n");
        return;
    }
    // cmp byte [Pro], 0 -> ret; the rest of the instruction is never reached.
    Apply(base, Patch{0x18454b0, {0x80, 0x3d, 0xbb, 0x40, 0x98, 0x01, 0x00},
                      {0xc3, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90},
                      "NEO-GTS-532 the launcher's TV keeps the Pro output (the game's quality or "
                      "frame-rate option no longer switches it)"});
}

// FIX-GT7-201 (RyGT #83): GT7 crashed mid-race on Windows 11 kernels that drop AVX state from an
// exception's context (FIX-SGT-194, JDK-8365196). Four frame-job producers (two per function, at
// GT7.exe+0x220f22b, +0x220f522, +0x239b2eb, +0x239b54b) copy a 48-byte block from their frame
// into a new job with two 256-bit loads and two overlapping 256-bit stores. When the job straddles
// a page the renderer write-protects, a store faults; on those kernels the upper halves of ymm0
// and ymm1 are already zero when any handler runs, so the job's +0x28/+0x30 stay zero and a later
// job reads a null pointer. Each copy goes to a stub that does it with 128-bit moves (three
// copies), which a resume keeps on every kernel. The registers end with the same low halves as
// before (xmm0 = block[0..16), xmm1 = block[16..32)); their upper halves are dead (xmm0 is
// loaded again and xmm1 is not read before both functions return). Applied only where all four
// sites hold GT7 1.71's or 1.73's bytes. SHADGT_GT7_JOB_XMM_COPY=0 turns it off.
namespace Gt7JobXmmCopy {

enum class Job : u8 { Rbx, R12, R13 }; // the register that holds the job
struct Site {
    u64 rva;
    Job job;
};
constexpr Site kSites171[] = {
    {0x220f22b, Job::R12}, {0x220f522, Job::Rbx}, {0x239b2eb, Job::R12}, {0x239b54b, Job::Rbx}};
constexpr Site kSites173[] = { // FEAT-GT7-821
    {0x20c4569, Job::R13}, {0x20c47ec, Job::Rbx}, {0x20012a9, Job::R13}, {0x20015a2, Job::Rbx}};
// vmovups ymm0,[rbp-0x60]; vmovups ymm1,[rbp-0x50]; vmovups [job+8],ymm0; vmovups [job+0x18],ymm1
constexpr u8 kR12Bytes[] = {0xc5, 0xfc, 0x10, 0x45, 0xa0, 0xc5, 0xfc, 0x10, 0x4d, 0xb0, 0xc4, 0xc1,
                            0x7c, 0x11, 0x44, 0x24, 0x08, 0xc4, 0xc1, 0x7c, 0x11, 0x4c, 0x24, 0x18};
constexpr u8 kRbxBytes[] = {0xc5, 0xfc, 0x10, 0x45, 0xa0, 0xc5, 0xfc, 0x10, 0x4d, 0xb0,
                            0xc5, 0xfc, 0x11, 0x43, 0x08, 0xc5, 0xfc, 0x11, 0x4b, 0x18};
constexpr u8 kR13Bytes[] = {0xc5, 0xfc, 0x10, 0x45, 0xa0, 0xc5, 0xfc, 0x10, 0x4d, 0xb0, 0xc4,
                            0xc1, 0x7c, 0x11, 0x45, 0x08, 0xc4, 0xc1, 0x7c, 0x11, 0x4d, 0x18};

std::span<const u8> BytesOf(const Site& site) {
    if (site.job == Job::Rbx) {
        return kRbxBytes;
    }
    return site.job == Job::R12 ? std::span<const u8>{kR12Bytes} : std::span<const u8>{kR13Bytes};
}

void Install(u8* base) {
    const char* env = std::getenv("SHADGT_GT7_JOB_XMM_COPY");
    if (env && env[0] == '0') {
        return;
    }
    const std::span<const Site> sites = Gt7Is173() ? kSites173 : kSites171;
    for (const Site& site : sites) {
        const auto bytes = BytesOf(site);
        if (!ReadableRange(base + site.rva, bytes.size()) ||
            std::memcmp(base + site.rva, bytes.data(), bytes.size()) != 0) {
            // GT Sport, or another GT7 build: silent unless the switch was set.
            if (env && env[0]) {
                std::fprintf(stderr, "[patch] FIX-GT7-201: original bytes differ, not applied\n");
            }
            return;
        }
    }
    u8* const stubs = AllocNear(base);
    if (!stubs) {
        std::fprintf(stderr, "[patch] FIX-GT7-201: no memory near the game's code, not applied\n");
        return;
    }
    std::vector<u8> code;
    std::vector<size_t> starts;
    const auto bytes = [&](std::initializer_list<u8> list) { code.insert(code.end(), list); };
    for (const Site& site : sites) {
        starts.push_back(code.size());
        const auto store = [&](u8 reg, u8 disp) { // vmovups [job+disp], xmm<reg>
            if (site.job == Job::R12) {
                bytes({0xc4, 0xc1, 0x78, 0x11, static_cast<u8>(0x44 | (reg << 3)), 0x24, disp});
            } else if (site.job == Job::R13) { // no SIB byte
                bytes({0xc4, 0xc1, 0x78, 0x11, static_cast<u8>(0x45 | (reg << 3)), disp});
            } else {
                bytes({0xc5, 0xf8, 0x11, static_cast<u8>(0x43 | (reg << 3)), disp});
            }
        };
        bytes({0xc5, 0xf8, 0x10, 0x45, 0xa0}); // vmovups xmm0, [rbp-0x60]
        bytes({0xc5, 0xf8, 0x10, 0x4d, 0xb0}); // vmovups xmm1, [rbp-0x50]
        store(0, 0x08);
        store(1, 0x18);
        bytes({0xc5, 0xf8, 0x10, 0x4d, 0xc0}); // vmovups xmm1, [rbp-0x40]
        store(1, 0x28);
        bytes({0xc5, 0xf8, 0x10, 0x4d, 0xb0}); // vmovups xmm1, [rbp-0x50] (as the game leaves it)
        const u64 back = reinterpret_cast<u64>(base + site.rva + BytesOf(site).size());
        bytes({0xff, 0x25, 0, 0, 0, 0}); // jmp [rip] -> after the game's four instructions
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<u8>(back >> (8 * i)));
    }
    std::memcpy(stubs, code.data(), code.size());
    DWORD previous = 0;
    if (!VirtualProtect(stubs, 0x1000, PAGE_EXECUTE_READ, &previous)) {
        std::fprintf(stderr, "[patch] FIX-GT7-201: stubs not executable, not applied\n");
        VirtualFree(stubs, 0, MEM_RELEASE);
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), stubs, code.size());
    int applied = 0;
    for (size_t i = 0; i < sites.size(); ++i) {
        const Site& site = sites[i];
        const auto original = BytesOf(site);
        const auto distance = reinterpret_cast<intptr_t>(stubs + starts[i]) -
                              reinterpret_cast<intptr_t>(base + site.rva + 5);
        if (distance < INT32_MIN || distance > INT32_MAX) {
            continue;
        }
        // jmp stub; int3 for the rest (nothing branches into these instructions).
        std::vector<u8> replacement(original.size(), 0xcc);
        replacement[0] = 0xe9;
        const s32 relative = static_cast<s32>(distance);
        std::memcpy(replacement.data() + 1, &relative, sizeof(relative));
        applied += Apply(base, Patch{site.rva, std::vector<u8>(original.begin(), original.end()),
                                     replacement, "FIX-GT7-201 frame-job copy with XMM moves"})
                       ? 1
                       : 0;
    }
    if (applied == 0) {
        VirtualFree(stubs, 0, MEM_RELEASE);
    }
}

} // namespace Gt7JobXmmCopy

// FIX-GT7-162: launching a replay crashed once (a read of address 0 on a Job thread at GT7.exe
// +0x1eaac3b). Each frame of an event, GT7's work module org_race (the std::function of
// GTFramework::Organizer::Impl::initialize's lambda $_7, GT7.exe+0x1eaa5d0) sets the race sound
// (bgm_effect, sfx_attenuation) from the Organizer's GTRace::RaceContext and reads the first
// 32-bit field of the object the context's shared_ptr at +0x58 points to, without a check. The
// race sequence (GTRaceApp::Sequence::Impl, module race_app) empties that shared_ptr during an
// event (GT7.exe+0x1f251e0) and it is filled again shortly after. Both modules have the same order
// key in the frame's first phase, and the game's executor only waits for its jobs between
// different keys, so the two run as concurrent jobs of one frame: nothing in the game's code
// orders the read and the emptying. The callback's two loads of the shared_ptr (control block,
// then pointer) go to a stub that tests the pointer first: null, the function leaves through its
// own end before any reference is taken, so that frame skips its race sound settings; set, the
// game's code goes on as before (with or without a control block). This also covers an emptying
// that lands between the two loads; one that lands after both and before the reference is taken
// is still the game's own, narrower, window. Applied only where every byte checked below is GT7's
// (no other game or version is changed). SHADGT_RACE_CONTEXT_GUARD=0 turns it off.
namespace Gt7RaceContextGuard {

// mov rbx,[r13+0x60] (control block); mov r15,[r13+0x58] (pointer); test rbx,rbx; jz kNoRef.
// The two loads (8 bytes) become a jmp to the stub.
constexpr Gt7Place kLoad{0x1eaa889, 0x1cc6a09};
constexpr u8 kLoadBytes[] = {0x49, 0x8b, 0x5d, 0x60, 0x4d, 0x8b, 0x7d, 0x58, 0x48,
                             0x85, 0xdb, 0x0f, 0x84, 0xa1, 0x03, 0x00, 0x00};
constexpr u8 kLoadBytes173[] = {0x49, 0x8b, 0x5d, 0x60, 0x4d, 0x8b, 0x7d, 0x58, 0x48,
                                0x85, 0xdb, 0x0f, 0x84, 0x58, 0x03, 0x00, 0x00};
constexpr size_t kLoadsSize = 8;
// With a control block: a reference taken (lea r14,[rbx+8]; ... call), the read, the release.
constexpr Gt7Place kRefPath{0x1eaa89a, 0x1cc6a1a};
constexpr u8 kRefPathBytes[] = {0x4c, 0x8d, 0x73, 0x08, 0x4c, 0x89, 0xf7, 0xbe, 0x01, 0x00, 0x00,
                                0x00, 0x31, 0xd2, 0xe8, 0x33, 0xab, 0xeb, 0x01, 0x45, 0x8b, 0x3f};
constexpr u8 kRefPathBytes173[] = {0x4c, 0x8d, 0x73, 0x08, 0x4c, 0x89, 0xf7, 0xbe, 0x01, 0x00, 0x00,
                                   0x00, 0x31, 0xd2, 0xe8, 0xd3, 0xe1, 0x30, 0x02, 0x45, 0x8b, 0x3f};
// Without one: mov r15d,[r15] (the read that faulted); jmp kResume.
constexpr Gt7Place kNoRef{0x1eaac3b, 0x1cc6d72};
constexpr u8 kNoRefBytes[] = {0x45, 0x8b, 0x3f, 0xe9, 0x88, 0xfc, 0xff, 0xff};
constexpr u8 kNoRefBytes173[] = {0x45, 0x8b, 0x3f, 0xe9, 0xd1, 0xfc, 0xff, 0xff};
// cmp r15d,10: where both paths go on.
constexpr Gt7Place kResume{0x1eaa8cb, 0x1cc6a4b};
constexpr u8 kResumeBytes[] = {0x41, 0x83, 0xff, 0x0a};
// The function's end, also reached from other paths: rbx reloaded with the stack guard's address,
// guard check against [rbp-0x30], add rsp,0x18, pops of rbx, r12-r15 and rbp, ret.
constexpr Gt7Place kEnd{0x1eaaae8, 0x1cc6b8b};
constexpr u8 kEndBytes[] = {0x48, 0x8b, 0x1d, 0xf1, 0x41, 0x6d, 0x03, 0x48, 0x8b, 0x03, 0x48,
                            0x3b, 0x45, 0xd0, 0x75, 0x5b, 0x48, 0x83, 0xc4, 0x18, 0x5b, 0x41,
                            0x5c, 0x41, 0x5d, 0x41, 0x5e, 0x41, 0x5f, 0x5d, 0xc3};
// FEAT-GT7-821: 1.73 takes the stack guard's address from r12, set before kLoad; the stub and Skipped() keep r12.
constexpr u8 kEndBytes173[] = {0x49, 0x8b, 0x04, 0x24, 0x48, 0x3b, 0x45, 0xd0, 0x0f, 0x85,
                               0xf1, 0x00, 0x00, 0x00, 0x48, 0x83, 0xc4, 0x18, 0x5b, 0x41,
                               0x5c, 0x41, 0x5d, 0x41, 0x5e, 0x41, 0x5f, 0x5d, 0xc3};

std::atomic<u64> g_skipped{0};

// Called from the stub on the game's Job thread when the pointer is null.
void PS4_SYSV_ABI Skipped(const void* control_block) {
    const u64 count = g_skipped.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 8 || (count & (count - 1)) == 0) {
        std::fprintf(stderr,
                     "[patch] FIX-GT7-162: race context empty (%s), this frame's race sound "
                     "settings skipped (%llu so far)\n",
                     control_block ? "pointer cleared, control block still read" : "emptied",
                     static_cast<unsigned long long>(count));
    }
}

bool Matches(u8* base, u64 rva, std::span<const u8> bytes) {
    return ReadableRange(base + rva, bytes.size()) && std::memcmp(base + rva, bytes.data(), bytes.size()) == 0;
}

void Install(u8* base) {
    const char* env = std::getenv("SHADGT_RACE_CONTEXT_GUARD");
    if (env && env[0] == '0') {
        return;
    }
    if (!Matches(base, kLoad, Gt7Bytes(kLoadBytes, kLoadBytes173)) ||
        !Matches(base, kRefPath, Gt7Bytes(kRefPathBytes, kRefPathBytes173)) ||
        !Matches(base, kNoRef, Gt7Bytes(kNoRefBytes, kNoRefBytes173)) ||
        !Matches(base, kResume, kResumeBytes) ||
        !Matches(base, kEnd, Gt7Bytes(kEndBytes, kEndBytes173))) {
        // GT Sport, or another GT7 build: silent unless the switch was set.
        if (env && env[0]) {
            std::fprintf(stderr, "[patch] FIX-GT7-162: original bytes differ, not applied\n");
        }
        return;
    }
    u8* const stub = AllocNear(base);
    if (!stub) {
        std::fprintf(stderr, "[patch] FIX-GT7-162: no memory near the game's code, not applied\n");
        return;
    }
    std::vector<u8> code;
    const auto bytes = [&](std::initializer_list<u8> list) { code.insert(code.end(), list); };
    const auto imm64 = [&](u64 value) {
        for (int i = 0; i < 8; ++i) code.push_back(static_cast<u8>(value >> (8 * i)));
    };
    const auto jump = [&](u64 rva) { // jmp [rip] -> the game's code
        bytes({0xff, 0x25, 0, 0, 0, 0});
        imm64(reinterpret_cast<u64>(base + rva));
    };
    code.insert(code.end(), kLoadBytes, kLoadBytes + kLoadsSize); // the game's two loads (the same in 1.73)
    bytes({0x4d, 0x85, 0xff});       // test r15, r15
    bytes({0x74, 0x00});             // jz empty (set below)
    const size_t jz_empty = code.size() - 1;
    bytes({0x48, 0x85, 0xdb});       // test rbx, rbx
    bytes({0x74, 0x0e});             // jz no_ref (over the next jump: 6 + 8 bytes)
    jump(kRefPath);                  // a control block: reference, read, release, as the game does
    bytes({0x45, 0x8b, 0x3f});       // no_ref: mov r15d, [r15]   (the game's kNoRef read)
    jump(kResume);
    const size_t empty = code.size();
    // The function's end reloads rbx (1.73's doesn't read it) and pops every callee-saved register
    // from its frame, so the stub may use rbx to keep rsp across a 16-byte aligned call of
    // Skipped(control block).
    bytes({0x48, 0x89, 0xdf});       // mov rdi, rbx
    bytes({0x48, 0x89, 0xe3});       // mov rbx, rsp
    bytes({0x48, 0x83, 0xe4, 0xf0}); // and rsp, -16
    bytes({0x48, 0xb8});             // mov rax, Skipped
    imm64(reinterpret_cast<u64>(&Skipped));
    bytes({0xff, 0xd0});             // call rax
    bytes({0x48, 0x89, 0xdc});       // mov rsp, rbx
    jump(kEnd);
    code[jz_empty] = static_cast<u8>(empty - (jz_empty + 1));
    std::memcpy(stub, code.data(), code.size());

    const auto distance =
        reinterpret_cast<intptr_t>(stub) - reinterpret_cast<intptr_t>(base + kLoad + 5);
    DWORD previous = 0;
    if (distance < INT32_MIN || distance > INT32_MAX ||
        !VirtualProtect(stub, 0x1000, PAGE_EXECUTE_READ, &previous)) {
        std::fprintf(stderr, "[patch] FIX-GT7-162: stub out of reach or not executable, not applied\n");
        VirtualFree(stub, 0, MEM_RELEASE);
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), stub, code.size());
    // jmp stub; int3 x3 (nothing jumps inside the two loads).
    const std::vector<u8> original(kLoadBytes, kLoadBytes + kLoadsSize);
    std::vector<u8> replacement{0xe9, 0, 0, 0, 0, 0xcc, 0xcc, 0xcc};
    const s32 relative = static_cast<s32>(distance);
    std::memcpy(replacement.data() + 1, &relative, sizeof(relative));
    if (!Apply(base, Patch{kLoad, original, replacement, "FIX-GT7-162 race context guard"})) {
        VirtualFree(stub, 0, MEM_RELEASE);
    }
}

} // namespace Gt7RaceContextGuard

namespace Gt7CarSign {
thread_local bool recording = false;
using Render = void(PS4_SYSV_ABI*)(void*, void*);
static Render render_original{};

static void PS4_SYSV_ABI RenderLabel(void* widget, void* context) {
    [[maybe_unused]] static const int seen = std::fputs("[native] GT7 CarSign: rendering a competitor label\n", stderr);
    const bool previous = std::exchange(recording, true);
    SCOPE_EXIT { recording = previous; };
    render_original(widget, context);
}

static void Install(u8* base) {
    // FIX-SGT-236: also on a screen taller than 16:9. There the HUD's picture is laid in the
    // centred 16:9 band (FIX-SGT-200), so a competitor's label left in it sat off its car, was
    // flattened with a native taller scene, and was cut where a HUD piece moved to an edge.
    const char* enabled = std::getenv("RYGT_ULTRAWIDE_CAR_SIGNS");
    const float aspect = Vulkan::RytyDisplayAspect();
    if (!Common::IsGt7() || (enabled && enabled[0] == '0') || aspect <= 0.0f ||
        std::abs(aspect - 16.0f / 9.0f) <= 0.01f) {
        return;
    }

    // GT7's GTEngine::CarSign implements MENU::IRender3D. Its render method draws
    // the rank, logo and name together using the race camera's projection.
    static constexpr std::array<u8, 12> adapter171{
        0x48, 0x81, 0xc7, 0x60, 0xff, 0xff, 0xff, 0xe9, 0xf4, 0xe9, 0xff, 0xff};
    static constexpr std::array<u8, 12> adapter173{ // FEAT-GT7-821
        0x48, 0x81, 0xc7, 0x60, 0xff, 0xff, 0xff, 0xe9, 0x04, 0xea, 0xff, 0xff};
    const auto& adapter = Gt7Is173() ? adapter173 : adapter171;
    const auto* thunk = base + Gt7Place{0x371b990, 0x38a9a10};
    if (!ReadableRange(thunk, adapter.size()) || std::memcmp(thunk, adapter.data(), adapter.size()) != 0) {
        std::fputs("[native] GT7 CarSign: unrecognized render method\n", stderr);
        return;
    }
    static constexpr std::array<u8, 13> prologue{
        0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static Native::NearCode code{base};
    render_original = reinterpret_cast<Render>(Native::HookEntry(
        code, base, Gt7Place{0x370a390, 0x3898420}, prologue, reinterpret_cast<void*>(&RenderLabel), "GT7 CarSign"));
}
} // namespace Gt7CarSign

namespace Gt7Mirror {
// FIX-SGT-242: the rear-view mirror of the bumper and bonnet views keeps its 16:9 size in a native
// wide or tall scene. GT7 sizes it as a share of the scene (800/1920 of the width, 128/1080 of the
// height) and gives it a camera made for 800:128, so it came out 1600 pixels wide at 3840x1080
// and 170 lines high at 1920x1440 (the owner's captures of 2026-11-27, RTX 4070), stretched. Its
// setting is five values the game initialises once (Ghidra, GT7 1.71: the view angle, the width,
// the height, the centre and a scale, from 0x1463d5620; 1.73: 0x14688c820) and reads every frame; they are set for
// the scene's size at each change of layout (Gt7MirrorSize). Left alone when they are not the
// values of that version. RYGT_GT7_MIRROR_16_9=0: off.
void Apply(u8* game, u32 setting, u32 scene_width, u32 scene_height) {
    struct Raw {
        float angle;
        s32 width, height, centre;
        float scale;
    };
    static_assert(sizeof(Raw) == 20);
    u8* const at = game + setting;
    static const bool known = [at] {
        const char* env = std::getenv("RYGT_GT7_MIRROR_16_9");
        if (env && env[0] == '0') {
            return false;
        }
        MEMORY_BASIC_INFORMATION info{};
        Raw raw{};
        const bool writable = ReadableRange(at, sizeof(Raw)) && VirtualQuery(at, &info, sizeof(info)) &&
                              (info.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0;
        if (writable) {
            std::memcpy(&raw, at, sizeof(raw));
        }
        const auto& d = Gt7MirrorSize::Default;
        const bool ok = writable && raw.angle == d.angle && raw.width == d.width &&
                        raw.height == d.height && raw.centre == 960 && raw.scale == d.scale;
        if (!ok) {
            std::fputs("[native] GT7 mirror: setting not recognized, left as the game has it\n", stderr);
        }
        return ok;
    }();
    if (!known) {
        return;
    }
    const Gt7MirrorSize::Setting wanted = Gt7MirrorSize::ForScene(scene_width, scene_height);
    Raw raw{};
    std::memcpy(&raw, at, sizeof(raw));
    if (raw.width == wanted.width && raw.height == wanted.height && raw.scale == wanted.scale &&
        raw.angle == wanted.angle) {
        return;
    }
    raw.angle = wanted.angle;
    raw.width = wanted.width;
    raw.height = wanted.height;
    raw.scale = wanted.scale;
    std::memcpy(at, &raw, sizeof(raw));
    std::fprintf(stderr, "[native] GT7 mirror: %d x %d of 1920x1080, scale %.4f, angle %.3f for a "
                         "%ux%u scene\n", wanted.width, wanted.height, wanted.scale, wanted.angle,
                 scene_width, scene_height);
}

// FIX-GT7-328: where the menus and the track of a taller screen have one layout (16:10 since FIX-GT7-278,
// DLAA), no change of it sets the mirror: 1920x1200 showed it 142 lines high instead of 128, with the 800:128
// camera stretched over it. The race module's hook sets it there. 1.73 only: 1.71 stays as it was.
struct InRaces {
    u8* game = nullptr; // null: not wanted
    u32 setting = 0, scene_width = 0, scene_height = 0;
};
InRaces g_in_races; // written before the game's threads start

void RaceFrame() {
    if (g_in_races.game) {
        Apply(g_in_races.game, g_in_races.setting, g_in_races.scene_width, g_in_races.scene_height);
    }
}
} // namespace Gt7Mirror

namespace Gt7NativeMenu {
// GT7 keeps three flip allocations until shutdown. Their pitch, addresses and allocation
// size stay fixed. GraphicsConfig rebuilds the scene targets when the logical size changes.
// FEAT-GT7-316: where each update has them (RVAs in the converted executable).
struct Sites {
    u32 scene_size, first_flip_size, projection_aspect;
    u32 pro_flags[3];    // PS4 Pro output, checkerboard, 4K targets
    u32 targets;         // the render targets' object
    u32 target_config;   // sets up the scene and screen targets
    u32 target_check;    // cmp byte [pro_flags[2]], 0
    std::array<u8, 7> target_check_code;
    u32 screen_constant; // mov rcx, (height << 32) | width
    u32 apply_config;    // GraphicsConfig's virtual, and its two vtable slots
    u32 config_slots[2];
    u32 extent;          // mov ebx, w; mov r15d, h; mov ecx, h; mov edx, w
    u32 flip_extent;     // the DLSS layout's mov r8d, w; nop; mov r9d, h; nop
    u32 hdr_flip_extent; // HDR's mov r8d, [scene_size]; mov r9d, [scene_size + 4]
    u32 aspect_getter;   // vmovss xmm0, [projection_aspect]; ret
    std::array<u8, 9> aspect_getter_code;
    u32 race_camera, race_camera_field; // mov dword [rbx + field], 16:9
    u32 view_setup;                     // mov dword [rdi + 0x34], 16:9
    u32 mirror;                         // Gt7Mirror
    // Rewards
    u32 reward_load;                    // the call of SceneFace.loadCommandFile
    std::array<u8, 5> reward_load_code;
    u32 reward_queue;                   // mov rdi, [r14 + 0x238]
    u32 reward_enqueue;                 // the call of reward_target
    std::array<u8, 5> reward_enqueue_code;
    u32 reward_target, reward_destroy;
    std::array<u8, 7> reward_destroy_code; // lea rax, [vtable] at reward_destroy + 6
    u32 reward_stage;                   // mov rax, [rsi + 0x10]
    u32 reward_setter;
};
constexpr Sites kSites[] = {
    {   // 1.71
        .scene_size = 0x595f610, .first_flip_size = 0x62ef29c, .projection_aspect = 0x3f5f510,
        .pro_flags = {0x62ef250, 0x62ef608, 0x62f5518}, .targets = 0x641c318,
        .target_config = 0x27cac80, .target_check = 0x27cad27,
        .target_check_code = {0x80, 0x3d, 0xea, 0xa7, 0xb2, 0x03, 0x00},
        .screen_constant = 0x27cadc6, .apply_config = 0x1bcc520,
        .config_slots = {0x539a7d8, 0x5461a28}, .extent = 0x17a7416, .flip_extent = 0x17a7aa5,
        .hdr_flip_extent = 0x17931c1,
        .aspect_getter = 0x1b4c3f0,
        .aspect_getter_code = {0xc5, 0xfa, 0x10, 0x05, 0x18, 0x31, 0x41, 0x02, 0xc3},
        .race_camera = 0x1e990eb, .race_camera_field = 0x9e894, .view_setup = 0x20b7938,
        .mirror = 0x63d5620,
        .reward_load = 0xbbfb78, .reward_load_code = {0xe8, 0x03, 0x00, 0x01, 0x00},
        .reward_queue = 0xbcfbd1, .reward_enqueue = 0xbcfbec,
        .reward_enqueue_code = {0xe8, 0x0f, 0x99, 0x5b, 0x01}, .reward_target = 0x2189500,
        .reward_destroy = 0xbb7260,
        .reward_destroy_code = {0x48, 0x8d, 0x05, 0xc3, 0x41, 0x57, 0x04},
        .reward_stage = 0xbb7719, .reward_setter = 0x10e1240,
    },
    {   // 1.73
        .scene_size = 0x5d63230, .first_flip_size = 0x67ac37c, .projection_aspect = 0x41cf640,
        .pro_flags = {0x67ac330, 0x67ac6e8, 0x67b25f8}, .targets = 0x68d34a8,
        .target_config = 0x2528c50, .target_check = 0x2528cf7,
        .target_check_code = {0x80, 0x3d, 0xfa, 0x98, 0x28, 0x04, 0x00},
        .screen_constant = 0x2528d96, .apply_config = 0x19e4cb0,
        .config_slots = {0x5796688, 0x585c238}, .extent = 0x1640e86, .flip_extent = 0x1641515,
        .hdr_flip_extent = 0x162c891,
        .aspect_getter = 0x19bb330,
        .aspect_getter_code = {0xc5, 0xfa, 0x10, 0x05, 0x08, 0x43, 0x81, 0x02, 0xc3},
        .race_camera = 0x1cb47c5, .race_camera_field = 0x9ea84, .view_setup = 0x1ea72e8,
        .mirror = 0x688c820,
        .reward_load = 0xc32588, .reward_load_code = {0xe8, 0x43, 0xfb, 0x00, 0x00},
        .reward_queue = 0xc42121, .reward_enqueue = 0xc4213c,
        .reward_enqueue_code = {0xe8, 0xff, 0x87, 0x33, 0x01}, .reward_target = 0x1f7a940,
        .reward_destroy = 0xc29c00,
        .reward_destroy_code = {0x48, 0x8d, 0x05, 0x73, 0x7c, 0x90, 0x04},
        .reward_stage = 0xc2a0b9, .reward_setter = 0x11a03b0,
    },
};
const Sites* at = &kSites[0];
u8* game;
// The track's scene (wide_width x height), the menus' 16:9 panel (menu_width x menu_height) and
// the display (output_width x output_height). FEAT-SGT-243: the display can be taller than 16:9
// too: the menus then keep its width and take fewer rows (1920x1080 in 1920x1200).
u32 wide_width, menu_width, height, menu_height, output_width, output_height;
bool dlss_layout;
bool native_dlaa;
std::atomic<u32> active_extent{};
using Configure = void(PS4_SYSV_ABI*)();
using ApplyConfig = void(PS4_SYSV_ABI*)(void*, int);
Configure configure_original;
ApplyConfig apply_original;
std::mutex configure_lock;

namespace Rewards {
// GT7RewardRootEvent.setSceneFace loads this stage before drawing the driver.
// The race organizer can still be active. The widget owns the stage; the script
// also saves and disables race rendering on opening and restores the same
// StateControl on closing.
std::atomic<void*> active_stage{};
void* race_control{};
std::mutex state_lock;
using QueueFile = void(PS4_SYSV_ABI*)(void*, u16, const char*, void*, u32);
using Destroy = void(PS4_SYSV_ABI*)(void*);
using SetRendering = void(PS4_SYSV_ABI*)(void*, void**);
QueueFile queue_original;
Destroy destroy_original;
SetRendering set_rendering_original;

bool IsRewardFile(std::string_view path) {
    constexpr std::string_view name = "Reward_Sequence.txt";
    const auto filename = path.substr(path.find_last_of("/\\") + 1);
    return filename.size() == name.size() &&
           _strnicmp(filename.data(), name.data(), name.size()) == 0;
}

void SetStage(void* next) { // called with state_lock held
    race_control = nullptr;
    active_stage.store(next, std::memory_order_release);
    std::fprintf(stderr, "[native] GT7 Rewards: %s\n",
                 next ? "request 16:9 before scene load" : "release menu layout");
}

void PS4_SYSV_ABI QueueStage(void* queue, u16 opcode, const char* path, void* callback, u32 id,
                             void* stage) {
    {
        std::scoped_lock lock{state_lock};
        void* current = active_stage.load();
        if (path && IsRewardFile(path)) {
            if (current != stage)
                SetStage(stage);
        } else if (current && current == stage) {
            SetStage(nullptr);
        }
    }
    queue_original(queue, opcode, path, callback, id);
}

void PS4_SYSV_ABI DestroyFace(void* widget) {
    {
        std::scoped_lock lock{state_lock};
        void* stage = active_stage.load();
        if (stage && stage == *reinterpret_cast<void**>(static_cast<u8*>(widget) + 0x10)) {
            SetStage(nullptr);
        }
    }
    destroy_original(widget);
}

void PS4_SYSV_ABI SetRaceRendering(void* result, void** args) {
    set_rendering_original(result, args);
    std::scoped_lock lock{state_lock};
    if (!active_stage.load())
        return;
    void* control = *static_cast<void**>(args[0]);
    const bool enabled = *static_cast<const u8*>(args[1]) != 0;
    if (enabled && control == race_control) {
        // A cached widget can outlive its page. Release as soon as the same control
        // resumes the race. If rendering was already disabled, widget teardown owns
        // exit.
        SetStage(nullptr);
    } else if (!enabled && !race_control) {
        race_control = control;
    }
}

void Install(Native::NearCode& code, u8* base) {
    // FIX-SGT-208: on with the native menu layout (it was opt-in, and nothing set it, so players
    // got the squeezed reward driver the layout was written for). RYGT_GT7_REWARDS_16_9=0: off.
    const char* opt = std::getenv("RYGT_GT7_REWARDS_16_9");
    if (opt && opt[0] == '0')
        return;
    // SceneFace.loadCommandFile has already acquired a live stage in r14 and
    // resolved the path in rdx. Observe only its enqueue call, before the worker
    // can render any commands.
    const auto matches = [&](u32 rva, std::span<const u8> bytes) {
        return ReadableRange(base + rva, bytes.size()) &&
               std::memcmp(base + rva, bytes.data(), bytes.size()) == 0;
    };
    const u32 enqueue = at->reward_enqueue, target = at->reward_target,
              destroy = at->reward_destroy, setter = at->reward_setter;
    constexpr u8 queue_code[]{0x49, 0x8b, 0xbe, 0x38, 0x02, 0x00, 0x00};
    constexpr u8 stage_code[]{0x48, 0x8b, 0x46, 0x10};
    constexpr u8 setter_code[]{0x8a, 0x09, 0x48, 0x8b, 0x00, 0x88,
                               0x88, 0x74, 0x02, 0x00, 0x00, 0xc3};
    if (!matches(at->reward_load, at->reward_load_code) ||
        !matches(at->reward_queue, queue_code) ||
        !matches(enqueue, at->reward_enqueue_code) ||
        !matches(at->reward_stage, stage_code) ||
        !matches(destroy + 6, at->reward_destroy_code) ||
        !matches(setter + 7, setter_code)) {
        std::fputs("[native] GT7 Rewards: unsupported scene binding\n", stderr);
        return;
    }
    const u8 destroy_entry[]{0x55, 0x48, 0x89, 0xe5, 0x53};
    const u8 setter_entry[]{0x48, 0x8b, 0x06, 0x48, 0x8b, 0x4e, 0x08};
    auto* stub = code.Alloc(64);
    if (!stub)
        return;
    Xbyak::CodeGenerator bridge(64, stub);
    bridge.mov(bridge.r9,
               bridge.r14); // sixth System V argument, the stage owning the command
    bridge.mov(bridge.rax, reinterpret_cast<uintptr_t>(&QueueStage));
    bridge.jmp(bridge.rax);
    FlushInstructionCache(GetCurrentProcess(), stub, bridge.getSize());
    destroy_original = reinterpret_cast<Destroy>(
        Native::HookEntry(code, base, destroy - Native::kEbootToExe, destroy_entry,
                          reinterpret_cast<void*>(&DestroyFace), "GT7 Rewards scene lifetime"));
    if (!destroy_original)
        return;
    set_rendering_original = reinterpret_cast<SetRendering>(Native::HookEntry(
        code, base, setter - Native::kEbootToExe, setter_entry,
        reinterpret_cast<void*>(&SetRaceRendering), "GT7 Rewards race rendering"));
    if (!set_rendering_original)
        return;
    queue_original = reinterpret_cast<QueueFile>(base + target);
    const s32 rel = static_cast<s32>(stub - (base + enqueue + 5));
    std::vector<u8> call{0xe8, 0, 0, 0, 0};
    std::memcpy(call.data() + 1, &rel, sizeof(rel));
    const std::vector<u8> original_call(at->reward_enqueue_code.begin(), at->reward_enqueue_code.end());
    if (Apply(base, {enqueue, original_call, call, "GT7 Rewards stage load"})) {
        std::fputs("[native] GT7 Rewards: scene tracking installed\n", stderr);
    }
}
} // namespace Rewards

u32 PackedExtent(u32 w, u32 h) { return (h << 16) | w; }

// FIX-SGT-238: a race project's whole-screen interfaces take the menus' layout, as Rewards does:
// the pre-race screen, the pause menu and the results. In the track's layout their interface is
// split from the scene and laid back at 16:9, which a menu's pages do not survive (HudSplitNow's
// note of 2026-11-11): on the owner's plays of 2026-11-27, at 1920x1200 and at 3840x1080, the
// buttons and translucent panels had wrong colours and flickered. GT7's race state (GAME-006)
// says when the race itself runs: from its countdown to its finish, and not while paused.
// Not with the DLSS layout, which has its own handling of these screens (FEAT-SGT-189).
// Off by default, RYGT_GT7_INTERFACE_16_9=1 turns it on: the owner prefers these screens at the
// scene's own shape (played both ways at 3840x1080 on 2026-11-27), where FIX-SGT-237 stops the
// flicker and FEAT-SGT-201 dims the pause to the edges; the buttons' tint is still off there.
bool InterfaceLayoutOn() {
    static const bool on = [] {
        const char* env = std::getenv("RYGT_GT7_INTERFACE_16_9");
        return env && env[0] == '1';
    }();
    return on;
}

// FIX-SGT-241: the track's layout only once the race has run for three of the race module's
// frames. Leaving the pause menu with Retry or Exit, GT7 clears the pause one frame before it
// ends the session: the race "ran" for that frame (17 ms on the owner's play of 2026-11-27 at
// 1920x1200, RTX 4070: "race starts", the track's layout, "not running", the menus' layout, four
// lines of the journal within 17 ms, at each Retry and Exit), and GT7 rebuilt its render targets
// twice for it. A real start or Continue takes the track's layout two frames later than before.
// RYGT_GT7_TRACK_HOLD=0: at once, as before.
bool TrackHoldOn() {
    static const bool on = [] {
        const char* env = std::getenv("RYGT_GT7_TRACK_HOLD");
        return !(env && env[0] == '0');
    }();
    return on;
}

// FEAT-GT7-204 (F01): RYGT_GT7_WIDE_MENUS=1 keeps the track's layout outside a race too, so the pages
// with a scene of their own (world map, World Circuits, cafe, garage) are drawn at the screen's
// shape with the interface in the 16:9 middle, as the pre-race page already is. On by itself on a
// 32:9 screen; off, the menus take their 16:9 layout as before. Rewards keeps its 16:9 layout either way.
bool WideMenusOn() {
    static const bool on = [] {
        // On by itself on a 32:9 screen, the only shape it is made and tested for; 0 = off.
        const char* env = std::getenv("RYGT_GT7_WIDE_MENUS");
        return Common::IsGt7() && !(env && env[0] == '0') && Vulkan::RytyDisplayAspect() > 3.4f;
    }();
    return on;
}

bool TrackRequested() {
    if (Rewards::active_stage.load(std::memory_order_acquire)) {
        return false;
    }
    if (!Vulkan::RytyGtsInRace()) {
        return WideMenusOn();
    }
    // FIX-GT7-274: org_race's gate opens while the Race Difficulty Selection menu is still
    // fading out (~3 s before GT7 opens a track session). Switching to the reduced track
    // layout before a session starts clears RytyGt7NativeDlssMenu() mid-menu, allowing
    // scale_guest_display to zoom the still-visible menu until it fades to black.
    // Hold the menu layout until a session opens (phase != 3 or scene ready), latched
    // until org_race's gate closes so pre-race -> race and Retry stay on the track layout.
    if (!WideMenusOn() && Vulkan::RytyRaceStartSignal() &&
        !g_gt7_race_session_entered.load(std::memory_order_acquire)) {
        return false;
    }
    if (!dlss_layout && !native_dlaa && InterfaceLayoutOn() && Vulkan::RytyRaceStartSignal()) {
        if (!Vulkan::RytyRaceRunning()) {
            return false;
        }
        if (TrackHoldOn() && g_race_running_frames.load(std::memory_order_relaxed) < 3) {
            return false;
        }
    }
    return true;
}

void PS4_SYSV_ABI ConfigureTargets() {
    std::scoped_lock lock{configure_lock};
    const bool track = TrackRequested();
    const u32 width = track ? wide_width : menu_width;
    const u32 scene_height = track ? height : menu_height;
    const u32 extent = PackedExtent(width, scene_height);
    const bool wide = output_width > menu_width || output_height > menu_height;
    const float ratio = track ? float(output_width) / output_height : 16.f / 9.f;
    auto* aspect = reinterpret_cast<float*>(game + at->projection_aspect);
    const bool changed = active_extent.load(std::memory_order_relaxed) != extent;
    bool applied = false;
    // FIX-SGT-250: PS4 Pro mode on a 1080p TV sets only the first flag (pro_flags[0] = 1) and keeps
    // the base PS4's 1920x1080 flips and scene (DIAG-SGT-249, 2026-11-28), so the layout applies
    // there too. A 4K TV draws its checkerboard picture itself: still skipped.
    // (Ryty::GetProMode() answers Base for GT7: GT7's Pro mode is the runtime's, read here as
    // the GT7 code above does.)
    static const bool pro_1080 = [] {
        const char* neo = std::getenv("SHADGT_NEO");
        const char* tv = std::getenv("SHADGT_NEO_TV");
        return neo && std::string_view{neo} == "1" && tv && std::string_view{tv} == "1080";
    }();
    const bool base_targets = (!game[at->pro_flags[0]] || pro_1080) &&
                              !game[at->pro_flags[1]] && !game[at->pro_flags[2]];
    {
        // DIAG-SGT-249: what GT7's targets hold when the layout is wanted (PS4 Pro mode skips it:
        // base_targets is false there). Once per distinct state.
        static std::string last;
        const auto* flips = reinterpret_cast<const u32*>(game + at->first_flip_size);
        const auto* sc = reinterpret_cast<const u32*>(game + at->scene_size);
        char line[256];
        std::snprintf(line, sizeof(line),
                      "flags %02x %02x %02x, flips %ux%u %ux%u %ux%u, scene %ux%u, want %ux%u %s",
                      game[at->pro_flags[0]], game[at->pro_flags[1]], game[at->pro_flags[2]], flips[0] & 0xffff,
                      flips[0] >> 16, flips[16] & 0xffff, flips[16] >> 16, flips[32] & 0xffff,
                      flips[32] >> 16, sc[0], sc[1], width, scene_height, track ? "track" : "menu");
        if (last != line) {
            last = line;
            std::fprintf(stderr, "[native] DIAG-SGT-249 GT7 targets: %s\n", line);
        }
    }
    if (base_targets && (changed || (wide && std::atomic_ref<float>(*aspect).load(std::memory_order_relaxed) != ratio))) {
        const u32 race_flip = PackedExtent(output_width, output_height);
        const u32 menu_flip = PackedExtent(menu_width, menu_height);
        bool ready = true;
        for (u32 i = 0; i < 3; ++i) {
            const auto flip = *reinterpret_cast<u32*>(game + at->first_flip_size + i * 0x40);
            ready &= flip == race_flip || flip == menu_flip;
        }
        auto* scene = reinterpret_cast<u32*>(game + at->scene_size);
        if (ready && ((scene[0] == wide_width && scene[1] == height) ||
                      (scene[0] == menu_width && scene[1] == menu_height))) {
            DWORD old{};
            if (!wide || VirtualProtect(aspect, sizeof(float), PAGE_READWRITE, &old)) {
                if (wide) {
                    std::atomic_ref<float>(*aspect).store(ratio, std::memory_order_relaxed);
                    DWORD ignored{};
                    VirtualProtect(aspect, sizeof(float), old, &ignored);
                    for (u32 i = 0; i < 3; ++i)
                        *reinterpret_cast<u32*>(game + at->first_flip_size + i * 0x40) = track ? race_flip : menu_flip;
                }
                scene[0] = width;
                scene[1] = scene_height;
                applied = true;
            }
        }
    }
    configure_original();
    if (applied) {
        active_extent.store(extent, std::memory_order_release);
        Gt7Mirror::Apply(game, at->mirror, width, scene_height); // FIX-SGT-242
        if (changed) {
            // The dimensions GT7 accepted, after updating its descriptor under its own lock.
            auto* targets = *reinterpret_cast<u8**>(game + at->targets);
            const auto* screen = reinterpret_cast<const u32*>(targets + 0x21c);
            const auto* scene = reinterpret_cast<const u32*>(targets + 0x238);
            std::fprintf(stderr, "[native] GT7 frame layout: %s, screen %ux%u, scene %ux%u%s\n",
                         track ? "track" : "menu", screen[0], screen[1], scene[0], scene[1],
                         !track && Rewards::active_stage.load() ? " (Rewards)" : "");
        }
    }
}

void PS4_SYSV_ABI ApplyGraphicsConfig(void* config, int force) {
    // This is the game's own render-settings boundary. Let it retire the previous
    // render targets and rebuild its dependent surfaces once on each transition.
    const bool track = TrackRequested();
    const u32 requested = track ? PackedExtent(wide_width, height) : PackedExtent(menu_width, menu_height);
    const float ratio = track ? float(output_width) / output_height : 16.f / 9.f;
    auto* aspect = reinterpret_cast<float*>(game + at->projection_aspect);
    const bool shaped = output_width > menu_width || output_height > menu_height;
    // libScePad can initialize its projection constant once after the first menu frame.
    apply_original(config, force || active_extent.load(std::memory_order_acquire) != requested ||
                           (shaped && std::atomic_ref<float>(*aspect).load(std::memory_order_relaxed) != ratio));
}

template <typename T>
std::vector<u8> Bytes(const T& value) {
    const auto* p = reinterpret_cast<const u8*>(&value);
    return {p, p + sizeof(T)};
}

void Install(u8* base) {
    // FIX-SGT-208: on by default. GT7 in native ultrawide (the launcher's scene patch, checked
    // below) renders its menus at 16:9 and switches its targets for the track. It was opt-in and
    // no launcher set it, so players got the other path (the finished wide menu picture squeezed
    // into the 16:9 middle) while the tested one stayed off. RYGT_GT7_NATIVE_MENU_16_9=0: off.
    const char* opt = std::getenv("RYGT_GT7_NATIVE_MENU_16_9");
    const char* menus = std::getenv("RYGT_ULTRAWIDE_MENUS");
    const char* guest_output = std::getenv("RYGT_DLSS_GUEST_OUTPUT");
    const char* native_menus = std::getenv("RYGT_DLSS_NATIVE_MENUS");
    const bool dlss = guest_output && std::string_view(guest_output) == "1";
    const bool enabled = dlss ? !(native_menus && native_menus[0] == '0')
                              : !(opt && opt[0] == '0') && !(menus && menus[0] == '0');
    if (!enabled || !g_gt7_race_hook_installed.load()) return;
    at = &kSites[g_gt7_race_site - kGt7RaceSites]; // FEAT-GT7-316: the update org_race was found in
    const auto mirror_in_races = [base] { // FIX-GT7-328
        const u8* const code = base + at->screen_constant; // mov rcx, (height << 32) | width
        if (at != &kSites[1] || !ReadableRange(code, 10) || code[0] != 0x48 || code[1] != 0xb9) return;
        u32 w{}, h{};
        std::memcpy(&w, code + 2, 4);
        std::memcpy(&h, code + 6, 4);
        if (u64(w) * 9 < u64(h) * 16) Gt7Mirror::g_in_races = {base, at->mirror, w, h};
    };
    const char* dlaa = std::getenv("RYGT_NATIVE_DLAA");
    const auto& layout = Vulkan::RytyUpscale::DlssLayout();
    if (dlss && !layout.Wide() && dlaa && std::string_view(dlaa) == "1") {
        // Menus and races already have the same size. Rewards can open before the race ends.
        native_dlaa = true;
        Native::NearCode near_code{base};
        Rewards::Install(near_code, base);
        mirror_in_races();
        return;
    }
    const u32 target_config = at->target_config, apply_config = at->apply_config;
    const u32 screen_constant = at->screen_constant;
    // Read the launcher's scene extent and verify its matching flip allocation.
    if (!ReadableRange(base + screen_constant, 10) || base[screen_constant] != 0x48 ||
        base[screen_constant + 1] != 0xb9) return;
    u32 w{}, h{};
    std::memcpy(&w, base + screen_constant + 2, 4);
    std::memcpy(&h, base + screen_constant + 6, 4);
    if (dlss) {
        if (layout.scene.width ? (w != layout.scene.width || h != layout.scene.height)
                               : (w != 1920 || h != 1080)) return;
    } else {
        // FIX-GT7-278: fit the finished menu on 16:10 instead of resizing the game's targets.
        const float aspect = Vulkan::RytyDisplayAspect();
        const char* tall_menus = std::getenv("RYGT_GT7_TALL_MENUS");
        const bool taller = u64(w) * 9 < u64(h) * 16;
        if (taller && !Gt7MenuLayout::NativeTallMenus(aspect, tall_menus)) mirror_in_races();
        if (h < 360 || h > 2160 || w > 7680 || w % 16 || !Gt7MenuLayout::Shaped(w, h) ||
            (taller && !Gt7MenuLayout::NativeTallMenus(aspect, tall_menus)) || u64(w) * h > 3840 * 2160 ||
            std::abs(aspect - float(w) / h) > .01f) return;
    }
    const u32 display_w = !dlss ? w : layout.output.width ? layout.output.width : 3840;
    const u32 display_h = !dlss ? h : layout.output.height ? layout.output.height : 2160;
    const u32 panel = Gt7MenuLayout::Panel(display_w, display_h).width;
    const u32 panel_height = Gt7MenuLayout::Panel(display_w, display_h).height;
    const bool wide = display_w > panel || display_h > panel_height;
    if (!dlss && !wide) return;
    const auto matches = [&](u32 rva, const std::vector<u8>& bytes) {
        return ReadableRange(base + rva, bytes.size()) &&
               std::memcmp(base + rva, bytes.data(), bytes.size()) == 0;
    };
    const std::vector<u8> prologue{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    if (dlss && (display_w != w || display_h != h) &&
        (!matches(at->flip_extent, {0x41,0xb8}) || !matches(at->flip_extent + 2, Bytes(display_w)) ||
         !matches(at->flip_extent + 7, {0x41,0xb9}) || !matches(at->flip_extent + 9, Bytes(display_h)) ||
         !matches(at->flip_extent + 6, {0x90}) || !matches(at->flip_extent + 13, {0x90}))) return;
    const auto code_of = [](const auto& bytes) { return std::vector<u8>(bytes.begin(), bytes.end()); };
    if (!matches(target_config, prologue) || !matches(at->extent + 1, Bytes(display_w)) ||
        !matches(at->extent + 17, Bytes(w)) || !matches(at->extent + 12, Bytes(h)) ||
        !matches(at->extent + 7, Bytes(display_h)) ||
        !matches(at->aspect_getter, code_of(at->aspect_getter_code)) ||
        !matches(at->target_check, code_of(at->target_check_code)) ||
        !matches(screen_constant + 10, {0x48,0x89,0x4d,0xb4}) ||
        !matches(apply_config, {0x85,0xf6,0x75,0x0a,0x80,0xbf,0x66,0x01,0x00,0x00,0x00}) ||
        !ReadableRange(base + at->first_flip_size, 0x84) || !ReadableRange(base + at->scene_size, 8)) return;

    std::vector<Patch> patches;
    apply_original = reinterpret_cast<ApplyConfig>(base + apply_config);
    // GTRender::GraphicsConfig and PDIScene::BasicGraphicsConfig share this virtual.
    for (const u32 slot : at->config_slots) {
        patches.push_back({slot, Bytes(apply_original), Bytes(&ApplyGraphicsConfig), "GT7 graphics config"});
    }
    // While constructing the base display target, read the active scene width and height.
    // This replaces only the launch-time immediate. The game compares its descriptor under
    // its own lock, sets the dirty bit and rebuilds the scene and screen together.
    std::vector<u8> load{0x48,0x8b,0x0d,0,0,0,0,0x90,0x90,0x90};
    const s32 delta = s32(at->scene_size) - s32(screen_constant + 7);
    std::memcpy(load.data() + 3, &delta, 4);
    patches.push_back({screen_constant, {base + screen_constant, base + screen_constant + 10},
                       load, "GT7 active screen extent"});

    // FIX-GT7-278: the optional native menu path changes scene_size to the 16:9 panel.
    // HDR re-registers the same flip allocations, which must keep all the track rows.
    if (display_h > panel_height && Gt7MenuLayout::Is16By10(Vulkan::RytyDisplayAspect())) {
        for (const auto& [site, reg, size] : {
                 std::tuple{at->hdr_flip_extent, u8{0xb8}, display_w},
                 std::tuple{at->hdr_flip_extent + 7, u8{0xb9}, display_h},
             }) {
            const u32 field = at->scene_size + (reg == 0xb9 ? 4 : 0);
            const s32 displacement = s32(field) - s32(site + 7);
            std::vector<u8> original{0x44, 0x8b, u8(reg == 0xb9 ? 0x0d : 0x05)};
            const auto relative = Bytes(displacement);
            original.insert(original.end(), relative.begin(), relative.end());
            std::vector<u8> fixed{0x41, reg};
            const auto extent = Bytes(size);
            fixed.insert(fixed.end(), extent.begin(), extent.end());
            fixed.push_back(0x90);
            patches.push_back({site, original, fixed, "GT7 HDR flip allocation extent"});
        }
    }

    if (dlss) {
        // The title's first frame may precede the first GraphicsConfig.apply.
        patches.push_back({at->extent + 17, Bytes(w), Bytes(panel), "GT7 initial menu width"});
        patches.push_back({at->extent + 12, Bytes(h), Bytes(panel_height), "GT7 initial menu height"});
    }
    // The two camera initializers normally embed the same 16:9 float that the game's
    // projection getter reads. Read the getter's data at both stores, including after
    // a change of session. xmm0 is overwritten at the following instruction at both sites.
    Native::NearCode near_code{base};
    if (wide) {
        for (const u32 site : {at->race_camera, at->view_setup}) {
            const bool race_camera = site == at->race_camera;
            std::vector<u8> store = race_camera ? std::vector<u8>{0xc7,0x83}
                                                : std::vector<u8>{0xc7,0x47,0x34};
            if (race_camera) {
                const auto field = Bytes(at->race_camera_field);
                store.insert(store.end(), field.begin(), field.end());
            }
            if (!matches(site, store)) return;
            float literal;
            std::memcpy(&literal, base + site + store.size(), sizeof(literal));
            if (literal != 16.f / 9.f && literal != float(display_w) / display_h) return;
            auto bytes = Bytes(literal);
            store.insert(store.end(), bytes.begin(), bytes.end());
            auto* memory = near_code.Alloc(64);
            if (!memory) return;
            const auto offset = memory - (base + site + 5);
            const auto data_offset = (base + at->projection_aspect) - (memory + 8);
            if (std::abs(static_cast<s64>(offset)) > INT32_MAX - 64 ||
                std::abs(static_cast<s64>(data_offset)) > INT32_MAX - 64) return;
            Xbyak::CodeGenerator code(64, memory);
            code.vmovss(code.xmm0, code.ptr[code.rip + (base + at->projection_aspect)]);
            if (race_camera) code.vmovss(code.ptr[code.rbx + at->race_camera_field], code.xmm0);
            else code.vmovss(code.ptr[code.rdi + 0x34], code.xmm0);
            code.jmp(base + site + store.size(), Xbyak::CodeGenerator::T_NEAR);
            FlushInstructionCache(GetCurrentProcess(), memory, code.getSize());
            std::vector<u8> jump(store.size(), 0x90);
            jump[0] = 0xe9;
            const auto rel = static_cast<s32>(offset);
            std::memcpy(jump.data() + 1, &rel, 4);
            patches.push_back({site, store, jump, "GT7 session camera"});
        }
    }
    for (const auto& p : patches) {
        if (!matches(static_cast<u32>(p.rva), p.original)) return;
    }
    game = base;
    wide_width = w;
    output_width = display_w;
    output_height = display_h;
    menu_width = panel;
    menu_height = panel_height;
    height = h;
    // No guest threads are running yet. Restore the previous profile if any write fails.
    size_t applied = 0;
    for (; applied < patches.size() && Apply(base, patches[applied]); ++applied) {}
    if (applied == patches.size()) {
        configure_original = reinterpret_cast<Configure>(Native::HookEntry(
            near_code, base, target_config - Native::kEbootToExe, prologue,
            reinterpret_cast<void*>(&ConfigureTargets), "GT7 scene and screen targets"));
        if (configure_original) {
            dlss_layout = dlss;
            Rewards::Install(near_code, base);
            std::fprintf(stderr, "[native] GT7 frame layout: installed, menu %ux%u, track %ux%u\n",
                         menu_width, menu_height, wide_width, height);
            return;
        }
    }
    while (applied > 0) {
        auto& p = patches[--applied];
        std::swap(p.original, p.replacement);
        Apply(base, p);
    }
}
} // namespace Gt7NativeMenu

// FEAT-SGT-476: GT7's real-time shadow range. The scene setup (1.71 eboot 0x1c3563c, 1.73
// 0x1a4dbfa, the same code) reads the course's EnvironmentSetting RealtimeShadowSetting (general,
// or onboard in a cockpit view): shadowFar into xmm10, firstSplitDistance into xmm9 and
// maxShadowFar (general only, 0 = no limit) is already in xmm11. Past shadowFar the ground only
// gets the whole-circuit shadow map, which is far coarser than the cascades. Those six
// position-independent loads (30 bytes, nothing branches into them) move to a stub that also
// scales the three distances. The cascades split the range by firstSplitDistance / shadowFar,
// so a larger first split carries the sharp shadows further out (tested: far x0.25 in a chase
// view, whose camera far stays, moved the blurry line well ahead of the car).
// SHADGT_GT7_SHADOW_RANGE=<first split scale> (the Graphics page's "Shadow distance": 2 or 4) or
// far=<scale>,split=<scale>; unset or 1: off.
namespace Gt7ShadowRange {
constexpr u8 kLoads[30] = {
    0xc4, 0x41, 0x7a, 0x10, 0x08,                   // vmovss xmm9, [r8]
    0xc5, 0x7a, 0x10, 0x17,                         // vmovss xmm10, [rdi]
    0x49, 0x8d, 0x8a, 0x20, 0xff, 0xff, 0xff,       // lea rcx, [r10 - 0xe0]
    0x4c, 0x8b, 0x6d, 0x30,                         // mov r13, [rbp + 0x30]
    0x44, 0x8b, 0x93, 0xcc, 0x06, 0x00, 0x00,       // mov r10d, [rbx + 0x6cc]
    0x44, 0x8b, 0x1e,                               // mov r11d, [rsi]
};
// The caller's camera parameters can bring their own far distance (+4, 0 = none), which then
// replaces shadowFar; scaling shadowFar alone changed nothing in a chase view. That load, with
// the move after it, gets the same scale.
constexpr u8 kOverride[9] = {
    0xc4, 0xc1, 0x7a, 0x10, 0x45, 0x04, // vmovss xmm0, [r13 + 4]
    0x49, 0x89, 0xf5,                   // mov r13, rsi
};
struct Sites {
    u32 loads;
    u32 override;
};
constexpr Sites kSites[] = {{0x1c4563c, 0x1c4581f} /* 1.71 */, {0x1a5dbfa, 0x1a5dddd} /* 1.73 */};

void Install(u8* base) {
    if (!Common::IsGt7()) return;
    const char* env = std::getenv("SHADGT_GT7_SHADOW_RANGE");
    if (!env || !*env) return;
    float far_scale = 1.0f;
    float split_scale = 1.0f;
    const std::string text{env};
    for (size_t start = 0; start < text.size();) {
        const size_t end = std::min(text.find(',', start), text.size());
        const std::string item = text.substr(start, end - start);
        if (item.rfind("far=", 0) == 0) far_scale = std::strtof(item.c_str() + 4, nullptr);
        else if (item.rfind("split=", 0) == 0) split_scale = std::strtof(item.c_str() + 6, nullptr);
        else split_scale = std::strtof(item.c_str(), nullptr);
        start = end + 1;
    }
    const auto valid = [](float v) { return v >= 0.25f && v <= 16.0f; };
    if (!valid(far_scale) || !valid(split_scale)) {
        std::fprintf(stderr, "[patch] GT7 shadow range: '%s' is out of range (0.25-16), not applied\n", env);
        return;
    }
    if (far_scale == 1.0f && split_scale == 1.0f) return;
    const auto matches = [base](u32 rva, const u8* bytes, size_t size) {
        return ReadableRange(base + rva, size) && std::memcmp(base + rva, bytes, size) == 0;
    };
    for (const Sites& site : kSites) {
        if (!matches(site.loads, kLoads, sizeof(kLoads)) ||
            !matches(site.override, kOverride, sizeof(kOverride))) {
            continue;
        }
        Native::NearCode near_code{base};
        u8* memory = near_code.Alloc(192);
        if (!memory) return;
        u8* const override_stub = memory + 128;
        if (std::abs(memory - (base + site.loads)) > INT32_MAX - 256 ||
            std::abs(memory - (base + site.override)) > INT32_MAX - 256) {
            return;
        }
        Xbyak::CodeGenerator code(128, memory);
        Xbyak::Label far_value, split_value;
        code.db(kLoads, sizeof(kLoads));
        code.vmulss(code.xmm10, code.xmm10, code.ptr[code.rip + far_value]);
        code.vmulss(code.xmm11, code.xmm11, code.ptr[code.rip + far_value]);
        code.vmulss(code.xmm9, code.xmm9, code.ptr[code.rip + split_value]);
        code.jmp(base + site.loads + sizeof(kLoads), Xbyak::CodeGenerator::T_NEAR);
        code.L(far_value);
        code.dd(std::bit_cast<u32>(far_scale));
        code.L(split_value);
        code.dd(std::bit_cast<u32>(split_scale));
        // 0 (no override) stays 0; the vucomiss after it sets the flags again.
        Xbyak::CodeGenerator over(64, override_stub);
        over.db(kOverride, sizeof(kOverride));
        over.vmulss(over.xmm0, over.xmm0, over.ptr[over.rip + far_value.getAddress()]);
        over.jmp(base + site.override + sizeof(kOverride), Xbyak::CodeGenerator::T_NEAR);
        FlushInstructionCache(GetCurrentProcess(), memory, 192);
        const auto jump_to = [base](u32 rva, size_t size, const u8* target) {
            std::vector<u8> jump(size, 0x90);
            jump[0] = 0xe9;
            const s32 rel = static_cast<s32>(target - (base + rva + 5));
            std::memcpy(jump.data() + 1, &rel, 4);
            return jump;
        };
        const Patch loads{site.loads, {std::begin(kLoads), std::end(kLoads)},
                          jump_to(site.loads, sizeof(kLoads), memory),
                          "FEAT-SGT-476 GT7 shadow range"};
        const Patch override{site.override, {std::begin(kOverride), std::end(kOverride)},
                             jump_to(site.override, sizeof(kOverride), override_stub),
                             "FEAT-SGT-476 GT7 shadow range (camera far)"};
        if (Apply(base, loads) && Apply(base, override)) {
            std::fprintf(stderr, "[patch] GT7 shadow range: far x%g, first split x%g\n", far_scale,
                         split_scale);
        }
        return;
    }
    std::fprintf(stderr, "[patch] GT7 shadow range: unsupported executable, not applied\n");
}
} // namespace Gt7ShadowRange

// FEAT-SGT-477: GT7's real-time shadow cascades at 2048, 4096 or 8192 texels instead of 1024
// (8192: about 1 GB in all, experimental; 4096 tested in races). The
// render-target setup (1.71 eboot 0x27baee3, 1.73 0x2518eb3) describes the cascade array as
// 1024x1024, four layers (movabs rax, 0x40000000400); the shadow pass and the shaders take the
// size from that target. Its pool (base mode mov eax, Pro mode mov ecx, set before the targets are
// made) grows by the extra bytes. Runs after the launcher's SHADGT_PATCH, which may have resized
// the same pools for the scene, and adds to whatever value is there.
// SHADGT_GT7_SHADOW_MAP_SIZE=2048|4096|8192 (the Graphics page's "Shadow resolution"); unset: 1024.
namespace Gt7ShadowMapSize {
struct Sites {
    u32 target; // movabs rax, 0x40000000400
    u32 pool;   // mov eax, imm32
    u32 pro;    // mov ecx, imm32
};
constexpr Sites kSites[] = {{0x27caee3, 0x27caa03, 0x27ca9f2} /* 1.71 */,
                            {0x2528eb3, 0x25289d3, 0x25289c2} /* 1.73 */};

void Install(u8* base) {
    if (!Common::IsGt7()) return;
    const char* env = std::getenv("SHADGT_GT7_SHADOW_MAP_SIZE");
    if (!env || !*env) return;
    const u32 size = static_cast<u32>(std::strtoul(env, nullptr, 10));
    if (size == 1024) return;
    if (size != 512 && size != 2048 && size != 4096 && size != 8192) { // (512: FEAT-SGT-514)
        std::fprintf(stderr, "[patch] GT7 shadow map size: '%s' is not 512, 2048, 4096 or 8192, not applied\n", env);
        return;
    }
    const std::vector<u8> original{0x48, 0xb8, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00};
    for (const Sites& site : kSites) {
        if (!ReadableRange(base + site.target, original.size()) ||
            std::memcmp(base + site.target, original.data(), original.size()) != 0 ||
            !ReadableRange(base + site.pool, 5) || base[site.pool] != 0xb8 ||
            !ReadableRange(base + site.pro, 5) || base[site.pro] != 0xb9) {
            continue;
        }
        // Four 32-bit depth layers.
        const u64 extra = size < 1024 ? 0 : (u64{size} * size - 1024u * 1024u) * 4 * 4;
        const auto grow = [&](u32 rva, const char* name) {
            u32 value;
            std::memcpy(&value, base + rva + 1, 4);
            if (u64{value} + extra > 0xffffffffull) return false;
            std::vector<u8> before{base + rva, base + rva + 5};
            std::vector<u8> after = before;
            const u32 grown = static_cast<u32>(value + extra);
            std::memcpy(after.data() + 1, &grown, 4);
            return Apply(base, Patch{rva, before, after, name});
        };
        std::vector<u8> replacement = original;
        std::memcpy(replacement.data() + 2, &size, 4);
        std::memcpy(replacement.data() + 6, &size, 4);
        if (grow(site.pool, "FEAT-SGT-477 GT7 render target pool") &&
            grow(site.pro, "FEAT-SGT-477 GT7 render target pool (Pro)") &&
            Apply(base, Patch{site.target, original, replacement,
                              "FEAT-SGT-477 GT7 shadow cascades"})) {
            Native::cascade_side = std::max(size, 1024u); // GFX-GT7-733
            std::fprintf(stderr, "[patch] GT7 shadow cascades: %ux%u, pools +%llu MB\n", size,
                         size, static_cast<unsigned long long>(extra >> 20));
        }
        return;
    }
    std::fprintf(stderr, "[patch] GT7 shadow map size: unsupported executable, not applied\n");
}
} // namespace Gt7ShadowMapSize

// FEAT-SGT-511: from SHADGT_GT7_WET_MIRROR_SMOOTH=16 on, the picture GT7 mirrors in a wet road is larger. The game
// takes its width and height as powers of two from the track's reflection settings, 2^9 on a wet road, each time it
// plans a picture's targets. Where it reads the 9, a stub near its code adds the steps; another size (a dealership's
// floor) stays. The pools the pictures lie in (as for FEAT-SGT-477) grow by the room of the larger picture, its depth
// and its smaller copies: some 11 and 44 MB in all, 2.7 before.
namespace Gt7WetMirrorSize {
struct Sites {
    u32 load;               // mov ecx, [the settings' size]
    std::vector<u8> before; // that instruction
    u32 pool;               // mov eax, imm32
    u32 pro;                // mov ecx, imm32
};

void Install(u8* base) {
    if (!Common::IsGt7()) return;
    const char* const env = std::getenv("SHADGT_GT7_WET_MIRROR_SMOOTH");
    const auto choice = Vulkan::SmoothMirror::ChoiceOf(env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0);
    // FEAT-SGT-514: SHADGT_GT7_WET_MIRROR_STEPS=-1|-2: half or a quarter as wide and high, for weak cards.
    const char* const fewer = std::getenv("SHADGT_GT7_WET_MIRROR_STEPS");
    const int asked = choice.samples == 1 && fewer ? std::atoi(fewer) : 0;
    const int steps = asked == -1 || asked == -2 ? asked : static_cast<int>(choice.steps);
    if (steps == 0) return;
    const Sites sites[] = {
        {0x23b6620, {0x41, 0x8b, 0x8c, 0x24, 0xec, 0x18, 0x00, 0x00}, 0x27caa03, 0x27ca9f2}, // 1.71
        {0x20dfdec, {0x41, 0x8b, 0x8f, 0xec, 0x18, 0x00, 0x00}, 0x25289d3, 0x25289c2},       // 1.73
    };
    for (const Sites& site : sites) {
        if (!ReadableRange(base + site.load, site.before.size()) ||
            std::memcmp(base + site.load, site.before.data(), site.before.size()) != 0 ||
            !ReadableRange(base + site.pool, 5) || base[site.pool] != 0xb8 ||
            !ReadableRange(base + site.pro, 5) || base[site.pro] != 0xb9) {
            continue;
        }
        u8* const stub = AllocNear(base);
        if (!stub) {
            std::fprintf(stderr, "[patch] GT7 wet road mirror: no memory near the game's code, its size stays 512x256\n");
            return;
        }
        const auto jump = [](const u8* from, const u8* to) {
            std::vector<u8> code{0xe9, 0, 0, 0, 0};
            const s32 distance = static_cast<s32>(to - (from + 5));
            std::memcpy(code.data() + 1, &distance, 4);
            return code;
        };
        std::vector<u8> code = site.before;
        code.insert(code.end(), {0x83, 0xf9, 0x09,                               // cmp ecx, 9
                                 0x75, 0x03,                                     // jne over the next
                                 0x83, 0xc1, static_cast<u8>(static_cast<s8>(steps))}); // add ecx, steps
        const auto back = jump(stub + code.size(), base + site.load + site.before.size());
        code.insert(code.end(), back.begin(), back.end());
        std::memcpy(stub, code.data(), code.size());
        FlushInstructionCache(GetCurrentProcess(), stub, code.size());

        const u64 extra = u64{steps < 0 ? 0u : steps == 1 ? 16u : 64u} << 20;
        const auto grow = [&](u32 rva, const char* name) {
            u32 value;
            std::memcpy(&value, base + rva + 1, 4);
            if (u64{value} + extra > 0xffffffffull) return false;
            const std::vector<u8> before{base + rva, base + rva + 5};
            std::vector<u8> after = before;
            const u32 grown = static_cast<u32>(value + extra);
            std::memcpy(after.data() + 1, &grown, 4);
            return Apply(base, Patch{rva, before, after, name});
        };
        std::vector<u8> replacement = jump(base + site.load, stub);
        replacement.resize(site.before.size(), 0x90);
        if (grow(site.pool, "FEAT-SGT-511 GT7 render target pool") &&
            grow(site.pro, "FEAT-SGT-511 GT7 render target pool (Pro)") &&
            Apply(base, Patch{site.load, site.before, replacement, "FEAT-SGT-511 GT7 wet road mirror"})) {
            Vulkan::SmoothMirror::g_steps = choice.steps;
            const u32 width = steps < 0 ? 512u >> -steps : Vulkan::SmoothMirror::Width();
            std::fprintf(stderr, "[patch] GT7 wet road mirror: %ux%u, pools +%llu MB\n", width, width / 2,
                         static_cast<unsigned long long>(extra >> 20));
        }
        return;
    }
    std::fprintf(stderr, "[patch] GT7 wet road mirror: unsupported executable, its size stays 512x256\n");
}
} // namespace Gt7WetMirrorSize

// FEAT-SGT-513: the picture around the cars that paint, chrome and glass mirror (SHADGT_GT7_CUBE_PIXELS=512, the Graphics
// page's "Car reflections", or 1024; unset: 256 pixels a side). GT7 knows sides of 256 to 2048 pixels and asks for 256 in a race.
// Where it makes the picture, the least size is raised; when it asks for more itself, it gets that.
// The picture, its depth, the wet road's mirror and other pictures of one step lie in the memory of a picture nobody
// sees, 4096x2160 with 8 bytes a pixel, 68 MB (half as wide without the PS4 Pro mode, so these sizes need it). At 1024
// that was full: the picture's colours got no place, and the job that filters them read whatever was there. That picture
// is made taller. The place of the size: GFX-GT7-797 (the headset's 512), by flyingkangooroo. The pools grow as for
// FEAT-SGT-477, by what the taller picture and the filtered cubes take.
namespace Gt7CubeSize {
struct Sites {
    u32 size;   // test r14d, r14d; mov eax, 256; lea rsi, [rbp-76]; cmovg eax, r14d
    u32 height; // mov dword [rsi+4], 2160: of the picture the others lie in
    u32 pool;   // mov eax, imm32
    u32 pro;    // mov ecx, imm32
};
constexpr Sites kSites[] = {{0x27cab16, 0x27cac03, 0x27caa03, 0x27ca9f2} /* 1.71 */,
                            {0x2528ae6, 0x2528bd3, 0x25289d3, 0x25289c2} /* 1.73 */};

void Install(u8* base) {
    if (!Common::IsGt7()) return;
    const char* const env = std::getenv("SHADGT_GT7_CUBE_PIXELS");
    const u32 size = env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0;
    if (size == 0 || size == 256) return;
    if (size != 64 && size != 128 && size != 512 && size != 1024) {
        std::fprintf(stderr, "[patch] GT7 car reflections: '%s' is not 64, 128, 512 or 1024, not applied\n", env);
        return;
    }
    if (size < 256) {
        // FEAT-SGT-514: smaller ones for weak cards, whoever asks for the picture. They need no room.
        const std::vector<u8> as_is{0x45, 0x85, 0xf6, 0xb8, 0x00, 0x01, 0x00, 0x00,
                                    0x48, 0x8d, 0x75, 0xb4, 0x41, 0x0f, 0x4f, 0xc6};
        // mov eax, size; nop; lea rsi, [rbp-76]; nop
        const std::vector<u8> small{0xb8, static_cast<u8>(size), 0x00, 0x00, 0x00, 0x0f, 0x1f, 0x00,
                                    0x48, 0x8d, 0x75, 0xb4, 0x0f, 0x1f, 0x40, 0x00};
        for (const Sites& site : kSites) {
            if (ReadableRange(base + site.size, as_is.size()) &&
                std::memcmp(base + site.size, as_is.data(), as_is.size()) == 0) {
                Apply(base, Patch{site.size, as_is, small, "FEAT-SGT-514 GT7 car reflections, smaller"});
                return;
            }
        }
        std::fprintf(stderr, "[patch] GT7 car reflections: unsupported executable, or the headset's own size: not applied\n");
        return;
    }
    if (const char* const neo = std::getenv("SHADGT_NEO"); !neo || neo[0] != '1') {
        std::fprintf(stderr, "[patch] GT7 car reflections: larger ones need the PS4 Pro mode, they stay at 256 pixels\n");
        return;
    }
    const std::vector<u8> original{0x45, 0x85, 0xf6, 0xb8, 0x00, 0x01, 0x00, 0x00,
                                   0x48, 0x8d, 0x75, 0xb4, 0x41, 0x0f, 0x4f, 0xc6};
    const std::vector<u8> height{0xc7, 0x46, 0x04}; // then the rows: 2160, or more for a larger picture (the launcher)
    for (const Sites& site : kSites) {
        if (!ReadableRange(base + site.size, original.size()) ||
            std::memcmp(base + site.size, original.data(), original.size()) != 0 ||
            !ReadableRange(base + site.height, height.size() + 4) ||
            std::memcmp(base + site.height, height.data(), height.size()) != 0 ||
            !ReadableRange(base + site.pool, 5) || base[site.pool] != 0xb8 ||
            !ReadableRange(base + site.pro, 5) || base[site.pro] != 0xb9) {
            continue;
        }
        // 32 rows of 4096 pixels are 1 MB; the filtered cubes take some 35 and 170 MB more.
        const u32 rows = size == 512 ? 1024 : 4096;
        const u64 extra = u64{rows / 32 + (size == 512 ? 48u : 192u)} << 20;
        const std::vector<u8> as_tall{base + site.height, base + site.height + height.size() + 4};
        std::vector<u8> taller = as_tall;
        u32 new_height;
        std::memcpy(&new_height, as_tall.data() + height.size(), 4);
        new_height += rows;
        std::memcpy(taller.data() + height.size(), &new_height, 4);
        const auto grow = [&](u32 rva, const char* name) {
            u32 value;
            std::memcpy(&value, base + rva + 1, 4);
            if (u64{value} + extra > 0xffffffffull) return false;
            const std::vector<u8> before{base + rva, base + rva + 5};
            std::vector<u8> after = before;
            const u32 grown = static_cast<u32>(value + extra);
            std::memcpy(after.data() + 1, &grown, 4);
            return Apply(base, Patch{rva, before, after, name});
        };
        // mov eax, size; cmp r14d, eax; lea rsi, [rbp-76]; cmovg eax, r14d
        const std::vector<u8> replacement{0xb8, 0x00, static_cast<u8>(size >> 8), 0x00, 0x00, 0x41, 0x39, 0xc6,
                                          0x48, 0x8d, 0x75, 0xb4, 0x41, 0x0f, 0x4f, 0xc6};
        if (grow(site.pool, "FEAT-SGT-513 GT7 render target pool") &&
            grow(site.pro, "FEAT-SGT-513 GT7 render target pool (Pro)") &&
            Apply(base, Patch{site.height, as_tall, taller, "FEAT-SGT-513 GT7 room for a step's pictures"}) &&
            Apply(base, Patch{site.size, original, replacement, "FEAT-SGT-513 GT7 car reflections"})) {
            std::fprintf(stderr, "[patch] GT7 car reflections: at least %u pixels a side, pools +%llu MB\n", size,
                         static_cast<unsigned long long>(extra >> 20));
        }
        return;
    }
    std::fprintf(stderr, "[patch] GT7 car reflections: unsupported executable, or the headset's own size: not applied\n");
}
} // namespace Gt7CubeSize

// FEAT-GTS-537: GT Sport's (1.69) reflections and shadows larger, or smaller for weak graphics cards. Its render-target setup
// is GT7's in an older form (FEAT-SGT-477, 511 and 513): the same pools, and one picture nobody sees whose memory a step's
// pictures share. Runs after the launcher's SHADGT_PATCH and adds to whatever sizes are there.
// SHADGT_GTS_CUBE_PIXELS=64|128|512|1024: the sides of the picture around the cars (256), whoever asks for it.
// SHADGT_GTS_SHADOW_MAP_SIZE=512|2048|4096|8192: the sides of the real-time shadow cascades (1024).
// SHADGT_GTS_WET_MIRROR_STEPS=-2..1: the picture a wet road mirrors (1024x512 on Tokyo) is halved or doubled so often.
// SHADGT_GTS_WET_MIRROR_SMOOTH=4|8|16|32: instead, that picture is drawn with so many samples for each pixel of 1024x512, from
// 16 on at 2048x1024 (as FEAT-SGT-511 in GT7), and it has this size on every wet track.
// SHADGT_GTS_NO_SPECTATORS=1: a track loads without its crowd, as when the game does not ask for one (FEAT-GT7-322).
// Not offered: the rear-view mirror off by the jump behind GTS-008's place. The game hands on the last frame's camera in the
// part it skips: the world counted as standing still, and the motion blur smeared the player's car (seen 2026-12-25).
namespace GtsGraphics {
constexpr u32 kPool = 0x19885dd, kPoolPro = 0x19885c8;       // mov eax, imm32; mov ecx, imm32
constexpr u32 kCube = 0x19885cd, kCubeDefault = 0x1988936;   // mov esi, 256; mov ebx, 256
constexpr u32 kSharedHeight = 0x19889b1;                     // mov dword [rbp-76], 2160
constexpr u32 kCascades = 0x1988cfc;                         // movabs rax, 0x40000000400
constexpr u32 kWetMirror = 0xac286a;                         // mov ecx, [r13+0x1280]: the power of two of its width
constexpr u32 kCrowd = 0xab03e6;                             // test r12d, r12d; je past the crowd's load

bool Holds(const u8* at, std::initializer_list<u8> bytes) {
    return ReadableRange(at, bytes.size() + 4) && std::memcmp(at, bytes.begin(), bytes.size()) == 0;
}

/// Puts another number into the instruction whose first `opcode` bytes stand before it.
bool SetNumber(u8* base, u32 rva, size_t opcode, u32 value, const char* name) {
    const std::vector<u8> before{base + rva, base + rva + opcode + 4};
    std::vector<u8> after = before;
    std::memcpy(after.data() + opcode, &value, 4);
    return before == after || Apply(base, Patch{rva, before, after, name});
}

u32 NumberAt(const u8* at) {
    u32 value;
    std::memcpy(&value, at, 4);
    return value;
}

/// The switch's number if it is one of those offered, or `otherwise`.
int Choice(const char* name, std::initializer_list<int> offered, int otherwise) {
    const char* const env = std::getenv(name);
    if (!env || !*env) return otherwise;
    const int asked = std::atoi(env);
    if (asked == otherwise || std::ranges::find(offered, asked) != offered.end()) return asked;
    std::fprintf(stderr, "[patch] FEAT-GTS-537: %s=%s is not one of its values, not applied\n", name, env);
    return otherwise;
}

/// The wet road's mirror: its power of two is read for each picture the game plans; a stub adds the steps to it, or
/// gives it `fixed` if that is not 0. Those below 9 stay.
bool PlanWetMirror(u8* base, int steps, u32 fixed) {
    u8* const stub = AllocNear(base);
    if (!stub) return false;
    const auto jump = [](const u8* from, const u8* to) {
        std::vector<u8> code{0xe9, 0, 0, 0, 0};
        const s32 distance = static_cast<s32>(to - (from + 5));
        std::memcpy(code.data() + 1, &distance, 4);
        return code;
    };
    const std::vector<u8> before{base + kWetMirror, base + kWetMirror + 7};
    std::vector<u8> code = before;
    // cmp ecx, 9; jl over the next; mov ecx, fixed or add ecx, steps
    if (fixed != 0) {
        code.insert(code.end(), {0x83, 0xf9, 0x09, 0x7c, 0x05, 0xb9, static_cast<u8>(fixed), 0x00, 0x00, 0x00});
    } else {
        code.insert(code.end(), {0x83, 0xf9, 0x09, 0x7c, 0x03, 0x83, 0xc1, static_cast<u8>(static_cast<s8>(steps))});
    }
    const auto back = jump(stub + code.size(), base + kWetMirror + before.size());
    code.insert(code.end(), back.begin(), back.end());
    std::memcpy(stub, code.data(), code.size());
    FlushInstructionCache(GetCurrentProcess(), stub, code.size());
    std::vector<u8> replacement = jump(base + kWetMirror, stub);
    replacement.resize(before.size(), 0x90);
    return Apply(base, Patch{kWetMirror, before, replacement, "FEAT-GTS-537 wet road mirror"});
}

void Install(u8* base) {
    if (Common::IsGt7()) return;
    const u32 cube = static_cast<u32>(Choice("SHADGT_GTS_CUBE_PIXELS", {64, 128, 512, 1024}, 256));
    const u32 cascades = static_cast<u32>(Choice("SHADGT_GTS_SHADOW_MAP_SIZE", {512, 2048, 4096, 8192}, 1024));
    const auto smooth = Vulkan::SmoothMirror::ChoiceOf(static_cast<u32>(Choice("SHADGT_GTS_WET_MIRROR_SMOOTH", {4, 8, 16, 32}, 0)));
    const bool smoothed = smooth.samples != 1;
    const int wet = smoothed ? static_cast<int>(smooth.steps) : Choice("SHADGT_GTS_WET_MIRROR_STEPS", {-2, -1, 1}, 0);
    if (Choice("SHADGT_GTS_NO_SPECTATORS", {1}, 0) == 1) {
        // je -> jmp
        Apply(base, Patch{kCrowd, {0x45, 0x85, 0xe4, 0x74, 0x40, 0x80, 0x7d, 0xd4, 0x00, 0x74, 0x3a},
                          {0x45, 0x85, 0xe4, 0xeb, 0x40, 0x80, 0x7d, 0xd4, 0x00, 0x74, 0x3a}, "FEAT-GTS-537 no spectators"});
    }
    if (cube == 256 && cascades == 1024 && wet == 0 && !smoothed) return;
    if (!Holds(base + kPool, {0xb8}) || !Holds(base + kPoolPro, {0xb9}) ||
        !Holds(base + kCube, {0xbe, 0x00, 0x01, 0x00, 0x00}) || !Holds(base + kCubeDefault, {0xbb, 0x00, 0x01, 0x00, 0x00}) ||
        !Holds(base + kSharedHeight, {0xc7, 0x45, 0xb4}) ||
        !Holds(base + kCascades, {0x48, 0xb8, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00}) ||
        !Holds(base + kWetMirror, {0x41, 0x8b, 0x8d, 0x80, 0x12, 0x00, 0x00})) {
        std::fprintf(stderr, "[patch] FEAT-GTS-537: unsupported executable, reflections and shadows stay as they are\n");
        return;
    }
    // The shared picture is 4096 pixels wide in the PS4 Pro mode, else 2048, with 8 bytes a pixel.
    const char* const neo = std::getenv("SHADGT_NEO");
    const bool pro = neo && neo[0] == '1';
    const u32 shared_mb = (cube == 512 ? 32u : cube == 1024 ? 128u : 0u) + (wet > 0 ? 32u : 0u);
    const u32 rows = shared_mb * (pro ? 32u : 64u);
    // Beside it: the filtered cubes, four 32-bit layers of the cascades, the wet mirror's smaller copies.
    const u64 side = std::max(cascades, 1024u);
    const u64 extra = (u64{shared_mb + (cube == 512 ? 48u : cube == 1024 ? 192u : 0u) + (wet > 0 ? 32u : 0u)} << 20) +
                      (side * side - 1024 * 1024) * 16;
    const u64 pool = NumberAt(base + kPool + 1) + extra, pool_pro = NumberAt(base + kPoolPro + 1) + extra;
    if (std::max(pool, pool_pro) > 0xffffffffull) {
        std::fprintf(stderr, "[patch] FEAT-GTS-537: the pictures would take more than 4 GB, not applied\n");
        return;
    }
    // The room first: without it nothing is made larger.
    if (extra != 0 && !(SetNumber(base, kPool, 1, static_cast<u32>(pool), "FEAT-GTS-537 render target pool") &&
                        SetNumber(base, kPoolPro, 1, static_cast<u32>(pool_pro), "FEAT-GTS-537 render target pool (Pro)") &&
                        SetNumber(base, kSharedHeight, 3, NumberAt(base + kSharedHeight + 3) + rows,
                                  "FEAT-GTS-537 room for a step's pictures"))) {
        return;
    }
    if (cube != 256) {
        SetNumber(base, kCube, 1, cube, "FEAT-GTS-537 car reflections");
        SetNumber(base, kCubeDefault, 1, cube, "FEAT-GTS-537 car reflections (default)");
    }
    if (cascades != 1024) {
        std::vector<u8> before{base + kCascades, base + kCascades + 10}, after = before;
        std::memcpy(after.data() + 2, &cascades, 4);
        std::memcpy(after.data() + 6, &cascades, 4);
        if (Apply(base, Patch{kCascades, before, after, "FEAT-GTS-537 shadow cascades"}) && cascades > 1024) {
            Native::cascade_side = cascades; // GFX-GT7-733
        }
    }
    const bool plan = wet != 0 || smoothed;
    const bool planned = plan && PlanWetMirror(base, wet, smoothed ? 10 + smooth.steps : 0);
    if (planned && smoothed) {
        Vulkan::SmoothMirror::g_width = 1024;
        Vulkan::SmoothMirror::g_steps = smooth.steps;
    }
    std::fprintf(stderr, "[patch] FEAT-GTS-537: car reflections %u, shadows %u, wet road %+d with %u samples%s, pools +%llu MB\n",
                 cube, cascades, planned ? wet : 0, planned ? smooth.samples : 1,
                 plan && !planned ? " (no memory near the game's code)" : "",
                 static_cast<unsigned long long>(extra >> 20));
}
} // namespace GtsGraphics
namespace Gt7DrawIdentity {
// FEAT-SGT-079 (free80, SHADGT_DRAW_TAG_SEND=4, the default since PERF-GT7-318): the engine's identity of a draw, for the draw
// replay's tag (see video_core/amdgpu/draw_identity.h). Two of GT7's draw call sites (eboot addresses; runtime =
// 0x140010000 + eboot) are sent through a stub of RyGT's that stores what identifies the draw there into the calling
// thread's slots and then jumps on to the game's own target; nothing of the game's code is moved or copied. Each call
// is checked (an E8 reaching the expected target) and left alone, logged once, when it differs. What each site
// stores was measured under the debugger (design note 52qh):
// - 0x26c445a, the shape-draw op's sub-view loop (76% of a frame's draws, return 0x1426D445F): M = [rbp-0x1d8] (the
//   model instance), pc = r13 (the op's address in the model's program), r14 (the shape's own long-lived record), r15;
// - 0x26c3d73, the same op's batch-run draw (return 0x1426D3D78): M and pc (the same frame as the first: rbp, r13).
// Left out: 0x26c9e27, a PGL draw of the same op (return 0x1426D9E2C, 81 draws): its unique value, rdx, was measured at
// the Gnm wrapper's entry, not at this call; the PGL function between them may change it.
// r11 is the stubs' only scratch register (a call site's r11 is dead: caller-saved, no argument); flags are untouched.
// The slots are reached through gs: the converted game runs on ordinary Windows threads, whose gs is the TEB (as
// gts_hooks.cpp already relies on, reading gs:[0x58] on the game's threads).
namespace S = DrawIdentityStub;
struct Site {
    u64 call;
    u64 target;
    u8 site;
    std::array<S::Src, 5> src;
    const char* name;
};
// free100 (SHADGT_DRAW_TAG_SEND=8 or 9): the sub-view loop's fifth value is r12 (8: the register at the call; 9: its
// interpreter frame slot [rbp-0x2c0]), which tells apart the loop's re-issues of one r14 (bit test at 0x1426D2831;
// design note 52qw-re). Other forms store 0 there (the hash leaves it out).
constexpr std::array<Site, 2> kSites{{
    {0x26c445a, 0xa90ef0, 1, {S::RbpModel, S::R13, S::R14, S::R15, S::None}, "shape draw, sub-view loop"},
    {0x26c3d73, 0xa90ef0, 2, {S::RbpModel, S::R13, S::None, S::None, S::None}, "shape draw, batch runs"},
}};
// FEAT-GT7-821: 1.73 keeps the same kinds of values in other registers and frame slots. A batch's last run, which
// jumps into the first call in 1.71, has a call of its own there. The fifth value of forms 8 and 9 is [rbp-0x280].
constexpr std::array<Site, 3> kSites173{{
    {0x241c46a, 0xafafb0, 1, {S::RbpModel173, S::R12, S::R15, S::R13, S::None}, "shape draw, sub-view loop"},
    {0x242318f, 0xafafb0, 1, {S::RbpModel173, S::R12, S::R15, S::R14, S::None}, "shape draw, last batch run"},
    {0x241bd8b, 0xafafb0, 2, {S::RbpModel173, S::RbpItem173, S::None, S::None, S::None}, "shape draw, batch runs"},
}};

void Install(u8* base) {
    const int form = DrawIdentity::g_form = DrawIdentity::AskedForm();
    // free81: 5-7 the variants; free100: 8 and 9 (r12)
    if (!Common::IsGt7() || form < 4 || form > 9) return;
    std::array<u32, 6> slot{};
    for (auto& s : slot) {
        const DWORD index = TlsAlloc();
        if (index == TLS_OUT_OF_INDEXES || index >= 64) { // only the TEB's own 64 slots are at a fixed gs offset
            std::fprintf(stderr, "[patch] FEAT-SGT-079 free80: no TLS slot below 64 (%lu): draw identity off\n",
                         static_cast<unsigned long>(index));
            return;
        }
        s = 0x1480 + 8 * index; // TEB TlsSlots
    }
    u8* const stubs = AllocNear(base);
    if (!stubs) {
        std::fprintf(stderr, "[patch] FEAT-SGT-079 free80: no memory near the game's code: draw identity off\n");
        return;
    }
    u32 used = 0, applied = 0;
    const auto sites = Gt7Is173() ? std::span<const Site>{kSites173} : std::span<const Site>{kSites};
    for (const Site& site : sites) {
        u8* const call = base + site.call + kTextRvaShift;
        u8* const target = base + site.target + kTextRvaShift;
        s32 rel = 0;
        if (ReadableRange(call, 5)) std::memcpy(&rel, call + 1, 4);
        if (!ReadableRange(call, 5) || call[0] != 0xe8 || call + 5 + rel != target) {
            std::fprintf(stderr, "[patch] FEAT-SGT-079 free80: draw identity site %#llx (%s): the call differs, "
                                 "not applied\n", static_cast<unsigned long long>(site.call), site.name);
            continue;
        }
        auto src = site.src;
        if (site.site == 1 && form >= 8) { // free100
            src[4] = Gt7Is173() ? S::RbpR14_173 : (form == 8 ? S::R12 : S::RbpR12);
        }
        const std::vector<u8> code = S::Build(src, slot, site.site, reinterpret_cast<u64>(target)); // RyGT's own code
        if (used + code.size() > 0x1000) break;
        u8* const stub = stubs + used;
        std::memcpy(stub, code.data(), code.size());
        used += u32((code.size() + 15) & ~size_t(15));
        FlushInstructionCache(GetCurrentProcess(), stub, code.size());
        const s32 new_rel = static_cast<s32>(stub - (call + 5));
        DWORD old_protect = 0;
        if (!VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &old_protect)) continue;
        std::memcpy(call + 1, &new_rel, 4);
        DWORD ignored = 0;
        VirtualProtect(call, 5, old_protect, &ignored);
        FlushInstructionCache(GetCurrentProcess(), call, 5);
        ++applied;
        std::fprintf(stderr, "[patch] FEAT-SGT-079 free80: draw identity site %u at %#llx (%s) applied\n", site.site,
                     static_cast<unsigned long long>(site.call), site.name);
    }
    // PERF-GT7-318: in an update of the game whose calls are others no draw has an identity, and the renderer knows
    // them by what they draw (DrawIdentity::Installed).
    if (applied != 0) DrawIdentity::g_slot = slot;
}
} // namespace Gt7DrawIdentity

// FEAT-GT7-462: GT7's Power Pack for players who own it. The PS4 game (1.71, 1.73) has all of it, but asks
// the store whether it is owned, which cannot answer here, and shows its ship on the world map only
// after Menu Book 9. SHADGT_GT7_POWER_PACK=1 answers both; the other buildings keep their own state.
// All three places are checked before the first is changed. Memory only, no file is touched.
namespace Gt7PowerPack {
constexpr Gt7Place kOwned{0x3b56e20, 0x3d9c8a0};     // bool: the entitlement is there
constexpr Gt7Place kOwnedFlag{0x3caa673, 0x3f06973}; // mov bl, [rbx+0x29]: the flag the store service keeps
constexpr Gt7Place kStatus{0x3b7ff90, 0x3dc6170};    // int (const std::string& building): 0 hidden, 1 appears, 2 shown
constexpr u8 kOwnedBytes[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53};
constexpr u8 kOwnedFlagBytes[] = {0x8a, 0x5b, 0x29};
constexpr u8 kStatusBytes[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
constexpr s32 kShown = 2;
using StatusFn = s32(PS4_SYSV_ABI*)(const u8*);
StatusFn status_original = nullptr;

// The game's std::string: characters (or a pointer to them from 16 on) at +8, size +0x18, room +0x20.
std::string_view GameString(const u8* text) {
    const u64 size = *reinterpret_cast<const u64*>(text + 0x18);
    const u64 room = *reinterpret_cast<const u64*>(text + 0x20);
    const char* chars = room < 16 ? reinterpret_cast<const char*>(text + 8)
                                  : *reinterpret_cast<const char* const*>(text + 8);
    return {chars, size};
}

s32 PS4_SYSV_ABI StatusHook(const u8* building) {
    const std::string_view name = GameString(building);
    if (name == "special_events") { // the ship; the map asks for each building by name
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[patch] FEAT-GT7-462: the Power Pack's ship is shown\n");
        });
        return kShown;
    }
    return status_original(building);
}

void Install(u8* base) {
    const char* env = std::getenv("SHADGT_GT7_POWER_PACK");
    if (!(env && env[0] == '1')) return;
    const auto matches = [&](u64 va, const auto& bytes) {
        const u8* at = base + va + Native::kEbootToExe;
        return ReadableRange(at, sizeof(bytes)) && std::memcmp(at, bytes, sizeof(bytes)) == 0;
    };
    if (!matches(kOwned, kOwnedBytes) || !matches(kOwnedFlag, kOwnedFlagBytes) ||
        !matches(kStatus, kStatusBytes)) {
        std::fprintf(stderr, "[patch] FEAT-GT7-462: neither GT7 1.71 nor 1.73, the Power Pack is left alone\n");
        return;
    }
    static Native::NearCode code{base};
    status_original = reinterpret_cast<StatusFn>(
        Native::HookEntry(code, base, kStatus, kStatusBytes, reinterpret_cast<void*>(&StatusHook),
                          "FEAT-GT7-462 map building state"));
    if (!status_original) return;
    Apply(base, {kOwned + Native::kEbootToExe, {0x55, 0x48, 0x89}, {0xb0, 0x01, 0xc3}, // mov al, 1; ret
                 "FEAT-GT7-462 Power Pack owned"});
    Apply(base, {kOwnedFlag + Native::kEbootToExe, {0x8a, 0x5b, 0x29}, {0xb3, 0x01, 0x90}, // mov bl, 1
                 "FEAT-GT7-462 Power Pack owned flag"});
}
} // namespace Gt7PowerPack

// FIX-GT7-825: RyGT's libSceWebBrowserDialog up to the nightly of 2026-12-17 throws a C++ exception when the game ends a web
// page that isn't open, or one that has finished, and the game closes: GT7 1.73 does so when the Power Pack is opened. RyGT's
// source has the cure (FIX-RT-171), the released library not yet: the same functions here, put over the library's.
// SHADGT_GT7_DIALOG_FIX=0: the library's own.
namespace DialogFix {
constexpr int kNotInitialized = int(0x80B80003u), kAlreadyInitialized = int(0x80B80004u), kNotFinished = int(0x80B80005u),
              kBusy = int(0x80B80007u), kNull = int(0x80B8000Du);
enum Status { None, Initialized, Running, Finished };
std::atomic<int> g_web{None};

int PS4_SYSV_ABI WebInitialize() {
    int expected = None;
    return g_web.compare_exchange_strong(expected, Initialized) ? 0 : kAlreadyInitialized;
}
int PS4_SYSV_ABI WebTerminate() {
    return g_web.exchange(None) == None ? kNotInitialized : 0;
}
int PS4_SYSV_ABI WebStatus() {
    return g_web.load();
}
int PS4_SYSV_ABI WebOpen(const void* param) {
    const int status = g_web.load();
    if (status == None) return kNotInitialized;
    if (status == Running) return kBusy;
    if (!param) return kNull;
    g_web = Finished; // nothing is shown: closed at once, as by the player
    return 0;
}
int PS4_SYSV_ABI WebClose() {
    return g_web.load() == None ? kNotInitialized : 0;
}
int PS4_SYSV_ABI WebResult(s32* result) {
    const int status = g_web.load();
    if (status == None) return kNotInitialized;
    if (!result) return kNull;
    if (status != Finished) return kNotFinished;
    *result = 1; // closed by the player
    return 0;
}

/// "mov rax, to; jmp rax" over the library's function. False: the library has no such function.
bool Over(HMODULE library, const char* nid, const void* to) {
    u8* const code = reinterpret_cast<u8*>(GetProcAddress(library, nid));
    if (!code || !ReadableRange(code, 12)) return false;
    u8 jump[12]{0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0};
    std::memcpy(jump + 2, &to, 8);
    DWORD old = 0, ignored = 0;
    if (!VirtualProtect(code, sizeof(jump), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(code, jump, sizeof(jump));
    VirtualProtect(code, sizeof(jump), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), code, sizeof(jump));
    return true;
}
template <class F>
const void* P(F* function) {
    return reinterpret_cast<const void*>(function);
}
/// True: done, or nothing to do.
bool Web() {
    const HMODULE library = GetModuleHandleA("libSceWebBrowserDialog.prx");
    if (!library) return false;
    const u32 done = Over(library, "jqb7HntFQFc", P(&WebInitialize)) + Over(library, "ocHtyBwHfys", P(&WebTerminate)) +
                     Over(library, "h1dR-t5ISgg", P(&WebStatus)) + Over(library, "FraP7debcdg", P(&WebOpen)) +
                     Over(library, "PSK+Eik919Q", P(&WebClose)) + Over(library, "vCaW0fgVQmc", P(&WebResult));
    std::fprintf(stderr, "[patch] FIX-GT7-825: closing a web page can't end the game (%u of 6 functions)\n", done);
    return true;
}
void Install() {
    const char* const env = std::getenv("SHADGT_GT7_DIALOG_FIX");
    if (!Common::IsGt7() || (env && env[0] == '0') || Web()) return;
    std::thread([] { // the library is loaded with the game's own, or when the game asks for it
        for (u32 i = 0; i < 36000 && !Web(); ++i) Sleep(100);
    }).detach();
}
} // namespace DialogFix

// FEAT-GT7-824: PERF-GT7-261 for GT7 1.73. libSceNet lets 1.71's failed online requests be made again at once, without RyGT
// online; its list has 1.71's five places only, and 1.73 waited 1.6 to 1.8 s a request at the start and at each return to the
// map. The same loops: "jle over the sleep" becomes "nop; jmp". RYGT_GT7_RETRY_WAIT=1 keeps the game's waits.
static void InstallGt7RetryWaits(u8* module) {
    if (!Gt7Is173()) return;
    const auto on = [](const char* name) {
        const char* const env = std::getenv(name);
        return env && env[0] == '1';
    };
    if (on("RYGT_GT7_RETRY_WAIT") || on("RYGT_ONLINE")) return;
    if (std::FILE* const settings = std::fopen("CUSA24769.RyGT.ini", "r")) { // the game's folder is the current one
        char line[1024];
        bool online = false;
        while (std::fgets(line, sizeof(line), settings)) online |= std::strncmp(line, "online=1", 8) == 0;
        std::fclose(settings);
        if (online) return;
    }
    constexpr struct { u64 at; u8 over[4]; } kWaits[]{
        {0x2e609eb, {0x0c, 0xf8, 0xff, 0xff}}, {0x2e65dba, {0x74, 0xfd, 0xff, 0xff}}, {0x2e67c87, {0xa7, 0xfb, 0xff, 0xff}},
        {0x2e6af50, {0x7c, 0xf7, 0xff, 0xff}}, {0x3212773, {0x05, 0xfb, 0xff, 0xff}},
    };
    u32 done = 0;
    for (const auto& wait : kWaits) {
        u8* const code = module + kTextRvaShift + wait.at;
        if (!ReadableRange(code, 6) || code[0] != 0x0f || code[1] != 0x8e || std::memcmp(code + 2, wait.over, 4) != 0) continue;
        DWORD old = 0, ignored = 0;
        if (!VirtualProtect(code, 2, PAGE_EXECUTE_READWRITE, &old)) continue;
        code[0] = 0x90, code[1] = 0xe9;
        VirtualProtect(code, 2, old, &ignored);
        FlushInstructionCache(GetCurrentProcess(), code, 2);
        ++done;
    }
    std::fprintf(stderr, "[patch] FEAT-GT7-824: without RyGT online, GT7's failed requests are made again at once (%u of %zu places)\n",
                 done, std::size(kWaits));
}

// FEAT-GT7-317, FEAT-GTS-536
bool Gt7RaceRate::Installed() {
    return RaceRateFrames::g_installed;
}
u32 Gt7RaceRate::Refreshes() {
    return RaceRateFrames::g_refresh_rate.load(std::memory_order_acquire);
}
std::chrono::steady_clock::time_point Gt7RaceRate::Refresh(std::chrono::steady_clock::time_point due) {
    return Installed() ? RaceRateFrames::Refresh(due) : due;
}
// FIX-GT7-895
bool Gt7RaceRate::HeadsetInstalled() {
    return Gt7RaceRateHooks::g_headset;
}
void Gt7RaceRate::HeadsetUpdate(const u8* race, u32 rate) {
    Gt7RaceRateHooks::HeadsetUpdate(race, rate);
}
void Gt7RaceRate::HeadsetStep(bool ticks, bool passes, bool ticked, float past) {
    Gt7RaceRateHooks::HeadsetStep(ticks, passes, ticked, past);
}

void RytyApplyGamePatches() {
    // FEAT-GT7-821: which update of GT7 runs, before the first patch asks. Only where 1.73's place is mapped.
    if (const u8* const game = reinterpret_cast<const u8*>(GetModuleHandleA(nullptr)) + kTextRvaShift;
        Common::IsGt7() && ReadableRange(game + 0x3563b40, 20)) {
        Vulkan::RytyVr::Places::Detect(game);
    }
    InstallGt7RetryWaits(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FEAT-GT7-824
    DialogFix::Install(); // FIX-GT7-825
    Gt7CarSign::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    Gt7DrawIdentity::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FEAT-SGT-079 (free80)
    InstallPhotoExport();
    InstallScopedMenuCompiles(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallPhotoCaptureWatch(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FIX-SGT-049
    InstallFileShareDelete();
    InstallReadRetry();
    InstallRetailBuild(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallDebugSettingsTab(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallGt7SkipIntro(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallGt7NoSpectators(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallGt7Units(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallExperimentalSceneViewport(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallMenuSnapshotSessionGuard(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallIdleKeyboardClose(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    Gt7HdrStatus::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    Gt7Presets::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // NEO-GT7-014
    GtsProOptions::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // NEO-GTS-506
    InstallGtsProOutputLock(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // NEO-GTS-532
    InstallWideCamera(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallTriggerTelemetry(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallTriggerTelemetryGt7(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallUi4kImages(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallMirrorHalfRate(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallMotionBlurOption(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    Gt7ShadowRange::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FEAT-SGT-476
    InstallUi4kImagesGt7(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // DLSS-GT7-005
    if (!WetReflectionsWanted() && Common::IsGt7()) {
        // FEAT-SGT-514: the same in GT7: test dl, cl; jne (reflect when wet) -> a six-byte nop
        auto* const exe = reinterpret_cast<u8*>(GetModuleHandleA(nullptr));
        const bool v173 = Gt7Is173();
        Apply(exe, Patch{v173 ? 0x20df3a1u : 0x23b5a7bu,
                         v173 ? std::vector<u8>{0x84, 0xca, 0x0f, 0x85, 0x1e, 0x0a, 0x00, 0x00}
                              : std::vector<u8>{0x84, 0xca, 0x0f, 0x85, 0x7c, 0x0b, 0x00, 0x00},
                         {0x84, 0xca, 0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00}, "FEAT-SGT-514 GT7 wet-road reflections off"});
    } else if (!WetReflectionsWanted()) {
        // jne (reflect when wet) -> two nops
        Apply(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)),
              Patch{0xac27db, {0x75, 0x77}, {0x90, 0x90}, "GTS-007 wet-road reflections off"});
    }
    InstallMiscHooks(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallLewisChallenge(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallScriptPatches(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallGt7ScriptDump(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // DIAG-GT7-043
    InstallPrepareTour(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));   // FEAT-SGT-127
    InstallSceneCommandLog(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // DIAG-SGT-320
    InstallGt7RaceSignal(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // GAME-002
    InstallGt7RivalCars(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));  // DIAG-GT7-808
    InstallGt7ShapePump(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));  // PERF-GT7-260
    Gt7RaceRateHooks::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FEAT-GT7-317
    Vulkan::Gt7LateFrames::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // PERF-SGT-501, after it
    InstallGtsRaceStartSignal(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // GAME-006
    GtsRaceRateHooks::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FEAT-GTS-536
    InstallGt7CpuOcclusion(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // GAME-003
    InstallGt7JobIdle(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));      // GAME-008
    InstallGt7InvitationTicketFix(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FIX-GT7-320
    Gt7Cipher::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));     // PERF-GT7-113
    Gt7RaceContextGuard::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FIX-GT7-162
    Gt7JobXmmCopy::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));       // FIX-GT7-201
    Gt7PowerPack::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));       // FEAT-GT7-462
    Vulkan::RytyVr::InstallGamePatches(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FEAT-GT7-300
    RytyWheel::Start(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));                    // FEAT-GT7-450
    RytySophy::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));                  // FEAT-GT7-464
    RytyRig::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));                    // FEAT-GT7-793
#ifndef NDEBUG
    InstallTextEntryDiag(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
#endif
    InstallFatalErrorDiag(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    if (!(std::getenv("SHADGT_DECALS") && std::getenv("SHADGT_DECALS")[0] == '0')) {
        SyncDecals();
    }
    auto* base = reinterpret_cast<u8*>(GetModuleHandleA(nullptr));
    ApplyEnvironmentPatches(base);
    Gt7NativeMenu::Install(base);
    InstallWideSceneAllocation(base); // WIDE-001: after the launcher's scene size
    Gt7ShadowMapSize::Install(base);  // FEAT-SGT-477: after the launcher's pool sizes
    Gt7WetMirrorSize::Install(base);  // FEAT-SGT-511: likewise
    Gt7CubeSize::Install(base);       // FEAT-SGT-513: likewise
    GtsGraphics::Install(base);       // FEAT-GTS-537: likewise
}

namespace Vulkan {
// The 16:9 panel GT7's menus are drawn at inside a display buffer registered at this size, or 0
// when the menus have the display's own size. FEAT-SGT-243: on a display taller than 16:9 the
// panel has the display's width and fewer rows, so both are returned.
u32 RytyGt7MenuWidth(u32 registered_width, u32 registered_height) {
    using namespace Gt7NativeMenu;
    return active_extent.load(std::memory_order_acquire) &&
           (output_width > menu_width || output_height > menu_height) &&
           registered_width == output_width && registered_height == output_height ? menu_width : 0;
}
u32 RytyGt7MenuHeight(u32 registered_width, u32 registered_height) {
    return RytyGt7MenuWidth(registered_width, registered_height) ? Gt7NativeMenu::menu_height : 0;
}
bool RytyGt7NativeDlssMenu() {
    using namespace Gt7NativeMenu;
    if (native_dlaa) return Rewards::active_stage.load(std::memory_order_acquire) != nullptr;
    return dlss_layout && active_extent.load(std::memory_order_acquire) != PackedExtent(wide_width, height);
}
// FEAT-GT7-204 (F02): the size of the screen as the game has it now (the track's or the menus' layout),
// width in the high half, or 0 before the layout is installed.
u64 RytyGt7ScreenExtent() {
    const u32 extent = Gt7NativeMenu::active_extent.load(std::memory_order_acquire);
    return (u64{extent & 0xffffu} << 32) | (extent >> 16);
}
bool RytyGt7MenuActive() {
    using namespace Gt7NativeMenu;
    return active_extent.load(std::memory_order_acquire) == PackedExtent(menu_width, menu_height);
}
bool RytyGt7RacePaused() {
    return g_gt7_race_paused.load(std::memory_order_relaxed);
}
bool RytyGt7ReplayReady() {
    return g_gt7_replay_ready.load(std::memory_order_relaxed) &&
           !Gt7NativeMenu::Rewards::active_stage.load(std::memory_order_acquire);
}
// GAME-006: the race runs (from its start countdown to its finish), and whether a hook reads it.
/// DIAG-GT7-811: the car the player's entry gets when it is built next (the hook of SHADGT_PLAYER_CAR).
void RytyGt7SetPlayerCar(s32 code) {
    g_gt7_player_car = code;
}

bool RytyRaceRunning() {
    return g_race_running.load(std::memory_order_relaxed);
}
// FEAT-SGT-387: GT7's idle demo plays its race (not one the player drives).
bool RytyIdleDemo() {
    return g_idle_demo.load(std::memory_order_relaxed);
}
bool RytyRaceStartSignal() {
    return RaceStartSignalOn() && g_race_signal.load(std::memory_order_relaxed);
}
// FIX-GTS-531: a GT Sport replay plays (its time runs).
bool RytyReplayPlaying() {
    return g_replay_playing.load(std::memory_order_relaxed);
}
// FEAT-GT7-300: counts the race module's frames: it stands still as soon as a race is left.
u64 RytyGt7RaceFrames() {
    return g_gt7_org_race_calls.load(std::memory_order_relaxed);
}
// FEAT-GT7-300: a race from its countdown to its finish, its pause menu included. Only as new as the
// race module's last frame (RytyGt7RaceFrames).
bool RytyGt7RaceOnTrack() {
    return g_gt7_race_on_track.load(std::memory_order_relaxed);
}
// FIX-GT7-339: a race's session is there, its countdown is not (the loading, the showing of the grid). False too where
// no hook reads the race's state.
bool RytyGt7RaceBeforeStart() {
    return RytyRaceStartSignal() && g_gt7_race_before_start.load(std::memory_order_relaxed);
}
bool RytyGt7RaceHookInstalled() {
    return g_gt7_race_hook_installed.load(std::memory_order_relaxed);
}
// FIX-110: true while a race project runs (see NoteProjectScript).
bool RytyGtsInRace() {
    return g_in_race.load(std::memory_order_relaxed);
}
// FIX-GT7-140: GT Sport's script-read hook is in, so RytyGtsInRace follows the game's projects.
bool RytyGtsProjectHooks() {
    return g_project_hooks.load(std::memory_order_relaxed);
}
// WIDE-015: true from a race project until the menus proper (its own pages included).
bool RytyGtsRaceSession() {
    return g_race_session.load(std::memory_order_relaxed);
}
// WIDE-059: the replay's photo mode is open.
bool RytyGtsPhotoMode() {
    return g_photo_mode.load(std::memory_order_relaxed);
}
// WIDE-020: the menu screen shown wide (1 main menu, 2 Home, 3 livery editor), or 0.
int RytyGtsMenuScreen() {
    return g_menu_screen.load(std::memory_order_relaxed);
}
bool RytyGtsMenuCaptureCanContinue() {
    return g_scoped_menu_compiles && g_capture_compiles.CanContinue();
}
bool RytyGtsMenuCaptureAvailable() {
    return g_scoped_menu_compiles;
}
// FIX-SGT-049: GT Sport is rendering a photo (see InstallPhotoCaptureWatch).
bool RytyGtsPhotoCaptureRunning() {
    if (g_in_race.load(std::memory_order_relaxed)) {
        return false;
    }
    const auto count_at = [](u64 address, s32 most) {
        s32 count = 0;
        return Core::RytyMemory::GuardedCopy(&count, reinterpret_cast<const void*>(address),
                                             sizeof(count)) && count >= 1 && count <= most;
    };
    // Scapes: three files a photo, at most four photos queued.
    if (const u64 stage = g_photo_stage.load(std::memory_order_relaxed);
        stage != 0 && g_photo_mode.load(std::memory_order_relaxed) && count_at(stage + 0xc18, 12)) {
        return true;
    }
    // A replay's photo mode: one count a photo.
    const u8* const slot = g_photo_handle_slot.load(std::memory_order_acquire);
    u64 handle = 0, framework = 0;
    if (!slot || !Core::RytyMemory::GuardedCopy(&handle, slot, sizeof(handle)) || handle == 0 ||
        !Core::RytyMemory::GuardedCopy(&framework, reinterpret_cast<const void*>(handle),
                                       sizeof(framework)) || framework == 0) {
        return false;
    }
#ifdef SHADGT_DIAGNOSTICS
    static std::atomic<u64> framework_seen{0};
    if (framework_seen.exchange(framework, std::memory_order_relaxed) != framework) {
        std::fprintf(stderr, "[patch] FIX-SGT-049 replay photo mode: framework %llx\n",
                     static_cast<unsigned long long>(framework));
    }
#endif
    return count_at(framework + 0x82e1c, 8);
}
bool RytyGtsMenuSnapshotsAllowed() {
    return g_snapshot_session_ready && g_snapshot_session.Idle() && !RytyGtsInRace();
}
} // namespace Vulkan
