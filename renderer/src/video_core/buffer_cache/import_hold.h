// FIX-GT7-905 (SHADGT_IMPORT_HOLD=0: off): the game's writes to a piece of memory wait while that piece is handed to the graphics card.
//
// vkAllocateMemory with a host pointer has Windows check the memory (ProbeForWrite, called by dxgmms2): it reads the first byte of
// every page and writes it back. That is two steps. A byte the game writes in between is lost: the old one stands there again. Shown
// on an RTX 5090 with a program of its own: 124,805 bytes lost in 16,144 imports of 2 MB, all at page starts. GT7 imports some 1,100
// pieces while it loads, script heap included, and crashed in its script engine in 1 of 450 starts with one stale byte at a page start.
//
// The import goes through a second view of the memory, so the game's own view can be read-only meanwhile. A thread that writes faults,
// waits for the import to end (Awaited, asked first in the fault handler) and writes again. The page watch changes protections too:
// it waits as well (Watching), so nobody's protection is put back over a newer one. Writes through other views (the card's, the
// renderer's copies back) are not covered.
//
// Watchers wait only once an import has begun, never while it still waits for watchers before it: one of those may need a lock that
// the newcomer holds. Only changes in the same piece count, and an import that waited 5 ms for them goes ahead without the hold, as
// all did before. (One of two starts with a first form of this, a plain reader-writer lock, stood still in the opening screens. Why is
// not known; whoever waits here for long says so in the log now.)
//
// Windows itself doesn't fault on a read-only page: a call that writes there (ReadFile, recv) fails. Retried does it once more after
// the wait; libkernel's own file reads have a second try through a host buffer already.
#pragma once

#ifdef _WIN32
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include <windows.h>

#include "common/types.h"

namespace VideoCore::ImportHold {

inline std::mutex g_mutex;             ///< held for a moment only
inline std::condition_variable g_changed;
inline std::vector<std::pair<VAddr, VAddr>> g_watchers; ///< changes of protection under way
inline bool g_importing{false}, g_awaiting{false};

inline std::atomic<VAddr> g_begin{0}, g_end{0};
inline std::atomic<DWORD> g_owner{0};
inline std::atomic<u64> g_waited{0}, g_unheld{0}, g_retried{0};
inline std::atomic<u64> g_watchers_waited{0}, g_longest_us{0}; ///< changes of protection that waited; the longest wait of all
inline std::atomic<const char*> g_phase{"-"};

/// With g_mutex held.
inline bool Imported(VAddr begin, VAddr end) {
    return g_importing && begin < g_end.load(std::memory_order_relaxed) && end > g_begin.load(std::memory_order_relaxed);
}

inline bool On() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_IMPORT_HOLD");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// Waits until nothing in [begin, end) is being imported. `lock` holds g_mutex.
inline void Wait(std::unique_lock<std::mutex>& lock, VAddr begin, VAddr end, const char* who) {
    const auto from = std::chrono::steady_clock::now();
    while (!g_changed.wait_for(lock, std::chrono::milliseconds(500), [&] { return !Imported(begin, end); })) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        std::fprintf(stderr, "[import] FIX-GT7-905: thread %lu (%s, %llx) has waited %.0f ms for the import of %llx-%llx by thread %lu (%s)\n", GetCurrentThreadId(), who, begin, ms,
                     g_begin.load(), g_end.load(), g_owner.load(), g_phase.load());
    }
    const u64 us = u64(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - from).count());
    if (us > g_longest_us.load(std::memory_order_relaxed)) g_longest_us.store(us, std::memory_order_relaxed);
}

/// Around a change of a watched page's protection.
class Watching {
public:
    Watching(VAddr begin, VAddr end) : range{begin, end} {
        if (!On() || g_owner.load(std::memory_order_relaxed) == GetCurrentThreadId()) return;
        std::unique_lock lock{g_mutex};
        if (Imported(begin, end)) {
            g_watchers_waited.fetch_add(1, std::memory_order_relaxed);
            Wait(lock, begin, end, "protection");
        }
        g_watchers.push_back(range), counted = true;
    }
    ~Watching() {
        if (!counted) return;
        bool awaited;
        {
            std::scoped_lock lock{g_mutex};
            *std::ranges::find(g_watchers, range) = g_watchers.back();
            g_watchers.pop_back();
            awaited = g_awaiting;
        }
        if (awaited) g_changed.notify_all();
    }
    Watching(const Watching&) = delete;
    Watching& operator=(const Watching&) = delete;

private:
    std::pair<VAddr, VAddr> range;
    bool counted{};
};

/// In the fault handler: true when the write hit a piece that was being imported. That is over now; write again.
inline bool Awaited(VAddr address) {
    if (address < g_begin.load(std::memory_order_acquire) || address >= g_end.load(std::memory_order_acquire) ||
        g_owner.load(std::memory_order_relaxed) == GetCurrentThreadId()) return false;
    g_waited.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock lock{g_mutex};
    Wait(lock, address, address + 1, "write");
    return true;
}

