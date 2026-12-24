// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>
#include <atomic>
#include <cwctype>
#include <map>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <algorithm>
#include <ctime>
#include <vector>
#include <string>
#include <thread>
#include <fmt/format.h>

#include "common/read_once.h"
#include "core/libraries/fiber/fiber.h"
#include "core/libraries/kernel/threads/pthread.h"

#include "common/error.h"
#include "common/logging/log.h"
#include "common/recorder_mutex.h"
#include "common/thread.h"
#include "ntapi.h"
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#elif defined(_WIN32)
#include <windows.h>
#include <tlhelp32.h>
#include "common/string_util.h"
#else
#if defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
#include <pthread_np.h>
#else
#include <pthread.h>
#endif
#include <sched.h>
#endif
#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __FreeBSD__
#define cpu_set_t cpuset_t
#endif

namespace Common {

#ifdef __APPLE__

void SetCurrentThreadRealtime(const std::chrono::nanoseconds period_ns) {
    // CPU time to grant.
    const std::chrono::nanoseconds computation_ns = period_ns / 2;

    // Determine the timebase for converting time to ticks.
    struct mach_timebase_info timebase{};
    mach_timebase_info(&timebase);
    const auto ticks_per_ns =
        static_cast<double>(timebase.denom) / static_cast<double>(timebase.numer);

    const auto period_ticks =
        static_cast<u32>(static_cast<double>(period_ns.count()) * ticks_per_ns);
    const auto computation_ticks =
        static_cast<u32>(static_cast<double>(computation_ns.count()) * ticks_per_ns);

    thread_time_constraint_policy policy = {
        .period = period_ticks,
        .computation = computation_ticks,
        // Should not matter since preemptible is false, but needs to be >= computation regardless.
        .constraint = computation_ticks,
        .preemptible = false,
    };

    int ret = thread_policy_set(
        pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
        reinterpret_cast<thread_policy_t>(&policy), THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (ret != KERN_SUCCESS) {
        LOG_ERROR(Common, "Could not set thread to real-time with period {} ns: {}",
                  period_ns.count(), ret);
    }
}

#else

void SetCurrentThreadRealtime(const std::chrono::nanoseconds period_ns) {
    // Not implemented
}

#endif

#ifdef _WIN32

namespace {
// FIX-GT7-022: the CPU set functions looked up at run time. Wine and Proton don't export all of
// them, and a direct import kept the whole library from loading there (the game crashed at start).
template <typename Fn>
Fn KernelProc(const char* name) {
    for (const wchar_t* library : {L"kernelbase.dll", L"kernel32.dll"}) {
        if (const HMODULE module = GetModuleHandleW(library)) {
            if (const auto found =
                    reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(module, name)))) {
                return found;
            }
        }
    }
    return Fn{};
}

BOOL CallGetSystemCpuSetInformation(PSYSTEM_CPU_SET_INFORMATION info, ULONG length,
                                    PULONG returned) {
    using Fn = BOOL(WINAPI*)(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG);
    static const auto proc = KernelProc<Fn>("GetSystemCpuSetInformation");
    return proc && proc(info, length, returned, GetCurrentProcess(), 0);
}

BOOL CallSetThreadSelectedCpuSets(HANDLE thread, const ULONG* ids, ULONG count) {
    using Fn = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
    static const auto proc = KernelProc<Fn>("SetThreadSelectedCpuSets");
    return proc && proc(thread, ids, count);
}

// Fail closed if the API is unavailable or the caller already selected CPUs.
bool HasThreadSelection(HANDLE thread) {
    using Fn = BOOL(WINAPI*)(HANDLE, PULONG, ULONG, PULONG);
    static const auto get = KernelProc<Fn>("GetThreadSelectedCpuSets");
    if (!get) return true;
    ULONG needed = 0;
    const BOOL ok = get(thread, nullptr, 0, &needed);
    return needed != 0 || (!ok && GetLastError() != ERROR_INSUFFICIENT_BUFFER);
}
bool ReadThreadCpuSelection(HANDLE thread, std::vector<ULONG>& ids) {
    using Fn = BOOL(WINAPI*)(HANDLE, PULONG, ULONG, PULONG);
    static const auto get = KernelProc<Fn>("GetThreadSelectedCpuSets");
    if (!get) return false;
    ULONG needed = 0;
    const BOOL ok = get(thread, nullptr, 0, &needed);
    if (!ok && GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
    ids.resize(needed);
    return !needed || get(thread, ids.data(), needed, &needed);
}
bool ReadProcessCpuSelection(std::vector<ULONG>& ids) {
    using Fn = BOOL(WINAPI*)(HANDLE, PULONG, ULONG, PULONG);
    static const auto get = KernelProc<Fn>("GetProcessDefaultCpuSets");
    if (!get) return false;
    ULONG needed = 0;
    const BOOL ok = get(GetCurrentProcess(), nullptr, 0, &needed);
    if (!ok && GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
    ids.resize(needed);
    return !needed || get(GetCurrentProcess(), ids.data(), needed, &needed);
}
std::mutex owner_policy_mutex;
std::vector<ULONG> owner_policy_default;
bool ProcessPolicyStillAllowed() {
    std::scoped_lock lock{owner_policy_mutex};
    DWORD_PTR process_mask = 0, system_mask = 0;
    std::vector<ULONG> current;
    return GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask) &&
           process_mask == system_mask && ReadProcessCpuSelection(current) &&
           std::ranges::is_permutation(current, owner_policy_default);
}
bool CpuSetAvailable(const SYSTEM_CPU_SET_INFORMATION& entry) {
    return entry.Type == CpuSetInformation &&
           (!entry.CpuSet.Allocated || entry.CpuSet.AllocatedToTargetProcess);
}
bool CpuSetsStillAvailable(std::span<const ULONG> ids) {
    ULONG bytes = 0;
    CallGetSystemCpuSetInformation(nullptr, 0, &bytes);
    if (!bytes) return false;
    std::vector<u8> data(bytes);
    if (!CallGetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(data.data()),
                                        bytes, &bytes)) return false;
    for (const ULONG id : ids) {
        bool found = false;
        for (ULONG offset = 0; offset < bytes;) {
            const auto& entry = *reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(data.data() + offset);
            if (!entry.Size || entry.Size > bytes - offset) return false;
            if (CpuSetAvailable(entry) && entry.CpuSet.Id == id) found = true;
            offset += entry.Size;
        }
        if (!found) return false;
    }
    return true;
}
thread_local bool compile_selection_applied = false;
thread_local std::vector<ULONG> compile_selection;

// PERF-088: the CPU sets and their efficiency classes (the highest class is the fast cores).
struct CoreClasses {
    std::vector<ULONG> fast_ids;
    std::vector<ULONG> slow_ids;
    std::vector<s8> fast_by_index; // by group * 64 + logical processor index: 1 fast, 0 slow
    bool hybrid = false;
    bool external_restrictions = false;
    std::vector<ULONG> compile_ids; // PERF-GT7-024: one kind of core: the compile cores
    std::vector<ULONG> game_ids;    // PERF-GT7-032: and the other cores
    std::vector<std::vector<ULONG>> game_cores; // PERF-GT7-048: the same, by physical core
    std::vector<std::vector<ULONG>> all_cores;  // PERF-GT7-048: every core: SHADGT_COMPILE_CORES=0
};

// PERF-GT7-055 (test, SHADGT_COMPILE_LOW=1): the driver's compile threads and the translators stay
// below normal priority whenever no draw waits for its pipeline, not only during a catch-up
// (PERF-GT7-032). In the pre-race the random grid brings ~47 driver compiles over 100 ms a race
// at normal priority beside the game's job threads: a fifth of the 66 ms frames of two runs had
// a compile or translate thread busy. Not switched by RYGT_AB: the driver's threads get their
// priority when they are found, every 10 s.
static bool CompileAlwaysLow() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_COMPILE_LOW");
        return env && env[0] == '1';
    }();
    return on;
}

