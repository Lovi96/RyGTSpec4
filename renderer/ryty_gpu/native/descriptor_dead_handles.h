// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

// The Vulkan handle types (64-bit: pointers to these), without the Vulkan headers here.
struct VkBuffer_T;
struct VkImageView_T;
struct VkImage_T;
#include <vector>

// PERF-GTS-375: descriptor sets kept across command lists hold Vulkan handles. A set is dropped
// before any buffer, image view, sampler or set layout it was written or allocated with is
// destroyed: the driver may give a new object the same handle value, and a kept set found by
// that value would point at the destroyed object. Every such destroy notes the handle here
// first; the recorder takes the notes before it looks a kept set up.
namespace Native::DeadHandles {
inline std::atomic<bool> enabled{false};
inline std::atomic<bool> pending{false};
inline std::mutex mutex;
inline std::vector<std::uint64_t> handles;

/// FEAT-SGT-079 (free14): what is known of a buffer or image view let go: where it was taken out
/// (the unlink: a side entry made there, `rule` set) and where it was destroyed (`site`, the
/// destroying thread's job, the jobs taken then and the thread). Filled by the renderer's hook.
struct DeadInfo {
    std::uint64_t serial = 0;      ///< the destroy's number (DestroySerial)
    const char* rule = nullptr;    ///< the unlink: which rule took it out (null: none noted)
    std::uint64_t rule_job = 0;    ///< the unlinking thread's job (0: none)
    std::uint64_t rule_taken = 0;  ///< jobs taken at the unlink
    std::uint64_t rule_flight = 0; ///< the flight mark at the unlink
    std::uint64_t begin = 0, end = 0; ///< the guest range it held (0: not known)
    const char* site = nullptr;    ///< the destroy: a label the destroying code set (null: none)
    std::uint64_t job = 0;         ///< the destroying thread's job (0: none)
    std::uint64_t taken = 0;       ///< jobs taken at the destroy
    std::string thread;            ///< the destroying thread's name
    std::int32_t owner = -1;       ///< the destroying thread's recorder owner (-1: not a recorder)
};
/// free14: set by the renderer: the calling thread's job, jobs taken, flight mark, thread id and
/// recorder owner (no hook: zeros).
using ContextFn = void (*)(DeadInfo& out, bool unlink);
inline std::atomic<ContextFn> g_context{nullptr};
/// free14: a label for the destroys this thread makes in a scope (the destroy's `site`).
inline thread_local const char* t_site = nullptr;
struct Site {
    const char* saved;
    explicit Site(const char* site) : saved{t_site} { t_site = site; }
    ~Site() { t_site = saved; }
};
inline std::atomic<std::uint64_t> destroy_serial{0};

/// FEAT-SGT-079 (free14): with two recorders, a buffer released is a change every memo must see:
/// the renderer's hook bumps its buffer generations with no job (seen by every job) before the
/// buffer is destroyed. Off (one recorder): nothing.
inline std::atomic<bool> release_bumps{false};
/// FEAT-SGT-079 (free46): with the released buffer's handle (free47's memo marks look it up).
using ReleaseFn = void (*)(std::uint64_t);
inline std::atomic<ReleaseFn> g_release{nullptr};

/// FEAT-SGT-079 (free13, SHADGT_RECORDER_B_FREE_HANDLES): the buffers and image views destroyed
/// and not made again since (Born at the creation sites that call it), for the handle check, one
/// set per kind. Off: nothing kept. free14: what is known of each (DeadInfo), and side entries
/// made where one is taken out, which the destroy takes over.
inline std::atomic<bool> track{false};
inline std::shared_mutex dead_mutex;
/// FEAT-SGT-079 (free25d): [2] images (Born where the RHI makes one, Note where it is destroyed).
inline std::array<std::unordered_map<std::uint64_t, DeadInfo>, 3> dead; ///< [0] buffers, [1] image views, [2] images
inline std::array<std::unordered_map<std::uint64_t, DeadInfo>, 3> retiring; ///< free14: unlinked, not destroyed yet
enum DeadKind : int { DeadBuffer = 0, DeadView = 1, DeadImage = 2, DeadOther = -1 };
/// How many handles of the dead sets fall into each slot, so that "not dead", the answer of nearly
/// every check, takes one load: the sets' lock was taken by every recorder at every handle bound, on
/// one line. Counted under the lock, before the handle is destroyed.
inline constexpr std::uint32_t DeadSlotBits = 15;
inline std::array<std::array<std::atomic<std::uint16_t>, std::size_t{1} << DeadSlotBits>, 3> dead_slots{};
inline std::atomic<std::uint16_t>& DeadSlot(std::uint64_t value, int kind) {
    return dead_slots[kind][(value * 0x9E3779B97F4A7C15ull) >> (64 - DeadSlotBits)];
}
/// False: not in the dead set (or not tracked). True: ask IsDead.
inline bool MayBeDead(std::uint64_t value, int kind) {
    return value != 0 && kind >= 0 && track.load(std::memory_order_relaxed) &&
           DeadSlot(value, kind).load(std::memory_order_acquire) != 0;
}
template <class Handle>
constexpr int KindOf() {
    if constexpr (std::is_same_v<Handle, VkBuffer_T*>) return DeadBuffer;
    else if constexpr (std::is_same_v<Handle, VkImageView_T*>) return DeadView;
    else if constexpr (std::is_same_v<Handle, VkImage_T*>) return DeadImage;
    else return DeadOther;
}

/// free14: where a buffer (kind 0) or image view (kind 1) is taken out to be destroyed later
/// (with its guest range when known): its DEAD line names the rule. Tracked only.
inline void Retiring(std::uint64_t value, int kind, const char* rule, std::uint64_t begin = 0,
                     std::uint64_t end = 0) {
    if (value == 0 || kind < 0 || !track.load(std::memory_order_relaxed)) {
        return;
    }
    DeadInfo info{};
    if (const auto fn = g_context.load(std::memory_order_acquire)) fn(info, true);
    info.rule = rule;
    info.begin = begin;
    info.end = end;
    std::unique_lock lock{dead_mutex};
    auto& side = retiring[kind];
    if (side.size() >= (1u << 16)) side.clear(); // bounded: the oldest are forgotten at once
    side[value] = info;
}

/// Any thread, before the handle is destroyed.
template <class Handle>
void Note(Handle handle) {
    const auto value = reinterpret_cast<std::uint64_t>(handle);
    // free14: every memo sees a buffer released, before it is destroyed and after it is in the
    // dead set (a memo met between the two is refused by the dead set, not taken as current).
    const auto release = [value] {
        if constexpr (KindOf<Handle>() == DeadBuffer) {
            if (value != 0 && release_bumps.load(std::memory_order_relaxed)) {
                if (const auto fn = g_release.load(std::memory_order_acquire)) fn(value);
            }
        }
    };
    const bool kept_sets = enabled.load(std::memory_order_relaxed);
    const bool tracked = track.load(std::memory_order_relaxed);
    if ((!kept_sets && !tracked) || value == 0) {
        release();
        return;
    }
    if constexpr (KindOf<Handle>() != DeadOther) {
        if (tracked) {
            DeadInfo destroy{};
            if (const auto fn = g_context.load(std::memory_order_acquire)) fn(destroy, false);
            destroy.site = t_site;
            destroy.serial = destroy_serial.fetch_add(1, std::memory_order_relaxed) + 1;
            std::unique_lock lock{dead_mutex};
            auto& set = dead[KindOf<Handle>()];
            if (set.size() >= (1u << 20)) { // bounded: the oldest are forgotten at once
                set.clear();
                for (auto& slot : dead_slots[KindOf<Handle>()]) slot.store(0, std::memory_order_release);
            }
            auto& side = retiring[KindOf<Handle>()];
            DeadInfo info{};
            if (const auto it = side.find(value); it != side.end()) {
                info = it->second;
                side.erase(it);
            }
            info.serial = destroy.serial;
            info.site = destroy.site;
            info.job = destroy.job;
            info.taken = destroy.taken;
            info.thread = destroy.thread;
            info.owner = destroy.owner;
            if (set.insert_or_assign(value, info).second) {
                DeadSlot(value, KindOf<Handle>()).fetch_add(1, std::memory_order_release);
            }
        }
    }
    release();
    if constexpr (KindOf<Handle>() == DeadImage) {
        return; // free25d: no set is written with an image (its views are noted themselves)
    }
    if (!kept_sets) {
        return;
    }
    std::scoped_lock lock{mutex};
    handles.push_back(value);
    pending.store(true, std::memory_order_release);
}

/// free13: a handle made (its value may be one destroyed before).
template <class Handle>
void Born(Handle handle) {
    static_assert(KindOf<Handle>() != DeadOther, "free13: buffers, image views and (free25d) images only");
    if (!track.load(std::memory_order_relaxed)) {
        return;
    }
    const auto value = reinterpret_cast<std::uint64_t>(handle);
    {
        std::shared_lock lock{dead_mutex};
        if (!dead[KindOf<Handle>()].contains(value) && !retiring[KindOf<Handle>()].contains(value)) return;
    }
    std::unique_lock lock{dead_mutex};
    if (dead[KindOf<Handle>()].erase(value) != 0) {
        DeadSlot(value, KindOf<Handle>()).fetch_sub(1, std::memory_order_release);
    }
    retiring[KindOf<Handle>()].erase(value); // free14: a side entry of an earlier object
}

/// free13: whether a buffer (kind 0) or image view (kind 1) was destroyed and not made again (as
/// far as the sites tell).
inline bool IsDead(std::uint64_t value, int kind) {
    if (!MayBeDead(value, kind)) {
        return false;
    }
    std::shared_lock lock{dead_mutex};
    return dead[kind].contains(value);
}

/// free14: IsDead, with what is known of it.
inline bool DeadWith(std::uint64_t value, int kind, DeadInfo& out) {
    if (!MayBeDead(value, kind)) {
        return false;
    }
    std::shared_lock lock{dead_mutex};
    const auto it = dead[kind].find(value);
    if (it == dead[kind].end()) return false;
    out = it->second;
    return true;
}

/// FEAT-SGT-079 (free25d): what is known of a handle now: 0 nothing (live, or not tracked), 1 given up and not
/// destroyed yet (a side entry: the rule that took it out), 2 destroyed and not made again.
inline int StateOf(std::uint64_t value, int kind, DeadInfo& out) {
    if (value == 0 || kind < 0 || !track.load(std::memory_order_relaxed)) {
        return 0;
    }
    std::shared_lock lock{dead_mutex};
    if (const auto it = dead[kind].find(value); it != dead[kind].end()) {
        out = it->second;
        return 2;
    }
    if (const auto it = retiring[kind].find(value); it != retiring[kind].end()) {
        out = it->second;
        return 1;
    }
    return 0;
}

/// The recorder: the handles noted since the last call. False when there are none.
inline bool Take(std::vector<std::uint64_t>& out) {
    if (!pending.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }
    out.clear();
    std::scoped_lock lock{mutex};
    out.swap(handles);
    return true;
}
} // namespace Native::DeadHandles
