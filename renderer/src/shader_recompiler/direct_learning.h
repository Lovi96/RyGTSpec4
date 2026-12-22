// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// PERF-GTS-479: which direct-eligible buffers of which shaders draws ever read in place (D3).
// A buffer a shader's draws never read in place is translated without the direct-memory path
// (most of a fragment shader's driver compile, measured in DIAG-GTS-477): its draws bind it as an
// SSBO, which is always right, so a wrong guess costs a copy, never a wrong picture.
//
// The file <shaders>/<serial>.direct-reads holds one line per shader: hash, binds seen over all
// runs, mask of buffer slots read in place at least once. It is read once at start, so every
// translation of a run decides the same way; the run's binds are merged in and saved every
// minute and at exit. Decisions use only what earlier runs saw.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <span>
#include <tsl/robin_map.h>
#include "common/fast_hash.h"
#include <string>
#include <unordered_map>

#include "common/bindless_switch.h"
#include "common/types.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/renderer_vulkan/native_mode.h"

namespace Shader::DirectLearning {

/// Binds a shader needs over all runs before its never-read-in-place buffers lose the path.
constexpr u64 MinBinds = 32;
/// Buffer slots tracked (slot index in Info::buffers); later slots keep the direct path.
constexpr u32 MaxSlots = 64;

struct Entry {
    u64 binds{};
    u64 in_place{}; // slot mask
};

struct State {
    std::mutex mutex;
    std::filesystem::path path;
    bool loaded{};
    std::unordered_map<u64, Entry> start;   // read at start, never changed (decisions)
    std::unordered_map<u64, Entry> session; // this run's binds only, merged in on save
    bool dirty{};
    std::chrono::steady_clock::time_point last_save{};
    std::atomic<u64> no_direct_slots{}; // decisions made this run (log)
    std::atomic<u64> relearned{};       // slots found read in place again this run (log)
};

inline State& GetState() {
    static State state;
    return state;
}

/// FIX-SGT-202: the learning is off unless SHADGT_LEARNED_DIRECT=1. A wrong guess did not cost
/// "a copy": a buffer learned off is bound whole, from guest memory, where its direct path read
/// only the bytes the shader used. GT Sport at Northern Isle (base PS4, 1080p) went from 59 to
/// 18 fps with a store whose shaders had been translated after its learned file had grown (10,653
/// shaders learned, 13 GiB/s received by the GPU over PCIe, 2-5 GB bound in place per frame, 64 W);
/// the same store and stack with the learning off ran at 58 fps, 1.8 GiB/s. The learned-back
/// path (NoteWouldReadInPlace) had not undone it over five such runs. Measured on an RTX 4070
/// only. Off, stored translations without a direct path are refused (LearnedDirectMatches) and
/// translated again once with it.
inline bool EnabledFrom(const char* env) {
    return env && env[0] == '1';
}

/// SHADGT_LEARNED_DIRECT=1 turns the learning on (FIX-SGT-202: off by default).
inline bool Enabled() {
    static const bool enabled = EnabledFrom(std::getenv("SHADGT_LEARNED_DIRECT"));
    return enabled;
}

inline std::unordered_map<u64, Entry> ReadFile(const std::filesystem::path& path) {
    std::unordered_map<u64, Entry> entries;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        char* end{};
        const u64 hash = std::strtoull(line.c_str(), &end, 16);
        const u64 binds = std::strtoull(end, &end, 10);
        const u64 mask = std::strtoull(end, &end, 16);
        if (hash != 0) {
            auto& entry = entries[hash];
            entry.binds = std::max(entry.binds, binds);
            entry.in_place |= mask;
        }
    }
    return entries;
}

/// Reads the learned file. Call once at start, before any translation.
inline size_t Load(const std::filesystem::path& path) {
    auto& state = GetState();
    std::scoped_lock lock{state.mutex};
    state.path = path;
    state.loaded = true;
    if (Enabled()) {
        std::error_code ec;
        if (std::filesystem::exists(path, ec)) {
            state.start = ReadFile(path);
        }
    }
    return state.start.size();
}

/// FIX-SGT-119: set while this thread translates as a store made before the learning did (every
/// direct path kept). Only for one translation, through IgnoreLearned.
inline thread_local bool t_ignore_learned = false;