bool CompileCoresOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_COMPILE_CORES");
        return !(env && env[0] == '0');
    }();
    return on;
}
const CoreClasses& GetCoreClasses() {
    static const CoreClasses classes = [] {
        CoreClasses result;
        // Never overwrite an explicit launcher/process policy. Group-aware
        // external CPU selections need a separate reconciliation strategy.
        DWORD_PTR process_mask = 0, system_mask = 0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask) ||
            process_mask != system_mask) result.external_restrictions = true;
        std::vector<ULONG> defaults;
        if (!ReadProcessCpuSelection(defaults) || !defaults.empty()) result.external_restrictions = true;
        ULONG length = 0;
        CallGetSystemCpuSetInformation(nullptr, 0, &length);
        std::vector<u8> buffer(length);
        auto* info = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data());
        if (length == 0 ||
            !CallGetSystemCpuSetInformation(info, length, &length)) {
            return result;
        }
        BYTE lowest = 255, highest = 0;
        for (ULONG offset = 0; offset < length;) {
            const auto& entry = *reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
            if (CpuSetAvailable(entry)) {
                lowest = std::min(lowest, entry.CpuSet.EfficiencyClass);
                highest = std::max(highest, entry.CpuSet.EfficiencyClass);
            }
            offset += entry.Size;
        }
        result.hybrid = lowest != highest;
        for (ULONG offset = 0; offset < length;) {
            const auto& entry = *reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
            if (CpuSetAvailable(entry)) {
                const bool fast = entry.CpuSet.EfficiencyClass == highest;
                if (fast) {
                    result.fast_ids.push_back(entry.CpuSet.Id);
                } else {
                    result.slow_ids.push_back(entry.CpuSet.Id);
                }
                const size_t index = size_t(entry.CpuSet.Group) * 64 +
                                     entry.CpuSet.LogicalProcessorIndex;
                if (result.fast_by_index.size() <= index) {
                    result.fast_by_index.resize(index + 1, -1);
                }
                result.fast_by_index[index] = fast ? 1 : 0;
            }
            offset += entry.Size;
        }
        LOG_INFO(Common, "PERF-088: {} CPU, {} fast logical processors",
                 result.hybrid ? "hybrid" : "uniform", result.fast_ids.size());
        if (!result.hybrid) {
            // PERF-GT7-024: in a GT7 race after a new track's start, ~1,100 new pipelines took four
            // cores for ~90 s, the driver's compiler threads anywhere: the game and the renderer
            // ran ~40% slower and frames doubled. Compiles get the last third of the cores (both
            // hardware threads of each), the others stay the game's and the renderer's.
            std::map<u32, std::vector<ULONG>> cores;
            for (ULONG offset = 0; offset < length;) {
                const auto& entry =
                    *reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
                if (CpuSetAvailable(entry)) {
                    cores[u32(entry.CpuSet.Group) << 8 | entry.CpuSet.CoreIndex].push_back(
                        entry.CpuSet.Id);
                }
                offset += entry.Size;
            }
            if (cores.size() >= 4) {
                for (const auto& [core, ids] : cores) {
                    result.all_cores.push_back(ids);
                }
                const size_t count = std::max<size_t>(2, (cores.size() + 2) / 3);
                auto it = cores.begin();
                std::advance(it, cores.size() - count);
                for (auto other = cores.begin(); other != it; ++other) {
                    result.game_ids.insert(result.game_ids.end(), other->second.begin(),
                                           other->second.end());
                    result.game_cores.push_back(other->second);
                }
                for (; it != cores.end(); ++it) {
                    result.compile_ids.insert(result.compile_ids.end(), it->second.begin(),
                                              it->second.end());
                }
                LOG_INFO(Common, "PERF-GT7-024: compiles on {} of {} cores ({} logical processors){}",
                         count, cores.size(), result.compile_ids.size(),
                         CompileCoresOn() ? "" : ", off (SHADGT_COMPILE_CORES=0)");
            }
        }
        return result;
    }();
    return classes;
}
} // namespace

void PreferPerformanceCores() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_FAST_CORES");
        return !(env && env[0] == '0');
    }();
    const auto& classes = GetCoreClasses();
    if (!enabled || !classes.hybrid || classes.fast_ids.empty()) {
        return;
    }
    // Not throttled as a background thread either (EcoQoS sends those to the slow cores).
    THREAD_POWER_THROTTLING_STATE throttling{};
    throttling.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    throttling.StateMask = 0;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &throttling,
                         sizeof(throttling));
    CallSetThreadSelectedCpuSets(GetCurrentThread(), classes.fast_ids.data(),
                             static_cast<ULONG>(classes.fast_ids.size()));
}

void PreferEfficiencyCores() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_BUILD_ON_SLOW_CORES");
        return !(env && env[0] == '0');
    }();
    const auto& classes = GetCoreClasses();
    if (!enabled || !classes.hybrid || classes.slow_ids.empty()) {
        return;
    }
    CallSetThreadSelectedCpuSets(GetCurrentThread(), classes.slow_ids.data(),
                             static_cast<ULONG>(classes.slow_ids.size()));
}

void PreferCompileCores() {
    const auto& classes = GetCoreClasses();
    if (classes.external_restrictions || !ProcessPolicyStillAllowed()) return;
    if (!compile_selection_applied && HasThreadSelection(GetCurrentThread())) return;
    if (classes.hybrid) {
        const char* env = std::getenv("SHADGT_BUILD_ON_SLOW_CORES");
        if (!(env && env[0] == '0') && !classes.slow_ids.empty() && CpuSetsStillAvailable(classes.slow_ids)) {
            compile_selection_applied = CallSetThreadSelectedCpuSets(GetCurrentThread(), classes.slow_ids.data(),
                static_cast<ULONG>(classes.slow_ids.size())) != FALSE;
            if (compile_selection_applied) compile_selection = classes.slow_ids;
        }
        return;
    }
    if (CompileCoresOn() && !classes.compile_ids.empty() && CpuSetsStillAvailable(classes.compile_ids)) {
        compile_selection_applied = CallSetThreadSelectedCpuSets(GetCurrentThread(), classes.compile_ids.data(),
                                  static_cast<ULONG>(classes.compile_ids.size())) != FALSE;
        if (compile_selection_applied) compile_selection = classes.compile_ids;
    }
}

