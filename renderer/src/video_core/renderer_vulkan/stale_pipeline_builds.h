// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>

namespace Vulkan {
// The lookup mutex serializes the map, draw promotion and this scan. The atomic claim also
// serializes cancellation with a worker starting the build.
template <typename Build>
bool CancelUnstartedPipeline(Build& build) {
    if (build.started.exchange(true)) return false;
    if constexpr (requires { build.new_shader_work.Release(); }) {
        build.new_shader_work.Release(); // FIX-SGT-411: a cancelled build is not compiling
    }
    build.promise.set_value();
    return true;
}

template <typename Map, typename Key>
std::size_t ExpireStaleAheadBuilds(Map& pending, const Key& current,
                                   std::chrono::steady_clock::time_point now) {
    std::size_t cancelled = 0;
    for (auto it = pending.begin(); it != pending.end();) {
        auto& build = *it->second;
        if (it->first == current || build.preloading || build.async || build.urgent ||
            now - build.queued < std::chrono::seconds{30} || !CancelUnstartedPipeline(build)) {
            ++it;
            continue;
        }
        it = pending.erase(it);
        ++cancelled;
    }
    return cancelled;
}

// FIX-SGT-277: an async build (PERF-076: its draws are skipped until it is built) whose draws
// stopped asking for it. Scrolling through GT7's Brand Central queued every car's pipelines;
// 32,000 builds waited, each compiled in turn though its car had gone, the driver kept them all
// (about 6 GB with the queue) and the race's own builds waited minutes behind them. One that no
// draw has skipped for `idle` (or, never skipped, since it was queued) and no worker has started
// is cancelled and leaves the map; a draw that needs it again starts it anew, as the first time.
// Not the current key, nor one a draw waits for outside the lookup lock (required_waiters).
template <typename Map, typename Key>
std::size_t ExpireIdleAsyncBuilds(Map& pending, const Key& current,
                                  std::chrono::steady_clock::time_point now,
                                  std::chrono::milliseconds idle) {
    using std::chrono::duration_cast;
    using std::chrono::milliseconds;
    if (idle.count() <= 0) return 0;
    const auto now_ms = duration_cast<milliseconds>(now.time_since_epoch()).count();
    std::size_t cancelled = 0;
    for (auto it = pending.begin(); it != pending.end();) {
        auto& build = *it->second;
        const auto queued_ms = duration_cast<milliseconds>(build.queued.time_since_epoch()).count();
        const auto skipped_ms = static_cast<long long>(build.last_skip_ms.load(std::memory_order_relaxed));
        const auto last_ms = queued_ms > skipped_ms ? queued_ms : skipped_ms;
        if (it->first == current || !build.async || build.preloading || build.urgent ||
            build.required_waiters != 0 || now_ms - last_ms < idle.count() ||
            !CancelUnstartedPipeline(build)) {
            ++it;
            continue;
        }
        it = pending.erase(it);
        ++cancelled;
    }
    return cancelled;
}

// FIX-SGT-395: a build finished in the background is installed only when a draw of its key comes
// again. One whose draws stopped (a car scrolled past in Brand Central, a read-ahead key never
// drawn) stayed in the map for the rest of the game with its pipeline and stage copies; the
// preparation tour's showroom pass left 11,748 of them after 103 cars (2026-12-07). One no draw
// has asked for in `idle` (its last skip, or its queue time) goes, at most `max` per call, through
// `drop(key, build)`. Only one whose key is stored once built (remember, FIX-SGT-086): a draw that
// needs it again builds it anew, from the driver's cache. Not the current key, nor one a draw waits
// for (required_waiters), nor the precompile's (preloading, libraries_only: its own adoption).
template <typename Map, typename Key, typename Drop>
std::size_t ExpireUnclaimedBuiltPipelines(Map& pending, const Key& current,
                                          std::chrono::steady_clock::time_point now,
                                          std::chrono::milliseconds idle, std::size_t max, Drop&& drop) {
    using std::chrono::duration_cast;
    using std::chrono::milliseconds;
    if (idle.count() <= 0) return 0;
    const auto now_ms = duration_cast<milliseconds>(now.time_since_epoch()).count();
    std::size_t dropped = 0;
    for (auto it = pending.begin(); it != pending.end() && dropped < max;) {
        auto& build = *it->second;
        const auto queued_ms = duration_cast<milliseconds>(build.queued.time_since_epoch()).count();
        const auto skipped_ms = static_cast<long long>(build.last_skip_ms.load(std::memory_order_relaxed));
        const auto last_ms = queued_ms > skipped_ms ? queued_ms : skipped_ms;
        if (it->first == current || build.preloading || build.libraries_only || !build.remember ||
            build.required_waiters != 0 || now_ms - last_ms < idle.count() || !build.done.valid() ||
            build.done.wait_for(std::chrono::seconds{0}) != std::future_status::ready) {
            ++it;
            continue;
        }
        drop(it->first, it->second);
        it = pending.erase(it);
        ++dropped;
    }
    return dropped;
}
} // namespace Vulkan