/// A call that has Windows write to [buffer, buffer + size). `call` says whether that failed for want of access. Then each page is
/// written to from here, without a change, which opens those that are watched; no import begins there until the call has had its turn.
template <class Call>
void Retried(void* buffer, size_t size, Call&& call) {
    if (!call() || !On() || !buffer || !size) return;
    const auto first = reinterpret_cast<VAddr>(buffer), last = first + size - 1;
    for (int turn = 0; turn < 8; ++turn) {
        const Watching watching{first, last + 1};
        for (VAddr page = first & ~VAddr{4095}; page <= last; page += 4096) {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<void*>(page), &info, sizeof(info)) != sizeof(info) || info.State != MEM_COMMIT ||
                !(info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) return;
            _InterlockedOr8(reinterpret_cast<volatile char*>(std::max(page, first)), 0);
        }
        g_retried.fetch_add(1, std::memory_order_relaxed);
        if (!call()) return;
    }
}

/// While it lives, nobody writes to [begin, end) through the game's view. For the import alone: take no lock that a writer may hold.
class Scope {
public:
    Scope(VAddr begin, VAddr end) : started{std::chrono::steady_clock::now()}, size{end - begin} {
        if (!On()) return;
        {
            std::unique_lock lock{g_mutex};
            g_awaiting = true;
            held = g_changed.wait_for(lock, std::chrono::milliseconds(5), [&] {
                return !g_importing && std::ranges::none_of(g_watchers, [&](const auto& w) { return w.first < end && w.second > begin; });
            });
            g_awaiting = false;
            if (!held) {
                ++g_unheld;
                return;
            }
            g_importing = true;
            g_phase.store("closing", std::memory_order_relaxed);
            g_owner.store(GetCurrentThreadId(), std::memory_order_relaxed);
            g_begin.store(begin, std::memory_order_release), g_end.store(end, std::memory_order_release);
        }
        for (VAddr at = begin; at < end;) {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof(info)) != sizeof(info)) break;
            const VAddr stop = std::min<VAddr>(end, reinterpret_cast<VAddr>(info.BaseAddress) + info.RegionSize);
            if (stop <= at) break;
            const DWORD closed = info.Protect == PAGE_READWRITE ? PAGE_READONLY : info.Protect == PAGE_EXECUTE_READWRITE ? PAGE_EXECUTE_READ : 0;
            DWORD old = 0;
            if (info.State == MEM_COMMIT && closed) {
                // What the whole run has: `old` is its first page's, which the game may just have changed.
                try {
                    runs.push_back({at, stop - at, info.Protect});
                } catch (const std::bad_alloc&) {
                    break;
                }
                if (!VirtualProtect(reinterpret_cast<void*>(at), stop - at, closed, &old)) runs.pop_back();
            }
            at = stop;
        }
        g_phase.store("in the driver", std::memory_order_relaxed);
        closed_at = std::chrono::steady_clock::now();
    }
    ~Scope() {
        if (!held) return;
        const auto imported = std::chrono::steady_clock::now();
        g_phase.store("opening", std::memory_order_relaxed);
        for (const Run& run : runs) {
            DWORD was = 0;
            VirtualProtect(reinterpret_cast<void*>(run.at), run.size, run.open, &was);
        }
        {
            std::scoped_lock lock{g_mutex};
            g_end.store(0, std::memory_order_release), g_begin.store(0, std::memory_order_release);
            g_owner.store(0, std::memory_order_relaxed);
            g_importing = false;
        }
        g_changed.notify_all();
        Note(imported);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    struct Run {
        VAddr at;
        u64 size;
        DWORD open;
    };
    void Note(std::chrono::steady_clock::time_point imported) const {
        static std::mutex mutex;
        static u64 count = 0, bytes = 0, pieces = 0;
        static double closing = 0, importing = 0, opening = 0, longest = 0;
        const auto ms = [](auto from, auto to) { return std::chrono::duration<double, std::milli>(to - from).count(); };
        const auto now = std::chrono::steady_clock::now();
        std::scoped_lock guard{mutex};
        ++count, bytes += size, pieces += runs.size();
        closing += ms(started, closed_at), importing += ms(closed_at, imported), opening += ms(imported, now);
        const double all = ms(started, now);
        const bool slow = all > longest;
        longest = std::max(longest, all);
        if (count == 1 || count % 200 == 0 || (slow && all > 2.0)) {
            std::fprintf(stderr, "[import] FIX-GT7-905: %llu pieces, %llu MB, %llu views; closed %.1f ms, imported %.1f, opened %.1f; longest %.2f ms (this one: %.2f ms, %llu KB, %zu views); "
                         "%llu writes waited, %llu protections, %.2f ms at most; %llu calls repeated; %llu imports without the hold\n", count, bytes >> 20, pieces, closing, importing, opening, longest, all, size >> 10, runs.size(), g_waited.load(std::memory_order_relaxed), g_watchers_waited.load(), g_longest_us.load() / 1000.0, g_retried.load(), g_unheld.load(std::memory_order_relaxed));
        }
    }
    std::vector<Run> runs;
    std::chrono::steady_clock::time_point started, closed_at{};
    u64 size;
    bool held{};
};

} // namespace VideoCore::ImportHold
#endif