void ReleaseCompileCores() {
    if (!compile_selection_applied) return;
    std::vector<ULONG> current;
    if (ReadThreadCpuSelection(GetCurrentThread(), current) &&
        std::ranges::is_permutation(current, compile_selection))
        CallSetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0);
    compile_selection_applied = false;
    compile_selection.clear();
}

// FIX-GT7-107: "every core" for compile work. With a core owner (PERF-GT7-048) the process
// default CPU set is the game's cores but the owners' (compile cores excluded): a thread without
// a set of its own runs there only, so compiles "widened" for a waiting draw, a catch-up or a
// backlog left the 3 compile cores for the game's 4 (a first race filled in at ~3.9 pipelines a
// second either way, ~7 with SHADGT_COMPILE_CORES=0). Every core but the owners' then, explicitly.
std::mutex g_wide_mutex;
std::vector<ULONG> g_wide_ids; ///< empty: no owner, the process default is every core

void SetWideCores(HANDLE thread) {
    std::scoped_lock lk{g_wide_mutex};
    // Fail closed (PERF-259): sets no longer available fall back to the process default.
    if (g_wide_ids.empty() || !CpuSetsStillAvailable(g_wide_ids)) {
        CallSetThreadSelectedCpuSets(thread, nullptr, 0);
    } else {
        CallSetThreadSelectedCpuSets(thread, g_wide_ids.data(), ULONG(g_wide_ids.size()));
    }
}

// A selection SetWideCores could have applied: none, or the explicit wide set.
bool IsWideSelection(const std::vector<ULONG>& current) {
    std::scoped_lock lk{g_wide_mutex};
    return current.empty() ||
           (!g_wide_ids.empty() && std::ranges::is_permutation(current, g_wide_ids));
}

void AllowAllCores() {
    SetWideCores(GetCurrentThread());
}

void MoveThreadToBackground(std::thread& thread) {
    const HANDLE handle = thread.native_handle();
    SetThreadPriority(handle, THREAD_PRIORITY_BELOW_NORMAL); // as ThreadPriority::Low
    CallSetThreadSelectedCpuSets(handle, nullptr, 0);
}

// PERF-GT7-048 (SHADGT_CORE_OWNERS=<mask>: 1 command processor, 2 recorder, 4 Vulkan commands; 0 none,
// the default): a renderer thread gets a physical core of its own, both hardware threads, from the
// last of the cores that aren't the compile cores; the process's threads without a CPU set of their
// own, the game's included, run on the rest (the first core takes the interrupts). Threads ask from
// their own loops; `wanted` false gives the core back. Measured on 8 cores and 16 threads only, the
// recorder's (mask 2), GT7's rain pre-race, switched within a run: 35.6 against 36.9 ms a frame
// and 43.0 against 44.5, a third run 46.6 against 46.1. The recorder and the command processor
// each, or all three, were worse: the game's job threads ran short of cores (2.4 to 2.8 ms more
// before the next frame).
// FIX-GTS-408 (shadgt7 FIX-GT7-165): no owner by default (it was the recorder's). With 6 cores and
// 12 threads the rest is 3 cores, after 2 compile cores and the owner's: GT7 ran at ~30 fps against
// ~50 without an owner (rygt7 issue 41, Ryzen 5 7500F and 5500X3D).
void UpdateCoreOwner(u32 slot, bool wanted) {
    static constinit Common::ReadOnce<u32> mask_once;
    const u32 mask = mask_once([] {
        const char* env = std::getenv("SHADGT_CORE_OWNERS");
        return env && *env ? u32(std::strtoul(env, nullptr, 0)) : u32{0};
    });
    if (((mask >> slot) & 1) == 0) {
        return;
    }
    thread_local int applied = -1;
    thread_local std::vector<ULONG> owned_process_default;
    thread_local std::vector<ULONG> owned_thread_selection;
    const auto release_thread_if_owned = [&] {
        std::vector<ULONG> selected;
        if (ReadThreadCpuSelection(GetCurrentThread(), selected) &&
            std::ranges::is_permutation(selected, owned_thread_selection))
            CallSetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0);
    };
    const int state = wanted ? 1 : 0;
    if (applied == state) {
        return;
    }
    if (!wanted && applied != 1) return;
    const auto& classes = GetCoreClasses();
    if (classes.external_restrictions) return;
    std::scoped_lock owner_lock{owner_policy_mutex};
    DWORD_PTR process_mask = 0, system_mask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask) || process_mask != system_mask) {
        if (!wanted) release_thread_if_owned();
        return;
    }
    std::vector<ULONG> current_default;
    if (!ReadProcessCpuSelection(current_default) ||
        (wanted ? !current_default.empty() : !std::ranges::is_permutation(current_default, owned_process_default))) {
        if (!wanted) release_thread_if_owned();
        return;
    }
    if (wanted && HasThreadSelection(GetCurrentThread())) return;
    const size_t owners = std::popcount(mask);
    // Multi-owner release needs coordinated process-wide state; fail closed.
    if (owners != 1) return;
    // Without compile cores, nothing is kept from the game's threads but the owners' cores.
    const auto& usable = CompileCoresOn() ? classes.game_cores : classes.all_cores;
    if (classes.hybrid || usable.size() < owners + 2) {
        static bool told_ignored = false; // under owner_policy_mutex; the loops ask every pass
        if (wanted && !std::exchange(told_ignored, true)) {
            LOG_INFO(Common, "PERF-GT7-048: core owners {:#x} (SHADGT_CORE_OWNERS) ignored: {}", mask,
                     classes.hybrid ? "hybrid CPU" : "too few cores");
        }
        return;
    }
    static bool told_applied = false;
    if (wanted && !std::exchange(told_applied, true)) {
        LOG_INFO(Common,
                 "PERF-GT7-048: core owners {:#x} (SHADGT_CORE_OWNERS), {} of {} usable cores left "
                 "to the other threads",
                 mask, usable.size() - owners, usable.size());
    }
    size_t index = 0; // from the last core down, in slot order
    for (u32 i = 0; i < slot; ++i) {
        index += (mask >> i) & 1;
    }
    const auto& own = usable[usable.size() - 1 - index];
    if (wanted && !CpuSetsStillAvailable(own)) return;
    std::vector<ULONG> current_thread;
    if (wanted || (ReadThreadCpuSelection(GetCurrentThread(), current_thread) &&
                   std::ranges::is_permutation(current_thread, owned_thread_selection))) {
        if (!CallSetThreadSelectedCpuSets(GetCurrentThread(), wanted ? own.data() : nullptr,
                                          wanted ? ULONG(own.size()) : 0)) return;
    }
    owned_thread_selection = wanted ? own : std::vector<ULONG>{};
    using Fn = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
    static const auto set_default = KernelProc<Fn>("SetProcessDefaultCpuSets");
    if (slot == std::countr_zero(mask) && set_default) {
        std::vector<ULONG> rest;
        for (size_t i = 0; i + owners < usable.size(); ++i) {
            rest.insert(rest.end(), usable[i].begin(), usable[i].end());
        }
        if (wanted && !CpuSetsStillAvailable(rest)) {
            release_thread_if_owned();
            return;
        }
        if (!set_default(GetCurrentProcess(), wanted ? rest.data() : nullptr,
                         wanted ? ULONG(rest.size()) : 0)) {
            static bool told_failed = false;
            if (wanted && !std::exchange(told_failed, true)) {
                LOG_ERROR(Common, "PERF-GT7-048: SetProcessDefaultCpuSets failed ({})",
                          GetLastError());
            }
            if (wanted) CallSetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0);
            return;
        }
        owned_process_default = wanted ? rest : std::vector<ULONG>{};
        owner_policy_default = owned_process_default;
        // FIX-GT7-107: compile work's "every core" is the rest and the compile cores.
        std::scoped_lock lk{g_wide_mutex};
        g_wide_ids.clear();
        if (wanted) {
            g_wide_ids = rest;
            if (CompileCoresOn()) {
                g_wide_ids.insert(g_wide_ids.end(), classes.compile_ids.begin(),
                                  classes.compile_ids.end());
            }
        }
    }
    applied = state;
}

