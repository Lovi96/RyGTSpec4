// SPDX-FileCopyrightText: Copyright 2026 RyGT contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-GT7-810: the stored pipelines a race needs, loaded from the driver's cache while the race
// loads. This file: the game's side says when a race's code runs. The loading is in
// vk_pipeline_cache_race_preload.cpp, the choice of pipelines in race_programs.h.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>

#include "common/types.h"

namespace Vulkan::RacePreload {

enum class Kind : u32 { Begin, End };
struct Request {
    Kind kind{};
    u64 session{};
};

struct Queue {
    std::mutex mutex;
    std::condition_variable_any cv;
    std::deque<Request> requests;
    std::chrono::steady_clock::time_point ended{};
    std::atomic<u64> session{0}; ///< odd: a race session, even: the menus
};
/// GAME-002 says "at the menus" when org_race hasn't run for fifteen seconds: twice in 66 races a slow
/// load did that 3 s before the start, and the race's code ran again 0.1-0.7 s later (2026-12-23).
inline constexpr std::chrono::seconds Resume{5};
inline Queue& Requests() {
    static Queue queue;
    return queue;
}

/// GAME-002 (any thread): the race's code runs, or the menus are back.
inline void Race(bool on) {
    auto& q = Requests();
    {
        std::scoped_lock lk{q.mutex};
        const u64 now = q.session.load();
        if (((now & 1) != 0) == on) return;
        const auto time = std::chrono::steady_clock::now();
        q.session.store(now + 1);
        if (on) {
            const bool resumed = time - q.ended < Resume;
            if (resumed) std::erase_if(q.requests, [](const Request& r) { return r.kind == Kind::End; });
            q.requests.push_back({Kind::Begin, now + 1}); // after an End not taken yet
        } else {
            q.ended = time;
            q.requests.clear();
            q.requests.push_back({Kind::End, now + 1});
        }
    }
    q.cv.notify_all();
}
inline bool Over(u64 session) {
    return Requests().session.load(std::memory_order_relaxed) != session;
}

} // namespace Vulkan::RacePreload
