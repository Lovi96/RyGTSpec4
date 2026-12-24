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
#include "ryty_gpu/draw_identity_stub.h"     // FEAT-SGT-079 (free80)
#include <cstdio>
#include <array>
#include <algorithm>
#include <bit>
#include <array>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <intrin.h>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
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
#include "ryty_gpu/native/entry_hook.h"
#include "ryty_gpu/native/menu_snapshot_session.h"
#include "ryty_gpu/native/menu_capture_compile_guard.h"
#include "ryty_gpu/native/menu_compile_policy.h"
#include "ryty_gpu/native/scene_history_origin.h"
#include "input/telemetry_haptics_output.h"
#include "input/trigger_feedback.h"
#include "ryty_gpu/ryty_dlssg.h"
#include "ryty_gpu/gt7_menu_layout.h"
#include "ryty_gpu/gt7_mirror_size.h"
#include "ryty_gpu/ryty_dlss_layout.h"
#include "ryty_gpu/wide_scene_size.h"
#include "core/file_format/psf.h"
#include "common/ryty_param_sfo.h"
#include "ryty_gpu/gt7_preset_options.h"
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
};
constexpr u64 kMiscCtor = 0x6c7370;
constexpr u64 kMiscCtorCalls[] = {0x10de5b9, 0x6c712a, 0x6c8faa};
constexpr u64 kTextRvaShift = 0x10000;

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
u8* AllocNear(u8* base) {
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const u64 granularity = system.dwAllocationGranularity;
    for (u64 distance = granularity; distance < (1ULL << 30); distance += granularity) {
        for (const s64 sign : {-1, 1}) {
            const u64 address =
                (reinterpret_cast<u64>(base) + sign * static_cast<s64>(distance)) & ~(granularity - 1);
            if (void* memory = VirtualAlloc(reinterpret_cast<void*>(address), 0x1000,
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

// Points the rel32 call at `call_rva` (which must call `target_rva`) at `hook` through a stub.
bool RedirectCall(u8* base, u8* stub, u64 call_rva, u64 target_rva, void* hook, const char* name) {
    u8* call = base + call_rva + kTextRvaShift;
    s32 rel = 0;
    std::memcpy(&rel, call + 1, 4);
    if (call[0] != 0xe8 || call + 5 + rel != base + target_rva + kTextRvaShift) {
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
constexpr u64 kGt7MakeScriptStream = 0x2bec690;     // void make(Stream** out, Stream** in, u8* iv)
constexpr u64 kGt7MakeScriptStreamCall = 0x2b7e712; // its call in the script loader
constexpr u64 kGt7ScriptStreamRead = 0x2beb2f0;     // u64 read(Stream*, u8* to, u64 size)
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
    void Text(std::string_view text) {
        Op(29);
        Sym(text);
    }
    void Int(s32 value) {
        Op(12);
        U32(static_cast<u32>(value));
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

// Copies a script file, changing the symbol indices and jumps that the added code moves.
class ArcadeScriptPatch {
public:
    explicit ArcadeScriptPatch(const std::vector<u8>& in) : in_{in} {}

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
            write_ = root_ == kArcadeControl || root_ == kArcadeTop;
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
        if (!ok_ || placed_ != std::size(kArcadeSites)) {
            return false;
        }
        out.swap(out_);
        return true;
    }

    u32 Placed() const { return placed_; }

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
            for (const auto& candidate : kArcadeSites) {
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
        Out32(stack + (site ? 8 : 0));
        Out32(locals + (site ? 4 : 0));
        Out32(statics + (site ? 2 : 0));
        Out32(count + code.Count());
        for (u32 i = 0; i < count && ok_; ++i) {
            if (site && i == site->at) {
                // Each site's first instruction is a variable's evaluation.
                if (pos_ + 5 > in_.size() || in_[pos_ + 4] != 38) {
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
    std::vector<u8> out_;
    size_t pos_{};
    bool ok_{true};
    bool write_{};
    std::string_view root_;
    std::vector<std::string_view> names_;
    std::vector<u32> map_;
    u32 mapped_{};
    u32 placed_{};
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
std::vector<ScriptCopy> g_script_copies;

void PS4_SYSV_ABI MakeScriptStreamHook(void** out, void* in, void* iv) {
    g_make_script_stream(out, in, iv);
    std::scoped_lock lock{g_script_dump_mutex};
    if (g_arcade_memory) {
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
        ArcadeScriptPatch patch{data};
        std::vector<u8> changed;
        if (patch.Run(changed)) {
            std::fprintf(stderr, "[patch] FIX-GT7-060 Arcade remembers its choices (%zu bytes added)\n",
                         changed.size() - data.size());
            data.swap(changed);
        } else if (patch.Placed() != 0) {
            std::fprintf(stderr, "[patch] FIX-GT7-060: Arcade's scripts differ, not applied\n");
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
    if (g_arcade_memory) {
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
    if (!dump && !g_arcade_memory) {
        return;
    }
    u8* stubs = AllocNear(base);
    if (!stubs) {
        std::fprintf(stderr, "[patch] DIAG-GT7-043: no memory near the game's code for the hooks\n");
        g_arcade_memory = false;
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
// was not observed, so the flag also falls when the module has not run for five seconds (one
// second fell during the stalls of a race's loading and countdown). Another version of the game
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
// module stops running for five seconds (the menus).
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
constexpr u64 kGt7ShapePumpCall = 0x269874e;
constexpr u64 kGt7ShapePump = 0x2698fb0;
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

void NoteGt7Race(bool race, const char* why) {
    if (!race) {
        g_gt7_race_session_entered.store(false, std::memory_order_release);
    }
    if (g_in_race.exchange(race) == race) {
        return;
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
        g_gt7_race_paused.store(open && paused && t.type != 3 && (t.requested || t.started),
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
    // The flag falls when the module stops running.
    std::thread([] {
        for (;;) {
            Sleep(250);
            const u64 last = g_gt7_org_race_ms.load(std::memory_order_relaxed);
            if (last != 0 && GetTickCount64() - last > 5000) {
                NoteGt7Race(false, "org_race has not run for five seconds");
            }
        }
    }).detach();
    std::fprintf(stderr, "[patch] GAME-002 GT7 race signal applied (org_race's gate)\n");
    if (RaceStartSignalOn()) StartRaceSignal(); // GAME-006
}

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
    bool running = false;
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
    }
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
    std::fprintf(stderr, "[patch] GAME-006 GT Sport race start signal applied (org_race)\n");
}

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
constexpr u64 kGt7OcclusionMode = 0x363f2b0;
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
constexpr u64 kGt7OcclusionModeOne = 0x31; // the 1 of "mov eax, 1"

void InstallGt7CpuOcclusion(u8* base) {
    const u64 rva = kGt7OcclusionMode + kTextRvaShift;
    const u8* const code = base + rva;
    if (!ReadableRange(code, sizeof(kGt7OcclusionModeCode)) ||
        std::memcmp(code, kGt7OcclusionModeCode, sizeof(kGt7OcclusionModeCode)) != 0) {
        // GT Sport, or a GT7 version this address is not for.
        char name[MAX_PATH]{};
        GetModuleFileNameA(nullptr, name, sizeof(name));
        if (std::string_view{name}.ends_with("GT7.exe") || std::string_view{name}.ends_with("Gran Turismo 7.exe")) { // FEAT-RT-082
            std::fprintf(stderr, "[patch] GAME-003: the occlusion choice is not where version 1.71 "
                                 "has it, GT7 picks its occlusion culling itself\n");
        }
        return;
    }
    const char* env = std::getenv("SHADGT_GT7_OCCLUSION");
    if (!(env && std::string_view{env} == "cpu")) {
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
constexpr u64 kGt7JobIdleBackEdge = 0x333d085; // cmp byte [r14+0x1a],0 ; je loop head
constexpr u8 kGt7JobIdleBackEdgeCode[] = {0x41, 0x80, 0x7e, 0x1a, 0x00, 0x0f, 0x84, 0x50, 0xff,
                                          0xff, 0xff};
constexpr u64 kGt7JobIdleResume = 0x333cfe2; // the loop head after its PAUSE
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
    const Patch patches[] = {
        {0x181bc7c, {0x20, 0xd0, 0x88, 0x05, 0xed, 0x1d, 0xae, 0x04},
         {0xb0, 0x01, 0x88, 0x05, 0xed, 0x1d, 0xae, 0x04},
         "DLSS-GT7-005 4K interface images (1/2)"},
        {0x18f3751, {0x20, 0xca, 0x40, 0x38, 0xd6, 0x0f, 0x85, 0xc2, 0x02, 0x00, 0x00},
         {0xb2, 0x01, 0x40, 0x38, 0xd6, 0x0f, 0x85, 0xc2, 0x02, 0x00, 0x00},
         "DLSS-GT7-005 4K interface images (2/2)"},
    };
    constexpr u64 flag_rva = 0x62fda71;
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
    g_telemetry_update_gt7(service, context);
    const auto* packet = static_cast<const u8*>(service) + 0x1dc;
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
constexpr u64 kSettingsMake = 0x27a2990; // exe RVA
constexpr u64 kSettingsSlot = 0x6415300; // exe RVA of the pointer the maker stores
constexpr u8 kMakePrologue[]{0x55, 0x48, 0x89, 0xe5, 0x53, 0x50}; // push rbp; mov rbp,rsp; push rbx; push rax
constexpr u8 kMakeStore[]{0x48, 0x89, 0x1d, 0x37, 0x29, 0xc7, 0x03}; // 0x27a29c2: mov [rip+..], rbx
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
    if (!matches(kSettingsMake, kMakePrologue) || !matches(0x27a29c2, kMakeStore) ||
        !matches(0x1eef329, kScaleRead) || !matches(0x20aad4f, kScaleRead) ||
        !matches(0x371a6e9, kScaleRead)) {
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

constexpr u64 kXor = 0x3326e10;         // void xor(Cipher* self, u8* data, s64 size, u64 offset)
constexpr u64 kLoop = 0x3326f4b;        // keystream merge and the byte loop
constexpr u64 kJoin = 0x3326e50;        // the block computation, after the seek
constexpr u64 kResume = 0x3326e5f;      // after the three loads moved to the stub
constexpr u64 kEpilogue = 0x3327092;    // stack check and return
constexpr u64 kDefaultSeek = 0x2bec400; // vtable +0x8 that the code inlines
constexpr u64 kDefaultNext = 0x2bec410; // vtable +0x10 that the code inlines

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
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(entry, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        std::memcmp(entry, kEntryBytes, sizeof(kEntryBytes)) != 0 ||
        std::memcmp(base + kLoop + kTextRvaShift, kLoopBytes, sizeof(kLoopBytes)) != 0 ||
        std::memcmp(base + kEpilogue + kTextRvaShift, kTailBytes, sizeof(kTailBytes)) != 0) {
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
// sites hold GT7 1.71's bytes. SHADGT_GT7_JOB_XMM_COPY=0 turns it off.
namespace Gt7JobXmmCopy {

struct Site {
    u64 rva;
    bool r12; // the job in r12 (else rbx)
};
constexpr Site kSites[] = {{0x220f22b, true}, {0x220f522, false}, {0x239b2eb, true}, {0x239b54b, false}};
// vmovups ymm0,[rbp-0x60]; vmovups ymm1,[rbp-0x50]; vmovups [job+8],ymm0; vmovups [job+0x18],ymm1
constexpr u8 kR12Bytes[] = {0xc5, 0xfc, 0x10, 0x45, 0xa0, 0xc5, 0xfc, 0x10, 0x4d, 0xb0, 0xc4, 0xc1,
                            0x7c, 0x11, 0x44, 0x24, 0x08, 0xc4, 0xc1, 0x7c, 0x11, 0x4c, 0x24, 0x18};
constexpr u8 kRbxBytes[] = {0xc5, 0xfc, 0x10, 0x45, 0xa0, 0xc5, 0xfc, 0x10, 0x4d, 0xb0,
                            0xc5, 0xfc, 0x11, 0x43, 0x08, 0xc5, 0xfc, 0x11, 0x4b, 0x18};

void Install(u8* base) {
    const char* env = std::getenv("SHADGT_GT7_JOB_XMM_COPY");
    if (env && env[0] == '0') {
        return;
    }
    for (const Site& site : kSites) {
        const u8* bytes = site.r12 ? kR12Bytes : kRbxBytes;
        const size_t size = site.r12 ? sizeof(kR12Bytes) : sizeof(kRbxBytes);
        if (!ReadableRange(base + site.rva, size) || std::memcmp(base + site.rva, bytes, size) != 0) {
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
    for (const Site& site : kSites) {
        starts.push_back(code.size());
        const auto store = [&](u8 reg, u8 disp) { // vmovups [job+disp], xmm<reg>
            if (site.r12) {
                bytes({0xc4, 0xc1, 0x78, 0x11, static_cast<u8>(0x44 | (reg << 3)), 0x24, disp});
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
        const u64 back = reinterpret_cast<u64>(base + site.rva + (site.r12 ? sizeof(kR12Bytes)
                                                                           : sizeof(kRbxBytes)));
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
    for (size_t i = 0; i < std::size(kSites); ++i) {
        const Site& site = kSites[i];
        const u8* original = site.r12 ? kR12Bytes : kRbxBytes;
        const size_t size = site.r12 ? sizeof(kR12Bytes) : sizeof(kRbxBytes);
        const auto distance = reinterpret_cast<intptr_t>(stubs + starts[i]) -
                              reinterpret_cast<intptr_t>(base + site.rva + 5);
        if (distance < INT32_MIN || distance > INT32_MAX) {
            continue;
        }
        // jmp stub; int3 for the rest (nothing branches into these instructions).
        std::vector<u8> replacement(size, 0xcc);
        replacement[0] = 0xe9;
        const s32 relative = static_cast<s32>(distance);
        std::memcpy(replacement.data() + 1, &relative, sizeof(relative));
        applied += Apply(base, Patch{site.rva, std::vector<u8>(original, original + size),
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
constexpr u64 kLoad = 0x1eaa889;
constexpr u8 kLoadBytes[] = {0x49, 0x8b, 0x5d, 0x60, 0x4d, 0x8b, 0x7d, 0x58, 0x48,
                             0x85, 0xdb, 0x0f, 0x84, 0xa1, 0x03, 0x00, 0x00};
constexpr size_t kLoadsSize = 8;
// With a control block: a reference taken (lea r14,[rbx+8]; ... call), the read, the release.
constexpr u64 kRefPath = 0x1eaa89a;
constexpr u8 kRefPathBytes[] = {0x4c, 0x8d, 0x73, 0x08, 0x4c, 0x89, 0xf7, 0xbe, 0x01, 0x00, 0x00,
                                0x00, 0x31, 0xd2, 0xe8, 0x33, 0xab, 0xeb, 0x01, 0x45, 0x8b, 0x3f};
// Without one: mov r15d,[r15] (the read that faulted); jmp kResume.
constexpr u64 kNoRef = 0x1eaac3b;
constexpr u8 kNoRefBytes[] = {0x45, 0x8b, 0x3f, 0xe9, 0x88, 0xfc, 0xff, 0xff};
// cmp r15d,10: where both paths go on.
constexpr u64 kResume = 0x1eaa8cb;
constexpr u8 kResumeBytes[] = {0x41, 0x83, 0xff, 0x0a};
// The function's end, also reached from other paths: rbx reloaded with the stack guard's address,
// guard check against [rbp-0x30], add rsp,0x18, pops of rbx, r12-r15 and rbp, ret.
constexpr u64 kEnd = 0x1eaaae8;
constexpr u8 kEndBytes[] = {0x48, 0x8b, 0x1d, 0xf1, 0x41, 0x6d, 0x03, 0x48, 0x8b, 0x03, 0x48,
                            0x3b, 0x45, 0xd0, 0x75, 0x5b, 0x48, 0x83, 0xc4, 0x18, 0x5b, 0x41,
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

bool Matches(u8* base, u64 rva, const u8* bytes, size_t size) {
    return ReadableRange(base + rva, size) && std::memcmp(base + rva, bytes, size) == 0;
}

void Install(u8* base) {
    const char* env = std::getenv("SHADGT_RACE_CONTEXT_GUARD");
    if (env && env[0] == '0') {
        return;
    }
    if (!Matches(base, kLoad, kLoadBytes, sizeof(kLoadBytes)) ||
        !Matches(base, kRefPath, kRefPathBytes, sizeof(kRefPathBytes)) ||
        !Matches(base, kNoRef, kNoRefBytes, sizeof(kNoRefBytes)) ||
        !Matches(base, kResume, kResumeBytes, sizeof(kResumeBytes)) ||
        !Matches(base, kEnd, kEndBytes, sizeof(kEndBytes))) {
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
    code.insert(code.end(), kLoadBytes, kLoadBytes + kLoadsSize); // the game's two loads
    bytes({0x4d, 0x85, 0xff});       // test r15, r15
    bytes({0x74, 0x00});             // jz empty (set below)
    const size_t jz_empty = code.size() - 1;
    bytes({0x48, 0x85, 0xdb});       // test rbx, rbx
    bytes({0x74, 0x0e});             // jz no_ref (over the next jump: 6 + 8 bytes)
    jump(kRefPath);                  // a control block: reference, read, release, as the game does
    bytes({0x45, 0x8b, 0x3f});       // no_ref: mov r15d, [r15]   (the game's kNoRef read)
    jump(kResume);
    const size_t empty = code.size();
    // The function's end reloads rbx and pops every callee-saved register from its frame, so the
    // stub may use rbx to keep rsp across a 16-byte aligned call of Skipped(control block).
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
    static constexpr std::array<u8, 12> adapter{
        0x48, 0x81, 0xc7, 0x60, 0xff, 0xff, 0xff, 0xe9, 0xf4, 0xe9, 0xff, 0xff};
    const auto* thunk = base + 0x371b990;
    if (!ReadableRange(thunk, adapter.size()) || std::memcmp(thunk, adapter.data(), adapter.size()) != 0) {
        std::fputs("[native] GT7 CarSign: unrecognized render method\n", stderr);
        return;
    }
    static constexpr std::array<u8, 13> prologue{
        0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static Native::NearCode code{base};
    render_original = reinterpret_cast<Render>(Native::HookEntry(
        code, base, 0x370a390, prologue, reinterpret_cast<void*>(&RenderLabel), "GT7 CarSign"));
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
    if (size != 2048 && size != 4096 && size != 8192) {
        std::fprintf(stderr, "[patch] GT7 shadow map size: '%s' is not 2048, 4096 or 8192, not applied\n", env);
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
        const u64 extra = (u64{size} * size - 1024u * 1024u) * 4 * 4;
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
            std::fprintf(stderr, "[patch] GT7 shadow cascades: %ux%u, pools +%llu MB\n", size,
                         size, static_cast<unsigned long long>(extra >> 20));
        }
        return;
    }
    std::fprintf(stderr, "[patch] GT7 shadow map size: unsupported executable, not applied\n");
}
} // namespace Gt7ShadowMapSize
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
    for (const Site& site : kSites) {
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
        if (site.site == 1 && form >= 8) src[4] = form == 8 ? S::R12 : S::RbpR12; // free100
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

void RytyApplyGamePatches() {
    Gt7CarSign::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    Gt7DrawIdentity::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FEAT-SGT-079 (free80)
    InstallPhotoExport();
    InstallScopedMenuCompiles(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallPhotoCaptureWatch(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FIX-SGT-049
    InstallFileShareDelete();
    InstallRetailBuild(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallDebugSettingsTab(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallGt7SkipIntro(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallGt7NoSpectators(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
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
    if (!WetReflectionsWanted()) {
        // jne (reflect when wet) -> two nops
        Apply(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)),
              Patch{0xac27db, {0x75, 0x77}, {0x90, 0x90}, "GTS-007 wet-road reflections off"});
    }
    InstallMiscHooks(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallLewisChallenge(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallScriptPatches(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    InstallGt7ScriptDump(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // DIAG-GT7-043
    InstallGt7RaceSignal(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // GAME-002
    InstallGt7ShapePump(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));  // PERF-GT7-260
    InstallGtsRaceStartSignal(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // GAME-006
    InstallGt7CpuOcclusion(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // GAME-003
    InstallGt7JobIdle(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));      // GAME-008
    InstallGt7InvitationTicketFix(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FIX-GT7-320
    Gt7Cipher::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));     // PERF-GT7-113
    Gt7RaceContextGuard::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr))); // FIX-GT7-162
    Gt7JobXmmCopy::Install(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));       // FIX-GT7-201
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
bool RytyRaceRunning() {
    return g_race_running.load(std::memory_order_relaxed);
}
bool RytyRaceStartSignal() {
    return RaceStartSignalOn() && g_race_signal.load(std::memory_order_relaxed);
}
// FIX-GTS-531: a GT Sport replay plays (its time runs).
bool RytyReplayPlaying() {
    return g_replay_playing.load(std::memory_order_relaxed);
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