bool HybridCpu() {
    return GetCoreClasses().hybrid;
}

namespace {
// PERF-GT7-024: the driver's compiler threads kept on the compile cores. Its threads all start in
// ucrtbase.dll like most others (first try: by start module, none found), so an unnamed thread
// busy since the last look is stopped for an instant and its instruction pointer read.
struct DriverCompileThreads {
    struct Thread {
        HANDLE handle = nullptr;
        u64 cpu_100ns = 0;
        u32 outside = 0;       ///< samples outside the compiler
        bool confined = false; ///< the compiler's: on the compile cores
        int priority = THREAD_PRIORITY_NORMAL; ///< PERF-GT7-032: its own, when confined
        int applied_priority = THREAD_PRIORITY_NORMAL;
        bool priority_owned = false;
    };
    std::mutex mutex;
    std::unordered_map<DWORD, Thread> threads; ///< unnamed threads still looked at, and confined
    std::unordered_map<DWORD, bool> left;      ///< threads not looked at again
    // Under the mutex: draws waiting for their pipeline (PERF-GT7-024), catch-ups running and
    // builds a thread waits for on itself (PERF-GT7-032), and what the confined threads have
    // (FIX-GT7-008).
    int waits = 0;
    int catch_up = 0;
    int backlog = 0; ///< FIX-GT7-106
    bool in_play = false; ///< FIX-GT7-109
    int foreground = 0;
    bool applied_wide = false;
    bool applied_low = false;
    std::atomic<bool> wide_now{false};
    // FIX-GT7-072: low from the start with SHADGT_COMPILE_LOW=1 (no draw waits yet), so that
    // CompileThreadsLow reads only this, never the counts it would race with.
    std::atomic<bool> low_now{CompileAlwaysLow()};
    u32 calls = 0;
    u32 reports = 0;
};

DriverCompileThreads& DriverThreads() {
    static DriverCompileThreads threads;
    return threads;
}

void ApplyCompileCores(HANDLE thread, bool wide) {
    const auto& ids = GetCoreClasses().compile_ids;
    if (wide) {
        SetWideCores(thread); // FIX-GT7-107
    } else if (CpuSetsStillAvailable(ids)) {
        CallSetThreadSelectedCpuSets(thread, ids.data(), static_cast<ULONG>(ids.size()));
    }
}

void ApplyCompilePriority(DriverCompileThreads::Thread& thread, bool low) {
    const int next = low ? std::min(thread.priority, int(THREAD_PRIORITY_BELOW_NORMAL))
                         : thread.priority;
    if (SetThreadPriority(thread.handle, next)) {
        thread.applied_priority = next;
        thread.priority_owned = true;
    }
}

// PERF-GT7-032: the confined threads follow the counts (under the mutex). A draw waiting for its
// pipeline: every core, normal priority (the game is stopped, the compiles are what it waits
// for). A build a thread waits for on itself: the compile cores, below normal (it goes first). A
// catch-up: every core, below normal (the time the game's and the renderer's threads leave).
void ApplyCompileState(DriverCompileThreads& d) {
    // FIX-GT7-106: a backlog of draws on screen: every core (FIX-GT7-107), foreground or not,
    // below normal priority: Monza's first race filled in at 7.7 pipelines a second, the same as at
    // normal priority. SHADGT_COMPILE_BACKLOG_LOW=0: the driver threads' own priority.
    const bool wide = !d.in_play && // FIX-GT7-109
                      (d.waits > 0 || d.backlog > 0 || (d.catch_up > 0 && d.foreground == 0));
    static const bool backlog_low = [] {
        const char* env = std::getenv("SHADGT_COMPILE_BACKLOG_LOW");
        return !(env && env[0] == '0');
    }();
    // PERF-GTS-494: in play (a race from its start) the compiles run below normal priority:
    // the frame rate goes first, whatever the compiles take (no draw waits for them there,
    // PERF-GTS-493). SHADGT_COMPILE_PLAY_LOW=0: as before.
    static const bool play_low = [] {
        const char* env = std::getenv("SHADGT_COMPILE_PLAY_LOW");
        return !(env && env[0] == '0');
    }();
    const bool low = d.waits == 0 && (d.backlog == 0 || backlog_low) &&
                     ((play_low && d.in_play) || d.foreground > 0 || d.catch_up > 0 ||
                      d.backlog > 0 || CompileAlwaysLow());
    d.wide_now.store(wide, std::memory_order_relaxed);
    d.low_now.store(low, std::memory_order_relaxed);
    if (!ProcessPolicyStillAllowed()) return;
    const bool cores = wide != d.applied_wide;
    const bool priority = low != d.applied_low;
    const bool previous_wide = d.applied_wide;
    d.applied_wide = wide;
    d.applied_low = low;
    if (!cores && !priority) {
        return;
    }
    for (auto& [tid, thread] : d.threads) {
        if (!thread.confined) {
            continue;
        }
        if (cores) {
            std::vector<ULONG> current;
            const auto& expected = GetCoreClasses().compile_ids;
            if (ReadThreadCpuSelection(thread.handle, current) &&
                (previous_wide ? IsWideSelection(current)
                               : std::ranges::is_permutation(current, expected)))
                ApplyCompileCores(thread.handle, wide);
        }
        if (priority) {
            const int expected = thread.priority_owned ? thread.applied_priority : thread.priority;
            if (GetThreadPriority(thread.handle) == expected) ApplyCompilePriority(thread, low);
        }
    }
}

// The compiler's code: nvgpucomp64.dll's image, once loaded.
bool CompilerRange(uintptr_t& begin, uintptr_t& end) {
    const HMODULE module = GetModuleHandleW(L"nvgpucomp64.dll");
    if (!module) {
        return false;
    }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const u8*>(module) + dos->e_lfanew);
    begin = reinterpret_cast<uintptr_t>(module);
    end = begin + nt->OptionalHeader.SizeOfImage;
    return true;
}

