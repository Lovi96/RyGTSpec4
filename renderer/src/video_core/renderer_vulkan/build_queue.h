// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <stop_token>

#include "common/types.h"
#include "video_core/renderer_vulkan/compiler_worker_budget.h"

namespace Vulkan {

/// FIX-GT7-100: pipeline builds queued or running (FIX-SGT-411: no longer what the compile notice
/// reads; see g_new_shader_work).
inline std::atomic<u32> g_build_jobs{0};

/// FEAT-SGT-392: set by the preparation tour at each step (steady_clock ticks; 0: none). The
/// pipeline trim then retires every pipeline unused since a little before it, pressure or not.
inline std::atomic<s64> g_tour_step_retire{0};

/// FIX-SGT-411: work on shaders that are new to this session, the only work the compile notice
/// counts. The notice read g_build_jobs, so every pipeline build said "Compiling shaders": stored
/// pipelines the precompile builds in the background, read-ahead builds, and builds the driver's
/// cache or the pipeline cache serves in milliseconds, whenever the game showed no new frame for
/// half a second. Counted now: a draw's shader translated because the shader store has no match
/// (on the command thread, or queued or running on a translation worker), and a pipeline build of
/// a draw that uses such a shader, until it is built or cancelled. Shaders read from the shader
/// store, the manifest's and the precompile's translations, and pipelines of stored shaders are
/// never counted, however long the driver takes over them.
inline std::atomic<u32> g_new_shader_work{0};
/// FIX-SGT-411: when the last such work ended (steady clock, ns), so the notice does not blink
/// out between a translation and the pipeline build that uses it.
inline std::atomic<s64> g_new_shader_work_end_ns{0};

/// FIX-SGT-411: one piece of new-shader work. Take and Release may come from different threads;
/// both are idempotent, and the destructor releases, so a cancelled or dropped job never leaves
/// the count up.
class NewShaderWork {
public:
    NewShaderWork() = default;
    ~NewShaderWork() {
        Release();
    }
    NewShaderWork(const NewShaderWork&) = delete;
    NewShaderWork& operator=(const NewShaderWork&) = delete;

    void Take() {
        if (!held.exchange(true, std::memory_order_acq_rel)) {
            g_new_shader_work.fetch_add(1, std::memory_order_relaxed);
        }
    }
    void Release() {
        if (held.exchange(false, std::memory_order_acq_rel)) {
            g_new_shader_work_end_ns.store(
                std::chrono::steady_clock::now().time_since_epoch().count(),
                std::memory_order_relaxed);
            g_new_shader_work.fetch_sub(1, std::memory_order_relaxed);
        }
    }

private:
    std::atomic<bool> held{};
};

/// FIX-SGT-411: new-shader work is going on, or ended within the last second.
inline bool NewShaderWorkRecent(std::chrono::steady_clock::time_point now) {
    if (g_new_shader_work.load(std::memory_order_relaxed) != 0) {
        return true;
    }
    const s64 end = g_new_shader_work_end_ns.load(std::memory_order_relaxed);
    return end != 0 && now.time_since_epoch().count() - end <
                           std::chrono::nanoseconds{std::chrono::seconds{1}}.count();
}

/// FIX-GT7-109: the game is in play (a race: slow frames for a second; FIX-GT7-120: kept by a
/// heavy scene), as PipelineCache::UpdateCatchUp measures it. Compile work then stays on its
/// cores at its usual width, and background compiles that read it pause.
inline std::atomic<bool> g_game_in_play{false};

/// FEAT-SGT-385: the preparation tour runs (or its builds are still queued): its jobs yield to the
/// others in menus too, so a menu's draws skipped meanwhile get their pipelines first.
inline std::atomic<bool> g_tour_yields{false};
/// FEAT-SGT-388: the build jobs a tour step asked for, and how many of them are over (run or
/// dropped): the preparation's bar shows what's left to compile, not only the tour's loads.
inline std::atomic<u64> g_tour_builds_queued{0};
inline std::atomic<u64> g_tour_builds_done{0};

/// The pipeline build workers' jobs (PERF-019). Urgent jobs (a draw waits) run last-first,
/// then FIX-GT7-009's Screen jobs (draws skipped again) in order, then Soon jobs (a draw went
/// on, PERF-GT7-025) in draw order, then PERF-171's tessellated read-ahead jobs (the cars), then
/// normal read-ahead in order. FIX-GT7-022: read-ahead jobs start only while fewer than
/// `background_limit` jobs run.
/// PERF-038: background jobs (stored pipelines built while
/// the game runs) run only when neither waits, on at most `max_background` workers at once,
/// and not while paused: each pipeline a draw needs pauses them for a while, so they never
/// compete with the builds the game is waiting for.
/// PERF-GT7-806: Stored jobs (pipelines the driver's cache has: a millisecond each) run first, on
/// `stored_limit` workers of their own: behind a race's two builds of new pipelines, 100 ms each,
/// a new track's stored ones waited for whole seconds with their draws left out.
class BuildQueue {
public:
    using Job = std::function<void()>;
    using Clock = std::chrono::steady_clock;
    enum class Kind { Urgent, Screen, Soon, Tessellated, Normal, Background, Stored, Preload };