/// FIX-SGT-119: this thread's translations ignore the learned file while it lives.
struct IgnoreLearned {
    bool previous = t_ignore_learned;
    IgnoreLearned() {
        t_ignore_learned = true;
    }
    ~IgnoreLearned() {
        t_ignore_learned = previous;
    }
    IgnoreLearned(const IgnoreLearned&) = delete;
    IgnoreLearned& operator=(const IgnoreLearned&) = delete;
};

/// PERF-SGT-257 (SHADGT_FRAGMENT_IN_PLACE, on by default; =0 off; native renderer only): every
/// fragment-stage candidate is translated without the direct-memory path, and its draws read it in
/// place through its storage descriptor where the page table would have
/// (NativeRenderer::BindBuffers). The direct path was 60-74% of a fragment library's driver
/// compile: GT Sport's cold fragment compiles went from a median of 394 to 142 ms of CPU, GT7's
/// (Release, cold) from 717 to 158 ms of wall time (RTX 4070, 566.36). The old renderer has no
/// such binding, so it keeps the path.
inline bool FragmentInPlace() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_FRAGMENT_IN_PLACE");
        return !(env && env[0] == '0') && Vulkan::NativeModeRequested();
    }();
    return on;
}

/// PERF-SGT-262 (SHADGT_VERTEX_IN_PLACE, on by default; =0 off; native renderer only): the same
/// for vertex shaders run as the hardware VS stage (no tessellation or geometry). GT7's vertex
/// libraries with the path took a median of 64 ms of driver CPU against 20 ms without it (RTX
/// 4070, 566.36, Diag); its vertex reads bind through the mirror, so draws are unchanged.
inline bool VertexInPlace() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_VERTEX_IN_PLACE");
        return !(env && env[0] == '0') && Vulkan::NativeModeRequested();
    }();
    return on;
}

inline bool IsTessStage(SwStage sw_stage) {
    return sw_stage == SwStage::TessellationControl || sw_stage == SwStage::TessellationEval;
}

/// PERF-SGT-477 (SHADGT_TESS_IN_PLACE, on by default; =0 off; bindless only:
/// the native renderer alone binds those modules): the
/// same for hull and domain shaders, which read by device address (BindlessAddressRow). Every read
/// jumped over the page-table walk, code hardly any draw runs (about 3 buffers of GT7's frame need
/// it): two thirds of the samples at those reads waited for instructions. The heaviest hull shader's
/// draws took 29% less GPU time without it (RTX 4070 Laptop, a test of its own).
inline bool TessInPlace() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_TESS_IN_PLACE");
        return !(env && env[0] == '0') && Common::BindlessOn();
    }();
    return on;
}

/// Whether any stage reads in place by descriptor (PERF-SGT-257/262).
inline bool AnyInPlace() {
    return FragmentInPlace() || VertexInPlace() || TessInPlace();
}

/// Whether a stage's direct candidates are translated without the path (PERF-SGT-257/262/477).
inline bool StageInPlace(HwStage hw_stage, SwStage sw_stage) {
    return (sw_stage == SwStage::Fragment && FragmentInPlace()) ||
           (hw_stage == HwStage::Vertex && sw_stage == SwStage::Vertex && VertexInPlace()) ||
           (IsTessStage(sw_stage) && TessInPlace());
}

/// Whether slot `slot` of shader `hash` is translated without the direct-memory path.
/// `in_place_stage`: StageInPlace for the shader's stage.
inline bool NoDirect(u64 hash, u32 slot, bool in_place_stage = false) {
    if (in_place_stage && !t_ignore_learned) {
        return true;
    }
    auto& state = GetState();
    if (!Enabled() || !state.loaded || slot >= MaxSlots || t_ignore_learned) {
        return false;
    }
    const auto it = state.start.find(hash); // never written after Load
    return it != state.start.end() && it->second.binds >= MinBinds &&
           !((it->second.in_place >> slot) & 1);
}