bool Unnamed(HANDLE thread) {
    PWSTR description = nullptr;
    const bool unnamed = FAILED(GetThreadDescription(thread, &description)) || !description ||
                         description[0] == L'\0';
    if (description) {
        LocalFree(description);
    }
    return unnamed;
}
} // namespace

// PERF-GT7-054: NtGetNextThread (ntdll, stable since Vista) walks one process's threads; it
// takes the previous thread's handle to continue, so that handle is closed only after the call.
using NtGetNextThreadFn = LONG(NTAPI*)(HANDLE process, HANDLE thread, ACCESS_MASK access,
                                       ULONG attributes, ULONG flags, PHANDLE next);

bool ForEachProcessThread(unsigned long access,
                          const std::function<bool(void*, unsigned long)>& fn) {
    static const NtGetNextThreadFn next_thread = [] {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<NtGetNextThreadFn>(GetProcAddress(ntdll, "NtGetNextThread"))
                     : nullptr;
    }();
    if (!next_thread) {
        return false;
    }
    HANDLE previous = nullptr;
    bool previous_kept = false;
    for (;;) {
        HANDLE next = nullptr;
        const LONG status = next_thread(GetCurrentProcess(), previous, access, 0, 0, &next);
        if (previous && !previous_kept) {
            CloseHandle(previous);
        }
        if (status < 0 || !next)
            return static_cast<ULONG>(status) == 0x8000001aUL; // STATUS_NO_MORE_ENTRIES
        previous = next;
        try { previous_kept = fn(next, GetThreadId(next)); }
        catch (...) { CloseHandle(next); throw; }
    }
}

void ConfineDriverCompileThreads() {
    const auto& classes = GetCoreClasses();
    if (!ProcessPolicyStillAllowed()) {
        ReleaseDriverCompileThreads();
        return;
    }
    if (classes.external_restrictions || classes.hybrid || classes.compile_ids.empty() || !CompileCoresOn()) {
        return;
    }
    uintptr_t compiler_begin = 0, compiler_end = 0;
    if (!CompilerRange(compiler_begin, compiler_end)) {
        return;
    }
    std::vector<DWORD> tids;
    const DWORD self = GetCurrentThreadId();
    // PERF-GT7-054: this process's threads only; the machine-wide snapshot as a fallback.
    const bool walked = ForEachProcessThread(THREAD_QUERY_LIMITED_INFORMATION,
                                             [&](void*, unsigned long tid) {
                                                 if (tid != self) {
                                                     tids.push_back(tid);
                                                 }
                                                 return false;
                                             });
    if (!walked) {
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) {
            return;
        }
        const DWORD pid = GetCurrentProcessId();
        THREADENTRY32 entry{.dwSize = sizeof(THREADENTRY32)};
        for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID == pid && entry.th32ThreadID != self) {
                tids.push_back(entry.th32ThreadID);
            }
        }
        CloseHandle(snapshot);
    }
    std::ranges::sort(tids);

    auto& d = DriverThreads();
    std::scoped_lock lk{d.mutex};
    ++d.calls;
    const auto alive = [&](DWORD tid) { return std::ranges::binary_search(tids, tid); };
    std::erase_if(d.threads, [&](auto& item) {
        DWORD exit_code = 0;
        if (alive(item.first) && GetExitCodeThread(item.second.handle, &exit_code) &&
            exit_code == STILL_ACTIVE) {
            return false;
        }
        CloseHandle(item.second.handle);
        return true;
    });
    // A reused TID must not inherit an earlier thread's skipped status.
    d.left.clear();
    u32 found = 0;
    for (const DWORD tid : tids) {
        if (d.left.contains(tid)) {
            continue;
        }
        auto [it, first] = d.threads.try_emplace(tid);
        auto& thread = it->second;
        if (first) {
            thread.handle = OpenThread(THREAD_QUERY_INFORMATION | THREAD_SET_LIMITED_INFORMATION |
                                           THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT,
                                       FALSE, tid);
            // The TID may have been reused after enumeration; never inspect or
            // suspend a thread belonging to another process.
            if (!thread.handle || GetProcessIdOfThread(thread.handle) != GetCurrentProcessId() ||
                HasThreadSelection(thread.handle) || !Unnamed(thread.handle)) {
                // Ours and the game's threads have names; so do most others.
                if (thread.handle) {
                    CloseHandle(thread.handle);
                }
                d.threads.erase(it);
                d.left.emplace(tid, false);
                continue;
            }
        }
        if (thread.confined) {
            continue;
        }
        FILETIME creation, exit, kernel, user;
        if (!GetThreadTimes(thread.handle, &creation, &exit, &kernel, &user)) {
            continue;
        }
        const u64 cpu = (u64(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime) +
                        (u64(user.dwHighDateTime) << 32 | user.dwLowDateTime);
        const u64 used = cpu - thread.cpu_100ns;
        thread.cpu_100ns = cpu;
        if (first || used < 1'000'000) { // under 100 ms in the last 2 s: not compiling now
            continue;
        }
        // Only GetThreadContext between the two calls: the stopped thread may hold any lock.
        uintptr_t ip = 0;
        if (SuspendThread(thread.handle) != DWORD(-1)) {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            const bool read = GetThreadContext(thread.handle, &context) != FALSE;
            ResumeThread(thread.handle);
            if (read) {
                ip = uintptr_t(context.Rip);
            }
        }
        if (ip >= compiler_begin && ip < compiler_end) {
            if (!ProcessPolicyStillAllowed() || HasThreadSelection(thread.handle)) continue;
            thread.confined = true;
            // PERF-GT7-032: its own priority, given back after a catch-up.
            if (const int own = GetThreadPriority(thread.handle);
                own != THREAD_PRIORITY_ERROR_RETURN) {
                thread.priority = own;
            }
            ApplyCompileCores(thread.handle, d.applied_wide);
            if (d.applied_low || (d.waits == 0 && CompileAlwaysLow())) { // PERF-GT7-055
                ApplyCompilePriority(thread, true);
            }
            ++found;
        } else if (++thread.outside >= 12) {
            // Busy, but never in the compiler when looked at.
            CloseHandle(thread.handle);
            d.threads.erase(it);
            d.left.emplace(tid, true);
        }
    }
    if (found != 0 && d.reports < 20) {
        ++d.reports;
        u32 confined = 0;
        for (const auto& [tid, thread] : d.threads) {
            confined += thread.confined ? 1 : 0;
        }
        LOG_INFO(Common, "PERF-GT7-024: {} driver compiler threads moved to the compile cores ({} "
                 "now)", found, confined);
    }
    if (d.calls == 60) {
        u32 confined = 0, watched = 0, busy_left = 0;
        for (const auto& [tid, thread] : d.threads) {
            (thread.confined ? confined : watched) += 1;
        }
        for (const auto& [tid, busy] : d.left) {
            busy_left += busy ? 1 : 0;
        }
        LOG_INFO(Common, "PERF-GT7-024: after 2 minutes, {} driver compiler threads on the compile "
                 "cores, {} unnamed threads still looked at, {} busy ones left (never in the "
                 "compiler)", confined, watched, busy_left);
    }
}