    explicit BuildQueue(u32 max_foreground_, u32 max_background_, u32 max_boost_ = 0)
        : max_foreground{max_foreground_}, max_background{max_background_},
          max_boost{std::max(max_background_, max_boost_)} {}

    /// PERF-098: while the splash screen shows, background jobs run on every worker and are
    /// never paused (no game draw waits for a pipeline yet).
    bool Boosted() const {
        return boost.load(std::memory_order_relaxed);
    }

    void SetBoost(bool on) {
        if (boost.exchange(on) != on) {
            cv.notify_all();
        }
    }

    /// FEAT-SGT-327: `tour`: queued for a step of the shader preparation's tour. While the game is
    /// in play (g_game_in_play: a race) such jobs yield to every other foreground job, whatever
    /// their kinds: a race the player started mid-tour doesn't wait behind the tour's backlog.
    void Push(Job&& job, Kind kind, bool heavy = false, bool tour = false) {
        {
            std::scoped_lock lk{mutex};
            switch (kind) {
            case Kind::Urgent:
                urgent.push_front({std::move(job), heavy, tour});
                break;
            case Kind::Screen:
                screen.push_back({std::move(job), heavy, tour});
                break;
            case Kind::Soon:
                soon.push_back({std::move(job), heavy, tour});
                break;
            case Kind::Tessellated:
                tessellated.push_back({std::move(job), heavy, tour});
                break;
            case Kind::Normal:
                normal.push_back({std::move(job), heavy, tour});
                break;
            case Kind::Background:
                background.push_back({std::move(job), heavy, tour});
                break;
            case Kind::Stored: // PERF-GT7-806
                stored.push_back({std::move(job), false, false});
                break;
            case Kind::Preload: // PERF-GT7-810
                preload.push_back({std::move(job), false, false});
                break;
            }
        }
        g_build_jobs.fetch_add(1, std::memory_order_relaxed); // FIX-GT7-100
        // PERF-GTS-360: one new job needs one worker. Only Pop waits on cv, and every worker
        // waits for the same condition, so if the woken one cannot take the job (no capacity)
        // none could, and the finish that frees capacity wakes them all. Waking every worker
        // for each job made the recorder, which queues the builds a draw needs, lose its core
        // in notify_all while they fought for cv's lock: a quarter of its time in Autopolis's
        // pipeline-build freezes (Nsight Systems trace).
        cv.notify_one();
    }

    /// Waits for the next job. False once stopped. `is_background` tells which queue it came
    /// from; a background job must be followed by FinishedBackground, any other by
    /// FinishedForeground, or with `is_stored` set by FinishedStored (a caller that doesn't ask gets
    /// no Stored job).
    bool Pop(Job& job, bool& is_background, std::stop_token stop, bool* is_heavy = nullptr, bool* is_read_ahead = nullptr,
             bool* is_stored = nullptr, bool* is_preload = nullptr) {
        if (is_stored) *is_stored = false;
        if (is_preload) *is_preload = false;
        std::unique_lock lk{mutex};
        while (true) {
            if (stop.stop_requested()) {
                return false;
            }
            if (is_stored && StoredReady()) { // PERF-GT7-806
                job = std::move(stored.front().job);
                stored.pop_front();
                ++running_stored;
                *is_stored = true;
                is_background = false;
                if (is_heavy) *is_heavy = false;
                if (is_read_ahead) *is_read_ahead = false;
                return true;
            }
            bool tour_ok = true;
            if (auto* entries = RunnableForeground(tour_ok); entries && HasCapacity(running_foreground, ForegroundLimit())) {
                auto next = Runnable(*entries, tour_ok);
                const bool heavy = next->heavy;
                job = std::move(next->job);
                entries->erase(next);
                running_heavy += heavy;
                if (is_heavy) *is_heavy = heavy;
                is_background = false;
                const bool read_ahead = entries == &normal || entries == &tessellated;
                if (is_read_ahead) *is_read_ahead = read_ahead;
                running_read_ahead += read_ahead;
                ++running_foreground;
                return true;
            }
            // PERF-GT7-810: a race's stored pipelines, after what draws ask for, on workers of their own.
            if (is_preload && PreloadReady()) {
                job = std::move(preload.front().job);
                preload.pop_front();
                ++running_preload;
                *is_preload = true;
                is_background = false;
                if (is_heavy) *is_heavy = false;
                if (is_read_ahead) *is_read_ahead = false;
                return true;
            }
            const auto now = Clock::now();
            const bool boosted = boost.load(std::memory_order_relaxed);
            const bool paused = !boosted && now < pause_until;
            const u32 limit = boosted ? max_boost : max_background;
            if (auto next = Runnable(background); next != background.end() && !paused && ReadAheadAvailable() && HasCapacity(running_background, limit)) {
                const bool heavy = next->heavy;
                job = std::move(next->job);
                background.erase(next);
                running_heavy += heavy;
                if (is_heavy) *is_heavy = heavy;
                ++running_background;
                ++running_read_ahead;
                if (is_read_ahead) *is_read_ahead = true;
                is_background = true;
                return true;
            }
            if (!background.empty() && paused) {
                cv.wait_until(lk, stop, pause_until, [&] {
                    return (is_stored && StoredReady()) || (is_preload && PreloadReady()) || (RunnableForeground() && HasCapacity(running_foreground, ForegroundLimit())) ||
                           boost.load(std::memory_order_relaxed) || Clock::now() >= pause_until;
                });
            } else {
                cv.wait(lk, stop, [&] {
                    const u32 limit = boost.load(std::memory_order_relaxed) ? max_boost
                                                                            : max_background;
                    return (is_stored && StoredReady()) || (is_preload && PreloadReady()) || (RunnableForeground() && HasCapacity(running_foreground, ForegroundLimit())) ||
                           (Runnable(background) != background.end() && ReadAheadAvailable() && HasCapacity(running_background, limit));
                });
            }
        }
    }

