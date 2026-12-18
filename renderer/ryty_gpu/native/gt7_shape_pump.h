#pragma once
#include <cstdint>

namespace Native {
// PERF-GT7-260: GT7 streams a course's geometry through four loaders. Its course update runs
// their pump once a frame, and a loader takes one chunk (256 KiB at most) a pump: four reads a
// frame, 240 a second at 60 frames a second, whatever the disk and the CPU can do. A race's
// session waits for the geometry around the car before it shows the scene ("render ready"):
// about 270 MiB at the Nurburgring, 5 to 6 s at 60 frames a second and 10 s at 30. While that
// wait lasts the pump is run again within the same update, as often as loaders come free and for
// at most a budget of milliseconds a frame. The game's time and frame rate are left alone.

inline constexpr std::uint32_t DefaultShapePumpBudgetMs = 8;
inline constexpr std::uint32_t MaxShapePumpBudgetMs = 12;

// SHADGT_GT7_SHAPE_PUMP_MS: 0 = off, 1 to 12 = the budget; unset or anything else = the default.
constexpr std::uint32_t ShapePumpBudgetMs(const char* env) {
    if (!env || !*env) return DefaultShapePumpBudgetMs;
    std::uint32_t value = 0;
    for (const char* c = env; *c; ++c) {
        if (*c < '0' || *c > '9') return DefaultShapePumpBudgetMs;
        value = value * 10 + static_cast<std::uint32_t>(*c - '0');
        if (value > MaxShapePumpBudgetMs) return DefaultShapePumpBudgetMs;
    }
    return value;
}

// The session's wait as the race module's hook read it: trusted while the module ran within the
// last half second, and for 30 s of one wait at most (a load that never ends keeps the game's
// own pace).
inline constexpr std::uint64_t RenderWaitFreshMs = 500;
inline constexpr std::uint64_t RenderWaitLimitMs = 30000;
constexpr bool RenderWaitNow(bool waiting, std::uint64_t module_age_ms, std::uint64_t waited_ms) {
    return waiting && module_age_ms < RenderWaitFreshMs && waited_ms < RenderWaitLimitMs;
}

// Whether the update runs the pump once more: a loader is active (`active_loaders`: their four
// flag bytes, any bit set), something is left to do (`pending` requests not started yet, or a
// read `in_flight` that the pump still has to finish) and the frame's budget is not spent. The
// work's own state does not tell: it stays "settled" from the last load while new requests wait,
// and a pump that trusted it ran 7 times instead of 900 in such a session (5.2 s instead of 1.5).
constexpr bool ShapePumpAgain(std::uint32_t active_loaders, std::uint32_t pending, bool in_flight,
                              std::uint64_t elapsed_us, std::uint32_t budget_ms) {
    return active_loaders != 0 && (pending != 0 || in_flight) &&
           elapsed_us < std::uint64_t{budget_ms} * 1000;
}
} // namespace Native