void ReleaseDriverCompileThreads() {
    auto& d = DriverThreads();
    std::scoped_lock lock{d.mutex};
    for (auto& [id, thread] : d.threads) {
        if (thread.confined) {
            std::vector<ULONG> current;
            if (ReadThreadCpuSelection(thread.handle, current) &&
                (std::ranges::is_permutation(current, GetCoreClasses().compile_ids) ||
                 (d.applied_wide && IsWideSelection(current))))
                CallSetThreadSelectedCpuSets(thread.handle, nullptr, 0);
            if (thread.priority_owned && GetThreadPriority(thread.handle) == thread.applied_priority)
                SetThreadPriority(thread.handle, thread.priority);
        }
        CloseHandle(thread.handle);
    }
    d.threads.clear();
    d.left.clear();
}

void SetCompileCoresWide(bool wide) {
    auto& d = DriverThreads();
    // FIX-GT7-008: the count changes and the threads follow it under one lock. Applied from the
    // count read before the lock, two transitions at once could leave the threads on the cores
    // the earlier one asked for (all cores with the count at 0, or the other way round).
    std::scoped_lock lk{d.mutex};
    d.waits += wide ? 1 : -1;
    ApplyCompileState(d);
}

bool CompileCoresWide() {
    return DriverThreads().wide_now.load(std::memory_order_relaxed);
}

void SetCompileCatchUp(bool on) {
    auto& d = DriverThreads();
    std::scoped_lock lk{d.mutex};
    d.catch_up += on ? 1 : -1;
    ApplyCompileState(d);
}

void SetCompileBacklog(bool on) {
    auto& d = DriverThreads();
    std::scoped_lock lk{d.mutex};
    d.backlog += on ? 1 : -1;
    ApplyCompileState(d);
}

void SetCompileInPlay(bool on) {
    auto& d = DriverThreads();
    std::scoped_lock lk{d.mutex};
    d.in_play = on;
    ApplyCompileState(d);
}

bool CompileThreadsLow() {
    // PERF-GT7-055 (SHADGT_COMPILE_LOW=1): ApplyCompileState counts it in low_now under the mutex.
    return DriverThreads().low_now.load(std::memory_order_relaxed);
}

namespace {
// PERF-GT7-032: the calling thread's own cores and priority during a foreground compile.
struct ForegroundSelf {
    int depth = 0;
    int priority = THREAD_PRIORITY_ERROR_RETURN;
    bool moved = false;
    std::vector<ULONG> sets;
};
thread_local ForegroundSelf foreground_self;

using GetThreadSelectedCpuSetsFn = BOOL(WINAPI*)(HANDLE, PULONG, ULONG, PULONG);
GetThreadSelectedCpuSetsFn GetThreadSelectedCpuSetsProc() {
    static const auto proc = [] {
        const auto found = KernelProc<GetThreadSelectedCpuSetsFn>("GetThreadSelectedCpuSets");
        if (!found) {
            // FIX-GT7-030: says why foreground compiles stay on the compile cores here.
            LOG_WARNING(Common, "FIX-GT7-022: no GetThreadSelectedCpuSets (Wine, Proton): "
                                "foreground compiles stay on the compile cores");
        }
        return found;
    }();
    return proc;
}
} // namespace

void BeginForegroundCompile() {
    auto& self = foreground_self;
    if (self.depth++ == 0) {
        const HANDLE current = GetCurrentThread();
        self.priority = GetThreadPriority(current);
        if (self.priority != THREAD_PRIORITY_ERROR_RETURN &&
            self.priority < THREAD_PRIORITY_ABOVE_NORMAL) {
            SetThreadPriority(current, THREAD_PRIORITY_ABOVE_NORMAL);
        }
        // Off the compile cores, where the other compiles stay meanwhile (its own sets kept).
        const auto& classes = GetCoreClasses();
        self.moved = false;
        const auto get_sets = GetThreadSelectedCpuSetsProc();
        if (get_sets && !classes.external_restrictions && ProcessPolicyStillAllowed() && !classes.hybrid && CompileCoresOn() &&
            !classes.game_ids.empty() && CpuSetsStillAvailable(classes.game_ids)) {
            ULONG count = 0;
            get_sets(current, nullptr, 0, &count);
            self.sets.resize(count);
            if (count == 0 || get_sets(current, self.sets.data(), count, &count)) {
                self.sets.resize(count);
                if (self.sets.empty() || (compile_selection_applied &&
                    std::ranges::is_permutation(self.sets, compile_selection)))
                    self.moved = CallSetThreadSelectedCpuSets(current, classes.game_ids.data(),
                                                          ULONG(classes.game_ids.size())) != FALSE;
            }
        }
    }
    auto& d = DriverThreads();
    std::scoped_lock lk{d.mutex};
    ++d.foreground;
    ApplyCompileState(d);
}

void EndForegroundCompile() {
    {
        auto& d = DriverThreads();
        std::scoped_lock lk{d.mutex};
        --d.foreground;
        ApplyCompileState(d);
    }
    auto& self = foreground_self;
    if (--self.depth == 0) {
        const HANDLE current = GetCurrentThread();
        if (self.moved) {
            std::vector<ULONG> current_sets;
            if (ReadThreadCpuSelection(current, current_sets) &&
                std::ranges::is_permutation(current_sets, GetCoreClasses().game_ids))
                CallSetThreadSelectedCpuSets(current, self.sets.empty() ? nullptr : self.sets.data(),
                                         ULONG(self.sets.size()));
        }
        if (self.priority != THREAD_PRIORITY_ERROR_RETURN &&
            GetThreadPriority(current) == std::max(self.priority, int(THREAD_PRIORITY_ABOVE_NORMAL))) {
            SetThreadPriority(current, self.priority);
        }
    }
}