    void FinishedForeground(bool heavy = false, bool read_ahead = false) {
        {
            std::scoped_lock lk{mutex};
            --running_foreground;
            running_read_ahead -= read_ahead;
            running_heavy -= heavy;
        }
        g_build_jobs.fetch_sub(1, std::memory_order_relaxed); // FIX-GT7-100
        cv.notify_all();
    }

    void FinishedStored() { // PERF-GT7-806
        {
            std::scoped_lock lk{mutex};
            --running_stored;
        }
        g_build_jobs.fetch_sub(1, std::memory_order_relaxed);
        cv.notify_all();
    }

    void FinishedPreload() { // PERF-GT7-810
        {
            std::scoped_lock lk{mutex};
            --running_preload;
        }
        g_build_jobs.fetch_sub(1, std::memory_order_relaxed);
        cv.notify_all();
    }

    void SetPreloadLimit(u32 limit) {
        { std::scoped_lock lk{mutex}; preload_limit = std::max(1u, limit); }
        cv.notify_all();
    }

    void SetStoredLimit(u32 limit) {
        { std::scoped_lock lk{mutex}; stored_limit = std::max(1u, limit); }
        cv.notify_all();
    }

    /// PERF-101: no draw or read-ahead build is queued or running.
    bool ForegroundIdle() {
        std::scoped_lock lk{mutex};
        return urgent.empty() && screen.empty() && soon.empty() && tessellated.empty() &&
               normal.empty() && running_foreground == 0 && stored.empty() && running_stored == 0;
    }

    void FinishedBackground(bool heavy = false) {
        {
            std::scoped_lock lk{mutex};
            --running_background;
            --running_read_ahead;
            running_heavy -= heavy;
        }
        g_build_jobs.fetch_sub(1, std::memory_order_relaxed); // FIX-GT7-100
        cv.notify_all();
    }

    /// No background job starts before `until` (jobs already running finish).
    void PauseBackground(Clock::time_point until) {
        std::scoped_lock lk{mutex};
        pause_until = std::max(pause_until, until);
    }

    size_t BackgroundQueued() {
        std::scoped_lock lk{mutex};
        return background.size();
    }

    /// PERF-160: jobs waiting for a worker, foreground and background.
    size_t Pending() {
        std::scoped_lock lk{mutex};
        return urgent.size() + screen.size() + soon.size() + tessellated.size() + normal.size() +
               background.size() + stored.size(); // not the preload (PERF-GT7-810): it has its own priority
    }

    bool Busy() {
        std::scoped_lock lk{mutex};
        return running_foreground || running_background || running_stored || !stored.empty() || running_preload || !preload.empty() || !urgent.empty() || !screen.empty() ||
               !soon.empty() || !tessellated.empty() || !normal.empty() || !background.empty();
    }

    void SetForegroundLimit(u32 limit) {
        { std::scoped_lock lk{mutex}; max_foreground = std::max(1u, limit); }
        cv.notify_all();
    }

    /// PERF-GT7-034: the limit itself (fewer while the game runs late).
    void SetMaxRunning(u32 limit) {
        SetForegroundLimit(limit);
    }