inline void SaveLocked(State& state) {
    if (state.path.empty() || !state.dirty) {
        return;
    }
    // Merge with what is on disk now (another run of the game may have written it).
    auto merged = ReadFile(state.path);
    for (const auto& [hash, entry] : state.start) {
        auto& out = merged[hash];
        out.binds = std::max(out.binds, entry.binds);
        out.in_place |= entry.in_place;
    }
    for (const auto& [hash, entry] : state.session) { // binds: this run's only
        const auto start = state.start.find(hash);
        const u64 earlier = start != state.start.end() ? start->second.binds : 0;
        auto& out = merged[hash];
        out.binds = std::max(out.binds, earlier + entry.binds);
        out.in_place |= entry.in_place;
    }
    const auto tmp = std::filesystem::path(state.path).concat(".tmp");
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) {
            return;
        }
        out << "# PERF-GTS-479: shader hash, binds seen, buffer slots read in place (hex mask)\n";
        for (const auto& [hash, entry] : merged) {
            char line[64];
            std::snprintf(line, sizeof(line), "%016llx %llu %llx\n",
                          static_cast<unsigned long long>(hash),
                          static_cast<unsigned long long>(entry.binds),
                          static_cast<unsigned long long>(entry.in_place));
            out << line;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, state.path, ec);
    if (!ec) {
        state.dirty = false;
    }
}

inline void Save() {
    auto& state = GetState();
    std::scoped_lock lock{state.mutex};
    SaveLocked(state);
}

/// A draw bound `entries` (the per-buffer direct-table words, mode in [3]) for shader `hash`;
/// `candidate` says which slots may be read in place. Cheap: each thread keeps its own counts and
/// takes the lock only at a bind milestone or when a slot is first read in place.
template <typename CandidateFn>
inline void NoteBind(u64 hash, std::span<const std::array<u32, 4>> entries,
                     CandidateFn&& candidate) {
    if (!Enabled()) {
        return;
    }
    struct Local {
        u64 binds{};
        u64 in_place{};
        u64 reported_binds{};
        u64 reported_in_place{};
    };
    // PERF-SGT-033: a flat map with the shader hash as its own hash (it is one already); the
    // node map's lookup was 1.2% of the GT7 recorder, once per bind of a direct-table shader.
    thread_local tsl::robin_map<u64, Local, Common::IdentityHash> local;
    auto& mine = local[hash];
    ++mine.binds;
    const u32 count = static_cast<u32>(std::min<size_t>(entries.size(), MaxSlots));
    for (u32 i = 0; i < count; ++i) {
        // Mode 1 reads in place; >1 (compute SSBO prefix) still reads past the prefix in place.
        if (entries[i][3] != 0 && candidate(i)) {
            mine.in_place |= u64{1} << i;
        }
    }
    // Powers of two, then every 4096: a thread's count is reported to within half, however the
    // binds of a shader are spread over the recorder threads.
    const bool milestone =
        (mine.binds & (mine.binds - 1)) == 0 || mine.binds % 4096 == 0;
    if (!milestone && mine.in_place == mine.reported_in_place) {
        return;
    }
    auto& state = GetState();
    std::scoped_lock lock{state.mutex};
    auto& entry = state.session[hash];
    entry.binds += mine.binds - mine.reported_binds;
    entry.in_place |= mine.in_place;
    mine.reported_binds = mine.binds;
    mine.reported_in_place = mine.in_place;
    state.dirty = true;
    const auto now = std::chrono::steady_clock::now();
    if (now - state.last_save >= std::chrono::minutes{1}) {
        state.last_save = now;
        SaveLocked(state);
    }
}

/// PERF-GTS-479 (unified renderer): a slot translated without the direct path whose bind met every
/// other condition for a read in place. Such a slot's draws give the table no entry for it, so
/// NoteBind could never see it read in place again and a wrong guess stayed for good. The copy
/// that replaced it was cheap in GT Sport, but in GT7 the buffers its races read in place were
/// learned off in the menus, and binding them as copies made thousands of GPU allocations a
/// second (510 ms frames on an 8 GB RTX 4070 Laptop). Recording the slot gives it its direct path
/// back at the next start; the same rule for every game.
inline void NoteWouldReadInPlace(u64 hash, u32 slot) {
    if (!Enabled() || slot >= MaxSlots) {
        return;
    }
    thread_local std::unordered_map<u64, u64> reported;
    const u64 bit = u64{1} << slot;
    auto& mine = reported[hash];
    if (mine & bit) {
        return;
    }
    mine |= bit;
    auto& state = GetState();
    std::scoped_lock lock{state.mutex};
    state.session[hash].in_place |= bit;
    state.dirty = true;
    state.relearned.fetch_add(1, std::memory_order_relaxed);
}

} // namespace Shader::DirectLearning