namespace {
// PERF-SGT-301 (SHADGT_RENDERER_CORES=0: off): under Wine and Proton the CPU set functions are
// missing, so none of the placements above apply (PERF-GT7-048's core owners included), and the
// game's job threads share hardware threads with the renderer's. The command processor, the
// recorder, the Vulkan command thread and the binder each wait for the one before them all frame.
// Here each gets a physical core of its own by affinity, from the second core on (the first takes
// most interrupts), as many as leave four cores to the rest, and every 2 s the process's other
// threads are moved off those cores. On a Ryzen 7 8700G (8 cores, SMT) under Proton, a GT7 replay
// ran at 45.0 FPS against 41.7 and its pre-replay screen at 59.6 against 58.0 (4 and 5 passes);
// with the four threads placed but the others left anywhere, 43.4 and 58.8 (6 passes). With SMT
// only (measured so), never on CPUs with two kinds of cores.
bool RendererCoresOn() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_RENDERER_CORES");
        return !(env && env[0] == '0');
    }();
    return on;
}

RendererCorePlan MakeRendererCorePlan() {
    // With CPU sets (Windows), PERF-GT7-048 places these threads, off by default (FIX-GTS-408).
    if (!RendererCoresOn() || KernelProc<GetThreadSelectedCpuSetsFn>("GetThreadSelectedCpuSets")) {
        return {};
    }
    DWORD_PTR process_mask = 0, system_mask = 0;
    if (GetActiveProcessorGroupCount() != 1 ||
        !GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask) ||
        process_mask != system_mask) {
        return {}; // over 64 processors, or the process was restricted from outside
    }
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    std::vector<u8> buffer(bytes);
    if (bytes == 0 ||
        !GetLogicalProcessorInformationEx(
            RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &bytes)) {
        return {};
    }
    std::vector<u64> cores;
    BYTE lowest = 255, highest = 0;
    for (DWORD offset = 0; offset < bytes;) {
        const auto& entry = *reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
            buffer.data() + offset);
        if (entry.Size == 0)
            break;
        if (entry.Relationship == RelationProcessorCore && entry.Processor.GroupCount == 1) {
            cores.push_back(u64(entry.Processor.GroupMask[0].Mask & process_mask));
            lowest = std::min(lowest, entry.Processor.EfficiencyClass);
            highest = std::max(highest, entry.Processor.EfficiencyClass);
        }
        offset += entry.Size;
    }
    const size_t core_count = std::ranges::count_if(cores, [](u64 mask) { return mask != 0; });
    auto plan = PlanRendererCores(std::move(cores), lowest == highest);
    if (plan.skipped) {
        LOG_WARNING(Common, "PERF-SGT-301: the renderer's threads keep every core ({})",
                    plan.skipped);
    } else {
        const auto given = std::ranges::count_if(plan.cores, [](u64 mask) { return mask != 0; });
        LOG_WARNING(Common,
                    "PERF-SGT-301: {} renderer threads get a core of their own (processors {:#x}), "
                    "{} of {} cores left to the other threads",
                    given, plan.reserved, core_count - given, core_count);
    }
    return plan;
}

const RendererCorePlan& GetRendererCorePlan() {
    static const RendererCorePlan plan = MakeRendererCorePlan();
    return plan;
}

std::mutex renderer_core_mutex;
std::vector<DWORD> renderer_core_threads; // the threads given a core, under renderer_core_mutex
} // namespace

void ClaimRendererCore(RendererCore role) {
    const KAFFINITY mask = KAFFINITY(GetRendererCorePlan().cores[size_t(role)]);
    if (mask == 0) {
        return;
    }
    {
        std::scoped_lock lock{renderer_core_mutex};
        renderer_core_threads.push_back(GetCurrentThreadId());
    }
    if (!SetThreadAffinityMask(GetCurrentThread(), mask)) {
        LOG_WARNING(Common, "PERF-SGT-301: no core of its own for renderer thread {} ({})",
                    u32(role), GetLastError());
    }
}

void KeepOffRendererCores() {
    const u64 reserved = GetRendererCorePlan().reserved;
    if (reserved == 0) {
        return;
    }
    // THREAD_BASIC_INFORMATION, which only the driver kit declares.
    struct BasicInformation {
        LONG exit_status;
        PVOID teb;
        HANDLE process;
        HANDLE thread;
        KAFFINITY affinity;
        LONG priority;
        LONG base_priority;
    };
    using QueryFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const auto query = [] {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<QueryFn>(reinterpret_cast<void*>(
                           GetProcAddress(ntdll, "NtQueryInformationThread")))
                     : nullptr;
    }();
    if (!query) {
        return;
    }
    std::vector<DWORD> own;
    {
        std::scoped_lock lock{renderer_core_mutex};
        own = renderer_core_threads;
    }
    // Wine's server asks for THREAD_SET_INFORMATION to change an affinity (the limited right is
    // enough on Windows only).
    ForEachProcessThread(
        THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_INFORMATION,
        [&](void* handle, unsigned long id) {
            if (std::ranges::find(own, DWORD(id)) != own.end())
                return false;
            BasicInformation info{};
            if (query(handle, 0 /* ThreadBasicInformation */, &info, sizeof(info), nullptr) < 0) {
                return false;
            }
            if (const u64 rest = AffinityOffRendererCores(info.affinity, reserved)) {
                SetThreadAffinityMask(handle, DWORD_PTR(rest));
            }
            return false;
        });
}

int CurrentCoreIsFast() {
    const auto& classes = GetCoreClasses();
    if (!classes.hybrid) {
        return -1;
    }
    PROCESSOR_NUMBER number;
    GetCurrentProcessorNumberEx(&number);
    const size_t index = size_t(number.Group) * 64 + number.Number;
    return index < classes.fast_by_index.size() ? classes.fast_by_index[index] : -1;
}

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    auto handle = GetCurrentThread();
    int windows_priority = 0;
    switch (new_priority) {
    case ThreadPriority::Low:
        windows_priority = THREAD_PRIORITY_BELOW_NORMAL;
        break;
    case ThreadPriority::Normal:
        windows_priority = THREAD_PRIORITY_NORMAL;
        break;
    case ThreadPriority::High:
        windows_priority = THREAD_PRIORITY_ABOVE_NORMAL;
        break;
    case ThreadPriority::VeryHigh:
        windows_priority = THREAD_PRIORITY_HIGHEST;
        break;
    case ThreadPriority::Critical:
        windows_priority = THREAD_PRIORITY_TIME_CRITICAL;
        break;
    default:
        windows_priority = THREAD_PRIORITY_NORMAL;
        break;
    }
    SetThreadPriority(handle, windows_priority);
}