    /// PERF-GT7-021: this many more jobs may run at once (0: back to the limit).
    void SetExtraRunning(u32 extra) {
        { std::scoped_lock lk{mutex}; extra_running = extra; }
        cv.notify_all();
    }

    /// FIX-GT7-022: a read-ahead job starts only while fewer than this many jobs run.
    void SetBackgroundLimit(u32 limit) {
        { std::scoped_lock lk{mutex}; background_limit = limit; }
        cv.notify_all();
    }

    void SetReadAheadLimit(u32 limit) {
        { std::scoped_lock lk{mutex}; max_read_ahead = std::max(1u, limit); }
        cv.notify_all();
    }

    /// Wakes the workers waiting for jobs or a pause, so they can see a stop request.
    void NotifyAll() {
        cv.notify_all();
    }

private:
    u32 max_foreground;
    const u32 max_background;
    const u32 max_boost;
    std::atomic<bool> boost{false};
    std::mutex mutex;
    std::condition_variable_any cv;
    // FEAT-SGT-403: boosted (the splash, a part of the preparation tour), foreground jobs run on
    // every boost worker too: the tour's builds are foreground ones (a draw skipped asks for
    // them), and with the play's limit they ran on 6 of 16 workers while the rest slept.
    u32 ForegroundLimit() const {
        return (boost.load(std::memory_order_relaxed) ? std::max(max_foreground, max_boost)
                                                       : max_foreground) +
               extra_running;
    }
    bool HasCapacity(u32 running_kind, u32 kind_limit) const {
        const u32 total_limit = (boost.load(std::memory_order_relaxed)
                                     ? std::max(max_foreground, max_boost)
                                     : max_foreground) +
                                extra_running;
        return running_kind < kind_limit &&
               running_foreground + running_background < total_limit;
    }
    bool ReadAheadAvailable() const {
        return boost.load(std::memory_order_relaxed) ||
               (running_read_ahead < max_read_ahead &&
                running_foreground + running_background < background_limit);
    }
    struct Entry { Job job; bool heavy; bool tour = false; };
    bool StoredReady() const { return !stored.empty() && running_stored < stored_limit; }
    std::deque<Entry> stored; ///< PERF-GT7-806
    u32 running_stored{};
    u32 stored_limit{4};
    bool PreloadReady() const { return !preload.empty() && running_preload < preload_limit; }
    std::deque<Entry> preload; ///< PERF-GT7-810
    u32 running_preload{};
    u32 preload_limit{1};
    std::deque<Entry> urgent;
    std::deque<Entry> screen;      ///< FIX-GT7-009
    std::deque<Entry> soon;        ///< PERF-GT7-025
    std::deque<Entry> tessellated; ///< PERF-171
    std::deque<Entry> normal;
    std::deque<Entry> background;
    // Keep queued heavy jobs out of worker threads until memory capacity is available.
    std::deque<Entry>::iterator Runnable(std::deque<Entry>& entries, bool tour_ok = true) {
        return std::find_if(entries.begin(), entries.end(), [this, tour_ok](const Entry& entry) {
            return (tour_ok || !entry.tour) &&
                   (!entry.heavy || running_heavy < CompilerWorkerBudget::HeavyQueueLimit());
        });
    }
    // PERF-109 (WillScarlettOhara, PERF-GT7-025): preserve priority while allowing
    // runnable lighter jobs to bypass heavy jobs blocked by the shared budget.
    // FEAT-SGT-327: in play, the tour's jobs come after all the others (`tour_ok` false while
    // another is found).
    std::deque<Entry>* RunnableForeground(bool& tour_ok) {
        const bool yield = g_game_in_play.load(std::memory_order_relaxed) ||
                           g_tour_yields.load(std::memory_order_relaxed); // FEAT-SGT-385
        for (const bool tour : {false, true}) {
            if (tour && !yield) {
                break;
            }
            tour_ok = !yield || tour;
            for (auto* entries : {&urgent, &screen, &soon}) {
                if (Runnable(*entries, tour_ok) != entries->end()) return entries;
            }
            if (ReadAheadAvailable()) {
                for (auto* entries : {&tessellated, &normal}) {
                    if (Runnable(*entries, tour_ok) != entries->end()) return entries;
                }
            }
        }
        tour_ok = true;
        return nullptr;
    }
    std::deque<Entry>* RunnableForeground() {
        bool tour_ok = true;
        return RunnableForeground(tour_ok);
    }
    u32 max_read_ahead{UINT32_MAX};
    u32 background_limit{~0u}; ///< FIX-GT7-022
    u32 extra_running{};       ///< PERF-GT7-021
    u32 running_read_ahead{};
    u32 running_heavy{};
    u32 running_background{};
    u32 running_foreground{};
    Clock::time_point pause_until{};
};

} // namespace Vulkan
