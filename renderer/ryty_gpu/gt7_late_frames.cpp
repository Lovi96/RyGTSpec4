// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// PERF-SGT-501: see gt7_late_frames.h. All addresses are those of update 1.71 (ryty_vr_places.h has 1.73's). The
// headset has hooks of its own at the same places (ryty_vr.cpp); only one of the two is ever installed.

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <span>

#include <windows.h>

#include "common/game_title.h"
#include "common/logging/log.h"
#include "ryty_gpu/gt7_late_frames.h"
#include "ryty_gpu/gt7_race_rate.h"
#include "ryty_gpu/native/entry_hook.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_vr_places.h"

namespace Vulkan::Gt7LateFrames {
namespace {

using Clock = std::chrono::steady_clock;
using RytyVr::Places::At;

constexpr int kLongestWait = 30; ///< s, for the card to finish a frame

enum class Mode { Off, On, Turns };

Mode Wanted() {
    static const Mode mode = [] {
        const char* const env = std::getenv("SHADGT_RACE_AHEAD");
        return !env || !*env ? Mode::On : env[0] == '0' ? Mode::Off : env[0] == '2' ? Mode::Turns : Mode::On;
    }();
    return mode;
}

double Between(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

/// SHADGT_RACE_AHEAD=2: both ways take turns in a race, so that one run measures both. The submit thread's.
class TurnsLog {
public:
    /// The next frame is taken. Whether it is one of those handed over early.
    bool Next(bool race) {
        const auto now = Clock::now();
        if (!race) {
            place = 0;
            return false;
        }
        const bool early = (place / kFrames) % 2 == 0;
        // The frame before took until now. The first ones of a turn still have the other way's.
        if (place != 0) {
            const u64 last = place - 1;
            if (last % kFrames >= kSettle) {
                Arm& arm = arms[(last / kFrames) % 2];
                const double ms = Between(taken, now);
                ++arm.frames;
                arm.ms += ms;
                arm.change += std::abs(ms - before);
            }
            before = Between(taken, now);
        } else {
            told = now;
        }
        taken = now;
        ++place;
        if (now - told >= std::chrono::seconds{10} && arms[0].frames && arms[1].frames) {
            const auto mean = [](const Arm& arm) { return arm.ms / static_cast<double>(arm.frames); };
            LOG_WARNING(Render_Vulkan,
                        "PERF-SGT-501 in 10 s: ms a frame (frames): handed over early {:.3f} ({}), when the card is done "
                        "{:.3f} ({}); of the early ones the builder waited {:.2f} ms a frame for the card; from one frame to "
                        "the next {:.2f} and {:.2f} ms",
                        mean(arms[0]), arms[0].frames, mean(arms[1]), arms[1].frames,
                        static_cast<double>(builder_waits.exchange(0, std::memory_order_relaxed)) / 1e6 /
                            (static_cast<double>(arms[0].frames) * kFrames / (kFrames - kSettle)),
                        arms[0].change / static_cast<double>(arms[0].frames), arms[1].change / static_cast<double>(arms[1].frames));
            arms = {};
            told = now;
        }
        return early;
    }
    std::atomic<u64> builder_waits{}; ///< ns

private:
    static constexpr u64 kFrames = 128, kSettle = 16;
    struct Arm {
        u64 frames{};
        double ms{}, change{}; ///< in all; and by how much each differs from the one before
    };
    std::array<Arm, 2> arms{};
    u64 place{};
    double before{};
    Clock::time_point taken{}, told{};
} g_turns;

struct State {
    bool ready{}; ///< set before the game runs
    u8* game{};   ///< where the eboot's address 0 is
    std::atomic<bool> ahead{}; ///< the frame submitted last may end early
    std::mutex mutex;
    std::condition_variable cv;
    Book book; ///< under `mutex`
    // The submit thread's.
    bool waiting{}; ///< a completion is held back
    u64 end{}, context{}, numbers[2]{};
    void* loop{};
    u64(PS4_SYSV_ABI* build)(void*, void*){};
} g;

template <typename... Args>
u64 CallGame(u64 address, Args... args) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(Args...)>(g.game + At(address))(args...);
}

/// Submit thread: what the game does when a frame is finished. `wait`: for the card; else only if it is done.
void Complete(bool wait) {
    if (!g.waiting) {
        return;
    }
    u64* frame = nullptr;
    {
        std::unique_lock lock{g.mutex};
        const auto done = [] { return g.book.IsDone(g.end); };
        if (!wait && !done()) {
            return;
        }
        // Not for good, but for longer than a driver or a start of the recorder has ever stood still: what is given back here the
        // card may still read. (A lost device ends the game by itself.)
        for (int passed = 5; !g.cv.wait_for(lock, std::chrono::seconds(5), done); passed += 5) {
            const bool on = passed >= kLongestWait;
            LOG_ERROR(Render_Vulkan, "PERF-SGT-501: the card has not finished a frame for {} s; {}", passed,
                      on ? "the game goes on" : "the game waits");
            if (on) {
                break;
            }
        }
        frame = g.book.TakeFrame(g.end);
    }
    g.waiting = false;
    if (frame) { // 0x1796c6d to 0x1796df8: who waits for this frame's end, then its memory
        std::atomic_ref<u64> head{frame[9]};
        u64 list = head.load();
        while (list >= 0x10000 && !head.compare_exchange_weak(list, u16(list + 1))) {
        }
        while (list >= 0x10000) {
            const u64* const node = reinterpret_cast<const u64*>(s64(list) >> 16);
            list = node[0];
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(node[1])(node[2]);
        }
        CallGame(0x1782690, frame + 4);
        CallGame(0x1782690, frame);
    }
    u8* const game = g.game;
    CallGame(0x3d57ef0, game + At(0x68471e8)); // 0x333c0f0, with the numbers of this frame
    std::memcpy(game + At(0x6847240), g.numbers, sizeof(g.numbers));
    CallGame(0x3d57fd0, game + At(0x68471f0));
    CallGame(0x3d57f10, game + At(0x68471e8));
    CallGame(0x3025db0, g.context); // 0x305436a to 0x30543a2
    CallGame(0x304d780, u64{3});
    CallGame(0x304cdb0, game + At(0x67f2870), game + At(0x304ced0));
    void* const object = *static_cast<void**>(g.loop);
    (*reinterpret_cast<u64(PS4_SYSV_ABI***)(void*)>(object))[0xa8 / 8](object);
    CallGame(0x30628d0);
    CallGame(0x3025e40);
    CallGame(0x3025f10);
    {
        std::scoped_lock lock{g.mutex};
        g.book.Complete();
    }
    g.cv.notify_all();
}

/// Interrupt thread, at a frame's end, before the submit thread hears of it.
void PS4_SYSV_ABI EndHook(u64* frame) {
    std::scoped_lock lock{g.mutex};
    g.book.Heard(frame);
}
/// Interrupt thread, after it: leave the frame's memory alone?
u64 PS4_SYSV_ABI KeepHook(u64*) {
    std::scoped_lock lock{g.mutex};
    return g.book.LastWasEarly() ? 1 : 0;
}
/// Submit thread: a frame was submitted, its end is awaited. First the card, for the one before it.
u64 PS4_SYSV_ABI WaitHook() {
    Complete(true);
    return CallGame(0x179bf00);
}
/// Submit thread: the numbers of the frames that are finished.
void PS4_SYSV_ABI NumbersHook() {
    bool early;
    {
        std::scoped_lock lock{g.mutex};
        early = g.book.LastWasEarly();
        g.end = g.book.LastEnd();
    }
    if (!early) {
        CallGame(0x333c0f0);
        return;
    }
    std::memcpy(g.numbers, g.game + At(0x6847230), sizeof(g.numbers));
    g.waiting = true;
}
/// Submit thread: the rest of a frame's completion. Not 0: later.
u64 PS4_SYSV_ABI ContextHook(u64 context, void* loop) {
    if (!g.waiting) {
        return 0;
    }
    g.context = context;
    g.loop = loop;
    std::scoped_lock lock{g.mutex};
    g.book.Hold();
    return 1;
}
/// Submit thread: takes the next built frame. Until there is one it makes up for what it held back.
u64 PS4_SYSV_ABI TakeHook(u8* queue, void* out) {
    const auto filled = [&] { // a frame is there, or the queue is closed
        return static_cast<volatile u8*>(queue)[0x19] != 0 || static_cast<volatile u8*>(queue)[0x1b] != 0;
    };
    while (g.waiting && !filled()) {
        Complete(false);
        if (g.waiting) {
            std::unique_lock lock{g.mutex};
            g.cv.wait_for(lock, std::chrono::microseconds(200), [] { return g.book.IsDone(g.end); });
        }
    }
    if (static_cast<volatile u8*>(queue)[0x1b] != 0) {
        Complete(true);
    }
    {
        std::scoped_lock lock{g.mutex};
        g.book.BeforeTake();
    }
    const u64 result = CallGame(0x304f400, queue, out);
    // In the pause menu and off the track the refreshes are the game's own 60: there it stays as the game does it. The rate
    // stays up for 30 more updates once a race is left; the race's code is gone sooner, and its memory with it.
    const bool race = Gt7RaceRate::Refreshes() > 60 && RytyVr::SceneRuns();
    const bool ahead = Wanted() == Mode::Turns ? g_turns.Next(race) : race;
    g.ahead.store(ahead, std::memory_order_relaxed);
    std::scoped_lock lock{g.mutex};
    g.book.Submits(ahead);
    return result;
}
/// Render thread: begins to build a frame, not before the card is done with the one whose memory it takes.
u64 PS4_SYSV_ABI BuildHook(void* loop, void* entry) {
    {
        std::unique_lock lock{g.mutex};
        if (!g.book.BuilderMayGoOn()) {
            const auto from = Clock::now();
            g.cv.wait_for(lock, std::chrono::seconds(kLongestWait + 1), [] { return g.book.BuilderMayGoOn(); });
            if (Wanted() == Mode::Turns) {
                g_turns.builder_waits.fetch_add(
                    static_cast<u64>(std::chrono::nanoseconds(Clock::now() - from).count()), std::memory_order_relaxed);
            }
        }
    }
    return g.build(loop, entry);
}

/// Whether the game has the code this file knows at `address` of 1.71: `bytes` there, or in 1.73 what the table has.
bool Matches(const u8* game, u64 address, std::span<const u8> bytes) {
    const std::span<const u8> expected = RytyVr::Places::Bytes(address, bytes);
    return !expected.empty() && std::memcmp(game + At(address), expected.data(), expected.size()) == 0;
}

} // namespace

void Install(u8* exe_base) {
    if (!Common::IsGt7() || Wanted() == Mode::Off || !Gt7RaceRate::Installed() || RytyVr::Requested() ||
        RytyVr::Places::Running() == RytyVr::Places::Update::None) {
        return;
    }
    u8* const game = exe_base + Native::kEbootToExe;
    static constexpr std::array<u8, 7> end{0x4c, 0x8b, 0x25, 0x99, 0xe9, 0xb4, 0x04};
    static constexpr std::array<u8, 11> release{0x49, 0x8b, 0x44, 0x24, 0x48, 0x48, 0x3d, 0x00, 0x00, 0x01, 0x00};
    static constexpr std::array<u8, 10> after{0x41, 0xbe, 0x01, 0x00, 0x00, 0x00, 0x4c, 0x8d, 0x65, 0xac};
    static constexpr std::array<u8, 5> take{0xe8, 0x3f, 0xb1, 0xff, 0xff};
    static constexpr std::array<u8, 10> waits{0xe8, 0xca, 0x7b, 0x74, 0xfe, 0xe8, 0xb5, 0x7d, 0x2e, 0x00};
    static constexpr std::array<u8, 10> context{0xe8, 0x41, 0x1a, 0xfd, 0xff, 0xbf, 0x03, 0x00, 0x00, 0x00};
    static constexpr std::array<u8, 9> next{0xe8, 0x69, 0x1b, 0xfd, 0xff, 0x48, 0x8b, 0x3b, 0x48};
    static constexpr std::array<u8, 13> build{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    if (!Matches(game, 0x1796c20, end) || !Matches(game, 0x1796c6d, release) || !Matches(game, 0x1796dfd, after) ||
        !Matches(game, 0x30542bc, take) || !Matches(game, 0x3054331, waits) || !Matches(game, 0x305436a, context) ||
        !Matches(game, 0x30543a2, next) || !Matches(game, 0x304f4a0, build)) {
        std::fprintf(stderr, "[patch] PERF-SGT-501: GT7's submit loop is not the one known, SHADGT_RACE_AHEAD not applied\n");
        return;
    }
    static Native::NearCode code{exe_base};
    u8* const cave = code.Alloc(256);
    if (!cave) {
        std::fprintf(stderr, "[patch] PERF-SGT-501: no memory near the game's code, SHADGT_RACE_AHEAD not applied\n");
        return;
    }
    g.game = game;
    g.build = reinterpret_cast<decltype(g.build)>(
        Native::HookEntry(code, exe_base, At(0x304f4a0), RytyVr::Places::Bytes(0x304f4a0, build),
                          reinterpret_cast<void*>(&BuildHook), "PERF-SGT-501 GT7 frame build"));
    if (!g.build) {
        return;
    }
    u8* at = cave;
    const auto put = [&](std::initializer_list<int> bytes) { for (int b : bytes) *at++ = u8(b); };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    const auto host = [&](auto* function) { // mov rax, function
        const u64 address = reinterpret_cast<u64>(function);
        put({0x48, 0xb8});
        std::memcpy(at, &address, 8);
        at += 8;
    };
    u8* const do_end = at;
    put({0x4c, 0x8b, 0x25}), rel(game + At(0x62e55c0));                       // mov r12, [the frame in flight]
    put({0x4c, 0x89, 0xe7}), host(&EndHook);                                  // mov rdi, r12
    put({0xff, 0xd0, 0xe9}), rel(game + At(0x1796c27));                       // call rax; jmp
    u8* const do_release = at;
    put({0x4c, 0x89, 0xe7}), host(&KeepHook);
    put({0xff, 0xd0, 0x84, 0xc0, 0x0f, 0x85}), rel(game + At(0x1796dfd));     // call rax; test al, al; jne
    put({0x49, 0x8b, 0x44, 0x24, 0x48, 0xe9}), rel(game + At(0x1796c72));     // mov rax, [r12+0x48]; jmp
    u8* const do_context = at;
    put({0x48, 0x89, 0xde, 0x57, 0x48, 0x83, 0xec, 0x08}), host(&ContextHook); // mov rsi, rbx; push rdi; sub rsp, 8
    put({0xff, 0xd0, 0x48, 0x83, 0xc4, 0x08, 0x5f});                          // call rax; add rsp, 8; pop rdi
    put({0x84, 0xc0, 0x0f, 0x85}), rel(game + At(0x30543a7));                 // test al, al; jne
    put({0xe8}), rel(game + At(0x3025db0)), put({0xe9}), rel(game + At(0x305436f));
    u8* const do_take = at;
    host(&TakeHook), put({0xff, 0xe0});                                       // jmp rax
    u8* const do_wait = at;
    host(&WaitHook), put({0xff, 0xe0});
    u8* const do_numbers = at;
    host(&NumbersHook), put({0xff, 0xe0});
    FlushInstructionCache(GetCurrentProcess(), cave, 256);
    bool patched = true;
    const auto patch = [&](u64 where, size_t size, u8 op, const u8* to) { // op: 0xe8 call, 0xe9 jmp
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) {
            patched = false;
            return;
        }
        const s32 d = s32(to - (p + 5));
        p[0] = op;
        std::memcpy(p + 1, &d, 4);
        std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    patch(0x1796c20, 7, 0xe9, do_end);
    patch(0x1796c6d, 5, 0xe9, do_release);
    patch(0x30542bc, 5, 0xe8, do_take);
    patch(0x3054331, 5, 0xe8, do_wait);
    patch(0x3054336, 5, 0xe8, do_numbers);
    patch(0x305436a, 5, 0xe9, do_context);
    g.ready = patched; // without it no end is early, and each hook does what the game did
    std::fprintf(stderr, patched ? "[patch] PERF-SGT-501 applied: in races above 60 pictures a second the next one is handed "
                                   "over while the card draws%s\n"
                                 : "[patch] PERF-SGT-501: the game's code cannot be changed%s\n",
                 patched && Wanted() == Mode::Turns ? ", by turns of 128" : "");
}

bool EndsAtDecode() {
    return g.ready ? g.ahead.load(std::memory_order_relaxed) : RytyVr::EndsAtDecode();
}

bool TakeEarlyEnd() {
    if (!g.ready) {
        return RytyVr::TakeEarlyFrameEnd();
    }
    std::scoped_lock lock{g.mutex};
    return g.book.TakeEarly();
}

void EndRecorded(Rasterizer& rasterizer) {
    if (!g.ready) {
        RytyVr::FrameEndRecorded(rasterizer);
    }
}

Clock::time_point EvenRefresh(Clock::time_point due) {
    static EvenPace pace;
    static Clock::time_point last{};
    if (g.ready && g.ahead.load(std::memory_order_relaxed)) {
        due = std::max(due, last + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(pace.Least())));
    }
    pace.Began(Between(last, due));
    last = due;
    return due;
}

void EndOnGpu() {
    if (!g.ready) {
        RytyVr::FrameEndOnGpu();
        return;
    }
    {
        std::scoped_lock lock{g.mutex};
        g.book.CardDone();
    }
    g.cv.notify_all();
}

} // namespace Vulkan::Gt7LateFrames