bool AccurateSleep(const std::chrono::nanoseconds duration, std::chrono::nanoseconds* remaining,
                   const bool interruptible) {
    const auto begin_sleep = std::chrono::high_resolution_clock::now();

    LARGE_INTEGER interval{
        .QuadPart = -1 * (duration.count() / 100u),
    };
    HANDLE timer = ::CreateWaitableTimer(NULL, TRUE, NULL);
    SetWaitableTimer(timer, &interval, 0, NULL, NULL, 0);
    const auto ret = WaitForSingleObjectEx(timer, INFINITE, interruptible);
    ::CloseHandle(timer);

    if (remaining) {
        const auto end_sleep = std::chrono::high_resolution_clock::now();
        const auto sleep_time = end_sleep - begin_sleep;
        *remaining = duration > sleep_time ? duration - sleep_time : std::chrono::nanoseconds(0);
    }
    return ret == WAIT_OBJECT_0;
}

#else

void PreferCompileCores() {}
void ReleaseCompileCores() {}
void UpdateCoreOwner(u32, bool) {}
bool HybridCpu() { return false; }
void ConfineDriverCompileThreads() {}
void ReleaseDriverCompileThreads() {}
bool ForEachProcessThread(unsigned long, const std::function<bool(void*, unsigned long)>&) { return false; }
void SetCompileCoresWide(bool) {}
bool CompileCoresWide() { return false; }
void SetCompileCatchUp(bool) {}
void SetCompileBacklog(bool) {}
void SetCompileInPlay(bool) {}
bool CompileThreadsLow() { return false; }
void BeginForegroundCompile() {}
void EndForegroundCompile() {}
void ClaimRendererCore(RendererCore) {}
void KeepOffRendererCores() {}

void PreferPerformanceCores() {}

void PreferEfficiencyCores() {}

void AllowAllCores() {}
void MoveThreadToBackground(std::thread&) {}

int CurrentCoreIsFast() {
    return -1;
}

void SetCurrentThreadPriority(ThreadPriority new_priority) {
    pthread_t this_thread = pthread_self();

    const auto scheduling_type = SCHED_OTHER;
    s32 max_prio = sched_get_priority_max(scheduling_type);
    s32 min_prio = sched_get_priority_min(scheduling_type);
    u32 level = std::max(static_cast<u32>(new_priority) + 1, 4U);

    struct sched_param params;
    if (max_prio > min_prio) {
        params.sched_priority = min_prio + ((max_prio - min_prio) * level) / 4;
    } else {
        params.sched_priority = min_prio - ((min_prio - max_prio) * level) / 4;
    }

    pthread_setschedparam(this_thread, scheduling_type, &params);
}

bool AccurateSleep(const std::chrono::nanoseconds duration, std::chrono::nanoseconds* remaining,
                   const bool interruptible) {
    timespec request = {
        .tv_sec = duration.count() / 1'000'000'000,
        .tv_nsec = duration.count() % 1'000'000'000,
    };
    timespec remain;
    int ret;
    while ((ret = nanosleep(&request, &remain)) < 0 && errno == EINTR) {
        if (interruptible) {
            break;
        }
        request = remain;
    }
    if (remaining) {
        *remaining = std::chrono::nanoseconds(remain.tv_sec * 1'000'000'000 + remain.tv_nsec);
    }
    return ret == 0 || errno != EINTR;
}

#endif

#ifdef _WIN32

// Sets the debugger-visible name of the current thread.
void SetCurrentThreadName(const char* name) {
    if (Libraries::Kernel::g_curthread) {
        Libraries::Kernel::g_curthread->name = name;
    }
    SetThreadDescription(GetCurrentThread(), UTF8ToUTF16W(name).data());
}

void SetThreadName(void* thread, const char* name) {
    SetThreadDescription(thread, UTF8ToUTF16W(name).data());
}

#else // !_WIN32, so must be POSIX threads

// MinGW with the POSIX threading model does not support pthread_setname_np
#if !defined(_WIN32) || defined(_MSC_VER)
void SetCurrentThreadName(const char* name) {
    if (Libraries::Kernel::g_curthread) {
        Libraries::Kernel::g_curthread->name = name;
    }
#ifdef __APPLE__
    pthread_setname_np(name);
#elif defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    pthread_set_name_np(pthread_self(), name);
#elif defined(__NetBSD__)
    pthread_setname_np(pthread_self(), "%s", (void*)name);
#elif defined(__linux__)
    // Linux limits thread names to 15 characters and will outright reject any
    // attempt to set a longer name with ERANGE.
    std::string truncated(name, std::min(strlen(name), static_cast<std::size_t>(15)));
    if (int e = pthread_setname_np(pthread_self(), truncated.c_str())) {
        errno = e;
        LOG_ERROR(Common, "Failed to set thread name to '{}': {}", truncated, GetLastErrorMsg());
    }
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

void SetThreadName(void* thread, const char* name) {
    // TODO
}
#endif

#if defined(_WIN32)
void SetCurrentThreadName(const char* name) {
    if (Libraries::Kernel::g_curthread) {
        Libraries::Kernel::g_curthread->name = name;
    }
    // Do Nothing on MinGW
}

void SetThreadName(void* thread, const char* name) {
    // Do Nothing on MinGW
}
#endif

#endif

AccurateTimer::AccurateTimer(std::chrono::nanoseconds target_interval)
    : target_interval(target_interval) {}

void AccurateTimer::Start() {
    const auto begin_sleep = std::chrono::high_resolution_clock::now();
    if (total_wait.count() > 0) {
        AccurateSleep(total_wait, nullptr, false);
    }
    start_time = std::chrono::high_resolution_clock::now();
    total_wait -= std::chrono::duration_cast<std::chrono::nanoseconds>(start_time - begin_sleep);
}

void AccurateTimer::End() {
    auto now = std::chrono::high_resolution_clock::now();
    total_wait +=
        target_interval - std::chrono::duration_cast<std::chrono::nanoseconds>(now - start_time);
}

void RecorderMutex::FlushOthers() noexcept { // PERF-GT7-722
#ifdef _WIN32
    FlushProcessWriteBuffers();
#endif
}

std::string GetCurrentThreadName() {
    using namespace Libraries::Kernel;
    if (g_curthread && !g_curthread->name.empty()) {
        if (g_curthread->tcb->tcb_fiber) {
            return fmt::format("{}@@{}", g_curthread->name,
                               g_curthread->tcb->tcb_fiber->current_fiber->name);
        }
        return g_curthread->name;
    }
#ifdef _WIN32
    PWSTR name{};
    if (FAILED(GetThreadDescription(GetCurrentThread(), &name)) || name == nullptr) {
        return "<unknown name>";
    }
    const auto result = Common::UTF16ToUTF8(name);
    LocalFree(name);
    return result;
#else
    char name[256];
    if (pthread_getname_np(pthread_self(), name, sizeof(name)) != 0) {
        return "<unknown name>";
    }
    return std::string{name};
#endif
}

} // namespace Common
