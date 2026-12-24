// SPDX-FileCopyrightText: Copyright 2026 shadGT Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace Common {

/// PERF-SGT-482: a switch read at its first use and constant from then on, for code that runs for
/// every draw. A function's `static const bool on = [] {...}();` costs six memory reads each time
/// (its guard, the module's thread-local index, the thread block, the module's slot, the thread's
/// epoch, the value); this is one read. Use it as
///     static constinit Common::ReadOnce<bool> on_once;
///     return on_once([] { ... });
/// The reader has no lock: threads that ask at the same moment for the first time each read, and must
/// all get the same value (an environment variable, a setting). A line it logs may then come twice.
template <typename T>
    requires(std::is_trivially_copyable_v<T> && sizeof(T) <= 4 && !std::is_floating_point_v<T>)
class ReadOnce {
public:
    constexpr ReadOnce() noexcept = default;
    ReadOnce(const ReadOnce&) = delete;
    ReadOnce& operator=(const ReadOnce&) = delete;

    template <typename Read>
    T operator()(Read&& read) {
        const Word now = word.load(std::memory_order_relaxed);
        if (now != 0) [[likely]] {
            return Value(now);
        }
        return First(std::forward<Read>(read));
    }

private:
    using Word = std::conditional_t<sizeof(T) == 1, std::uint16_t, std::uint64_t>;
    using Bits = std::conditional_t<sizeof(T) == 1, std::uint8_t,
                                    std::conditional_t<sizeof(T) == 2, std::uint16_t, std::uint32_t>>;

    static T Value(Word now) {
        return static_cast<T>(static_cast<Bits>(now - 1));
    }

    template <typename Read>
#ifdef _MSC_VER
    __declspec(noinline)
#else
    __attribute__((noinline, cold))
#endif
    T First(Read&& read) {
        const T value = static_cast<T>(read());
        word.store(static_cast<Word>(static_cast<Word>(static_cast<Bits>(value)) + 1),
                   std::memory_order_relaxed);
        return value;
    }

    std::atomic<Word> word{0}; ///< 0: not read yet; else the value + 1
};

/// PERF-SGT-482: an object made once under the language's own lock and never replaced, then reached
/// with one read. `make` returns a reference to it (a function's static, or one that is never freed).
template <typename T>
class MadeOnce {
public:
    constexpr MadeOnce() noexcept = default;
    MadeOnce(const MadeOnce&) = delete;
    MadeOnce& operator=(const MadeOnce&) = delete;

    template <typename Make>
    T& operator()(Make&& make) {
        if (T* made = at.load(std::memory_order_acquire)) [[likely]] {
            return *made;
        }
        T& made = make();
        at.store(&made, std::memory_order_release);
        return made;
    }

private:
    std::atomic<T*> at{nullptr};
};

} // namespace Common
