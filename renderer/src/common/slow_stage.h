// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <cstdlib>

namespace Common {

/// DIAG-GT7-322, measurement only: slows one stage down to see how much the frame depends on it.
/// SHADGT_SLOW_RECORDER, _COMMANDS, _BINDER: percent of the stage's own working time added;
/// SHADGT_SLOW_DECODER: ns added per job handed over; SHADGT_SLOW_SUBMIT: us added per game frame.
inline unsigned SlowSetting(const char* name) {
    const char* const env = std::getenv(name);
    return env ? unsigned(std::strtoul(env, nullptr, 10)) : 0u;
}

inline void SpinFor(std::chrono::nanoseconds time) {
    const auto until = std::chrono::steady_clock::now() + time;
    while (std::chrono::steady_clock::now() < until) {
    }
}

/// Adds `percent` of the time since Begin(). Costs nothing but a test when off.
class SlowStage {
public:
    explicit SlowStage(unsigned percent_) : percent{percent_} {}
    void Begin() {
        if (percent) [[unlikely]] {
            begin = std::chrono::steady_clock::now();
        }
    }
    void End() {
        if (percent) [[unlikely]] {
            // Single jobs are shorter than the clock's step: saved up until it is worth a wait.
            owed += (std::chrono::steady_clock::now() - begin) * percent / 100;
            if (owed >= std::chrono::microseconds{2}) {
                SpinFor(owed);
                owed = {};
            }
        }
    }

private:
    unsigned percent;
    std::chrono::steady_clock::time_point begin{};
    std::chrono::nanoseconds owed{};
};

} // namespace Common
