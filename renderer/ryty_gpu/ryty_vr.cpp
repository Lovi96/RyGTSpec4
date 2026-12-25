// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-300, see ryty_vr.h.

#include "ryty_gpu/ryty_vr_ab.h"
#include "ryty_gpu/ryty_vr_probe.h"
#include "ryty_gpu/ryty_vr_places.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/gt7_race_rate.h"
#include "ryty_vr_programs.h"

#ifdef RYGT_OPENXR

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <windows.h>

#include <vk_mem_alloc.h>

#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "common/elf_info.h"
#include "common/slow_stage.h"
#include "common/thread.h"
#include "ryty_gpu/native/entry_hook.h"
#include "ryty_gpu/native/card_trail.h"
#include "ryty_gpu/ryty_vr_cards.h"
#include "ryty_gpu/ryty_vr_focus.h"
#include "ryty_gpu/ryty_vr_in_place.h"
#include "ryty_gpu/ryty_vr_hud_log.h"
#include "ryty_gpu/ryty_vr_hud_steady.h"
#include "ryty_gpu/ryty_vr_pace.h"
#include "ryty_gpu/ryty_vr_times.h"
#include "ryty_gpu/ryty_sophy.h"
#include "core/memory.h"
#include "video_core/renderer_vulkan/card_writes.h"
#include "video_core/renderer_vulkan/shader_work.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/host_shaders/vr_aa_comp.h"
#include "video_core/host_shaders/vr_focus_aa_comp.h"
#include "video_core/host_shaders/vr_focus_comp.h"
#include "video_core/host_shaders/vr_panel_comp.h"

namespace Vulkan {
// ryty_game_patch.cpp
bool RytyGt7RaceOnTrack(); // a race, from its countdown to its finish, its pause menu included
u64 RytyGt7RaceFrames(); // the race module's frames so far
void RytyGt7SetPlayerCar(s32 code); // DIAG-GT7-811
}

#ifdef RYGT_VR_DEV
/// DIAG-GT7-454: the far shadow maps made last, for the word `farmap`.
static std::mutex g_far_mutex;
static std::vector<std::pair<u64, u32>> g_far_maps; // read by the scene, newest use last
void RytyVrNoteFarMap(u64 image, u32 side) {
    std::scoped_lock lock{g_far_mutex};
    if (!g_far_maps.empty() && g_far_maps.back().first == image) return;
    std::erase_if(g_far_maps, [&](const auto& one) { return one.first == image; });
    g_far_maps.emplace_back(image, side);
    if (g_far_maps.size() > 2) g_far_maps.erase(g_far_maps.begin());
}
#endif

namespace Vulkan::RytyVr {

void UseOneCpuHalf(bool one); // PERF-GT7-307
std::optional<FocusShown> AimSharpView();
u32 EyePixels();
void SetEffectsPicture(int steps); // GFX-GT7-795, below
namespace {

template <typename... Args>
void Log(const char* format, Args... args) {
    char line[512];
    if constexpr (sizeof...(args) == 0) {
        std::snprintf(line, sizeof(line), "%s", format);
    } else {
        std::snprintf(line, sizeof(line), format, args...);
    }
    std::fprintf(stderr, "[vr] %s\n", line);
    std::fflush(stderr);
}

#ifdef RYGT_VR_DEV
/// Development builds: SHADGT_VR_TEST names a file, read four times a second, that holds words:
/// "keep" never turns stereo off, "off" turns it off, "shots" writes the headset's pictures beside it.
float Jitter();
std::atomic<u64> g_run_steps{0}; ///< steps since the race's clock runs
bool Dev(const char* word) {
    static const char* const path = std::getenv("SHADGT_VR_TEST");
    if (!path) {
        return false;
    }
    static std::mutex mutex;
    static std::string words;
    static std::chrono::steady_clock::time_point read{};
    std::scoped_lock lock{mutex};
    if (const auto now = std::chrono::steady_clock::now();
        now - read > std::chrono::milliseconds(250)) {
        read = now;
        words.clear();
        if (std::FILE* file = std::fopen(path, "rb")) {
            char text[1024]{};
            words.assign(text, std::fread(text, 1, sizeof(text) - 1, file));
            std::fclose(file);
        }
    }
    return words.find(word) != std::string::npos;
}
#else
constexpr bool Dev(const char*) {
    return false;
}
#endif

using Places::At; // FEAT-GT7-820: an address of 1.71 -> of the update that runs
/// For what is no address: offsets in the game's objects and bytes of ours that differ in 1.73.
bool Is173() {
    return Places::Running() == Places::Update::V173;
}

// GT7 1.71 (CUSA24769), addresses in its eboot.
constexpr u64 kPoseGetter = 0x3456bf0;
constexpr u64 kSwitch = 0x30550c0;
// Variables read in every frame: the running update's own addresses once MovePlaces was called.
u64 kEyeFov = 0x640c1b0;      // left eye, then right: left, right, up, down tangents
u64 kFovHeight = 0x640c1d0;   // (up - down) / 2
u64 kEyePictures = 0x62df3e0; // three descriptors of 0x40 bytes, used in turn
u64 kManager = 0x6da01e8;     // -> object, +0xc8 -> the frame manager
u64 kVrOn = 0x62df608, kVrFlat = 0x62df609, kNoHeadset = 0x62df60a;
void MovePlaces() {
    for (u64* const place : {&kEyeFov, &kFovHeight, &kEyePictures, &kManager, &kVrOn, &kVrFlat, &kNoHeadset}) {
        *place = At(*place);
    }
}
// In the frame manager: the requests its loop takes, and the state that guards them.
constexpr u64 kState = 0x160, kDisplayRequest = 0x164, kNoHeadsetRequest = 0x174;

/// What the game's pose getter answers.
struct GamePose {
    float position[4];
    float rotation[4];
};
struct GamePoses {
    GamePose device, left, right, head;
    u64 reprojection[2];
    u8 position_tracked;
    u8 tracked;
};
static_assert(offsetof(GamePoses, left) == 0x20 && offsetof(GamePoses, head) == 0x60 &&
              offsetof(GamePoses, position_tracked) == 0x90);

struct Views {
    std::array<XrPosef, 2> eye{};
    std::array<XrFovf, 2> fov{};
    XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    XrVector3f gaze{0, 0, -1}; ///< where the eyes look, seen from the head
    bool gaze_valid = false;
    bool valid = false;
    XrTime time = 0; ///< what the head was located for
    XrTime newest_time = 0; ///< what the newest place of the head was for when the game took one (PERF-GT7-875)
    u64 steps = 0;   ///< the race's steps when the game took it
#ifdef RYGT_VR_DEV
    u64 picture = 0; ///< DIAG-GT7-873: its number in the log of the display's panels
#endif
};
std::atomic<u64> g_steps_taken{}; // the race's, so far

/// GFX-GT7-368 (SHADGT_VR_EVEN=0: off): the race's steps and the refresh a picture is shown at go together.
bool EvenMotion() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_EVEN");
        return !env || env[0] != '0';
    }();
    return on;
}

u8* g_game{};                  // the game's address 0, once its code was checked
std::atomic<bool> g_running{}; // the session shows frames
std::atomic<bool> g_recentre_asked{}; // FEAT-GT7-789

std::mutex g_views_mutex;
Views g_views;                     // the newest from the headset
std::atomic<float> g_frame_jitter_x{}, g_frame_jitter_y{}; // GFX-GT7-366: the frame now recorded, of the eye picture
std::array<Views, 3> g_drawn_with; // by eye picture: what the game was told for it

/// PERF-GT7-875 (SHADGT_VR_HEAD_AT_SHOW=0: off): the head at the refreshes a picture begun now can be shown at. The newest place
/// is for a fixed time after the headset's last refresh, but which refresh the picture gets is settled by its steps: the
/// head's age changed by whole refreshes from picture to picture (7 to 8 ms give or take), and near things trembled.
bool HeadAtShow() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_HEAD_AT_SHOW"); // 7.8 to 8.2 ms give or take without, 4.4 to 4.8 with it
        return !env || env[0] != '0';
    }();
    return on;
}
struct HeadsAhead {
    struct Place {
        XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
        std::array<XrPosef, 2> eye{};
        XrTime time = 0;
    };
    bool valid = false;
    s64 first = 0; ///< the refresh of places[0], one more for each after it
    s64 delay = 0; ///< refreshes from a picture's steps to showing it, when these were made
    std::array<Place, 6> places{};
};
HeadsAhead g_heads_ahead; // under g_views_mutex

/// Asks the game for its headset-less VR mode or for its normal one, the way its own switch
/// (0x30550c0) does; its frame loop takes the request at its next frame.
bool RequestStereo(bool on) {
    u8* const object = *reinterpret_cast<u8**>(g_game + kManager);
    u8* const manager = object ? *reinterpret_cast<u8**>(object + 0xc8) : nullptr;
    if (!manager) {
        return false;
    }
    const auto request = [&](u64 at) {
        return std::atomic_ref<s32>{*reinterpret_cast<s32*>(manager + at)};
    };
    const s32 display = request(kDisplayRequest).load();
    if ((display != -1 && display != 0) || request(0x16c).load() != -1 ||
        request(0x170).load() != -1) {
        return false; // another change of the display is asked for
    }
    std::atomic_ref<u8> state{manager[kState]};
    u8 idle = 0;
    if (!state.compare_exchange_strong(idle, u8{1})) {
        return false;
    }
    // A display request left at 0 is taken after this one and turns VR off again.
    request(kDisplayRequest).store(-1);
    request(kNoHeadsetRequest).store(on ? 1 : 0);
    state.store(2);
    Log("asked the game to turn stereo %s", on ? "on" : "off");
    return true;
}

// Frames whose end the game was told of before the GPU got there.
std::mutex g_ends_mutex;
std::condition_variable g_ends_cv;
u64 g_ends_early{};
std::atomic<u64> g_frames_begun{};
u64 g_ends_done{};
u64 g_ends_recorded{}; // PERF-GT7-397
bool g_end_may_be_early{}; // one per frame the game builds in stereo

// PERF-GT7-316 (SHADGT_VR_LATE_COMPLETION=1): the end interrupt lets the game's submit thread go on, but in
// the game it also means "the GPU is finished": the interrupt thread frees the frame's two arenas, the submit
// thread then raises the completed-frame numbers, runs listeners and drops the frame's context (two more
// arenas). Freed 2 MB chunks go to whoever asks next, so labels of the frame the GPU still drew landed in new
// command lists. Here an early end only releases the submit thread. The rest, the frame's completion, runs on
// the submit thread once the GPU is done: while it waits for the next frame, else right after that one's
// submit. The frame after that is not begun before, so no more memory is in use than without this.
struct LateCompletion {
    bool ready{}; ///< set before the game runs
    u8* game{};
    // Under g_ends_mutex.
    u64 ends_seen{};                           ///< early ends the interrupt thread has met
    bool end_early{};                          ///< the newest end was early
    std::vector<std::pair<u64, u64*>> frames;  ///< early end, the game's render frame
    u64 held{}, completed{}, builder_needs{};  ///< counts of completions
    u64 builder_recorded{};                    ///< PERF-GT7-397: the early end to be recorded before it builds
    // The submit thread's.
    bool waiting{};
    u64 end{}, context{}, numbers[2]{};
    void* loop{};
    u64(PS4_SYSV_ABI* build)(void*, void*){};
};
LateCompletion g_late;

/// PERF-GT7-397. It was off from FIX-GT7-443 on, for surfaces out of place for one picture: the game wrote a frame while
/// the card was still at the one whose memory it takes over. AwaitBuild waits for that one's copies and compute lists
/// now (PERF-GT7-763, 764), and none was seen in 250 s of races (PERF-GT7-769). SHADGT_VR_BUILD_EARLY=0: off.
bool BuildsEarly() {
#ifdef RYGT_VR_DEV
    if (Dev("buildearly")) return true;
    if (Ab::g_on && Ab::g_what == 'b') return Ab::Side('b'); // DIAG-GT7-760
#endif
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_BUILD_EARLY");
        const char* const copied = std::getenv("SHADGT_GT7_FRAME_COPY"); // without the copy the card reads the game's memory
        return !(env && env[0] == '0') && !(copied && *copied && std::atoi(copied) < 2);
    }();
    return on;
}

template <typename... Args>
u64 CallGame(u64 address, Args... args) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(Args...)>(g_late.game + At(address))(args...);
}

/// Submit thread: what the game does when a frame is finished. `wait`: for the GPU; else only if it is done.
void CompleteLate(bool wait) {
    LateCompletion& l = g_late;
    if (!l.waiting) {
        return;
    }
    u64* frame = nullptr;
    {
        std::unique_lock lock{g_ends_mutex};
        const auto done = [&] { return g_ends_done >= l.end; };
        if (!wait && !done()) {
            return;
        }
        // Not for good: a lost device signals nothing any more.
        if (!g_ends_cv.wait_for(lock, std::chrono::seconds(5), done)) {
            Log("the GPU did not finish a frame in 5 s; the game goes on");
            CardTrail::Report("a frame took 5 s"); // DIAG-GT7-737
            const u32 read = CardWrites::TellLargest( // DIAG-GT7-460: before a reset clears them
                [](void* to, const void* from, size_t bytes) { return Core::RytyMemory::GuardedCopy(to, from, bytes); },
                [](const CardWrites::IndirectDraw& draw, const std::array<u32, 5>& words) {
                    Log("  frame %llu, vs %llx, arguments %llx: %u indices, %u instances, first %u %u %u",
                        static_cast<unsigned long long>(draw.frame), static_cast<unsigned long long>(draw.vertex_program),
                        static_cast<unsigned long long>(draw.arguments), words[0], words[1], words[2], words[3], words[4]);
                });
            Log("  the largest of %u draws the GPU was not done with, with the arguments it wrote as they are in video memory", read);
        }
        for (auto it = l.frames.begin(); it != l.frames.end(); ++it) {
            if (it->first == l.end) {
                frame = it->second;
                l.frames.erase(it);
                break;
            }
        }
    }
    l.waiting = false;
    if (frame) { // 0x1796c6d to 0x1796df8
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
    u8* const game = l.game;
    CallGame(0x3d57ef0, game + At(0x68471e8)); // 0x333c0f0, with the numbers of this frame
    std::memcpy(game + At(0x6847240), l.numbers, sizeof(l.numbers));
    CallGame(0x3d57fd0, game + At(0x68471f0));
    CallGame(0x3d57f10, game + At(0x68471e8));
    CallGame(0x3025db0, l.context); // 0x305436a to 0x30543a2
    CallGame(0x304d780, u64{3});
    CallGame(0x304cdb0, game + At(0x67f2870), game + At(0x304ced0));
    void* const object = *static_cast<void**>(l.loop);
    (*reinterpret_cast<u64(PS4_SYSV_ABI***)(void*)>(object))[0xa8 / 8](object);
    CallGame(0x30628d0);
    CallGame(0x3025e40);
    CallGame(0x3025f10);
    {
        std::scoped_lock lock{g_ends_mutex};
        ++l.completed;
    }
    g_ends_cv.notify_all();
}

/// Interrupt thread, at a frame's end, before the submit thread hears of it.
void PS4_SYSV_ABI LateEndHook(u64* frame) {
    std::scoped_lock lock{g_ends_mutex};
    LateCompletion& l = g_late;
    l.end_early = g_ends_early != l.ends_seen;
    l.ends_seen = g_ends_early;
    if (l.end_early) {
        l.frames.emplace_back(l.ends_seen, frame);
    }
}
/// Interrupt thread, after it: leave the frame's memory alone?
u64 PS4_SYSV_ABI LateKeepHook(u64* frame) {
    std::scoped_lock lock{g_ends_mutex};
    // The submit thread may have completed it by now; then it is not to be freed here either.
    return g_late.end_early ? 1 : 0;
}
/// Submit thread: a frame was submitted, its end is awaited. First the one before it.
u64 PS4_SYSV_ABI LateWaitHook() {
    RYVR_TIME('m');
    CompleteLate(true);
    RYVR_TIME('M');
    const u64 result = CallGame(0x179bf00);
    RYVR_TIME('n');
    return result;
}
/// Submit thread: the completed-frame numbers.
void PS4_SYSV_ABI LateNumbersHook() {
    bool early;
    {
        std::scoped_lock lock{g_ends_mutex};
        early = g_late.end_early;
        g_late.end = g_late.ends_seen;
    }
    if (!early) {
        CallGame(0x333c0f0);
        return;
    }
    std::memcpy(g_late.numbers, g_late.game + At(0x6847230), sizeof(g_late.numbers));
    g_late.waiting = true;
}
/// Submit thread: the rest of the completion. Not 0: later.
u64 PS4_SYSV_ABI LateContextHook(u64 context, void* loop) {
    if (!g_late.waiting) {
        return 0;
    }
    g_late.context = context;
    g_late.loop = loop;
    std::scoped_lock lock{g_ends_mutex};
    ++g_late.held;
    return 1;
}
/// Submit thread: takes the next built frame. Taking it lets the builder begin another.
u64 PS4_SYSV_ABI LatePopHook(u8* queue, void* out) {
    RYVR_TIME('x', u64(g_late.waiting));
    const auto filled = [&] { // a frame is there, or the queue is closed
        return static_cast<volatile u8*>(queue)[0x19] != 0 || static_cast<volatile u8*>(queue)[0x1b] != 0;
    };
    while (g_late.waiting && !filled()) {
        CompleteLate(false);
        if (g_late.waiting) {
            std::unique_lock lock{g_ends_mutex};
            g_ends_cv.wait_for(lock, std::chrono::microseconds(200), [] { return g_ends_done >= g_late.end; });
        }
    }
    if (static_cast<volatile u8*>(queue)[0x1b] != 0) {
        CompleteLate(true);
    }
    {
        std::scoped_lock lock{g_ends_mutex};
        g_late.builder_needs = g_late.held;
        g_late.builder_recorded = g_ends_early;
    }
    const u64 result = CallGame(0x304f400, queue, out);
    RYVR_TIME('X');
    return result;
}
std::atomic<bool> g_no_runs{}; ///< PERF-GT7-426
/// Submit thread, PERF-GT7-425: a built frame is at hand. The game submits it only `ticks` refreshes after `from`,
/// the refresh its build began with. A frame a little late thus waited for the next refresh with the recorder and
/// the card idle, up to 12 ms, several times a second in Tokyo. The game's update and its flips keep to the
/// refreshes by themselves, so in stereo it goes at once. SHADGT_VR_SUBMIT_AT_ONCE=0: as before.
u64 PS4_SYSV_ABI SubmitTickHook(int ticks, u64 from) {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_SUBMIT_AT_ONCE");
        return !(env && env[0] == '0');
    }();
    const bool at_once = on && EndsAtDecode() && !Dev("tickwait");
#ifdef RYGT_VR_DEV
    // The words "tickwait" and "noruns" (PERF-GT7-426): as before. Frames a second of each stretch, to compare within a run.
    const int words = Dev("tickwait") + 2 * Dev("noruns") + 4 * Dev("carmid") + 8 * (Dev("carfine") + 2 * Dev("carlow") + 4 * Dev("carmix"));
    g_no_runs.store(words & 2, std::memory_order_relaxed);
    static int was = 0;
    static u64 frames = 0, early = 0;
    static auto since = std::chrono::steady_clock::now();
    ++frames;
    early += *reinterpret_cast<volatile u64*>(g_late.game + At(0x6d8c830)) - from < u64(std::max(ticks, 0));
    if (words != was) {
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - since).count();
        static constexpr const char* names[]{"-", "tickwait", "noruns", "both", "carmid", "5", "6", "7", "carfine", "9", "10", "11", "12", "13", "14", "15", "carlow",
            "17", "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30", "31", "carmix"};
        Log("submit at once %s: %llu frames in %.2f s, %.1f a second; %llu came before their tick (of %d)",
            names[was], static_cast<unsigned long long>(frames), seconds, double(frames) / seconds,
            static_cast<unsigned long long>(early), ticks);
        was = words, frames = early = 0, since = now;
    }
#endif
    return at_once ? 0 : CallGame(0x3454b70, ticks, from);
}
/// Until the card and the recorder have what the next frame's build takes over.
void AwaitBuild() {
    std::unique_lock lock{g_ends_mutex};
    g_ends_cv.wait_for(lock, std::chrono::seconds(6),
                       [] {
                           // PERF-GT7-397: the card's last work on a frame no longer holds the one after the next
                           // up: its arenas stay until it is done, and what the recorder copied it has copied.
                           return g_late.completed >= g_late.builder_needs ||
                                  (BuildsEarly() && g_late.completed + 1 >= g_late.builder_needs &&
                                   g_ends_recorded >= g_late.builder_recorded);
                       });
}
/// Render thread: takes the update's newest state, to build a frame of it. FIX-GT7-435: the wait comes first. The
/// update may go on only when the build has begun (semaphore +0x330, signalled at 0x304f6e9). Waiting with the state
/// in hand held it up to a refresh, and once builds were shorter than its own turn it missed one refresh, thus one
/// step of the race, for each picture that took two. A state left in the queue it replaces by a newer one instead.
/// SHADGT_VR_WAIT_FIRST=0, or the word "waitafter": as before.
u64 PS4_SYSV_ABI LateStateHook(u8* queue, void* out) {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_WAIT_FIRST");
        return !(env && env[0] == '0');
    }();
    if (on && !Dev("waitafter")) {
        AwaitBuild();
    }
    const u64 result = CallGame(0x304f400, queue, out);
#ifdef RYGT_VR_DEV
    HudLog::StateTaken(); // DIAG-GT7-877
#endif
    return result;
}
/// Render thread: begins to build a frame.
u64 PS4_SYSV_ABI LateBuildHook(void* loop, void* entry) {
    AwaitBuild(); // has waited already, unless LateStateHook is off
    RYVR_TIME('B');
    static const unsigned slow_us = Common::SlowSetting("SHADGT_SLOW_SUBMIT"); // DIAG-GT7-322
    if (slow_us) [[unlikely]] {
        Common::SpinFor(std::chrono::microseconds{slow_us});
    }
    return g_late.build(loop, entry);
}

/// The game begins to build a frame: not before the GPU is done with the frame whose memory it takes.
void WaitForEarlyEnds() {
    if (g_late.ready) { // LateBuildHook has waited
        g_frames_begun.fetch_add(1, std::memory_order_relaxed);
        std::scoped_lock lock{g_ends_mutex};
        g_end_may_be_early = true;
        return;
    }
    g_frames_begun.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock lock{g_ends_mutex};
    g_end_may_be_early = true;
    const u64 wanted = g_ends_early;
    // Never waits for good: a lost device signals nothing any more.
    g_ends_cv.wait_for(lock, std::chrono::milliseconds(500), [&] { return g_ends_done >= wanted; });
}

using PoseGetter = u64(PS4_SYSV_ABI*)(GamePoses*, s32, u64);
PoseGetter g_pose_getter{};

u64 PS4_SYSV_ABI PoseHook(GamePoses* out, s32 index, u64 time) {
    const u64 result = g_pose_getter(out, index, time);
    if (!g_game || g_game[kNoHeadset] != 1 || index < 0 || index > 2) {
        return result;
    }
    RYVR_TIME('h', index);
    WaitForEarlyEnds();
    RYVR_TIME('H', index); // a frame starts
    // Stereo left on while a race is torn down lost the GPU device (an invalid read, in the second
    // the race ended): off as soon as the race module stands still or the race is over. Not for the
    // pause menu: going off in the moment it opened lost the device too.
    static u64 race_frames = 0;
    static u32 still = 0;
    const u64 frames = RytyGt7RaceFrames();
    still = frames == race_frames ? still + 1 : 0;
    race_frames = frames;
    if (((still >= 3 && still % 3 == 0) || !RytyGt7RaceOnTrack()) && !Dev("keep")) {
        RequestStereo(false);
    }
    std::scoped_lock lock{g_views_mutex};
    g_drawn_with[index] = g_views;
    // The race steps on a thread of its own and each picture shows a later step than the one before, but the
    // count read here can still lack it (GFX-GT7-368; it fits the camera's way in 2499 of 2500 pictures).
    static u64 steps = 0;
    const u64 now = g_steps_taken.load(std::memory_order_relaxed);
    const u64 before = steps;
    steps = steps > now + 3 ? now : std::max(now, steps + 1);
    if (steps > before) SetEffectsPicture(static_cast<int>(std::min<u64>(steps - before, 6))); // GFX-GT7-795
    Views& views = g_drawn_with[index];
    views.steps = steps;
    views.newest_time = views.time;
    if (g_heads_ahead.valid && Ab::Side('5')) { // a refresh outside the table gets its nearest end: no jump back to the other way
        const s64 at = s64(steps) + g_heads_ahead.delay - g_heads_ahead.first;
        const HeadsAhead::Place& place = g_heads_ahead.places[size_t(std::clamp<s64>(at, 0, s64(g_heads_ahead.places.size()) - 1))];
        views.head = place.head, views.eye = place.eye, views.time = place.time;
    }
#ifdef RYGT_VR_DEV
    views.picture = HudLog::NotePicture();
    HudLog::CheckSteps(steps); // DIAG-GT7-877
#endif
    if (!views.valid || Dev("nopose")) {
        return result; // the game's own fixed pose
    }
    const auto put = [](GamePose& to, const XrPosef& from) {
        to = {{from.position.x, from.position.y, from.position.z, 1.0f},
              {from.orientation.x, from.orientation.y, from.orientation.z, from.orientation.w}};
    };
    put(out->device, views.head);
    put(out->head, views.head);
    put(out->left, views.eye[0]);
    put(out->right, views.eye[1]);
    out->position_tracked = 1;
    out->tracked = 1;
#ifdef RYGT_VR_DEV
    if (Dev("norot")) {
        for (GamePose* pose : {&out->device, &out->left, &out->right, &out->head}) {
            pose->rotation[0] = pose->rotation[1] = pose->rotation[2] = 0.0f, pose->rotation[3] = 1.0f;
        }
    }
    if (Dev("headswing")) { // the head turns 20 degrees to each side, in 2.4 seconds there and back
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const float half = 0.175f * float(std::sin(t * 2.6));
        for (GamePose* pose : {&out->device, &out->left, &out->right, &out->head}) {
            pose->rotation[0] = pose->rotation[2] = 0.0f, pose->rotation[1] = std::sin(half), pose->rotation[3] = std::cos(half);
        }
    }
    if (Dev("nofov")) {
        return 1;
    }
#endif
    // The frame loop set its fixed field of view just before this call and reads it after.
    float tangents[2][4];
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrFovf& fov = views.fov[eye];
        tangents[eye][0] = std::tan(fov.angleLeft);
        tangents[eye][1] = std::tan(fov.angleRight);
        tangents[eye][2] = std::tan(fov.angleUp);
        tangents[eye][3] = std::tan(fov.angleDown);
    }
    std::memcpy(g_game + kEyeFov, tangents, sizeof(tangents));
    const float height = (tangents[0][2] - tangents[0][3]) * 0.5f;
    std::memcpy(g_game + kFovHeight, &height, sizeof(height));
    return 1;
}

/// Whether the game has the code this file knows at `address` of 1.71: `bytes` there, or in 1.73 what the table has.
bool Matches(const u8* game, u64 address, std::span<const u8> bytes, const char* name) {
    const std::span<const u8> expected = Places::Bytes(address, bytes);
    if (!expected.empty() && std::memcmp(game + At(address), expected.data(), expected.size()) == 0) {
        return true;
    }
    if (Places::Running() == Places::Update::V173) {
        Log("%s (%#llx in 1.71) is not known in 1.73: what needs it is off", name, static_cast<unsigned long long>(address));
    } else {
        Log("%s at %#llx is not GT7 1.71's: VR is off", name, static_cast<unsigned long long>(address));
    }
    return false;
}

/// Native::HookEntry and CountEntry at an address of 1.71. The moved instructions are the running update's own.
void* Hook(Native::NearCode& code, u8* exe_base, u64 address, std::span<const u8> prologue, void* hook, const char* name) {
    const std::span<const u8> expected = Places::Bytes(address, prologue);
    if (expected.empty()) {
        Log("%s (%#llx in 1.71) is not known in 1.73: not hooked", name, static_cast<unsigned long long>(address));
        return nullptr;
    }
    return Native::HookEntry(code, exe_base, At(address), expected, hook, name);
}
std::atomic<u64>* Count(Native::NearCode& code, u8* exe_base, u64 address, std::span<const u8> prologue, const char* name) {
    const std::span<const u8> expected = Places::Bytes(address, prologue);
    return expected.empty() ? nullptr : Native::CountEntry(code, exe_base, At(address), expected, name);
}

/// SHADGT_VR_FOVEATION, on unless 0.
bool Foveation() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_FOVEATION");
        return !(env && env[0] == '0');
    }();
    return on;
}

XrVector3f Turn(const XrQuaternionf& q, const XrVector3f& v) {
    const XrVector3f t{2.0f * (q.y * v.z - q.z * v.y), 2.0f * (q.z * v.x - q.x * v.z),
                       2.0f * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + q.y * t.z - q.z * t.y, v.y + q.w * t.y + q.z * t.x - q.x * t.z,
            v.z + q.w * t.z + q.x * t.y - q.y * t.x};
}

XrQuaternionf Times(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
/// `part` is given as seen from `whole`: where it is.
XrPosef Placed(const XrPosef& whole, const XrPosef& part) {
    const XrVector3f at = Turn(whole.orientation, part.position);
    return {Times(whole.orientation, part.orientation), {whole.position.x + at.x, whole.position.y + at.y, whole.position.z + at.z}};
}
/// The other way round: `part` as seen from `whole`.
XrPosef SeenFrom(const XrPosef& whole, const XrPosef& part) {
    const XrQuaternionf back{-whole.orientation.x, -whole.orientation.y, -whole.orientation.z, whole.orientation.w};
    return {Times(back, part.orientation), Turn(back, {part.position.x - whole.position.x, part.position.y - whole.position.y, part.position.z - whole.position.z})};
}

// --- OpenXR ----------------------------------------------------------------------------------------

XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system = XR_NULL_SYSTEM_ID;
std::vector<std::string> g_instance_extensions, g_device_extensions; // the renderer keeps pointers
bool g_device_ok = false;
/// The headset takes a wide and a sharp picture for each eye in one layer. Laid over the wide one as a layer
/// of its own, the sharp picture makes Varjo's compositor black out everything around it.
bool g_four_views = false;
bool g_gaze_extension = false; // the runtime can tell where the eyes look

bool Ok(XrResult result, const char* what) {
    if (XR_SUCCEEDED(result)) {
        return true;
    }
    char text[XR_MAX_RESULT_STRING_SIZE] = "?";
    if (g_instance != XR_NULL_HANDLE) {
        xrResultToString(g_instance, result, text);
    }
    Log("%s: %s (%d)", what, text, static_cast<int>(result));
    return false;
}

template <typename Function>
Function Get(const char* name) {
    PFN_xrVoidFunction function{};
    xrGetInstanceProcAddr(g_instance, name, &function);
    return reinterpret_cast<Function>(function);
}

/// The space-separated names the runtime answers.
template <typename Function>
std::vector<std::string> ReadExtensions(const char* name) {
    const auto read = Get<Function>(name);
    u32 size = 0;
    if (!read || !Ok(read(g_instance, g_system, 0, &size, nullptr), name) || size == 0) {
        return {};
    }
    std::string text(size, '\0');
    if (!Ok(read(g_instance, g_system, size, &size, text.data()), name)) {
        return {};
    }
    text.resize(std::strlen(text.c_str()));
    std::vector<std::string> out;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find(' ', at), text.size());
        if (end > at) {
            out.push_back(text.substr(at, end - at));
        }
        at = end + 1;
    }
    return out;
}

bool CreateInstance() {
    static const bool created = [] {
        std::vector<const char*> extensions{XR_KHR_VULKAN_ENABLE_EXTENSION_NAME};
        u32 offered = 0;
        xrEnumerateInstanceExtensionProperties(nullptr, 0, &offered, nullptr);
        std::vector<XrExtensionProperties> offers(offered, {XR_TYPE_EXTENSION_PROPERTIES});
        xrEnumerateInstanceExtensionProperties(nullptr, offered, &offered, offers.data());
        if (const char* const list = std::getenv("SHADGT_VR_LIST_EXTENSIONS"); list && list[0] == '1') {
            for (const XrExtensionProperties& offer : offers) {
                Log("the runtime offers %s %u", offer.extensionName, offer.extensionVersion);
            }
        }
        const auto has = [&](std::string_view name) {
            return std::ranges::any_of(offers, [&](const XrExtensionProperties& offer) {
                return name == offer.extensionName;
            });
        };
        if (FocusWanted() && has(XR_VARJO_QUAD_VIEWS_EXTENSION_NAME)) {
            extensions.push_back(XR_VARJO_QUAD_VIEWS_EXTENSION_NAME);
            g_four_views = true;
        }
        if (Foveation() && has(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME)) {
            extensions.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
            g_gaze_extension = true;
        }
        XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
        std::strcpy(info.applicationInfo.applicationName, "Gran Turismo 7");
        std::strcpy(info.applicationInfo.engineName, "RyGT");
        info.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        info.enabledExtensionCount = static_cast<u32>(extensions.size());
        info.enabledExtensionNames = extensions.data();
        if (!Ok(xrCreateInstance(&info, &g_instance), "xrCreateInstance")) {
            g_instance = XR_NULL_HANDLE;
            return false;
        }
        XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
        xrGetInstanceProperties(g_instance, &properties);
        XrSystemGetInfo system{XR_TYPE_SYSTEM_GET_INFO};
        system.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        if (!Ok(xrGetSystem(g_instance, &system, &g_system), "no headset (xrGetSystem)")) {
            g_system = XR_NULL_SYSTEM_ID;
            return false;
        }
        XrSystemEyeGazeInteractionPropertiesEXT gaze{
            XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
        XrSystemProperties about{XR_TYPE_SYSTEM_PROPERTIES, g_gaze_extension ? &gaze : nullptr};
        xrGetSystemProperties(g_instance, g_system, &about);
        g_gaze_extension = g_gaze_extension && gaze.supportsEyeGazeInteraction;
        if (g_four_views) {
            u32 count = 0;
            xrEnumerateViewConfigurations(g_instance, g_system, 0, &count, nullptr);
            std::vector<XrViewConfigurationType> types(count);
            xrEnumerateViewConfigurations(g_instance, g_system, count, &count, types.data());
            g_four_views = std::ranges::find(types, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO) != types.end();
            Log(g_four_views ? "the headset takes four views" : "the headset takes two views only");
        }
        Log("headset \"%s\" through %s", about.systemName, properties.runtimeName);
        return true;
    }();
    return created;
}

// --- The pictures between the recorder and the headset's thread ------------------------------------

/// A copy of one frame's picture: two layers (the eyes) or one (the flat picture).
struct Picture {
    VkImage image{};
    VmaAllocation memory{};
    u32 width = 0, height = 0, layers = 0;
    vk::Format format{};
    bool swapped = false; ///< the bytes are blue, green, red
    Views views;
    u64 sequence = 0; ///< 0: holds nothing
    u64 tick = 0;     ///< the GPU finished it at this tick; 0: not submitted yet
    bool reading = false;
    VkImage sharp{}; ///< the sharp view's copy, if the frame has one ("shown" set)
    VmaAllocation sharp_memory{};
    VkImageView sharp_view{};
    FocusShown shown;
#ifdef RYGT_VR_DEV
    s32 code_bit = -1; ///< DIAG-GT7-451: which programs it was drawn without
#endif
    VkImageView smooth_to{};   ///< GFX-GT7-362: the picture as a storage image
    VkImage smooth_from{};     ///< the eyes' copy the smoothing reads
    VmaAllocation smooth_from_memory{};
    VkImageView smooth_from_view{};
};
/// GFX-GT7-362 (SHADGT_VR_AA): the eyes' edges smoothed on their way to the headset; GT7 runs no
/// anti-aliasing of its own in VR. 0 = off, 1 = on (the wide view and the sharp one).
bool SmoothEdges() {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_VR_AA");
        return env && env[0] == '1';
    }();
    return on;
}

/// GFX-GT7-365 (SHADGT_VR_SHARPEN=0.01..1): contrast-adaptive sharpening of both views, after the
/// smoothing if that is on. 0 or unset: off.
float Sharpen() {
    static const float amount = [] {
        const char* env = std::getenv("SHADGT_VR_SHARPEN");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.0f, 1.0f) : 0.0f;
    }();
    return amount;
}
/// GFX-GT7-366 (SHADGT_VR_JITTER=0.01..2): how far, in eye pixels, the eye cameras move from frame to
/// frame for the game's TAA (SHADGT_VR_GAME_TAA=3). 0 or unset: off.
float Halton(u32 i, u32 base) {
    float f = 1.0f, r = 0.0f;
    for (; i > 0; i /= base) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
    }
    return r;
}
/// GFX-GT7-366 (SHADGT_VR_JITTER=pixels, 0 off): the size of the scene's sub-pixel jitter in the eyes.
float Jitter() {
    static const float amount = [] {
        const char* env = std::getenv("SHADGT_VR_JITTER");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.0f, 2.0f) : 0.0f;
    }();
    return amount;
}
/// The eyes' post pass (smoothing and/or sharpening) instead of the plain copy.
bool PostPass() {
    return SmoothEdges() || Sharpen() > 0.0f;
}
/// GFX-GT7-708 (SHADGT_VR_SHARPEN_REACH, 1): how far the sharpening looks in the sharp view, in its pixels; no further
/// than a pixel of the headset (its density).
float SharpenReach() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SHARPEN_REACH");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 1.0f, 2.0f) : 1.0f;
    }();
    return Dev("reach10") ? 1.0f : Dev("reach12") ? 1.25f : Dev("reach15") ? 1.5f : wanted;
}
/// GFX-GT7-707 (SHADGT_VR_DITHER=0: off): the game's last picture has 10 bits a colour, the headset's 8. A noise of
/// one step hides the bands this makes in skies, fog and the dark cabin.
bool Dither() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_DITHER");
        return !(env && env[0] == '0');
    }();
    return on && !Dev("nodither");
}
struct PostConstants {
    float sharpen;
    u32 smooth_edges;
    float reach;
    float dither;
    u32 frame;
};
PostConstants Post(float dense = 1.0f) {
    static u32 frame = 0; // the recorder's thread only
    // Dev words, with the pass on: "sharp0" none, "sharp3" 0.3, "sharp6" 0.6, "sharp10" full.
    const float amount = Dev("sharp0") ? 0.0f : Dev("sharp3") ? 0.3f : Dev("sharp6") ? 0.6f : Dev("sharp10") ? 1.0f : Sharpen();
    return {amount, SmoothEdges() ? 1u : 0u, std::min(SharpenReach(), std::max(dense, 1.0f)), Dither() ? 1.0f / 255.0f : 0.0f, ++frame};
}

struct Retired {
    VkImage image;
    VmaAllocation memory;
    u64 tick;
    VkImageView view{};
};

std::atomic<float> g_monitor_aspect{}; // MonitorAspect
std::atomic<float> g_asked_width{6496.0f}, g_asked_height{6427.0f}; // pixels an eye the headset asks for
const Instance* g_vulkan{};
std::mutex g_pictures_mutex;
std::array<Picture, 5> g_pictures;
std::vector<Retired> g_retired;
Picture* g_recorded{};
u64 g_sequence = 0;
vk::Semaphore g_timeline{};

/// DIAG-GT7-877: when the card finished each eye picture, to the microsecond. The headset's thread only sees which are done, once a refresh.
struct FinishWatch {
    struct Item {
        vk::Semaphore timeline;
        u64 tick = 0, steps = 0;
    };
    std::mutex mutex;
    std::condition_variable handed_over;
    std::vector<Item> items;
    std::vector<Pace::Finished> finished;
    bool begun = false;

    void Submitted(const Item& item) {
        {
            std::scoped_lock lock{mutex};
            if (items.size() < 16) items.push_back(item);
            if (!std::exchange(begun, true)) std::thread{[this] { Run(); }}.detach();
        }
        handed_over.notify_one();
    }
    void Take(std::vector<Pace::Finished>& to) {
        std::scoped_lock lock{mutex};
        to.swap(finished);
        finished.clear();
    }
    void Run() {
        for (;;) {
            Item item;
            {
                std::unique_lock lock{mutex};
                handed_over.wait(lock, [&] { return !items.empty(); });
                item = items.front();
                items.erase(items.begin());
            }
            const vk::SemaphoreWaitInfo info{.semaphoreCount = 1, .pSemaphores = &item.timeline, .pValues = &item.tick};
            const vk::Result result = g_vulkan->GetDevice().waitSemaphores(&info, 1'000'000'000);
            const double now = Pace::Now();
            if (result == vk::Result::eSuccess) {
                std::scoped_lock lock{mutex};
                if (finished.size() < 64) finished.push_back({item.steps, now});
            } else if (result != vk::Result::eTimeout) {
                return; // the device is gone
            }
        }
    }
};
FinishWatch g_finish_watch;

bool MakePicture(Picture& picture, u32 width, u32 height, u32 layers, vk::Format format) {
    if (picture.image && picture.width == width && picture.height == height &&
        picture.layers == layers && picture.format == format) {
        return true;
    }
    if (picture.image) {
        // The last commands that wrote it may still run.
        g_retired.push_back({picture.image, picture.memory, picture.tick, picture.smooth_to});
    }
    if (picture.smooth_from) {
        g_retired.push_back({picture.smooth_from, picture.smooth_from_memory, picture.tick, picture.smooth_from_view});
    }
    if (picture.sharp) {
        g_retired.push_back({picture.sharp, picture.sharp_memory, picture.tick, picture.sharp_view});
    }
    picture = {};
    const VkImageCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = static_cast<VkFormat>(format),
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (layers == 2 && format == vk::Format::eR8G8B8A8Unorm && PostPass() ? VK_IMAGE_USAGE_STORAGE_BIT : 0u),
    };
    const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO};
    if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &allocation, &picture.image, &picture.memory,
                       nullptr) != VK_SUCCESS) {
        picture = {};
        Log("no memory for a %ux%u picture", width, height);
        return false;
    }
    picture.width = width;
    picture.height = height;
    picture.layers = layers;
    picture.format = format;
    return true;
}

/// The copies hold sRGB-encoded bytes. A blit converts by format: from UNORM the game's encoded values
/// go over as they are; linear ones (sRGB formats read linear, floats are) are encoded.
vk::Format CopyFormat(vk::Format from) {
    switch (from) {
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eA2B10G10R10UnormPack32:
    case vk::Format::eA2R10G10B10UnormPack32:
        return vk::Format::eR8G8B8A8Unorm;
    default:
        return vk::Format::eR8G8B8A8Srgb;
    }
}

/// Whether red and blue change places between the formats.
bool Swapped(vk::Format picture, vk::Format view) {
    const auto blue_first = [](vk::Format format) {
        return format == vk::Format::eB8G8R8A8Unorm || format == vk::Format::eB8G8R8A8Srgb ||
               format == vk::Format::eA2R10G10B10UnormPack32;
    };
    return blue_first(picture) != blue_first(view);
}

vk::ImageSubresourceLayers Layers(u32 count) {
    return {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = count};
}
vk::ImageSubresourceRange Range(u32 count) {
    return {.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = count};
}

// --- The headset's thread --------------------------------------------------------------------------

/// PERF-GT7-391: the last physical core of that half can be the recorder's alone. With another thread on the
/// core's second processor each of its jobs takes 12 % longer (Tokyo: 2,010 ns against 1,775). It pays where the
/// recorder is the limit (Tokyo's open stretch, 78 -> 87 pictures a second) and costs where the game's own
/// threads are (a race start with 20 cars: 83 -> 75), so CoreTrial finds out while driving.
/// SHADGT_VR_RECORDER_CORE: 0 never, 1 always, unset: by trial.
struct RecorderCore {
    HANDLE recorder = nullptr;
    std::vector<ULONG> all, less, core; // the half, the half without the core, the core
    bool own = false;

    void Set(bool on) {
        if (!recorder || core.empty() || on == own) {
            return;
        }
        const auto& rest = on ? less : all;
        SetProcessDefaultCpuSets(GetCurrentProcess(), rest.data(), ULONG(rest.size()));
        SetThreadSelectedCpuSets(recorder, on ? core.data() : nullptr, on ? ULONG(core.size()) : 0);
        own = on;
    }
    void LetGo() {
        if (recorder) {
            SetThreadSelectedCpuSets(recorder, nullptr, 0);
            CloseHandle(recorder);
        }
        *this = {};
    }
} g_recorder_core; // the headset's thread only

/// PERF-GT7-848: the game gets the other half of the processor, the renderer's threads this one: the four that pass each
/// draw along a physical core each, the two that answer the game two cores between them each. The game's twelve job
/// threads took turns with them on eight cores before; a recorder's job takes 19 % less now (SUGO 1,681 -> 1,358 ns, 78 -> 87
/// pictures a second; placed and put back by turns in one race). What the halves share is read in one go, unlike in 307,
/// where Windows moved every thread between them. SHADGT_VR_PLACES=0: as before.
struct ThreadPlaces {
    struct Place {
        std::wstring_view name;
        u32 first, count; ///< physical cores of the renderer's half, from its last one down
    };
    static constexpr std::array<Place, 6> kPlaces{{{L"shadGT:GpuRecorder", 0, 1},
                                                   {L"shadGT:GpuCommandProcessor", 1, 1},
                                                   {L"shadGT:Binder", 2, 1},
                                                   {L"shadGT:VkCommands", 3, 1},
                                                   {L"shadGT:GpuSchedPriorityPendingOpsRunner", 4, 2},
                                                   {L"shadGT:AsyncComputeFences", 6, 2}}};
    std::vector<ULONG> game, half; // the game's processors; all of the renderer's half
    std::vector<std::pair<HANDLE, std::vector<ULONG>>> threads;
    bool on = false;

    static bool Wanted() {
        static const bool wanted = [] {
            const char* const env = std::getenv("SHADGT_VR_PLACES");
            return !(env && env[0] == '0');
        }();
        return wanted;
    }
    void Set(bool wanted) {
        if (threads.empty() || wanted == on) return;
        const auto& rest = wanted ? game : half;
        SetProcessDefaultCpuSets(GetCurrentProcess(), rest.data(), ULONG(rest.size()));
        for (const auto& [thread, sets] : threads) {
            SetThreadSelectedCpuSets(thread, wanted ? sets.data() : nullptr, wanted ? ULONG(sets.size()) : 0);
        }
        on = wanted;
    }
    void LetGo() {
        for (const auto& [thread, sets] : threads) {
            SetThreadSelectedCpuSets(thread, nullptr, 0);
            CloseHandle(thread);
        }
        *this = {};
    }
} g_places; // the headset's thread only

int RecorderCoreMode() {
    static const int mode = [] {
        const char* const env = std::getenv("SHADGT_VR_RECORDER_CORE");
        return env && *env ? std::atoi(env) : -1;
    }();
    return mode;
}

/// Now and then, below 88 pictures a second: the other way for a second and a half between two such stretches
/// of the present one; kept when it was 3 % better than both together.
class CoreTrial {
    static constexpr double Stretch = 1.5, Rest = 5.0;
    double from = 0, rest = Rest; ///< a trial costs pictures: each that changes nothing doubles the time to the next
    u64 begun = 0;
    int stage = -1; // -1 at rest, 0 to 2 the stretches
    std::array<double, 3> rates{};

public:
    void Step(double now, u64 pictures, bool racing) {
        if (RecorderCoreMode() >= 0 || !racing || g_recorder_core.core.empty()) {
            stage = -1, from = now, begun = pictures, rest = Rest;
            return;
        }
        if (now - from < (stage < 0 ? rest : Stretch)) {
            return;
        }
        const double rate = double(pictures - begun) / (now - from);
        from = now, begun = pictures;
        if (stage < 0) {
            stage = rate < 88.0 ? 0 : -1;
            return;
        }
        rates[stage] = rate;
        if (stage == 0) {
            g_recorder_core.Set(!g_recorder_core.own);
            stage = 1;
        } else if (stage == 1) {
            g_recorder_core.Set(!g_recorder_core.own);
            stage = 2;
        } else {
            const bool better = rates[1] > 1.03 * 0.5 * (rates[0] + rates[2]);
            rest = better ? Rest : std::min(rest * 2.0, 120.0);
            if (better) {
                g_recorder_core.Set(!g_recorder_core.own);
            }
            static u32 told = 0;
            if (told++ < 40) {
                Log("the recorder's own core: %.1f, %.1f, %.1f pictures/s, now %s", rates[0], rates[1], rates[2],
                    g_recorder_core.own ? "on" : "off");
            }
            stage = -1;
        }
    }
};

class Headset {
public:
    Headset(u32 family_, u32 index_, u32 copy_family_, u32 copy_index_)
        : family{family_}, index{index_}, copy_family{copy_family_}, copy_index{copy_index_} {}

    void Run() {
        Common::SetCurrentThreadName("shadGT:VR");
        if (!CreateSession()) {
            return;
        }
        while (!lost) {
            Poll();
            if (g_running.load(std::memory_order_relaxed)) {
                Frame();
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            DriveGame();
        }
        g_running = false;
        Log("the headset session ended");
    }

private:
    struct Chain {
        XrSwapchain handle = XR_NULL_HANDLE;
        std::vector<XrSwapchainImageVulkanKHR> images;
        u32 width = 0, height = 0, layers = 0;
        bool swapped = false;
        bool filled = false;
    };

    bool CreateSession() {
        const auto requirements =
            Get<PFN_xrGetVulkanGraphicsRequirementsKHR>("xrGetVulkanGraphicsRequirementsKHR");
        XrGraphicsRequirementsVulkanKHR need{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
        if (!requirements ||
            !Ok(requirements(g_instance, g_system, &need), "xrGetVulkanGraphicsRequirementsKHR")) {
            return false;
        }
        XrGraphicsBindingVulkanKHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
        binding.instance = g_vulkan->GetInstance();
        binding.physicalDevice = g_vulkan->GetPhysicalDevice();
        binding.device = g_vulkan->GetDevice();
        binding.queueFamilyIndex = family;
        binding.queueIndex = index;
        XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO, &binding};
        info.systemId = g_system;
        if (!Ok(xrCreateSession(g_instance, &info, &session), "xrCreateSession")) {
            return false;
        }
        XrReferenceSpaceCreateInfo space_info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        space_info.poseInReferenceSpace.orientation.w = 1.0f;
        space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        if (!Ok(xrCreateReferenceSpace(session, &space_info, &room), "xrCreateReferenceSpace") ||
            !Ok(xrCreateReferenceSpace(session, &space_info, &space), "xrCreateReferenceSpace")) {
            return false;
        }
        space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        if (!Ok(xrCreateReferenceSpace(session, &space_info, &head), "xrCreateReferenceSpace")) {
            return false;
        }
        if (g_gaze_extension) {
            MakeGaze();
        }
        away = gaze != XR_NULL_HANDLE; // FIX-GT7-896: the first time the eyes are seen counts too
        u32 count = 0;
        xrEnumerateSwapchainFormats(session, 0, &count, nullptr);
        std::vector<int64_t> formats(count);
        xrEnumerateSwapchainFormats(session, count, &count, formats.data());
        for (const int64_t format : {int64_t{VK_FORMAT_R8G8B8A8_SRGB}, int64_t{VK_FORMAT_B8G8R8A8_SRGB}}) {
            if (std::ranges::find(formats, format) == formats.end()) {
                Log("the runtime lacks picture format %d", static_cast<int>(format));
                return false;
            }
        }
        const vk::Device device = g_vulkan->GetDevice();
        queue = device.getQueue(family, index);
        const auto [pool_result, made_pool] = device.createCommandPool(
            {.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = family});
        const auto [fence_result, made_fence] = device.createFence({});
        if (pool_result != vk::Result::eSuccess || fence_result != vk::Result::eSuccess) {
            return false;
        }
        pool = made_pool;
        fence = made_fence;
        const auto [buffer_result, buffers] =
            device.allocateCommandBuffers({.commandPool = pool,
                                           .level = vk::CommandBufferLevel::ePrimary,
                                           .commandBufferCount = 1});
        if (buffer_result != vk::Result::eSuccess) {
            return false;
        }
        commands = buffers.front();
        copy_queue = device.getQueue(copy_family, copy_index);
        const auto [copy_result, made_copies] = device.createCommandPool(
            {.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = copy_family});
        if (copy_result != vk::Result::eSuccess) {
            return false;
        }
        copy_pool = made_copies;
        const auto [copies_result, copies] =
            device.allocateCommandBuffers({.commandPool = copy_pool,
                                           .level = vk::CommandBufferLevel::ePrimary,
                                           .commandBufferCount = 1});
        if (copies_result != vk::Result::eSuccess) {
            return false;
        }
        copy_commands = copies.front();
        u32 view_count = 0;
        std::array<XrViewConfigurationView, 2> sizes{XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW},
                                                     XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW}};
        if (XR_SUCCEEDED(xrEnumerateViewConfigurationViews(g_instance, g_system,
                                                           XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
                                                           &view_count, sizes.data()))) {
            g_asked_width = float(sizes[0].recommendedImageRectWidth);
            g_asked_height = float(sizes[0].recommendedImageRectHeight);
            Log("session ready; the headset asks for %ux%u, takes up to %ux%u",
                sizes[0].recommendedImageRectWidth, sizes[0].recommendedImageRectHeight,
                sizes[0].maxImageRectWidth, sizes[0].maxImageRectHeight);
        }
        return true;
    }

    /// The eyes' direction as an OpenXR pose action. Without it the middle of the view stays sharp.
    void MakeGaze() {
        XrActionSetCreateInfo set_info{XR_TYPE_ACTION_SET_CREATE_INFO};
        std::strcpy(set_info.actionSetName, "eyes");
        std::strcpy(set_info.localizedActionSetName, "Eyes");
        if (!Ok(xrCreateActionSet(g_instance, &set_info, &actions), "xrCreateActionSet")) {
            return;
        }
        XrActionCreateInfo action_info{XR_TYPE_ACTION_CREATE_INFO};
        std::strcpy(action_info.actionName, "gaze");
        std::strcpy(action_info.localizedActionName, "Where the eyes look");
        action_info.actionType = XR_ACTION_TYPE_POSE_INPUT;
        XrAction action = XR_NULL_HANDLE;
        XrPath profile{}, pose{};
        if (!Ok(xrCreateAction(actions, &action_info, &action), "xrCreateAction") ||
            !Ok(xrStringToPath(g_instance, "/interaction_profiles/ext/eye_gaze_interaction", &profile),
                "the gaze profile") ||
            !Ok(xrStringToPath(g_instance, "/user/eyes_ext/input/gaze_ext/pose", &pose), "the gaze pose")) {
            return;
        }
        const XrActionSuggestedBinding binding{action, pose};
        XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        suggested.interactionProfile = profile;
        suggested.countSuggestedBindings = 1;
        suggested.suggestedBindings = &binding;
        XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        attach.countActionSets = 1;
        attach.actionSets = &actions;
        XrActionSpaceCreateInfo space_info{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        space_info.action = action;
        space_info.poseInActionSpace.orientation.w = 1.0f;
        if (!Ok(xrSuggestInteractionProfileBindings(g_instance, &suggested), "the gaze binding") ||
            !Ok(xrAttachSessionActionSets(session, &attach), "xrAttachSessionActionSets") ||
            !Ok(xrCreateActionSpace(session, &space_info, &gaze), "xrCreateActionSpace")) {
            gaze = XR_NULL_HANDLE;
        }
    }

    void LocateGaze(Views& views, XrTime time) {
        if (gaze == XR_NULL_HANDLE) {
            return;
        }
        const XrActiveActionSet active{actions, XR_NULL_PATH};
        XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        XrSpaceLocation at{XR_TYPE_SPACE_LOCATION};
        constexpr XrSpaceLocationFlags need =
            XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
        views.gaze_valid = xrSyncActions(session, &sync) == XR_SUCCESS &&
                           XR_SUCCEEDED(xrLocateSpace(gaze, head, time, &at)) &&
                           (at.locationFlags & need) == need;
        if (views.gaze_valid) {
            views.gaze = Turn(at.pose.orientation, {0, 0, -1});
        }
        if (views.gaze_valid != told_gaze) {
            told_gaze = views.gaze_valid;
            Log(told_gaze ? "eye tracking: sharp where the eyes look"
                          : "eye tracking lost: sharp in the middle");
        }
    }

    void Poll() {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(g_instance, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                lost = true;
            } else if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                XrEventDataSessionStateChanged change;
                std::memcpy(&change, &event, sizeof(change));
                Log("session state %d", static_cast<int>(change.state));
                // FIX-GT7-896: without eye tracking a headset that was taken off shows only here. VISIBLE and back to FOCUSED comes
                // in the middle of a drive too and says nothing.
                if (gaze == XR_NULL_HANDLE && centred && change.state <= XR_SESSION_STATE_SYNCHRONIZED) {
                    away = true;
                }
                focused = change.state == XR_SESSION_STATE_FOCUSED;
                if (change.state == XR_SESSION_STATE_FOCUSED && !centred) {
                    centred = recentre = true;
                }
                if (change.state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                    begin.primaryViewConfigurationType =
                        g_four_views ? XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO
                                     : XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    g_running = Ok(xrBeginSession(session, &begin), "xrBeginSession");
                } else if (change.state == XR_SESSION_STATE_STOPPING) {
                    g_running = false;
                    Ok(xrEndSession(session), "xrEndSession");
                } else if (change.state == XR_SESSION_STATE_EXITING ||
                           change.state == XR_SESSION_STATE_LOSS_PENDING) {
                    lost = true;
                }
            }
            event = {XR_TYPE_EVENT_DATA_BUFFER};
        }
    }

    /// Makes where the head is and looks now (its turn only, not its tilt) the game's middle. The
    /// runtime's own origin can be anywhere in the room.
    void Recentre(XrTime time) {
        XrSpaceLocation at{XR_TYPE_SPACE_LOCATION};
        constexpr XrSpaceLocationFlags need =
            XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
        if (!XR_SUCCEEDED(xrLocateSpace(head, room, time, &at)) || (at.locationFlags & need) != need) {
            return; // tried again at the next frame
        }
        const XrQuaternionf& q = at.pose.orientation;
        const float yaw = std::atan2(2.0f * (q.w * q.y + q.x * q.z),
                                     1.0f - 2.0f * (q.x * q.x + q.y * q.y));
        XrReferenceSpaceCreateInfo info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        info.poseInReferenceSpace.orientation = {0, std::sin(yaw * 0.5f), 0, std::cos(yaw * 0.5f)};
#ifdef RYGT_VR_DEV
        // DIAG-GT7-856 (RYGT_VR_LEVEL=1): its tilt too. A headset that lies on the desk looked at the windscreen's edge: whether the sharp view
        // showed road or roof differed from start to start (rain: 10 or 250 million pixels), and a driver looks at the road.
        if (const char* const env = std::getenv("RYGT_VR_LEVEL"); env && env[0] == '1') info.poseInReferenceSpace.orientation = q;
#endif
        info.poseInReferenceSpace.position = at.pose.position;
        XrSpace made = XR_NULL_HANDLE;
        if (!Ok(xrCreateReferenceSpace(session, &info, &made), "xrCreateReferenceSpace")) {
            return;
        }
        xrDestroySpace(space);
        space = made;
        recentre = false;
        told_views = false;
        still_since = 0, far_away = false; // the head's places so far were seen from the old middle (NoteWorn)
        Log("recentred: %.2f %.2f %.2f in the room, turned %.0f degrees", at.pose.position.x,
            at.pose.position.y, at.pose.position.z, yaw * 57.29578f);
    }

    /// FIX-GT7-896 (SHADGT_VR_CENTRE_ON_WEAR=0: off): the middle was set once, when the session got the focus. The headset may lie
    /// away from the seat then and be turned away: its wearer saw black, beside the menu's panel or out of the
    /// car. So once it is put on the middle is set anew, one time: the eyes are seen again after the head was more than 30 cm
    /// from the middle without them, and then it is still for half a second (4 s at most, for the picture must not stay black).
    /// The head's place counts only once the eyes were gone for a second: eye tracking also drops out for a moment while its wearer
    /// leans over, and that place must not become the middle.
    void NoteWorn(XrTime now) {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_CENTRE_ON_WEAR");
            return !env || env[0] != '0';
        }();
        if (!on) return;
        Views views;
        {
            std::scoped_lock lock{g_views_mutex};
            views = g_views;
        }
        if (!views.valid || views.time == worn_views) return; // the head was not found this time
        worn_views = views.time;
        constexpr XrTime kMs = 1'000'000;
        constexpr float kDegrees = 57.29578f;
        const XrVector3f& p = views.head.position;
        const float off = std::hypot(p.x, p.y, p.z);
        const bool eyes = gaze != XR_NULL_HANDLE;
        if (!(eyes ? views.gaze_valid : focused)) {
            const bool gone = now - worn_at > 1000 * kMs; // not for a blink; worn_at is 0 until the headset is first put on
            if (off > 0.30f && (gone || !eyes)) {
                away = away || eyes; // without eye tracking Poll tells
                far_away = far_away || away;
            }
            if (gone) settling = false;
            return;
        }
        worn_at = now;
        if (!away) return;
        // The state came back only once the headset was on: the head may have moved before the first place was told.
        if (!eyes && off > 0.30f) far_away = true;
        if (RytyGt7RaceOnTrack() && !far_away) { // a race's middle was set when stereo came on
            away = settling = false;
            return;
        }
        if (!settling) settling = true, settles_from = now, still_since = 0;
        const XrPosef moved = SeenFrom(still_at, views.head);
        const float turned = 2.0f * std::acos(std::min(std::abs(moved.orientation.w), 1.0f)) * kDegrees;
        if (still_since == 0 || std::hypot(moved.position.x, moved.position.y, moved.position.z) > 0.02f || turned > 4.0f) {
            still_at = views.head, still_since = now;
        }
        if (now - still_since < 500 * kMs && now - settles_from < 4000 * kMs) return;
        away = far_away = settling = false;
        const XrQuaternionf& q = views.head.orientation;
        const float yaw = std::atan2(2.0f * (q.w * q.y + q.x * q.z), 1.0f - 2.0f * (q.x * q.x + q.y * q.y)) * kDegrees;
        if (off <= 0.05f && std::abs(yaw) <= 8.0f) return; // it is the middle already
        Log("headset put on: %.2f m from the middle, turned %.0f degrees; recentred", off, yaw);
        recentre = true;
    }

    /// A key, while the game has the keyboard.
    static bool KeyPressed(int key, bool& was_down) {
        DWORD process = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &process);
        const bool down = process == GetCurrentProcessId() && (GetAsyncKeyState(key) & 0x8000) != 0;
        const bool pressed = down && !was_down;
        was_down = down;
        return pressed;
    }

    std::array<u64, 10> each{}; ///< pictures taken in each second since the last report
    u32 each_count = 0;
    u64 each_from = 0;

    /// DIAG-GT7-700: the shaders made while the game runs: compiled/from the store/draws left out, by the second.
    struct ShaderCounts {
        u32 built{}, loaded{}, skipped{};
        bool operator==(const ShaderCounts&) const = default;
    };
    ShaderCounts shaders_seen{}, shaders_from{};
    std::string shader_line;
    std::chrono::steady_clock::time_point shaders_began{}, shaders_last{};

    void NoteShaders(std::chrono::steady_clock::time_point now) {
        namespace Work = ::Vulkan::ShaderWork;
        const auto of = [](const std::atomic<u32>& count) { return count.load(std::memory_order_relaxed); };
        const ShaderCounts at{of(Work::built), of(Work::loaded), of(Work::skipped)};
        const auto since = [&](auto from) { return std::chrono::duration<double>(now - from).count(); };
        const u32 building = of(Work::building);
        if (at != shaders_seen || building != 0) {
            if (shaders_began.time_since_epoch().count() == 0) {
                shaders_began = now;
                shaders_from = shaders_seen;
            }
            shaders_last = now;
            shader_line += ' ' + std::to_string(at.built - shaders_seen.built) + '/' +
                           std::to_string(at.loaded - shaders_seen.loaded) + '/' +
                           std::to_string(at.skipped - shaders_seen.skipped);
            shaders_seen = at;
        } else {
            shader_line += " -";
            if (shaders_began.time_since_epoch().count() != 0 && since(shaders_last) >= 2.5) {
                Log("the shaders are ready since %.1f s: %u compiled, %u from the store, %u draws left out, in %.1f s",
                    since(shaders_last), at.built - shaders_from.built, at.loaded - shaders_from.loaded,
                    at.skipped - shaders_from.skipped, std::chrono::duration<double>(shaders_last - shaders_began).count());
                shaders_began = {};
            }
        }
    }

    /// A line every ten seconds: the frame rates, to judge a run by its log.
    void Report() {
        ++frames;
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - reported).count();
        // The seconds one by one too: a slow race start does not show in ten.
        if (each_count < each.size() && seconds >= double(each_count + 1)) {
            each[each_count++] = taken - each_from;
            each_from = taken;
            NoteShaders(now);
        }
        if (seconds < 10.0) {
            return;
        }
        if (reported.time_since_epoch().count() != 0) {
            std::string line;
            for (u32 i = 0; i < each_count; ++i) {
                line += ' ' + std::to_string(each[i]);
            }
            Log("pictures in each second:%s", line.c_str());
            if (shader_line.find('/') != std::string::npos) {
                Log("shaders in each second, compiled/from the store/draws left out:%s", shader_line.c_str());
            }
            char stars[96]{};
            if (const StarCounts counts = TakeStarCounts(); counts.asked != 0 && taken != 0) {
                std::snprintf(stars, sizeof(stars), ", sharp view without %.1f of %.1f star draws a picture",
                              double(counts.left_out) / double(taken), double(counts.asked) / double(taken));
            }
            Log("%s: %.1f pictures/s from the game (%.1f made), %.1f frames/s in the headset%s",
                show_eyes ? "stereo" : "flat", double(taken) / seconds, double(made) / seconds,
                double(frames) / seconds, stars);
            if (show_eyes) {
                Log("pictures shown for 1, 2, 3 and more refreshes: %u %u %u %u; %llu times one was left waiting",
                    holds[0], holds[1], holds[2], holds[3], static_cast<unsigned long long>(waiting));
                const double n = std::max(late_count, 1u), mean = late_sum / n;
                Log("race steps less refreshes, -2 to 2: %u %u %u %u %u; head shown %.1f ms late, give or take %.1f; delay changed %u times",
                    moves[0], moves[1], moves[2], moves[3], moves[4], mean,
                    std::sqrt(std::max(late_squares / n - mean * mean, 0.0)), delay_changes);
            }
        }
        each_count = 0;
        shader_line.clear();
        each_from = 0;
        reported = now;
        frames = taken = 0;
        made = waiting = 0;
        holds = {};
        moves = {};
        if (show_eyes) {
            Log("headset thread: %llu refreshes passed, %llu used; taking a picture %.1f ms, at most %.1f, over 6 ms %u times",
                static_cast<unsigned long long>(refresh - refresh_told), static_cast<unsigned long long>(take_count),
                take_sum / std::max(take_count, 1u), take_most, take_long);
            Log("headset's software: frame start %.1f ms, at most %.1f; frame end %.1f ms, at most %.1f; refresh told %.2f to %.2f ms; %u frames not shown (headset not in use)",
                wait_sum / std::max(take_count, 1u), wait_most, end_sum / std::max(take_count, 1u), end_most,
                period_least * 1e-6, period_most * 1e-6, not_shown);
        }
        if (Pace::On() && show_eyes) pace.Report();
        if (waits + waits_left_out != 0) { // PERF-GT7-876
            Log("waited for a late picture %u times, %u were in time, %.1f ms each; %u times not, the last copies were slow", waits, waits_won,
                waits_ms / std::max(waits, 1u), waits_left_out);
            waits = waits_won = waits_left_out = 0, waits_ms = 0;
        }
        if (ahead_count != 0) { // PERF-GT7-875
            Log("head located for %u refreshes ahead: %.2f ms a refresh, at most %.2f; the first is %.1f ms after the refresh now, each %.1f ms before its own",
                static_cast<u32>(g_heads_ahead.places.size()), ahead_ms / ahead_count, ahead_most, ahead_lead / ahead_count, HeadAge());
            ahead_ms = ahead_most = ahead_lead = 0, ahead_count = 0;
        }
#ifdef RYGT_VR_DEV
        if (apart_count != 0) {
            Log("the head's place for one refresh, asked twice a refresh apart: %.3f mm, %.4f degrees apart; for two refreshes, asked at once: %.3f mm, %.4f degrees",
                apart_same[0] / apart_count, apart_same[1] / apart_count, apart_next[0] / apart_count, apart_next[1] / apart_count);
            apart_same = apart_next = {}, apart_count = 0;
        }
        ReportSides();
#endif
        wait_sum = wait_most = end_sum = end_most = period_least = period_most = 0;
        not_shown = 0;
        refresh_told = refresh;
        take_sum = take_most = 0;
        take_long = take_count = 0;
        delay_changes = 0;
        late_sum = late_squares = 0;
        late_count = 0;
    }

#ifdef RYGT_VR_DEV
    /// A head that moves without one, by words: "yaw=", "pitch=" in degrees, "x=", "y=", "z=" in cm,
    /// held; "swing" goes to and fro between that and its opposite.
    static void PretendMotion(Views& views) {
        static std::array<float, 5> by{};
        static std::chrono::steady_clock::time_point read{};
        const auto now = std::chrono::steady_clock::now();
        if (now - read > std::chrono::milliseconds(200)) {
            read = now;
            by = {};
            if (const char* path = std::getenv("SHADGT_VR_TEST")) {
                if (std::FILE* file = std::fopen(path, "r")) {
                    char word[64];
                    while (std::fscanf(file, "%63s", word) == 1) {
                        constexpr std::array names{"yaw=", "pitch=", "x=", "y=", "z="};
                        for (size_t n = 0; n < names.size(); ++n) {
                            if (std::strncmp(word, names[n], std::strlen(names[n])) == 0) {
                                by[n] = float(std::atof(word + std::strlen(names[n])));
                            }
                        }
                    }
                    std::fclose(file);
                }
            }
        }
        if (by == std::array<float, 5>{}) {
            return;
        }
        const double t = double(views.time) * 1e-9; // where it is at the time it was located for (PERF-GT7-875), not now
        const float wave = Dev("swing") ? float(std::sin(t * 1.5)) : 1.0f;
        const float yaw = by[0] * wave / 57.29578f * 0.5f, pitch = by[1] * wave / 57.29578f * 0.5f;
        const XrVector3f move{by[2] * wave * 0.01f, by[3] * wave * 0.01f, by[4] * wave * 0.01f};
        const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        const XrQuaternionf turn{cy * sp, sy * cp, -sy * sp, cy * cp};
        const auto apply = [&](XrPosef& pose) {
            const XrVector3f at = Turn(turn, pose.position);
            pose.position = {at.x + move.x, at.y + move.y, at.z + move.z};
            pose.orientation = Times(turn, pose.orientation);
        };
        apply(views.head);
        apply(views.eye[0]);
        apply(views.eye[1]);
    }
#endif

    void Locate(XrTime time, XrTime now) {
        Views views;
        XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
        const u32 views_wanted = g_four_views ? 4 : 2; // the wide ones come first
        info.viewConfigurationType = g_four_views ? XR_VIEW_CONFIGURATION_TYPE_PRIMARY_QUAD_VARJO
                                                  : XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        info.displayTime = time;
        info.space = space;
        XrViewState state{XR_TYPE_VIEW_STATE};
        std::array<XrView, 4> located;
        located.fill({XR_TYPE_VIEW});
        u32 count = 0;
        XrSpaceLocation head_at{XR_TYPE_SPACE_LOCATION};
        constexpr XrViewStateFlags need =
            XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        constexpr XrSpaceLocationFlags need_head =
            XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
        views.valid =
            XR_SUCCEEDED(xrLocateViews(session, &info, &state, views_wanted, &count, located.data())) &&
            count == views_wanted && (state.viewStateFlags & need) == need &&
            XR_SUCCEEDED(xrLocateSpace(head, space, time, &head_at)) &&
            (head_at.locationFlags & need_head) == need_head;
        if (!views.valid) {
            return; // keep the last one
        }
        for (u32 eye = 0; eye < 2; ++eye) {
            views.eye[eye] = located[eye].pose;
            views.fov[eye] = located[eye].fov;
            if (FocusReady()) {
                // Both eyes' sharp views are drawn around the same place in their pictures: straight ahead
                // has to be at the same place in both, so each sees as far in as out.
                const float out = std::max(-views.fov[eye].angleLeft, views.fov[eye].angleRight);
                views.fov[eye].angleLeft = -out;
                views.fov[eye].angleRight = out;
            }
        }
        views.head = head_at.pose;
        views.time = time;
        const std::array<XrPosef, 2> eyes_in_head{SeenFrom(views.head, views.eye[0]), SeenFrom(views.head, views.eye[1])};
#ifdef RYGT_VR_DEV
        PretendMotion(views);
#endif
        LocateGaze(views, now);
        if (!told_views) {
            told_views = true;
            for (u32 eye = 0; eye < 2; ++eye) {
                const XrQuaternionf& q = views.eye[eye].orientation;
                const XrVector3f& p = views.eye[eye].position;
                const XrFovf& fov = views.fov[eye];
                Log("eye %u: at %.3f %.3f %.3f, turned %.3f %.3f %.3f %.3f, tangents %.3f %.3f %.3f %.3f",
                    eye, p.x, p.y, p.z, q.x, q.y, q.z, q.w, std::tan(fov.angleLeft),
                    std::tan(fov.angleRight), std::tan(fov.angleUp), std::tan(fov.angleDown));
            }
        }
        const HeadsAhead ahead = LocateAhead(views, eyes_in_head);
        std::scoped_lock lock{g_views_mutex};
        g_views = views;
        g_heads_ahead = ahead;
    }

    /// PERF-GT7-875: how long before its refresh a picture's place of the head is, ms. SHADGT_VR_HEAD_AHEAD_MS, else 15; -1: the mean
    /// that the newest place would have had: then only the spread changes.
    double HeadAge() const {
        static const double set = [] {
            const char* const env = std::getenv("SHADGT_VR_HEAD_AHEAD_MS");
            return env && *env ? std::clamp(std::strtod(env, nullptr), -1.0, 60.0) : 15.0;
        }();
        return set >= 0 ? set : usual_age;
    }

    /// Here and not in PoseHook: that is a thread of the game's, and these calls go through whatever sits on top of OpenXR.
    HeadsAhead LocateAhead(const Views& views, const std::array<XrPosef, 2>& eyes_in_head) {
        HeadsAhead ahead;
        if (!HeadAtShow() || !show_eyes || !InOrder() || !EvenMotion() || RacePictureLimit() != 0 || lag_count == 0) {
            return ahead;
        }
        const auto from = std::chrono::steady_clock::now();
        ahead.delay = delay;
        ahead.first = std::max(s64(g_steps_taken.load(std::memory_order_relaxed)) + delay, s64(refresh) + 1);
        for (size_t i = 0; i < ahead.places.size(); ++i) {
            const double later = double(ahead.first + s64(i) - s64(refresh)) * refresh_length - HeadAge() * 1e6;
            HeadsAhead::Place& place = ahead.places[i];
            place.time = last_time + XrDuration(std::min(later, 100e6));
            XrSpaceLocation at{XR_TYPE_SPACE_LOCATION};
            constexpr XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
            if (!XR_SUCCEEDED(xrLocateSpace(head, space, place.time, &at)) || (at.locationFlags & need) != need) {
                if (i == 0) return {};
                place = ahead.places[i - 1];
                continue;
            }
            Views one = views;
            one.head = at.pose, one.time = place.time;
            for (u32 eye = 0; eye < 2; ++eye) one.eye[eye] = Placed(at.pose, eyes_in_head[eye]);
#ifdef RYGT_VR_DEV
            PretendMotion(one);
#endif
            place.head = one.head, place.eye = one.eye;
        }
        ahead.valid = true;
        const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        ahead_ms += took, ahead_most = std::max(ahead_most, took), ++ahead_count;
        ahead_lead += double(ahead.places[0].time - last_time) * 1e-6;
#ifdef RYGT_VR_DEV
        CompareAhead(ahead);
#endif
        return ahead;
    }
#ifdef RYGT_VR_DEV
    /// Does the runtime heed the time it is asked for? The same refresh located twice, a refresh apart, should differ less than two
    /// refreshes located at once, as long as the head moves.
    void CompareAhead(const HeadsAhead& ahead) {
        const auto apart = [](const XrPosef& a, const XrPosef& b, std::array<double, 2>& sum) {
            const double x = a.position.x - b.position.x, y = a.position.y - b.position.y, z = a.position.z - b.position.z;
            const XrQuaternionf turn = SeenFrom(a, b).orientation;
            sum[0] += std::sqrt(x * x + y * y + z * z) * 1000;
            sum[1] += 2 * std::asin(std::min(1.0, std::sqrt(double(turn.x) * turn.x + double(turn.y) * turn.y + double(turn.z) * turn.z))) * 57.29578;
        };
        const s64 last = ahead.first - ahead_before.first;
        if (ahead_before.valid && last >= 0 && last < s64(ahead.places.size())) {
            apart(ahead.places[0].head, ahead_before.places[size_t(last)].head, apart_same);
            apart(ahead.places[0].head, ahead.places[1].head, apart_next);
            ++apart_count;
        }
        ahead_before = ahead;
    }

    // DIAG-GT7-877: RYGT_VR_AB with 5 (SHADGT_VR_HEAD_AT_SHOW), 6 (.._WAIT_LATE_MS), 9 (.._DELAY_KEEP), 0 (.._LOCK_CLOCK) or 1 (all): how even the
    // pictures are on each side. The switch itself has to be on too. Give stretches of 10 s or more: RYGT_VR_AB_STRETCH=10.
    struct SideCount {
        u64 passed = 0, used = 0, pictures = 0, repeats = 0, wrong = 0, delays = 0, slow = 0, waits = 0, waits_won = 0, ages = 0;
        double age = 0, age_squares = 0;
    };
    static constexpr std::array<char, 5> kSideLetters{'5', '6', '9', '0', '1'};
    /// The side that is up, or null: no comparison, or it has only just changed.
    SideCount* SideNow() {
        if (!Ab::g_on || !show_eyes || !Ab::g_begun.load(std::memory_order_relaxed)) return nullptr;
        const char what = Ab::g_what.load(std::memory_order_relaxed);
        const bool now = Ab::g_side.load(std::memory_order_relaxed);
        const auto letter = std::ranges::find(kSideLetters, what);
        if (letter == kSideLetters.end()) return nullptr;
        if (what != side_what || now != side_new) side_what = what, side_new = now, side_since = refresh;
        const double settle = std::min(2.0, Ab::Stretch() / 4) * 90;
        return double(refresh - side_since) < settle ? nullptr : &side_counts[size_t(letter - kSideLetters.begin())][now];
    }
    void ReportSides() const {
        for (size_t i = 0; i < kSideLetters.size(); ++i) {
            for (u32 side = 0; side < 2; ++side) {
                const SideCount& c = side_counts[i][side];
                if (c.passed == 0) continue;
                const double seconds = double(c.passed) * refresh_length * 1e-9, n = double(std::max<u64>(c.ages, 1)), mean = c.age / n;
                Log("by turns %c, %s, %.0f s: %.1f pictures/s; a second: %.2f wrong, %.2f repeats, %.2f delay changes, %.2f takes over 6 ms; head %.1f ms old, give or take %.2f; "
                    "refreshes %llu passed, %llu used; waited %llu times, %llu in time",
                    kSideLetters[i], side ? "new" : "old", seconds, double(c.pictures) / seconds, double(c.wrong) / seconds, double(c.repeats) / seconds, double(c.delays) / seconds,
                    double(c.slow) / seconds, mean, std::sqrt(std::max(c.age_squares / n - mean * mean, 0.0)), static_cast<unsigned long long>(c.passed),
                    static_cast<unsigned long long>(c.used), static_cast<unsigned long long>(c.waits), static_cast<unsigned long long>(c.waits_won));
            }
        }
    }
#endif

    bool MakeChain(Chain& chain, const Picture& picture) {
        if (chain.handle != XR_NULL_HANDLE && chain.width == picture.width &&
            chain.height == picture.height && chain.layers == picture.layers &&
            chain.swapped == picture.swapped) {
            return true;
        }
        if (chain.handle != XR_NULL_HANDLE) {
            xrDestroySwapchain(chain.handle); // its last copy was waited for
        }
        chain = {};
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                          XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        info.format = picture.swapped ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB;
        info.sampleCount = 1;
        info.width = picture.width;
        info.height = picture.height;
        info.faceCount = 1;
        info.arraySize = picture.layers;
        info.mipCount = 1;
        if (!Ok(xrCreateSwapchain(session, &info, &chain.handle), "xrCreateSwapchain")) {
            chain.handle = XR_NULL_HANDLE;
            return false;
        }
        u32 count = 0;
        xrEnumerateSwapchainImages(chain.handle, 0, &count, nullptr);
        chain.images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        if (!Ok(xrEnumerateSwapchainImages(
                    chain.handle, count, &count,
                    reinterpret_cast<XrSwapchainImageBaseHeader*>(chain.images.data())),
                "xrEnumerateSwapchainImages")) {
            return false;
        }
        chain.width = picture.width;
        chain.height = picture.height;
        chain.layers = picture.layers;
        chain.swapped = picture.swapped;
        Log("%s pictures in the headset: %ux%u", chain.layers == 2 ? "eye" : "flat", chain.width,
            chain.height);
        return true;
    }

    // --- The card in the upper left: the game's pictures a second (FEAT-GT7-392), the Sophy sign (FEAT-GT7-468), a test's title (FEAT-GT7-881) ---
    // SHADGT_VR_FPS=1 shows the number from the start; Insert turns it on and off. It counts new pictures of the game
    // that reached the headset, not the headset's own refreshes. The card is painted only when something on it changes.
    // The tag the game shows over a car in VR has no driver's name, so "(Sophy)" (FEAT-GT7-467) is not seen in a
    // VR race. While Sophy drives the computer cars, the word SOPHY stands beside the number, for the first
    // seconds after it took them (at the start and after each restart). SHADGT_GT7_SOPHY_VR_SIGN: the seconds,
    // 0 = never, always = as long as Sophy drives.
    /// It hangs a metre before the head, in the upper left quarter of the view; a pixel's size there (about 35 to a degree).
    static constexpr float kCardLeft = -0.46f, kCardTop = 0.36f, kCardPixel = 0.0005f;
    bool counter_on = [] {
        const char* const env = std::getenv("SHADGT_VR_FPS");
        return env && env[0] == '1';
    }();
    double sign_seconds = [] {
        const char* const env = std::getenv("SHADGT_GT7_SOPHY_VR_SIGN");
        if (!env || !env[0]) {
            return 20.0;
        }
        return std::strcmp(env, "always") == 0 ? -1.0 : std::max(0.0, std::atof(env));
    }();
    bool insert_down = false, card_failed = false;
    u64 counted = 0;                               ///< pictures taken, ever
    std::array<std::pair<double, u64>, 3> counts{}; ///< time and `counted`, half a second apart
    u32 counter_value = ~0u;
    double sign_since = 0.0;
    CoreTrial core_trial; ///< PERF-GT7-391
    struct CardShows {
        u32 value = ~0u; ///< ~0: no number
        bool sophy = false;
        bool operator==(const CardShows&) const = default;
    };
    CardShows card_shows;
    bool card_visible = false;
    std::optional<Cards::Card> card_base; ///< without the number
    vk::Buffer card_buffer;
    u32* card_pixels = nullptr;

    /// A buffer of `pixels` pixels that this process writes and a headset picture is filled from.
    bool MakeSmallBuffer(u32 pixels, vk::Buffer& made, u32*& made_pixels) {
        const vk::Device device = g_vulkan->GetDevice();
        const auto [made_result, buffer] = device.createBuffer(
            {.size = pixels * 4, .usage = vk::BufferUsageFlagBits::eTransferSrc});
        if (made_result != vk::Result::eSuccess) {
            return false;
        }
        const auto needs = device.getBufferMemoryRequirements(buffer);
        const auto types = g_vulkan->GetPhysicalDevice().getMemoryProperties();
        constexpr auto want = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
        for (u32 type = 0; type < types.memoryTypeCount; ++type) {
            if (!(needs.memoryTypeBits >> type & 1) || (types.memoryTypes[type].propertyFlags & want) != want) {
                continue;
            }
            const auto [memory_result, memory] =
                device.allocateMemory({.allocationSize = needs.size, .memoryTypeIndex = type});
            if (memory_result != vk::Result::eSuccess) {
                continue;
            }
            void* at = nullptr;
            if (device.bindBufferMemory(buffer, memory, 0) != vk::Result::eSuccess ||
                device.mapMemory(memory, 0, VK_WHOLE_SIZE, {}, &at) != vk::Result::eSuccess) {
                return false;
            }
            made = buffer;
            made_pixels = static_cast<u32*>(at);
            return true;
        }
        return false;
    }

    /// Twice a second: the pictures of the last second. Then the card, if anything on it changed.
    void UpdateCard() {
        if (KeyPressed(VK_INSERT, insert_down)) {
            counter_on = !counter_on;
        }
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now - counts[2].first >= 0.5) {
            counts = {counts[1], counts[2], {now, counted}};
            if (counts[0].first != 0) {
                counter_value = u32(std::lround(double(counts[2].second - counts[0].second) / (now - counts[0].first)));
            }
        }
        const bool driving = sign_seconds != 0.0 && RytySophy::DrivenCars() > 0;
        if (!driving) {
            sign_since = 0.0;
        } else if (sign_since == 0.0) {
            sign_since = now;
        }
        const CardShows shows{counter_on ? counter_value : ~0u, driving && (sign_seconds < 0.0 || now - sign_since < sign_seconds)};
#ifdef RYGT_VR_DEV
        const bool title = !Cards::Test().title.empty();
#else
        constexpr bool title = false;
#endif
        card_visible = shows.value != ~0u || shows.sophy || title;
        if (!card_visible || card_failed || (shows == card_shows && card_chain.filled)) {
            return;
        }
        if (!card_base || (shows.value != ~0u) != (card_shows.value != ~0u) || shows.sophy != card_shows.sophy) {
#ifdef RYGT_VR_DEV
            if (title) {
                card_base.emplace(Cards::kTitleWidth, Cards::kTitleTop + Cards::kTitleHeight);
                Cards::Title(*card_base, Cards::Test());
            } else
#endif
                card_base.emplace(Cards::kRateWidth + 10 + Cards::kSophyWidth, Cards::kRateHeight);
            Cards::Base(*card_base, shows.value != ~0u, shows.sophy);
        }
        Cards::Card card = *card_base;
        if (shows.value != ~0u) Cards::Rate(card, shows.value);
        if (!card_pixels && !MakeSmallBuffer(card.Width() * card.Height(), card_buffer, card_pixels)) {
            card_failed = true;
            Log("no memory for the card");
            return;
        }
        std::memcpy(card_pixels, card.Pixels().data(), card.Pixels().size() * sizeof(u32));
        Picture picture;
        picture.width = card.Width();
        picture.height = card.Height();
        picture.layers = 1;
        picture.swapped = false;
        if (Fill(card_chain, picture, card_buffer)) {
            card_shows = shows;
        } else {
            card_failed = true;
        }
    }

    /// Copies a finished picture into the chain's next image.
    bool Fill(Chain& chain, const Picture& picture, vk::Buffer from_buffer = {}) {
        const Filling one{&chain, &picture, from_buffer};
        return Fill({&one, 1}) == 1;
    }
    struct Filling {
        Chain* chain;
        const Picture* picture;
        vk::Buffer from_buffer{};
    };
    /// Several at once, with one submission and one wait for the card (PERF-GT7-876). How many of them, from the first on, were done.
    size_t Fill(std::span<const Filling> all) {
        std::array<vk::Image, 2> targets{};
        size_t count = 0;
        for (; count < std::min(all.size(), targets.size()); ++count) {
            Chain& chain = *all[count].chain;
            if (!MakeChain(chain, *all[count].picture)) {
                break;
            }
            u32 at = 0;
            if (!Ok(xrAcquireSwapchainImage(chain.handle, nullptr, &at), "xrAcquireSwapchainImage")) {
                break;
            }
            XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wait.timeout = XR_INFINITE_DURATION;
            if (!Ok(xrWaitSwapchainImage(chain.handle, &wait), "xrWaitSwapchainImage")) {
                break;
            }
            targets[count] = vk::Image{chain.images[at].image};
        }
        if (count == 0) {
            return 0;
        }
        (void)copy_commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        for (size_t i = 0; i < count; ++i) {
            const Picture& picture = *all[i].picture;
            const vk::Image target = targets[i];
            const auto barrier = [&](vk::ImageLayout from, vk::ImageLayout to, vk::AccessFlags2 before,
                                     vk::AccessFlags2 after) {
                const vk::ImageMemoryBarrier2 image{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = before,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .dstAccessMask = after,
                    .oldLayout = from,
                    .newLayout = to,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = target,
                    .subresourceRange = Range(picture.layers),
                };
                copy_commands.pipelineBarrier2(
                    vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &image});
            };
            barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, {},
                    vk::AccessFlagBits2::eTransferWrite);
            const vk::ImageCopy region{.srcSubresource = Layers(picture.layers),
                                       .dstSubresource = Layers(picture.layers),
                                       .extent = {picture.width, picture.height, 1}};
            if (all[i].from_buffer) {
                const vk::BufferImageCopy whole{.imageSubresource = Layers(1), .imageExtent = {picture.width, picture.height, 1}};
                copy_commands.copyBufferToImage(all[i].from_buffer, target, vk::ImageLayout::eTransferDstOptimal, whole);
            } else {
                CmdBuf{copy_commands}.copyImage(vk::Image{picture.image}, vk::ImageLayout::eGeneral, target,
                                                vk::ImageLayout::eTransferDstOptimal, region);
            }
            barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::AccessFlagBits2::eTransferWrite,
                    vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite);
        }
        (void)copy_commands.end();
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &copy_commands};
        const vk::Device device = g_vulkan->GetDevice();
        const bool copied = copy_queue.submit(submit, fence) == vk::Result::eSuccess &&
                            device.waitForFences(fence, true, ~0ull) == vk::Result::eSuccess;
        if (!copied) {
            Log("a copy to the headset failed");
            lost = true; // the device is gone
            return 0;
        }
        (void)device.resetFences(fence);
        for (size_t i = 0; i < count; ++i) {
            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            if (!Ok(xrReleaseSwapchainImage(all[i].chain->handle, &release), "xrReleaseSwapchainImage")) {
                return i;
            }
            all[i].chain->filled = true;
        }
        return count;
    }

    // --- The menus' panel (FEAT-GT7-318) ---
    // A quad layer looks coarse: the headset's compositor draws it into a view of few pixels. So the panel
    // is drawn here into the same four views as a race's eyes, at the headset's density where they look.

    static constexpr float kPanelHalf = 1.2f, kPanelAway = 2.0f; // metres

    /// A picture of our own, with a view for the panel's shader.
    struct Drawn {
        Picture picture;
        vk::ImageView view;
    };

    bool MakeDrawn(Drawn& drawn, u32 width, u32 height, u32 layers, u32 levels, vk::ImageUsageFlags usage) {
        const vk::Device device = g_vulkan->GetDevice();
        Picture& picture = drawn.picture;
        if (picture.image && picture.width == width && picture.height == height) {
            return true;
        }
        if (picture.image) { // what used it was waited for
            device.destroyImageView(drawn.view);
            vmaDestroyImage(g_vulkan->GetAllocator(), picture.image, picture.memory);
            drawn = {};
        }
        const VkImageCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {width, height, 1},
            .mipLevels = levels,
            .arrayLayers = layers,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = static_cast<VkImageUsageFlags>(usage),
        };
        const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO};
        if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &allocation, &picture.image, &picture.memory, nullptr) !=
            VK_SUCCESS) {
            drawn = {};
            return false;
        }
        const auto [result, view] = device.createImageView(
            {.image = vk::Image{picture.image},
             .viewType = layers == 2 ? vk::ImageViewType::e2DArray : vk::ImageViewType::e2D,
             .format = vk::Format::eR8G8B8A8Unorm,
             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, levels, 0, layers}});
        if (result != vk::Result::eSuccess) {
            vmaDestroyImage(g_vulkan->GetAllocator(), picture.image, picture.memory);
            drawn = {};
            return false;
        }
        drawn.view = view;
        picture.width = width;
        picture.height = height;
        picture.layers = layers;
        return true;
    }

    bool MakePanelPipeline() {
        if (panel_tried) {
            return bool(panel_pipeline);
        }
        panel_tried = true;
        const vk::Device device = g_vulkan->GetDevice();
        const vk::SamplerCreateInfo sampler{.magFilter = vk::Filter::eLinear,
                                            .minFilter = vk::Filter::eLinear,
                                            .mipmapMode = vk::SamplerMipmapMode::eLinear,
                                            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
                                            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
                                            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
                                            .maxLod = VK_LOD_CLAMP_NONE};
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{
            {{0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
             {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute}}};
        const vk::DescriptorSetLayoutCreateInfo set_info{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = 2,
            .pBindings = bindings.data()};
        const vk::PushConstantRange push{vk::ShaderStageFlagBits::eCompute, 0, sizeof(PanelPush)};
        const vk::ShaderModule module = CompileSPV(VR_PANEL_COMP, device);
        vk::DescriptorSetLayout set_layout;
        if (module && device.createSampler(&sampler, nullptr, &panel_sampler) == vk::Result::eSuccess &&
            device.createDescriptorSetLayout(&set_info, nullptr, &set_layout) == vk::Result::eSuccess) {
            const vk::PipelineLayoutCreateInfo layout_info{.setLayoutCount = 1,
                                                           .pSetLayouts = &set_layout,
                                                           .pushConstantRangeCount = 1,
                                                           .pPushConstantRanges = &push};
            if (device.createPipelineLayout(&layout_info, nullptr, &panel_layout) == vk::Result::eSuccess) {
                const vk::ComputePipelineCreateInfo info{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
                    .layout = panel_layout};
                if (device.createComputePipelines({}, 1, &info, nullptr, &panel_pipeline) != vk::Result::eSuccess) {
                    panel_pipeline = nullptr;
                }
            }
        }
        device.destroyShaderModule(module);
        Log(panel_pipeline ? "the menus are drawn into the headset's views" : "the menus' panel could not be built");
        return bool(panel_pipeline);
    }

    static void Barrier(vk::CommandBuffer list, VkImage image, u32 level, u32 levels, u32 layers, vk::ImageLayout from,
                        vk::ImageLayout to) {
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .oldLayout = from,
            .newLayout = to,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk::Image{image},
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, level, levels, 0, layers}};
        list.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    }

    /// Runs what `commands` holds now and waits for it.
    bool RunCommands() {
        (void)commands.end();
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &commands};
        const vk::Device device = g_vulkan->GetDevice();
        if (queue.submit(submit, fence) != vk::Result::eSuccess ||
            device.waitForFences(fence, true, ~0ull) != vk::Result::eSuccess) {
            Log("the menus' panel could not be drawn");
            lost = true; // the device is gone
            return false;
        }
        (void)device.resetFences(fence);
        return true;
    }

    /// Takes a flat picture over as the panel's, with smaller versions of itself.
    bool LoadPanel(const Picture& flat) {
        constexpr u32 kLevels = 5;
        if (!MakePanelPipeline() ||
            !MakeDrawn(panel, flat.width, flat.height, 1, kLevels,
                       vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                           vk::ImageUsageFlagBits::eSampled)) {
            return false;
        }
        const VkImage image = panel.picture.image;
        (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        Barrier(commands, image, 0, kLevels, 1, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral);
        const vk::ImageCopy region{
            .srcSubresource = Layers(1), .dstSubresource = Layers(1), .extent = {flat.width, flat.height, 1}};
        CmdBuf{commands}.copyImage(vk::Image{flat.image}, vk::ImageLayout::eGeneral, vk::Image{image},
                                   vk::ImageLayout::eGeneral, region);
        for (u32 level = 1; level < kLevels; ++level) {
            Barrier(commands, image, level - 1, 1, 1, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral);
            const auto corner = [&](u32 of) {
                return vk::Offset3D{s32(std::max(flat.width >> of, 1u)), s32(std::max(flat.height >> of, 1u)), 1};
            };
            const vk::ImageBlit half{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, level - 1, 0, 1},
                .srcOffsets = std::array<vk::Offset3D, 2>{vk::Offset3D{0, 0, 0}, corner(level - 1)},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, level, 0, 1},
                .dstOffsets = std::array<vk::Offset3D, 2>{vk::Offset3D{0, 0, 0}, corner(level)}};
            CmdBuf{commands}.blitImage(vk::Image{image}, vk::ImageLayout::eGeneral, vk::Image{image},
                                       vk::ImageLayout::eGeneral, half, vk::Filter::eLinear);
        }
        panel.picture.swapped = flat.swapped;
        return RunCommands();
    }

    struct PanelPush {
        float turned[2][4], at[2][4], tangents[2][4], panel[4];
    };

    void DispatchPanel(const Drawn& into, const Views& views, const FocusShown& part, bool fade) {
        PanelPush push{};
        for (u32 eye = 0; eye < 2; ++eye) {
            const XrPosef& pose = views.eye[eye];
            const XrFovf& fov = views.fov[eye];
            const float left = std::tan(fov.angleLeft), right = std::tan(fov.angleRight);
            const float up = std::tan(fov.angleUp), down = std::tan(fov.angleDown);
            const float x = 0.5f / part.zoom_x, y = 0.5f / part.zoom_y;
            const std::array<float, 4> turned{pose.orientation.x, pose.orientation.y, pose.orientation.z,
                                              pose.orientation.w};
            const std::array<float, 4> at{pose.position.x, pose.position.y, pose.position.z, 0.0f};
            const std::array<float, 4> tangents{
                left + (right - left) * (part.x - x), left + (right - left) * (part.x + x),
                up + (down - up) * (part.y - y), up + (down - up) * (part.y + y)};
            std::ranges::copy(turned, push.turned[eye]);
            std::ranges::copy(at, push.at[eye]);
            std::ranges::copy(tangents, push.tangents[eye]);
        }
        push.panel[0] = kPanelHalf;
        push.panel[1] = kPanelHalf * float(panel.picture.height) / float(panel.picture.width);
        push.panel[2] = kPanelAway;
        push.panel[3] = fade ? 1.0f : 0.0f;
        Barrier(commands, into.picture.image, 0, 1, 2, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral);
        const vk::DescriptorImageInfo from{
            .sampler = panel_sampler, .imageView = panel.view, .imageLayout = vk::ImageLayout::eGeneral};
        const vk::DescriptorImageInfo to{.imageView = into.view, .imageLayout = vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 2> writes{
            {{.dstBinding = 0,
              .descriptorCount = 1,
              .descriptorType = vk::DescriptorType::eCombinedImageSampler,
              .pImageInfo = &from},
             {.dstBinding = 1,
              .descriptorCount = 1,
              .descriptorType = vk::DescriptorType::eStorageImage,
              .pImageInfo = &to}}};
        commands.bindPipeline(vk::PipelineBindPoint::eCompute, panel_pipeline);
        commands.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, panel_layout, 0, writes);
        commands.pushConstants(panel_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
        commands.dispatch((into.picture.width + 7) / 8, (into.picture.height + 7) / 8, 2);
        Barrier(commands, into.picture.image, 0, 1, 2, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral);
    }

    /// The panel as the eyes see it now, into the chains; what `views` says is where.
    bool DrawPanel(const Views& views, FocusShown& sharp) {
        const std::optional<FocusShown> aim = AimSharpView();
        const u32 side = aim ? 2048 : 4096;
        constexpr auto kUsage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc;
        if (!views.valid || !MakeDrawn(panel_wide, side, side, 2, 1, kUsage) ||
            (aim && !MakeDrawn(panel_sharp, side, side, 2, 1, kUsage))) {
            return false;
        }
        (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        DispatchPanel(panel_wide, views, {}, false);
        sharp = {};
        if (aim) {
            // Whatever the race's sharp picture is, as many pixels to a degree here as the headset asks for.
            sharp = *aim;
            const float scale = float(FocusSide()) / float(side);
            sharp.zoom_x *= scale;
            sharp.zoom_y *= scale;
            sharp.side = side;
            DispatchPanel(panel_sharp, views, sharp, true);
        }
        if (!RunCommands()) {
            return false;
        }
        panel_wide.picture.swapped = panel_sharp.picture.swapped = panel.picture.swapped;
        if (!Fill(panel_chain, panel_wide.picture)) {
            return false;
        }
        if (aim && !Fill(panel_sharp_chain, panel_sharp.picture)) {
            sharp = {};
        }
#ifdef RYGT_VR_DEV
        if (Shoot(panel_wide.picture) && aim) {
            Shoot(panel_sharp.picture, true);
        }
#endif
        return true;
    }

#ifdef RYGT_VR_DEV
    /// DIAG-GT7-443, word "flash": looks at 64 rows of each new picture, in 128 fields, and tells of one that differs from both its
    /// neighbours over a good part of the view while these are alike: a mesh that flew apart for one picture. The three go to
    /// vrtest/flash.bin (number, share, then 3 x 2 x 64 x 128 bytes of brightness).
    void LookForFlash(const Picture& picture) {
        static constexpr u32 kRows = 64, kFields = 128;
        static VkBuffer buffer{};
        static VmaAllocation memory{};
        static VmaAllocationInfo mapped{};
        static std::array<std::vector<u8>, 3> last;
        static u32 pictures = 0, found = 0;
        if (!Dev("flash") || picture.layers != 2 || picture.width < kFields || picture.width > 2048) {
            for (auto& one : last) one.clear();
            return;
        }
        if (!buffer) {
            const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                          .size = u64{2048} * 4 * kRows * 2,
                                          .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            const VmaAllocationCreateInfo host{
                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                .usage = VMA_MEMORY_USAGE_AUTO};
            if (vmaCreateBuffer(g_vulkan->GetAllocator(), &info, &host, &buffer, &memory, &mapped) != VK_SUCCESS) return;
        }
        const u32 width = picture.width, height = picture.height;
        std::vector<vk::BufferImageCopy> rows;
        for (u32 eye = 0; eye < 2; ++eye) {
            for (u32 row = 0; row < kRows; ++row) {
                rows.push_back({.bufferOffset = u64{eye * kRows + row} * width * 4,
                                .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, eye, 1},
                                .imageOffset = {0, s32((row * 2 + 1) * height / (kRows * 2)), 0},
                                .imageExtent = {width, 1, 1}});
            }
        }
        (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        commands.copyImageToBuffer(vk::Image{picture.image}, vk::ImageLayout::eGeneral, vk::Buffer{buffer}, rows);
        (void)commands.end();
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &commands};
        const vk::Device device = g_vulkan->GetDevice();
        if (queue.submit(submit, fence) != vk::Result::eSuccess ||
            device.waitForFences(fence, true, ~0ull) != vk::Result::eSuccess) return;
        (void)device.resetFences(fence);
        vmaInvalidateAllocation(g_vulkan->GetAllocator(), memory, 0, VK_WHOLE_SIZE);
        std::vector<u8> now(size_t{2} * kRows * kFields);
        const u8* const from = static_cast<const u8*>(mapped.pMappedData);
        for (size_t at = 0; at < now.size(); ++at) {
            const u32 row = u32(at / kFields), field = u32(at % kFields);
            u32 sum = 0, n = 0;
            for (u32 x = field * width / kFields; x < (field + 1) * width / kFields; ++x, ++n) {
                const u8* const pixel = from + (u64{row} * width + x) * 4;
                sum += pixel[0] + 2 * pixel[1] + pixel[2];
            }
            now[at] = u8(sum / (4 * n));
        }
        std::rotate(last.begin(), last.begin() + 1, last.end());
        last[2] = std::move(now);
        ++pictures;
        Events::g_on.store(true, std::memory_order_relaxed);
        if (pictures % 1500 == 0) Events::Print(stderr, "no flash, to compare", 150);
        Probe::Step();
        if (pictures % 1500 == 0) Probe::Print(stderr, "no flash, to compare", 5), Probe::PrintReads(stderr, 60);
        if (Dev("flashall")) { // DIAG-GT7-444: every picture, for flashtrace.py
            static std::FILE* const all = std::fopen("flashall.bin", "wb");
            if (all) {
                const u32 head[2]{pictures, u32(picture.sequence)};
                std::fwrite(head, sizeof(head), 1, all);
                std::fwrite(last[2].data(), last[2].size(), 1, all);
                std::fflush(all);
            }
        }
        if (last[0].empty() || last[1].empty()) return;
        u32 odd = 0;
        for (size_t at = 0; at < last[2].size(); ++at) {
            const int a = last[0][at], b = last[1][at], c = last[2][at];
            odd += std::abs(b - a) > 24 && std::abs(b - c) > 24 && std::abs(a - c) < 12;
        }
        if (odd * 50 > last[2].size()) { // 2 %
            Log("flash %u in picture %u: %.1f %% of the view for one picture%s", ++found, pictures, 100.0 * odd / double(last[2].size()),
                !Ab::g_on ? "" : Ab::g_side.load(std::memory_order_relaxed) ? " (NEW side)" : " (old side)"); // DIAG-GT7-775
            Events::Print(stderr, "before a flash", 150);
            Probe::Print(stderr, "before a flash", 5);
            Probe::PrintReads(stderr, 60);
            static std::FILE* const out = std::fopen("flash.bin", "wb");
            if (out) {
                const u32 head[2]{pictures, odd};
                std::fwrite(head, sizeof(head), 1, out);
                for (const auto& one : last) std::fwrite(one.data(), one.size(), 1, out);
                std::fflush(out);
            }
        }
    }
    /// Word `farmap`: each far shadow map once, 16 bits a texel, to <SHADGT_VR_TEST>.far<n>-<side>.
    void SaveFarMaps() {
        static bool saved = false;
        if (saved || !Dev("farmap")) {
            return;
        }
        saved = true;
        std::vector<std::pair<u64, u32>> maps;
        {
            std::scoped_lock lock{g_far_mutex};
            maps = g_far_maps;
        }
        for (u32 n = 0; n < maps.size(); ++n) {
            const auto [image, side] = maps[n];
            const u64 size = u64{side} * side * 2;
            const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                                          .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            const VmaAllocationCreateInfo host{
                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                .usage = VMA_MEMORY_USAGE_AUTO};
            VkBuffer buffer{};
            VmaAllocation memory{};
            VmaAllocationInfo mapped{};
            if (vmaCreateBuffer(g_vulkan->GetAllocator(), &info, &host, &buffer, &memory, &mapped) != VK_SUCCESS) return;
            (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
            commands.copyImageToBuffer(
                vk::Image{reinterpret_cast<VkImage>(image)}, vk::ImageLayout::eGeneral, vk::Buffer{buffer},
                vk::BufferImageCopy{.imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eDepth, .layerCount = 1},
                                    .imageExtent = {side, side, 1}});
            (void)commands.end();
            const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &commands};
            const vk::Device device = g_vulkan->GetDevice();
            if (queue.submit(submit, fence) == vk::Result::eSuccess &&
                device.waitForFences(fence, true, ~0ull) == vk::Result::eSuccess) {
                (void)device.resetFences(fence);
                vmaInvalidateAllocation(g_vulkan->GetAllocator(), memory, 0, VK_WHOLE_SIZE);
                const std::string path = std::string{std::getenv("SHADGT_VR_TEST")} + ".far" + std::to_string(n) + "-" + std::to_string(side);
                if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(mapped.pMappedData, size, 1, file);
                    std::fclose(file);
                }
            }
            vmaDestroyBuffer(g_vulkan->GetAllocator(), buffer, memory);
        }
    }
    /// Writes a picture as it goes to the headset: width, height, layers, then its bytes.
    bool Shoot(const Picture& picture, bool with_last = false) {
        static u32 number = 0;
        static std::chrono::steady_clock::time_point last{};
        const auto now = std::chrono::steady_clock::now();
#ifdef RYGT_VR_DEV
        // SHADGT_VR_SHOOT_AT=3,12.5: also at these seconds of the race's clock, so that two runs show the same place.
        static std::vector<double> at = [] {
            std::vector<double> all;
            if (const char* v = std::getenv("SHADGT_VR_SHOOT_AT")) {
                for (char* end{}; *v; v = *end ? end + 1 : end) all.push_back(std::strtod(v, &end));
            }
            return all;
        }();
        const double race_second = static_cast<double>(g_run_steps.load()) / std::max(RaceRefreshRate(), 60u);
        const bool due = !with_last && !at.empty() && race_second >= at.front();
        if (due) {
            Log("a picture at %.2f s of the race%s", race_second, !Ab::g_on ? "" : Ab::g_side.load(std::memory_order_relaxed) ? " (new side)" : " (old side)");
            at.erase(at.begin());
        }
#else
        constexpr bool due = false;
#endif
        if (!with_last && !due && (!Dev("shots") || now - last < std::chrono::milliseconds(Dev("burst") ? 0 : 1500))) {
            return false;
        }
        last = now;
        const u64 size = u64{picture.width} * picture.height * picture.layers * 4;
        const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                      .size = size,
                                      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        const VmaAllocationCreateInfo host{
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO};
        VkBuffer buffer{};
        VmaAllocation memory{};
        VmaAllocationInfo mapped{};
        if (vmaCreateBuffer(g_vulkan->GetAllocator(), &info, &host, &buffer, &memory, &mapped) !=
            VK_SUCCESS) {
            return false;
        }
        (void)commands.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        commands.copyImageToBuffer(
            vk::Image{picture.image}, vk::ImageLayout::eGeneral, vk::Buffer{buffer},
            vk::BufferImageCopy{.imageSubresource = Layers(picture.layers),
                                .imageExtent = {picture.width, picture.height, 1}});
        (void)commands.end();
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &commands};
        const vk::Device device = g_vulkan->GetDevice();
        if (queue.submit(submit, fence) == vk::Result::eSuccess &&
            device.waitForFences(fence, true, ~0ull) == vk::Result::eSuccess) {
            (void)device.resetFences(fence);
            vmaInvalidateAllocation(g_vulkan->GetAllocator(), memory, 0, VK_WHOLE_SIZE);
            const std::string path =
                std::string{std::getenv("SHADGT_VR_TEST")} + "." + std::to_string(number++) + ".raw";
            if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
                const u32 head[4]{picture.width, picture.height, picture.layers, u32(picture.swapped) | u32(picture.code_bit + 1) << 8};
                std::fwrite(head, sizeof(head), 1, file);
                std::fwrite(mapped.pMappedData, size, 1, file);
                std::fclose(file);
            }
        }
        vmaDestroyBuffer(g_vulkan->GetAllocator(), buffer, memory);
        return true;
    }
#endif

    /// FEAT-GT7-306 (SHADGT_VR_SMOOTH=1, with SHADGT_VR_HALF_RATE=1; word `smooth`): in stereo the runtime
    /// gets a frame only when there is a new picture, not the old one again at each refresh. It then sees a
    /// program at half the rate, for which Varjo's motion smoothing makes the pictures in between.
    static bool Smooth() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_SMOOTH");
            return env && (env[0] == '1' || env[0] == '2');
        }();
        return on || Dev("smooth");
    }
    /// SHADGT_VR_SMOOTH=2 (PERF-GT7-316): waits for the picture between xrBeginFrame and xrEndFrame, as a program
    /// does that needs two refreshes for a frame, and not before xrWaitFrame, where it looks idle.
    static bool SmoothInside() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_SMOOTH");
            return env && env[0] == '2';
        }();
        return on;
    }

    bool NewPicture() const {
        std::scoped_lock lock{g_pictures_mutex};
        if (!g_timeline) {
            return false;
        }
        const auto [result, done] = g_vulkan->GetDevice().getSemaphoreCounterValue(g_timeline);
        return result == vk::Result::eSuccess && std::ranges::any_of(g_pictures, [&](const Picture& picture) {
            return picture.sequence > shown && picture.tick != 0 && picture.tick <= done;
        });
    }

    /// Not for long: the runtime has to hear from us in stalls too.
    void AwaitPicture() const {
        if (!show_eyes || !Smooth() || RacePictureLimit() == 0) {
            return;
        }
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(30);
        while (!NewPicture() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }

    /// PERF-GT7-357 (SHADGT_VR_IN_ORDER=0: off): in stereo at the full rate the pictures are shown in
    /// their order, with at most one left waiting. Always the newest lost 9 of the game's 87 a second: two
    /// finished within one refresh, one was dropped, and the next refresh had none.
    static bool InOrder() {
        static const bool on = [] {
            const char* const env = std::getenv("SHADGT_VR_IN_ORDER");
            return !env || env[0] != '0';
        }();
        return on;
    }

    /// GFX-GT7-368 (EvenMotion): the race moves on in whole refreshes, one or two a picture. Shown
    /// as soon as they were ready, up to a third of the pictures came a refresh too early or too late for how
    /// far the cars had moved. Now each is shown at its own refresh: its steps and a fixed delay.

    /// A picture became ready `lag` refreshes after its steps. The delay is the least that all but two of the
    /// last 90 keep.
    void NoteLag(s64 lag) {
        lags[lag_count++ % lags.size()] = lag;
        const size_t n = std::min<size_t>(lag_count, lags.size());
        // The count started over, or the race stood still for a while: start over too.
        s64 recent = lag;
        for (size_t i = 1; i <= std::min<size_t>(n, 8); ++i) {
            recent = std::max(recent, lags[(lag_count - i) % lags.size()]);
        }
        if (lag_count == 1 || lag > delay + 3 || (n >= 8 && recent + 2 <= delay)) {
            lags[0] = lag;
            lag_count = 1;
            lower_for = 0;
            delay = recent;
            return;
        }
        std::array<s64, 90> sorted = lags;
        std::sort(sorted.begin(), sorted.begin() + n, std::greater<>());
        const s64 wanted = sorted[std::min<size_t>(n - 1, 2)];
        if (wanted > delay) {
            delay = wanted;
            lower_for = 0;
            ++delay_changes;
        } else if (n == lags.size() && wanted < delay) {
            // PERF-GT7-876: it rises at once and falls only after this many pictures that would all have kept the lower one.
            if (++lower_for > (Ab::Side('9') ? DelayKeep() : 0)) {
                delay = wanted;
                lower_for = 0;
                ++delay_changes;
            }
        } else {
            lower_for = 0;
        }
    }
    /// SHADGT_VR_DELAY_KEEP=<pictures>, 0: falls as soon as 90 in a row keep the lower one. Near the limit it went up and down about
    /// every other second, and each change is a jump of a step.
    static u32 DelayKeep() {
        static const u32 keep = [] {
            const char* const env = std::getenv("SHADGT_VR_DELAY_KEEP");
            return env && *env ? u32(std::min(std::strtoul(env, nullptr, 10), 9000ul)) : 0u;
        }();
        return keep;
    }

    /// PERF-GT7-876 (SHADGT_VR_WAIT_LATE_MS=<0..3>): finished pictures were looked for once, right after xrWaitFrame. One due now that
    /// was a millisecond late waited for the next refresh. The headset's software leaves room: a copy takes 3 of 11 ms.
    static double WaitLateMs() {
        static const double most = [] {
            const char* const env = std::getenv("SHADGT_VR_WAIT_LATE_MS");
            return env && *env ? std::clamp(std::strtod(env, nullptr), 0.0, 3.0) : 0.0;
        }();
        return most;
    }
    void AwaitDue() {
        if (WaitLateMs() <= 0.0 || !show_eyes || !InOrder() || !EvenMotion() || RacePictureLimit() != 0 || lag_count == 0 || !Ab::Side('6')) {
            return;
        }
        vk::Semaphore timeline;
        u64 tick = 0;
        {
            std::scoped_lock lock{g_pictures_mutex};
            if (!g_timeline) {
                return;
            }
            const auto [result, done] = g_vulkan->GetDevice().getSemaphoreCounterValue(g_timeline);
            if (result != vk::Result::eSuccess) {
                return;
            }
            for (const Picture& picture : g_pictures) {
                if (picture.sequence <= shown || picture.tick == 0 || picture.layers != 2 || picture.views.steps == 0 ||
                    s64(picture.views.steps) + delay > s64(refresh)) {
                    continue; // shown, not handed to the card yet, or not due
                }
                if (picture.tick <= done) {
                    return; // there is one to show
                }
                tick = tick == 0 ? picture.tick : std::min(tick, picture.tick);
            }
            timeline = g_timeline;
        }
        if (tick == 0) {
            return;
        }
        if (*std::ranges::max_element(copies_took) > 4.5) { // a wait and a slow copy could miss the refresh
            ++waits_left_out;
            return;
        }
        const auto from = std::chrono::steady_clock::now();
        const vk::SemaphoreWaitInfo info{.semaphoreCount = 1, .pSemaphores = &timeline, .pValues = &tick};
        const bool in_time = g_vulkan->GetDevice().waitSemaphores(&info, u64(WaitLateMs() * 1e6)) == vk::Result::eSuccess;
        ++waits, waits_won += in_time;
        waits_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        // TakePicture looks again and notes its lag as this refresh: the delay does not rise for it.
    }

    /// Shows a picture the GPU finished and that was not shown yet: the next one (PERF-GT7-357) or the newest.
    void TakePicture() {
        if (Dev("nofill")) {
            return;
        }
        ++held;
        if (show_eyes && held < 2 && RacePictureLimit() != 0 && !Smooth()) {
            return; // each picture for two refreshes
        }
        Picture* newest = nullptr;
        {
            std::scoped_lock lock{g_pictures_mutex};
            if (!g_timeline) {
                return;
            }
            const auto [result, done] = g_vulkan->GetDevice().getSemaphoreCounterValue(g_timeline);
            if (result != vk::Result::eSuccess) {
                return;
            }
            const u64 finished = done;
            std::erase_if(g_retired, [&](const Retired& old) {
                if (old.tick > finished) {
                    return false;
                }
                if (old.view) {
                    g_vulkan->GetDevice().destroyImageView(vk::ImageView{old.view});
                }
                vmaDestroyImage(g_vulkan->GetAllocator(), old.image, old.memory);
                return true;
            });
            std::array<Picture*, std::tuple_size_v<decltype(g_pictures)>> ready{};
            size_t count = 0;
            for (Picture& picture : g_pictures) {
                if (picture.sequence > shown && picture.tick != 0 && picture.tick <= finished) {
                    ready[count++] = &picture;
                }
            }
            if (count == 0) {
                return;
            }
            std::ranges::sort(ready.begin(), ready.begin() + count, {}, &Picture::sequence);
            if (const u64 last = ready[count - 1]->sequence; last > made_to) {
                made += last - made_to;
                made_to = last;
            }
            const bool in_order = show_eyes && InOrder() && RacePictureLimit() == 0 && ready[0]->layers == 2;
            newest = ready[in_order && count > 1 ? count - 2 : count - 1];
            if (in_order && EvenMotion() && ready[0]->views.steps != 0) {
                for (size_t i = 0; i < count; ++i) {
                    if (ready[i]->sequence > judged) {
                        judged = ready[i]->sequence;
                        NoteLag(s64(refresh) - s64(ready[i]->views.steps));
                    }
                }
                newest = nullptr;
                for (size_t i = 0; i < count; ++i) {
                    if (s64(ready[i]->views.steps) + delay <= s64(refresh)) {
                        newest = ready[i];
                    }
                }
                waiting += newest != ready[count - 1];
                if (!newest) {
                    return; // its refresh is still to come
                }
            } else {
                waiting += in_order && count > 1;
            }
            // GFX-GT7-437: a race's first eye pictures have no sharp view yet. Shown, the headset went from the menu's
            // panel to a soft picture and then jumped to the sharp one.
            if (show_eyes) without_sharp = 0;
            else if (newest->layers == 2 && FocusSide() != 0 && newest->shown.side == 0 && !Dev("softstart") && ++without_sharp < 180) return;
            newest->reading = true; // the recorder leaves it alone
        }
        const bool eyes = newest->layers == 2;
        const bool drawn = !eyes && LoadPanel(*newest);
        panel_shown = drawn;
        const auto copying = std::chrono::steady_clock::now();
        Picture sharp_picture;
        sharp_picture.image = newest->sharp;
        sharp_picture.width = sharp_picture.height = newest->shown.side;
        sharp_picture.layers = 2;
        sharp_picture.swapped = newest->swapped;
        const std::array<Filling, 2> both{{{eyes ? &eye_chain : &flat_chain, newest}, {&sharp_chain, &sharp_picture}}};
        const size_t wanted_copies = drawn ? 0 : eyes && newest->shown.side != 0 ? 2 : 1;
        size_t copies = 0;
        if (wanted_copies == 2 && WaitLateMs() > 0.0 && Ab::Side('6')) { // PERF-GT7-876: the time it waits comes out of this, too
            copies = Fill(both);
        } else {
            while (copies < wanted_copies && Fill({&both[copies], 1}) == 1) ++copies;
        }
        if (drawn || copies != 0) {
            copies_took[copies_at++ % copies_took.size()] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - copying).count();
            sharp_shown = {};
            if (copies == 2) {
                sharp_shown = newest->shown;
            }
            show_eyes = eyes;
            const XrFovf& seen = newest->views.fov[0];
            const float high = std::tan(seen.angleUp) - std::tan(seen.angleDown);
            g_monitor_aspect = eyes && high > 0.0f ? 2.0f * (std::tan(seen.angleRight) - std::tan(seen.angleLeft)) / high : 0.0f;
            ++taken, ++counted;
            ++holds[std::clamp(held, 1u, 4u) - 1];
            if (eyes && eye_views.steps != 0) {
                const s64 moved = s64(newest->views.steps - eye_views.steps) - s64(refresh - shown_at);
                ++moves[std::clamp<s64>(moved, -2, 2) + 2];
            }
            held = 0;
            shown_at = refresh;
#ifdef RYGT_VR_DEV
            if (eyes) HudLog::PictureShown(newest->views.picture, refresh, newest->views.steps != 0 ? s64(refresh) - s64(newest->views.steps) - delay : 0);
#endif
            if (eyes) {
                eye_views = newest->views;
                if (eye_views.newest_time != 0) { // PERF-GT7-875: a slow mean, so that the constant part moves unseen
                    age_count = std::min(age_count + 1, 512u);
                    usual_age += (std::clamp(double(last_time - eye_views.newest_time) * 1e-6, 0.0, 60.0) - usual_age) / age_count;
                }
            }
        }
#ifdef RYGT_VR_DEV
        LookForFlash(*newest);
        SaveFarMaps();
        if (Shoot(*newest) && newest->shown.side != 0) {
            Picture sharp;
            sharp.image = newest->sharp;
            sharp.width = sharp.height = newest->shown.side;
            sharp.layers = 2;
            sharp.swapped = newest->swapped;
            sharp.code_bit = newest->code_bit;
            Shoot(sharp, true);
            const FocusShown& s = newest->shown;
            Log("sharp picture: around %.6f %.6f, enlarged %.4f %.4f", s.x, s.y, s.zoom_x, s.zoom_y);
        }
#endif
        shown = newest->sequence;
        std::scoped_lock lock{g_pictures_mutex};
        newest->reading = false;
    }

    /// DIAG-GT7-877, and SHADGT_VR_LOCK_CLOCK: the race's clock is only steered while it makes a tick for each of the headset's refreshes.
    void KeepPace(s64 delay_was) {
        g_finish_watch.Take(just_finished);
        if (!show_eyes) {
            pace.Clear();
            return;
        }
        pace.Take(just_finished);
        pace.Judge(refresh, delay_was);
        if (!Pace::LockWanted()) return;
        const double ticks = refresh_length * 1e-9 * RaceRefreshRate(); // in one refresh of the headset
        if (EvenMotion() && InOrder() && RacePictureLimit() == 0 && lag_count != 0 && std::abs(ticks - 1.0) < 0.005 && Ab::Side('0')) {
            // How long before the look, from a model of this: 2 ms with the delay as it was, 7 with one that is held longer.
            pace.Steer(delay, DelayKeep() != 0 && Ab::Side('9') ? 7.0 : 2.0);
        } else {
            pace.Hold();
        }
    }

    void Frame() {
        XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState state{XR_TYPE_FRAME_STATE};
        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
        if (!SmoothInside()) {
            AwaitPicture();
        }
        const auto waits_from = std::chrono::steady_clock::now();
        if (!Ok(xrWaitFrame(session, &wait, &state), "xrWaitFrame") ||
            !Ok(xrBeginFrame(session, &begin), "xrBeginFrame")) {
            lost = true;
            return;
        }
        // DIAG-GT7-815: how long the headset's software holds this thread, and whether it shows the pictures at all.
        const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waits_from).count();
        wait_sum += waited, wait_most = std::max(wait_most, waited), not_shown += !state.shouldRender;
        if (KeyPressed(VK_HOME, home_down) || g_recentre_asked.exchange(false, std::memory_order_relaxed)) {
            recentre = true;
        }
        if (recentre) {
            Recentre(state.predictedDisplayTime);
        }
        Report();
        // Refreshes so far, the missed ones too.
        const double period = state.predictedDisplayPeriod > 0 ? double(state.predictedDisplayPeriod) : 1e9 / 90;
        // FIX-GT7-814: a frame counts as one refresh, and one more as soon as the late parts of the frames before it make up a
        // whole one. Rounded each by itself, frames 1.44 refreshes long (a headset in use, the card full) counted as one
        // each: 695 in 10 s for 900. The race's steps ran ahead of the count, and finished pictures waited for refreshes
        // long gone. The length is the shortest told: a late runtime tells a longer one.
        refresh_length = refresh_length == 0 ? period : std::min(refresh_length, period);
        period_least = period_least == 0 ? period : std::min(period_least, period);
        period_most = std::max(period_most, period);
        u64 whole = 1;
        if (last_time != 0) {
            refresh_part += double(state.predictedDisplayTime - last_time) / refresh_length - 1.0;
            if (refresh_part >= 1.0) {
                whole += u64(refresh_part);
                refresh_part -= std::floor(refresh_part);
            } else if (refresh_part <= -1.0) {
                whole = 0;
                refresh_part = std::max(refresh_part + 1.0, -1.0);
            }
        }
        refresh += whole;
        last_time = state.predictedDisplayTime;
        // What the game draws with this shows about two of its frames later.
        Locate(state.predictedDisplayTime + (show_eyes ? kAhead : 0), state.predictedDisplayTime);
        NoteWorn(state.predictedDisplayTime);
        if (SmoothInside()) {
            AwaitPicture();
        }
#ifdef RYGT_VR_DEV
        SideCount* const side = SideNow();
        const std::array<u32, 5> moves_were = moves;
        const u32 delays_were = delay_changes, taken_were = taken, waits_were = waits, won_were = waits_won;
#endif
        const s64 delay_was = delay;
        if (Pace::On() && show_eyes) {
            if (display_from == 0) display_from = last_time;
            pace.Look(refresh, whole, Pace::Now(), double(last_time - display_from) * 1e-6, refresh_length * 1e-6);
        }
        AwaitDue();
        const auto taking = std::chrono::steady_clock::now();
        TakePicture();
        const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - taking).count();
        if (Pace::On()) KeepPace(delay_was);
        ++take_count, take_sum += took, take_most = std::max(take_most, took), take_long += took > 6.0;
        if (show_eyes && eye_views.time != 0) {
            const double late = double(state.predictedDisplayTime - eye_views.time) * 1e-6;
            late_sum += late, late_squares += late * late, ++late_count;
#ifdef RYGT_VR_DEV
            if (side) side->age += late, side->age_squares += late * late, ++side->ages;
#endif
        }
#ifdef RYGT_VR_DEV
        if (side) {
            side->passed += whole, ++side->used, side->pictures += taken - taken_were, side->repeats += taken == taken_were, side->delays += delay_changes - delays_were;
            side->slow += took > 6.0, side->waits += waits - waits_were, side->waits_won += waits_won - won_were;
            for (size_t i = 0; i < moves.size(); ++i) side->wrong += i != 2 ? moves[i] - moves_were[i] : 0;
        }
#endif

        UpdateCard();
#ifdef RYGT_VR_DEV
        g_places.Set(Ab::Side('p'));
#endif
        core_trial.Step(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(), counted,
                        show_eyes);
        Views seen = eye_views;
        FocusShown sharp_part = sharp_shown;
        bool panel_drawn = false;
        if (state.shouldRender && !show_eyes && panel_shown) {
            {
                std::scoped_lock lock{g_views_mutex};
                seen = g_views;
            }
            panel_drawn = DrawPanel(seen, sharp_part);
        }
        const Chain& wide_chain = panel_drawn ? panel_chain : eye_chain;
        const Chain& middle_chain = panel_drawn ? panel_sharp_chain : sharp_chain;
        std::array<XrCompositionLayerProjectionView, 4> eyes{}; // the last two: the sharp part, if it goes along
        XrCompositionLayerProjection stereo{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        std::array<XrCompositionLayerProjectionView, 2> sharp_eyes{};
        XrCompositionLayerProjection sharp{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        XrCompositionLayerQuad flat{XR_TYPE_COMPOSITION_LAYER_QUAD}, card{XR_TYPE_COMPOSITION_LAYER_QUAD};
        std::array<const XrCompositionLayerBaseHeader*, 3> layers{};
        u32 layer_count = 0;
        if (state.shouldRender && (show_eyes || panel_drawn) && wide_chain.filled && seen.valid) {
            for (u32 eye = 0; eye < 2; ++eye) {
                eyes[eye] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
                eyes[eye].pose = seen.eye[eye];
                eyes[eye].fov = seen.fov[eye];
                eyes[eye].subImage.swapchain = wide_chain.handle;
                eyes[eye].subImage.imageRect.extent = {s32(wide_chain.width), s32(wide_chain.height)};
                eyes[eye].subImage.imageArrayIndex = eye;
            }
            stereo.space = space;
            stereo.viewCount = 2;
            stereo.views = eyes.data();
            layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&stereo);
            if (g_four_views) {
                // There have to be four. Without a sharp picture the wide one does for both.
                eyes[2] = eyes[0];
                eyes[3] = eyes[1];
                stereo.viewCount = 4;
            }
            if (sharp_part.side != 0 && !Dev("nosharp")) {
                // The middle part of the same view again, over it.
                for (u32 eye = 0; eye < 2; ++eye) {
                    sharp_eyes[eye] = eyes[eye];
                    const XrFovf& fov = eyes[eye].fov;
                    const auto part = [](float from, float to, float at) {
                        return std::atan(std::tan(from) + (std::tan(to) - std::tan(from)) * at);
                    };
                    const float x = 0.5f / sharp_part.zoom_x, y = 0.5f / sharp_part.zoom_y;
                    sharp_eyes[eye].fov = {part(fov.angleLeft, fov.angleRight, sharp_part.x - x),
                                           part(fov.angleLeft, fov.angleRight, sharp_part.x + x),
                                           part(fov.angleUp, fov.angleDown, sharp_part.y - y),
                                           part(fov.angleUp, fov.angleDown, sharp_part.y + y)};
                    sharp_eyes[eye].subImage.swapchain = middle_chain.handle;
                    sharp_eyes[eye].subImage.imageRect.extent = {s32(middle_chain.width), s32(middle_chain.height)};
                }
                if (g_four_views) {
                    eyes[2] = sharp_eyes[0];
                    eyes[3] = sharp_eyes[1];
                }
                sharp.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                   XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
                sharp.space = space;
                sharp.viewCount = 2;
                sharp.views = sharp_eyes.data();
                if (!g_four_views) {
                    layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&sharp);
                }
            }
        } else if (state.shouldRender && !show_eyes && !panel_shown && flat_chain.filled) {
            flat.space = space;
            flat.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            flat.subImage.swapchain = flat_chain.handle;
            flat.subImage.imageRect.extent = {s32(flat_chain.width), s32(flat_chain.height)};
            flat.pose = {{0, 0, 0, 1}, {0, 0, -kPanelAway}};
            flat.size = {2.0f * kPanelHalf, 2.0f * kPanelHalf * float(flat_chain.height) / float(flat_chain.width)};
            layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&flat);
        }
        if (layer_count != 0 && card_visible && card_chain.filled && !card_failed && !Dev("nocounter")) {
            card.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                              XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
            card.space = head;
            card.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            card.subImage.swapchain = card_chain.handle;
            card.subImage.imageRect.extent = {s32(card_chain.width), s32(card_chain.height)};
            card.size = {kCardPixel * float(card_chain.width), kCardPixel * float(card_chain.height)};
            card.pose = {{0, 0, 0, 1}, {kCardLeft + 0.5f * card.size.width, kCardTop - 0.5f * card.size.height, -1.0f}};
            layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&card);
        }
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = state.predictedDisplayTime;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        end.layerCount = layer_count;
        end.layers = layer_count != 0 ? layers.data() : nullptr;
        const auto ends_from = std::chrono::steady_clock::now();
        if (!Ok(xrEndFrame(session, &end), "xrEndFrame") && ++failed_frames > 100) {
            lost = true;
        }
        const double ended = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ends_from).count();
        end_sum += ended, end_most = std::max(end_most, ended);
    }

    /// Stereo in a race and its pause menu, the normal picture elsewhere. The race module also runs behind
    /// the menu before a race, after the finish and in replays: in VR mode the game draws those as a
    /// small flat picture over the old one, with its menus on top.
    void DriveGame() {
        const auto now = std::chrono::steady_clock::now();
        if (const u64 frames = RytyGt7RaceFrames(); frames != race_frames) {
            race_frames = frames;
            race_seen = now;
        }
        bool want = g_running.load(std::memory_order_relaxed) && RytyGt7RaceOnTrack() &&
                          now - race_seen < std::chrono::milliseconds(250);
        if (Dev("off")) {
            want = false;
        } else if (!want && Dev("keep")) {
            return;
        }
        if (want != wanted) {
            wanted = want;
            since = now;
        }
        // A display request of the game's own (a Retry can bring one) turns VR off and leaves the
        // no-headset flag on: then stereo is asked for again.
        const bool on = g_game[kNoHeadset] != 0 && (g_game[kVrOn] != 0 || !want);
        UseOneCpuHalf(on && want);
        // On during the countdown, off at once.
        if ((want && now - since < std::chrono::milliseconds(300)) || now < next_request ||
            on == want) {
            return;
        }
        if (RequestStereo(want) && want) {
            recentre = true;
        }
        next_request = now + std::chrono::milliseconds(want ? 3000 : 100);
    }

    static constexpr XrDuration kAhead = 20'000'000; // ns

    u32 family, index;
    u32 copy_family, copy_index; ///< PERF-GT7-369: the finished pictures' way to the headset
    XrSession session = XR_NULL_HANDLE;
    XrSpace room = XR_NULL_HANDLE, space = XR_NULL_HANDLE, head = XR_NULL_HANDLE;
    XrActionSet actions = XR_NULL_HANDLE;
    XrSpace gaze = XR_NULL_HANDLE;
    bool told_gaze = false;
    vk::Queue queue, copy_queue;
    vk::CommandPool pool, copy_pool;
    vk::CommandBuffer commands, copy_commands;
    vk::Fence fence;
    Chain eye_chain, flat_chain, sharp_chain, panel_chain, panel_sharp_chain, card_chain;
    Drawn panel, panel_wide, panel_sharp;
    bool panel_tried = false, panel_shown = false;
    vk::Sampler panel_sampler;
    vk::PipelineLayout panel_layout;
    vk::Pipeline panel_pipeline;
    FocusShown sharp_shown; ///< what the sharp chain's newest image shows; no side: nothing
    Views eye_views;
    bool show_eyes = false, told_views = false, lost = false, wanted = false;
    bool recentre = false, centred = false, home_down = false;
    // FIX-GT7-896 (NoteWorn): the headset was taken off, and more than 30 cm from the middle; it is on again and comes to rest.
    bool away = false, far_away = false, settling = false;
    bool focused = false;                      ///< the session's state, as Poll last heard it
    XrPosef still_at{{0, 0, 0, 1}, {0, 0, 0}}; ///< the head, since `still_since` (0: not known)
    XrTime still_since = 0, settles_from = 0, worn_at = 0;
    XrTime worn_views = 0;                     ///< the time of the last place that was looked at
    u32 failed_frames = 0, frames = 0, taken = 0;
    u64 waiting = 0; ///< refreshes that left a finished picture for the next one (PERF-GT7-357)
    u64 made = 0, made_to = 0; ///< the pictures the GPU finished, shown or not, and the last one counted
    u32 held = 0;                 ///< headset frames the newest picture has been up
    u32 without_sharp = 0;        ///< refreshes a race's first eye pictures waited for the sharp view (GFX-GT7-437)
    std::array<u32, 4> holds{};   ///< pictures by that, since the last report
    u64 refresh = 0;              ///< refreshes so far (GFX-GT7-368)
    u64 shown_at = 0;             ///< the refresh the newest picture was first shown at
    XrTime last_time = 0;
    double refresh_length = 0, refresh_part = 0; ///< ns; how late the frames since the last whole refresh were (FIX-GT7-814)
    double period_least = 0, period_most = 0;    ///< ns a refresh, as told since the last report
    double wait_sum = 0, wait_most = 0, end_sum = 0, end_most = 0; ///< ms in the headset's software (DIAG-GT7-815)
    u32 not_shown = 0;                           ///< frames it does not show: nobody wears it
    u64 refresh_told = 0;
    u64 judged = 0;               ///< the last picture whose lag was noted
    std::array<s64, 90> lags{};   ///< refreshes between pictures' steps and the GPU finishing them
    size_t lag_count = 0;
    s64 delay = 0;                ///< refreshes from a picture's steps to showing it
    u32 delay_changes = 0;
    u32 lower_for = 0;            ///< pictures in a row that a lower delay would have done for (PERF-GT7-876)
    std::array<double, 3> copies_took{}; ///< ms, the last pictures' copies to the headset
    size_t copies_at = 0;
    u32 waits = 0, waits_won = 0, waits_left_out = 0;
    double waits_ms = 0;
    double take_sum = 0, take_most = 0; ///< ms a refresh spent on taking a picture over
    u32 take_count = 0;
    u32 take_long = 0;                  ///< refreshes that spent over 6
    /// Pictures by the race's steps since the one before, less the refreshes that one was shown for: 0 is
    /// even motion, anything else a jump.
    std::array<u32, 5> moves{};
    double late_sum = 0, late_squares = 0; ///< ms from the time the head was located for to the refresh
    u32 late_count = 0;
    Pace::Keeper pace; ///< DIAG-GT7-877
    std::vector<Pace::Finished> just_finished;
    XrTime display_from = 0;
    double usual_age = 20; ///< ms before a picture's refresh that the newest place of the head was for (PERF-GT7-875)
    u32 age_count = 32;
    double ahead_ms = 0, ahead_most = 0, ahead_lead = 0;
    u32 ahead_count = 0;
#ifdef RYGT_VR_DEV
    HeadsAhead ahead_before;
    std::array<double, 2> apart_same{}, apart_next{}; ///< mm, degrees
    u32 apart_count = 0;
    std::array<std::array<SideCount, 2>, kSideLetters.size()> side_counts{};
    char side_what = 0;
    bool side_new = false;
    u64 side_since = 0;
#endif
    u64 shown = 0, race_frames = 0;
    std::chrono::steady_clock::time_point since{}, next_request{}, race_seen{},
        reported{};
};

} // namespace

#ifdef RYGT_VR_DEV
bool DevWord(const char* word) {
    return Dev(word);
}
#endif
bool FrameJitter(float& x, float& y) {
    if (Jitter() <= 0.0f) return false;
    x = g_frame_jitter_x.load(std::memory_order_relaxed);
    y = g_frame_jitter_y.load(std::memory_order_relaxed);
    return true;
}

float TaaShareWanted() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_TAA_SHARE");
        return env && *env ? std::clamp(static_cast<float>(std::atof(env)), 0.0f, 1.0f) : 0.12f;
    }();
    return wanted;
}

float TaaMark() { // vr_taa.frag's c[5]
    return Dev("nocount") ? 3.0f : 2.0f;
}

/// GFX-GT7-798 (SHADGT_VR_GLINT, 1 to 64): how bright a small light may be before vr_taa.frag's mean takes it for one picture's noise.
/// It presses bright values below 1, so a glint of three pixels on paint or chrome weighs no more than the paint beside it and goes out.
float GlintKnee() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_GLINT");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 1.0f, 64.0f) : 1.0f;
    }();
#ifdef RYGT_VR_DEV
    if (Dev("noglint")) return 1.0f;
    if (Dev("glint16")) return 16.0f;
    if (Dev("glint32")) return 32.0f;
#endif
    return wanted;
}

/// GFX-GT7-445: 1: beside the sun vr_taa.frag blends as the game does; SHADGT_VR_SUN_TAA=0, word "suntaa": 0, not so.
float SunAsGame() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SUN_TAA");
        return env && env[0] == '0' ? 0.0f : 1.0f;
    }();
#ifdef RYGT_VR_DEV
    if (Dev("suntaa")) return 0.0f;
    if (Dev("turnpaint")) return 2.0f;
    if (Dev("taaparts")) return 3.0f;
    if (Dev("taaold")) return 4.0f;
    if (Dev("noturns")) return -1.0f;
#endif
    return wanted;
}

// GFX-GT7-430: how vr_taa.frag, which stands in for the game's TAA, blends: the share of a new picture and how
// fast a sample counts less with its distance from the pixel's middle (0: only the nearest one counts).
// GFX-GT7-706: `wide`: the wide view's own share, SHADGT_VR_TAA_SHARE_WIDE. Its pixels are large and lie at the edge
// of the eye, which sees flicker best; a glance uncovers nothing in it, for it does not move with the eyes.
bool TaaShare(float& share, float& falloff, bool wide) {
    static const float wanted = TaaShareWanted();
    static const float wanted_wide = [] {
        const char* const env = std::getenv("SHADGT_VR_TAA_SHARE_WIDE");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.02f, 1.0f) : 0.07f;
    }();
    share = wide && wanted > 0.0f ? wanted_wide : wanted, falloff = 3.0f;
#ifdef RYGT_VR_DEV
    if (Dev("taagame")) return false;
    if (Dev("taa08")) share = 0.08f;
    if (Dev("taa18")) share = 0.18f;
    if (wide && Dev("wide05")) share = 0.05f;
    if (wide && Dev("wide07")) share = 0.07f;
    if (wide && Dev("wide12")) share = 0.12f;
    if (Dev("taaplain")) falloff = 0.0f;
    if (Dev("taasoft")) falloff = 1.0f;
#endif
    return share > 0.0f;
}

// --- Foveated rendering ---------------------------------------------------------------------------
// The GPU's shading rate image: one texel for each 16x16 pixels of each eye. It is written at a flip,
// between two frames, so one image serves all of them.

struct Rates {
    static constexpr u32 kTile = 16, kSlots = 16;
    VkImage image{};
    VkBuffer staging{};
    u8* mapped{};
    u32 width = 0, height = 0; ///< of the eye picture
    u32 slot = 0, frames = 0;
    bool written = false;
    std::array<XrVector3f, 2> gaze{};
    std::array<XrFovf, 2> fov{};
    bool tracked = false;
    vk::ImageView view{};
};
Rates g_rates;                                        // the recorder's
std::atomic<VkImageView> g_rate_view{};               // for passes, once written
std::atomic<u64> g_rate_size{};                       // width << 32 | height

bool MakeRates(u32 width, u32 height) {
    if (g_rates.image && g_rates.width == width && g_rates.height == height) {
        return true;
    }
    if (g_rates.width != 0) {
        return false; // the eye size never changes while the game runs
    }
    g_rates.width = width;
    g_rates.height = height;
    const u32 columns = (width + Rates::kTile - 1) / Rates::kTile;
    const u32 rows = (height + Rates::kTile - 1) / Rates::kTile;
    const VkImageCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8_UINT,
        .extent = {columns, rows, 1},
        .mipLevels = 1,
        .arrayLayers = 2,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    const VmaAllocationCreateInfo device_memory{.usage = VMA_MEMORY_USAGE_AUTO};
    const VkBufferCreateInfo buffer{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = u64{columns} * rows * 2 * Rates::kSlots,
                                    .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    const VmaAllocationCreateInfo host{
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                 VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO,
        .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
    VmaAllocation image_memory{}, buffer_memory{};
    VmaAllocationInfo mapped{};
    if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &device_memory, &g_rates.image, &image_memory,
                       nullptr) != VK_SUCCESS ||
        vmaCreateBuffer(g_vulkan->GetAllocator(), &buffer, &host, &g_rates.staging, &buffer_memory,
                        &mapped) != VK_SUCCESS) {
        g_rates.image = {};
        Log("no memory for the shading rates: no foveated rendering");
        return false;
    }
    g_rates.mapped = static_cast<u8*>(mapped.pMappedData);
    const auto [result, view] = g_vulkan->GetDevice().createImageView(
        {.image = vk::Image{g_rates.image},
         .viewType = vk::ImageViewType::e2DArray,
         .format = vk::Format::eR8Uint,
         .subresourceRange = Range(2)});
    if (result != vk::Result::eSuccess) {
        g_rates.image = {};
        return false;
    }
    g_rates.view = view;
    Log("foveated rendering: %ux%u rates for each eye", columns, rows);
    return true;
}

/// PERF-GT7-845 (SHADGT_VR_SOFT=<pixel program>,<..>): nothing by itself yet.
const std::vector<u32>& SoftPrograms() {
    static const std::vector<u32> programs = [] {
        std::vector<u32> all;
        const char* at = std::getenv("SHADGT_VR_SOFT");
        while (at && *at) {
            char* end = nullptr;
            const u32 hash = u32(std::strtoul(at, &end, 16));
            if (end == at) break;
            if (hash != 0) all.push_back(hash);
            at = *end == ',' ? end + 1 : end;
        }
        return all;
    }();
    return programs;
}

/// GFX-GT7-712 (SHADGT_VR_RATES): the largest block of pixels that shares one shader run in the wide view: 4 (4x4, as it
/// was made for one large view), 2 (2x2) or 0 (none). At 1280 pixels its blocks showed: clouds were made of squares.
/// GFX-GT7-747: 0 unless asked. Only the left eye had it (what is drawn for the right alone goes to passes of one layer, which take
/// no rates), so the eyes differed; and it saves 1 to 2 % of the card at High Speed Ring, where the card is the limit.
u32 LargestRate() {
    static const u32 wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_RATES");
        return env && *env ? u32(std::clamp(std::atoi(env), 0, 4)) : 0u;
    }();
    return Dev("norates") ? 0u : Dev("rates2") ? 2u : Dev("rates4") ? 4u : wanted;
}

/// Full detail around the gaze, then one shader run for 2x2 pixels, then for 4x4. An eye resolves about
/// 60 / (1 + degrees / 2.3) pixels per degree, so with gaze the rings hide; without it they are wider.
void WriteRates(u8* out, u32 columns, u32 rows, const XrFovf& fov, const XrVector3f& gaze, bool tracked) {
    const float near_cos = std::cos((tracked ? 12.0f : 20.0f) / 57.29578f);
    const float far_cos = std::cos((tracked ? 25.0f : 35.0f) / 57.29578f);
    const float near_2 = near_cos * near_cos, far_2 = far_cos * far_cos;
    const u8 coarsest = LargestRate() > 2 ? 0xa : 0x5;
    const float left = std::tan(fov.angleLeft), right = std::tan(fov.angleRight);
    const float up = std::tan(fov.angleUp), down = std::tan(fov.angleDown);
    for (u32 row = 0; row < rows; ++row) {
        const float y = up + (down - up) * (float(row) + 0.5f) / float(rows);
        for (u32 column = 0; column < columns; ++column) {
            const float x = left + (right - left) * (float(column) + 0.5f) / float(columns);
            const float along = std::max(x * gaze.x + y * gaze.y - gaze.z, 0.0f);
            const float cos_2 = along * along / (x * x + y * y + 1.0f);
            *out++ = cos_2 >= near_2 ? 0x0 : cos_2 >= far_2 ? 0x5 : coarsest; // log2 width << 2 | log2 height
        }
    }
}

// PERF-GT7-845: 2x2 everywhere, for passes of soft things in either view.
constexpr u32 kSoftSide = 256; // tiles: 4096 pixels
std::atomic<VkImageView> g_soft_view{};
void MakeSoftRates(Scheduler& scheduler) {
    static u32 frames = 0;
    static VkImageView made{};
    if (frames > 3 || SoftPrograms().empty() || !g_vulkan->IsShadingRateAttachmentOn()) return;
    if (frames++ == 3) g_soft_view = made; // recorded and past by now
    if (frames != 1) return;
    const VkImageCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8_UINT,
        .extent = {kSoftSide, kSoftSide, 1},
        .mipLevels = 1,
        .arrayLayers = 2,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    const VmaAllocationCreateInfo device_memory{.usage = VMA_MEMORY_USAGE_AUTO};
    VkImage image{};
    VmaAllocation memory{};
    frames = 100; // (in case it fails)
    if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &device_memory, &image, &memory, nullptr) != VK_SUCCESS) return;
    const auto [result, view] = g_vulkan->GetDevice().createImageView({.image = vk::Image{image},
                                                                       .viewType = vk::ImageViewType::e2DArray,
                                                                       .format = vk::Format::eR8Uint,
                                                                       .subresourceRange = Range(2)});
    if (result != vk::Result::eSuccess) return;
    scheduler.EndRendering();
    const auto commands = scheduler.CommandBuffer();
    vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eNone,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{image},
        .subresourceRange = Range(2),
    };
    commands.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    vk::ClearColorValue two{};
    two.uint32[0] = 0x5; // log2 width << 2 | log2 height
    commands.clearColorImage(vk::Image{image}, vk::ImageLayout::eGeneral, two, Range(2));
    barrier.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer;
    barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
    barrier.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShadingRateAttachmentKHR;
    barrier.dstAccessMask = vk::AccessFlagBits2::eFragmentShadingRateAttachmentReadKHR;
    barrier.oldLayout = vk::ImageLayout::eGeneral;
    commands.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    made = static_cast<VkImageView>(view);
    frames = 1;
}

/// At a flip: the rates for the next frame.
void UpdateRates(Scheduler& scheduler, u32 width, u32 height) {
    MakeSoftRates(scheduler);
    if (!g_vulkan->IsShadingRateAttachmentOn() || !MakeRates(width, height)) {
        return;
    }
    Views views;
    {
        std::scoped_lock lock{g_views_mutex};
        views = g_views;
    }
    if (!views.valid) {
        return;
    }
    if (g_rates.written && ++g_rates.frames == 3) {
        // Passes that other threads still recorded for the frames before are past by now.
        g_rate_size = u64{width} << 32 | height;
        g_rate_view = static_cast<VkImageView>(g_rates.view);
    }
    XrVector3f direction = views.gaze_valid ? views.gaze : XrVector3f{0, 0, -1};
#ifdef RYGT_VR_DEV
    if (Dev("look")) {
        direction = {0.5f, 0.0f, -0.866f}; // 30 degrees to the right
        views.gaze_valid = true;
    }
#endif
    direction = Turn(views.head.orientation, direction);
    std::array<XrVector3f, 2> gaze;
    static u32 largest = 0;
    bool same = g_rates.written && g_rates.tracked == views.gaze_valid && largest == LargestRate();
    largest = LargestRate();
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrQuaternionf& q = views.eye[eye].orientation;
        gaze[eye] = Turn({-q.x, -q.y, -q.z, q.w}, direction);
        const XrVector3f& old = g_rates.gaze[eye];
        same = same && std::abs(gaze[eye].x - old.x) + std::abs(gaze[eye].y - old.y) < 0.005f &&
               std::memcmp(&g_rates.fov[eye], &views.fov[eye], sizeof(XrFovf)) == 0;
    }
    if (same) {
        return;
    }
    const u32 columns = (width + Rates::kTile - 1) / Rates::kTile;
    const u32 rows = (height + Rates::kTile - 1) / Rates::kTile;
    const u64 size = u64{columns} * rows;
    const u64 offset = size * 2 * g_rates.slot;
    g_rates.slot = (g_rates.slot + 1) % Rates::kSlots;
    for (u32 eye = 0; eye < 2; ++eye) {
        WriteRates(g_rates.mapped + offset + size * eye, columns, rows, views.fov[eye], gaze[eye],
                   views.gaze_valid);
    }
#ifdef RYGT_VR_DEV
    if (static u32 told = 0; told++ < 4 || told % 2000 == 0) { // DIAG-GT7-746
        for (u32 eye = 0; eye < 2; ++eye) {
            const u8* const p = g_rates.mapped + offset + size * eye;
            Log("rates of eye %u: %u of %u in full detail, gaze %.2f %.2f %.2f (tracked %u), fov %.2f %.2f %.2f %.2f", eye, u32(std::count(p, p + size, u8{0})),
                u32(size), gaze[eye].x, gaze[eye].y, gaze[eye].z, u32(views.gaze_valid), views.fov[eye].angleLeft, views.fov[eye].angleRight,
                views.fov[eye].angleUp, views.fov[eye].angleDown);
        }
    }
#endif
    scheduler.EndRendering();
    const auto commands = scheduler.CommandBuffer();
    vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = g_rates.written ? vk::ImageLayout::eGeneral : vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{g_rates.image},
        .subresourceRange = Range(2),
    };
    commands.pipelineBarrier2(
        vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    commands.copyBufferToImage(vk::Buffer{g_rates.staging}, vk::Image{g_rates.image},
                               vk::ImageLayout::eGeneral,
                               vk::BufferImageCopy{.bufferOffset = offset,
                                                   .imageSubresource = Layers(2),
                                                   .imageExtent = {columns, rows, 1}});
    barrier.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer;
    barrier.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
    barrier.dstStageMask = vk::PipelineStageFlagBits2::eFragmentShadingRateAttachmentKHR;
    barrier.dstAccessMask = vk::AccessFlagBits2::eFragmentShadingRateAttachmentReadKHR;
    barrier.oldLayout = vk::ImageLayout::eGeneral;
    commands.pipelineBarrier2(
        vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
    g_rates.written = true;
    g_rates.gaze = gaze;
    g_rates.fov = views.fov;
    g_rates.tracked = views.gaze_valid;
}

/// Where the next frame's sharp view looks. It stays while the eyes move little: each move
/// makes the game's smoothing over time start over at the view's edge.
/// GFX-GT7-432 (SHADGT_VR_SHARP_DENSITY=1..2): the sharp view's pixels to a degree, as a factor of what the headset
/// asks for. The same pixels cover a smaller part around the gaze: 1 covers 44 degrees, 1.5 30. The runtime brings them
/// down to the headset's own, so each of those is made of 1.5 x 1.5: real samples against grain.
float SharpDensity() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SHARP_DENSITY");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 1.0f, 2.0f) : 1.0f;
    }();
    return Dev("dense10") ? 1.0f : Dev("dense12") ? 1.25f : Dev("dense15") ? 1.5f : Dev("dense20") ? 2.0f : wanted;
}

std::optional<FocusShown> AimSharpView() {
    Views views;
    {
        std::scoped_lock lock{g_views_mutex};
        views = g_views;
    }
    if (!FocusReady() || !views.valid) {
        return std::nullopt;
    }
    // A blink or a moment's loss keeps the last place. Lost for longer: the middle, and as wide as can be.
    static XrVector3f last{0, 0, -1};
    static std::chrono::steady_clock::time_point seen_at{};
    const auto now = std::chrono::steady_clock::now();
    if (views.gaze_valid) last = views.gaze, seen_at = now;
    bool tracked = now - seen_at < std::chrono::seconds(1);
    XrVector3f direction = tracked ? last : XrVector3f{0, 0, -1};
#ifdef RYGT_VR_DEV
    tracked |= Dev("dense") || Dev("look") || Dev("gazeswing") || Dev("gazejump");
    if (Dev("look")) {
        direction = {0.34f, 0.0f, -0.94f}; // 20 degrees to the right
    } else if (Dev("gazeswing")) {
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        direction = {float(0.4 * std::sin(t)), float(0.2 * std::cos(t * 0.7)), -0.9f};
    } else if (Dev("gazejump")) { // eight jumps of 15 degrees a second
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        direction = u64(t * 8.0) & 1 ? XrVector3f{0.12f, 0.05f, -0.99f} : XrVector3f{-0.12f, -0.02f, -0.99f};
    }
#endif
    const float dense = tracked ? SharpDensity() : 1.0f;
    direction = Turn(views.head.orientation, direction);
    float x = 0.0f, y = 0.0f, across = 0.0f, high = 0.0f;
    for (u32 eye = 0; eye < 2; ++eye) {
        const XrQuaternionf& q = views.eye[eye].orientation;
        const XrVector3f gaze = Turn({-q.x, -q.y, -q.z, q.w}, direction);
        const float left = std::tan(views.fov[eye].angleLeft), right = std::tan(views.fov[eye].angleRight);
        const float up = std::tan(views.fov[eye].angleUp), down = std::tan(views.fov[eye].angleDown);
        const float away = std::max(-gaze.z, 0.1f);
        x += 0.5f * (gaze.x / away - left) / (right - left);
        y += 0.5f * (up - gaze.y / away) / (up - down);
        across = right - left;
        high = up - down;
    }
    static float at_x = 0.5f, at_y = 0.5f;
    const float kStill = 0.05f / dense; // tangent, about 3 degrees; less where the sharp view is smaller
    if (std::abs(x - at_x) * across > kStill || std::abs(y - at_y) * high > kStill) {
        at_x = x;
        at_y = y;
    }
    // As many pixels to a degree as the headset asks for. Its own eye views are narrower (Locate).
    const float sharp = static_cast<float>(FocusSide());
    const float density = g_asked_height / high * dense;
    return FocusShown{.x = at_x, .y = at_y, .zoom_x = across * density / sharp, .zoom_y = high * density / sharp,
                      .dense = dense};
}

/// GFX-GT7-362: the eyes' copy for the headset with their edges smoothed, instead of the plain blit.
/// The eyes go first into an image of the picture's own (what the game's eye image allows is not
/// ours to know), which vr_aa.comp reads. SmoothingReady: the pipeline and images, false: blit as
/// before; SmoothedCopy: into the frame's command list.
vk::PipelineLayout g_smooth_layout;
vk::Pipeline g_smooth_pipeline;
bool SmoothingReady(Picture& picture, u32 width, u32 height) {
    if (!PostPass() || picture.layers != 2 || picture.format != vk::Format::eR8G8B8A8Unorm) {
        return false;
    }
    const vk::Device device = g_vulkan->GetDevice();
    static vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout& layout = g_smooth_layout;
    vk::Pipeline& pipeline = g_smooth_pipeline;
    static bool made = false;
    if (!made) {
        made = true;
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{
            {{0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
             {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute}}};
        const vk::DescriptorSetLayoutCreateInfo set_info{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = 2,
            .pBindings = bindings.data()};
        const vk::ShaderModule module = CompileSPV(VR_AA_COMP, device);
        if (module && device.createDescriptorSetLayout(&set_info, nullptr, &set_layout) == vk::Result::eSuccess) {
            const vk::PushConstantRange post_range{vk::ShaderStageFlagBits::eCompute, 0, sizeof(PostConstants)};
            const vk::PipelineLayoutCreateInfo layout_info{.setLayoutCount = 1, .pSetLayouts = &set_layout,
                                                           .pushConstantRangeCount = 1, .pPushConstantRanges = &post_range};
            if (device.createPipelineLayout(&layout_info, nullptr, &layout) == vk::Result::eSuccess) {
                const vk::ComputePipelineCreateInfo info{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
                    .layout = layout};
                (void)device.createComputePipelines({}, 1, &info, nullptr, &pipeline);
            }
        }
        device.destroyShaderModule(module);
        Log(pipeline ? "the eyes' post pass: smoothing %s, sharpening %.2f" : "the eyes' post pass could not be built",
            SmoothEdges() ? "on" : "off", Sharpen());
    }
    if (!pipeline) {
        return false;
    }
    if (!picture.smooth_from) {
        const VkImageCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_A2B10G10R10_UNORM_PACK32, // GFX-GT7-707: as the game's
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 2,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        };
        const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO};
        if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &allocation, &picture.smooth_from,
                           &picture.smooth_from_memory, nullptr) != VK_SUCCESS) {
            picture.smooth_from = {};
            return false;
        }
        const vk::ImageViewCreateInfo from{.image = vk::Image{picture.smooth_from},
                                           .viewType = vk::ImageViewType::e2DArray,
                                           .format = vk::Format::eA2B10G10R10UnormPack32,
                                           .subresourceRange = Range(2)};
        const vk::ImageViewCreateInfo to{.image = vk::Image{picture.image},
                                         .viewType = vk::ImageViewType::e2DArray,
                                         .format = vk::Format::eR8G8B8A8Unorm,
                                         .subresourceRange = Range(2)};
        const auto [r1, v1] = device.createImageView(from);
        const auto [r2, v2] = device.createImageView(to);
        if (r1 != vk::Result::eSuccess || r2 != vk::Result::eSuccess) {
            if (r1 == vk::Result::eSuccess) device.destroyImageView(v1);
            if (r2 == vk::Result::eSuccess) device.destroyImageView(v2);
            vmaDestroyImage(g_vulkan->GetAllocator(), picture.smooth_from, picture.smooth_from_memory);
            picture.smooth_from = {};
            return false;
        }
        picture.smooth_from_view = v1;
        picture.smooth_to = v2;
    }
    return true;
}

void SmoothedCopy(vk::CommandBuffer commands, Picture& picture, vk::Image eyes, u32 width, u32 height) {
    const vk::ImageMemoryBarrier2 into_copy{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{picture.smooth_from},
        .subresourceRange = Range(2),
    };
    commands.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &into_copy});
    const std::array<vk::Offset3D, 2> corners{
        {{.x = 0, .y = 0, .z = 0}, {.x = s32(width), .y = s32(height), .z = 1}}};
    const vk::ImageBlit region{.srcSubresource = Layers(2), .srcOffsets = corners,
                               .dstSubresource = Layers(2), .dstOffsets = corners};
    commands.blitImage(eyes, vk::ImageLayout::eGeneral, vk::Image{picture.smooth_from}, vk::ImageLayout::eGeneral,
                       region, vk::Filter::eNearest);
    const vk::MemoryBarrier2 copied{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead | vk::AccessFlagBits2::eShaderStorageWrite,
    };
    commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
    const vk::DescriptorImageInfo from{.imageView = vk::ImageView{picture.smooth_from_view},
                                       .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo to{.imageView = vk::ImageView{picture.smooth_to},
                                     .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 2> writes{
        {{.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &from},
         {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &to}}};
    commands.bindPipeline(vk::PipelineBindPoint::eCompute, g_smooth_pipeline);
    commands.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, g_smooth_layout, 0, writes);
    const PostConstants post = Post();
    commands.pushConstants(g_smooth_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(post), &post);
    commands.dispatch((width + 7) / 8, (height + 7) / 8, 2);
}

/// Into the frame's command list: the sharp view's copy for the headset, with its soft edge.
void CopySharpView(vk::CommandBuffer commands, Picture& picture, vk::Image wide) {
    picture.shown = {};
    FocusShown shown;
    if (!FocusPicture(commands, wide, shown)) {
        return;
    }
    const vk::Device device = g_vulkan->GetDevice();
    static vk::DescriptorSetLayout set_layout;
    static vk::PipelineLayout layout;
    static vk::Pipeline pipeline;
    static bool made = false;
    if (!made) {
        made = true;
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{
            {{0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
             {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute}}};
        const vk::DescriptorSetLayoutCreateInfo set_info{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = 2,
            .pBindings = bindings.data()};
        const vk::ShaderModule module = PostPass() ? CompileSPV(VR_FOCUS_AA_COMP, device) : CompileSPV(VR_FOCUS_COMP, device);
        if (module && device.createDescriptorSetLayout(&set_info, nullptr, &set_layout) == vk::Result::eSuccess) {
            const vk::PushConstantRange post_range{vk::ShaderStageFlagBits::eCompute, 0, sizeof(PostConstants)};
            const vk::PipelineLayoutCreateInfo layout_info{.setLayoutCount = 1, .pSetLayouts = &set_layout,
                                                           .pushConstantRangeCount = 1, .pPushConstantRanges = &post_range};
            if (device.createPipelineLayout(&layout_info, nullptr, &layout) == vk::Result::eSuccess) {
                const vk::ComputePipelineCreateInfo info{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
                    .layout = layout};
                (void)device.createComputePipelines({}, 1, &info, nullptr, &pipeline);
            }
        }
        device.destroyShaderModule(module);
        Log(pipeline ? "the sharp view goes to the headset" : "the sharp view's copy could not be built");
    }
    if (!pipeline) {
        return;
    }
    if (!picture.sharp) {
        const VkImageCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {shown.side, shown.side, 1},
            .mipLevels = 1,
            .arrayLayers = 2,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
        };
        const VmaAllocationCreateInfo allocation{.usage = VMA_MEMORY_USAGE_AUTO};
        if (vmaCreateImage(g_vulkan->GetAllocator(), &info, &allocation, &picture.sharp, &picture.sharp_memory,
                           nullptr) != VK_SUCCESS) {
            picture.sharp = {};
            return;
        }
        const auto [result, view] = device.createImageView({.image = vk::Image{picture.sharp},
                                                            .viewType = vk::ImageViewType::e2DArray,
                                                            .format = vk::Format::eR8G8B8A8Unorm,
                                                            .subresourceRange = Range(2)});
        if (result != vk::Result::eSuccess) {
            vmaDestroyImage(g_vulkan->GetAllocator(), picture.sharp, picture.sharp_memory);
            picture.sharp = {};
            return;
        }
        picture.sharp_view = view;
    }
    const vk::ImageMemoryBarrier2 target{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{picture.sharp},
        .subresourceRange = Range(2),
    };
    commands.pipelineBarrier2(
        vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &target});
    const vk::DescriptorImageInfo from{.imageView = vk::ImageView{shown.view},
                                       .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo to{.imageView = vk::ImageView{picture.sharp_view},
                                     .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 2> writes{
        {{.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &from},
         {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &to}}};
    commands.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
    commands.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
    const PostConstants post = Post(shown.dense);
    commands.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(post), &post);
    commands.dispatch((shown.side + 7) / 8, (shown.side + 7) / 8, 2);
    picture.shown = shown;
}

bool WantsFoveation() {
    return g_device_ok && Foveation();
}

bool SoftProgram(u32 hash) {
    const auto& programs = SoftPrograms();
    return !programs.empty() && std::ranges::find(programs, hash) != programs.end() && g_soft_view.load(std::memory_order_relaxed) && Ab::Side('u');
}

bool IsSoftRates(const void* chained) {
    const auto* const rates = static_cast<const VkRenderingFragmentShadingRateAttachmentInfoKHR*>(chained);
    return rates && rates->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR && rates->imageView != VK_NULL_HANDLE &&
           rates->imageView == g_soft_view.load(std::memory_order_acquire);
}

std::optional<vk::RenderingFragmentShadingRateAttachmentInfoKHR> PassRates(u32 width, u32 height,
                                                                           u32 layers, bool depth, bool soft) {
    if (const VkImageView view = soft ? g_soft_view.load(std::memory_order_acquire) : VkImageView{}) {
        return vk::RenderingFragmentShadingRateAttachmentInfoKHR{
            .imageView = vk::ImageView{view},
            .imageLayout = vk::ImageLayout::eGeneral,
            .shadingRateAttachmentTexelSize = {Rates::kTile, Rates::kTile},
        };
    }
    const VkImageView view = g_rate_view.load(std::memory_order_acquire);
    if (!view) {
        return std::nullopt;
    }
    const bool eyes = g_rate_size.load(std::memory_order_relaxed) == (u64{width} << 32 | height);
#ifdef RYGT_VR_DEV
    static std::mutex mutex;
    static std::vector<std::array<u32, 3>> told;
    {
        std::scoped_lock lock{mutex};
        const std::array<u32, 3> size{width, height, layers};
        if (std::ranges::find(told, size) == told.end()) {
            told.push_back(size);
            Log("pass of %ux%u, %u layers%s", width, height, layers, eyes ? ", an eye's size" : "");
        }
    }
#endif
    if (LargestRate() < 2 || !eyes || layers != 2 || !(depth || Dev("allrates"))) {
        return std::nullopt;
    }
    return vk::RenderingFragmentShadingRateAttachmentInfoKHR{
        .imageView = vk::ImageView{view},
        .imageLayout = vk::ImageLayout::eGeneral,
        .shadingRateAttachmentTexelSize = {Rates::kTile, Rates::kTile},
    };
}

float MonitorAspect() {
    return g_monitor_aspect.load(std::memory_order_relaxed);
}

bool Requested() {
    static const bool requested = [] {
        const char* env = std::getenv("SHADGT_VR");
        return env && env[0] == '1';
    }();
    return requested;
}

/// The side of the game's square eye pictures. Its own are 1344x1512, 1.4 times PSVR's panel: coarse on
/// a headset with a wider view and a finer panel.
u32 EyePixels() {
    static const u32 pixels = [] {
        const char* const env = std::getenv("SHADGT_VR_EYE_PIXELS");
        const int wanted = env ? std::atoi(env) : 0;
        if (wanted <= 0 && FocusWanted()) {
            return 2048u; // the sharp view needs a square one
        }
        return wanted <= 0 ? 0u : static_cast<u32>(std::clamp(wanted, 960, 4096)) & ~15u;
    }();
    return pixels;
}

/// The game makes its eye pictures (0x1783300) with 960x1080 times a scale, 1.4 unless its "vrscale"
/// argument says otherwise, and sizes everything else it draws a race with by them. Two constants of our
/// own, in the padding before that function, take the place of its 960 and 1080.
void SetEyeSize(u8* game) {
    static constexpr u64 kConstants = 0x17832f8, kWidth = 0x1783311, kHeight = 0x1783319;
    static constexpr std::array<u8, 8> padding{0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    static constexpr std::array<u8, 8> width{0xc5, 0xfa, 0x59, 0x0d, 0x9f, 0xc0, 0x7c, 0x02};
    static constexpr std::array<u8, 8> height{0xc5, 0xfa, 0x59, 0x05, 0x9b, 0xc0, 0x7c, 0x02};
    if (EyePixels() == 0 || !Matches(game, kConstants, padding, "the space for the eye size") ||
        !Matches(game, kWidth, width, "the eye width") ||
        !Matches(game, kHeight, height, "the eye height")) {
        return;
    }
    u8* const start = game + At(kConstants);
    constexpr size_t size = kHeight + 8 - kConstants;
    DWORD old = 0;
    if (!VirtualProtect(start, size, PAGE_EXECUTE_READWRITE, &old)) {
        Log("the game's code cannot be changed: its own eye size stays");
        return;
    }
    // All of a race's pictures lie in one block (0x27ba9e0): 176 MiB, 443 on a PS4 Pro. It is full at
    // about 2200x2200; past that the reflection map is missing and the game reads null.
    static constexpr u64 kProBlock = 0x27ba9f2, kBlock = 0x27baa03;
    static constexpr std::array<u8, 5> pro_block{0xb9, 0x00, 0x00, 0xb0, 0x1b};
    static constexpr std::array<u8, 5> block{0xb8, 0x00, 0x00, 0x00, 0x0b};
    const u64 pixels = u64{EyePixels()} * EyePixels();
    if (pixels > 2048 * 2048) {
        DWORD was = 0;
        u8* const code = game + At(kProBlock);
        constexpr size_t length = kBlock + 5 - kProBlock;
        if (Matches(game, kProBlock, pro_block, "the block of a Pro's race pictures") &&
            Matches(game, kBlock, block, "the block of the race's pictures") &&
            VirtualProtect(code, length, PAGE_EXECUTE_READWRITE, &was)) {
            const u32 bytes = static_cast<u32>(
                (std::min<u64>(0x0b000000 * pixels / (1344 * 1512), 0x7f000000) + 0x1fffff) & ~0x1fffffull);
            const u32 pro_bytes = std::max(bytes, 0x1bb00000u);
            std::memcpy(game + At(kProBlock) + 1, &pro_bytes, sizeof(pro_bytes));
            std::memcpy(game + At(kBlock) + 1, &bytes, sizeof(bytes));
            VirtualProtect(code, length, was, &was);
            FlushInstructionCache(GetCurrentProcess(), code, length);
            Log("%u MiB for the race's pictures", bytes >> 20);
        }
    }
    const float side = (static_cast<float>(EyePixels()) + 0.5f) / 1.4f; // the game cuts the fraction off
    const std::array<float, 2> constants{side, side};
    const s32 to_width = static_cast<s32>(kConstants) - static_cast<s32>(kWidth + 8);
    const s32 to_height = static_cast<s32>(kConstants + 4) - static_cast<s32>(kHeight + 8);
    std::memcpy(start, constants.data(), sizeof(constants));
    std::memcpy(game + At(kWidth) + 4, &to_width, sizeof(to_width));
    std::memcpy(game + At(kHeight) + 4, &to_height, sizeof(to_height));
    VirtualProtect(start, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), start, size);
    Log("eye pictures of %ux%u asked for", EyePixels(), EyePixels());
}

/// The reflection map's filter (0x27ea910) leaves when its source object is not there, but not when that
/// object has no data yet, as happened with eye pictures of 2304 and more (a read of null). Now it leaves
/// then too.
void SkipEmptyReflections(Native::NearCode& code, u8* game) {
    static constexpr u64 kTest = 0x27ea97e, kGoOn = 0x27ea98b, kLeave = 0x27ed94c;
    // mov rax, [rsi+0x58]; test rax, rax; je kLeave
    static constexpr std::array<u8, 13> test{0x48, 0x8b, 0x46, 0x58, 0x48, 0x85, 0xc0,
                                             0x0f, 0x84, 0xc1, 0x2f, 0x00, 0x00};
    if (!Matches(game, kTest, test, "the reflection filter's test")) {
        return;
    }
    u8* const cave = code.Alloc(32);
    u8* const at = game + At(kTest);
    DWORD old = 0;
    if (!cave || !VirtualProtect(at, test.size(), PAGE_EXECUTE_READWRITE, &old)) {
        return;
    }
    const auto jump = [](u8* from, const u8* to) {
        const s32 distance = static_cast<s32>(to - (from + 4));
        std::memcpy(from, &distance, sizeof(distance));
    };
    std::memcpy(cave, test.data(), test.size());
    jump(cave + 9, game + At(kLeave));
    // cmp qword ptr [rax+0xe8], 0; je kLeave; jmp kGoOn
    static constexpr std::array<u8, 10> data{0x48, 0x83, 0xb8, 0xe8, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x84};
    std::memcpy(cave + 13, data.data(), data.size());
    jump(cave + 23, game + At(kLeave));
    cave[27] = 0xe9;
    jump(cave + 28, game + At(kGoOn));
    at[0] = 0xe9;
    jump(at + 1, cave);
    VirtualProtect(at, test.size(), old, &old);
    FlushInstructionCache(GetCurrentProcess(), cave, 32);
    FlushInstructionCache(GetCurrentProcess(), at, test.size());
}

/// The interface inside the car is drawn with a view kept level with the world, while the scene's leans
/// with the car: on a banked turn it was rotated by the whole lean. It now takes the scene's view. The
/// view objects' byte +0x24 says which; both makers (the panels, the marks on cars) clear it.
void LeanInterface(u8* game) {
    // xor eax, eax; then al goes to the view object's +0x18 (written again later) and +0x24.
    static constexpr std::array<u8, 14> panels{0x31, 0xc0, 0x88, 0x85, 0xa8, 0xfe, 0xff,
                                               0xff, 0x88, 0x85, 0xb4, 0xfe, 0xff, 0xff};
    static constexpr std::array<u8, 8> marks{0x31, 0xc0, 0x88, 0x47, 0x18, 0x88, 0x47, 0x24};
    static constexpr u64 kPanels = 0x36dbed0, kMarks = 0x3709e6e;
    if (!Matches(game, kPanels, panels, "the panels' view") ||
        !Matches(game, kMarks, marks, "the marks' view")) {
        return;
    }
    for (const u64 address : {kPanels, kMarks}) {
        u8* const at = game + At(address);
        DWORD old = 0;
        if (VirtualProtect(at, 2, PAGE_EXECUTE_READWRITE, &old)) {
            at[0] = 0xb0, at[1] = 0x01; // mov al, 1
            VirtualProtect(at, 2, old, &old);
            FlushInstructionCache(GetCurrentProcess(), at, 2);
        }
    }
}

/// The race steps once per display refresh: 1/60 s of physics and one tick of its clock, whatever the
/// refresh rate. At the headset's rate a step is one refresh long. The clock's ticks stay 1/60 s
/// everywhere (lap times, rules, replays): the steps that would put it ahead give none. What moves by
/// the clock (the cars' places) reads it in milliseconds, so those also count the time since the tick.
using RaceSteps = void(PS4_SYSV_ABI*)(u8*, int);
RaceSteps g_race_steps{};
u32 g_race_rate = 60;                    // steps per second now
float g_step_seconds = 0.016683333f;     // the next step's length
u64* g_since_tick{};                     // in 1/3 ms, as the game's ticks * 50; next to its code
// mov dword ptr [reg + offset], 1.001f / 60: the same step for the race's other modules.
constexpr std::array<u64, 3> kStepConstants{0x1e9a637, 0x1edc112, 0x1eedf68};

/// GFX-GT7-795 (SHADGT_VR_EFFECTS_CLOCK=0: off): spray, smoke, dust, sparks and the drops on the windscreen take a picture for 1/60 s.
/// At 90 steps a second they ran 1.5 times too fast: short lives, long steps. Four places give them their time: the race's steps since the
/// last picture times 1.001/60 (0x1edc324), the refreshes times 1/60 or 1/120 (0x1ee764c), a fixed 1/60 (0x349ee9d) and a tenth of
/// the first. The tyres' effects also leave a picture's amount out below 0.3, 0.1, 0.01 and 0.001: these shrink with the step.
struct EffectsClock {
    double rates[2]{60.0, 120.0};
    float step = 0.016683333f, least = 0.3f, least_light = 0.1f, least_far = 0.01f, least_ground = 0.001f;
    float fixed = 1.0f / 60.0f;
};
EffectsClock* g_effects_clock{}; // near the game's code, which reads it
u32 g_effects_rate = 60;

void SetEffectsRate(u32 rate) {
    if (!g_effects_clock) return;
    g_effects_rate = rate;
    const float part = 60.0f / static_cast<float>(rate);
    *g_effects_clock = {.rates = {double(rate), 2.0 * rate}, .step = 0.016683333f * part, .least = 0.3f * part, .least_light = 0.1f * part,
                        .least_far = 0.01f * part, .least_ground = 0.001f * part, .fixed = 1.0f / static_cast<float>(rate)};
}

/// The clocks that count pictures: this one is as long as its steps, also where fewer than 90 are made.
void SetEffectsPicture(int steps) {
    if (!g_effects_clock || g_effects_rate == 60) return;
    const int count = std::clamp(steps, 1, 6);
    // FIX-GT7-901: in stereo the game counts one refresh a picture, however long that was. In the flat seconds before the start it counts the
    // two it waits for, so the steps must not count again: its smoke and spray ran twice too fast there.
    const int refreshes = InStereo() ? count : 1;
    g_effects_clock->rates[0] = double(g_effects_rate) / refreshes, g_effects_clock->rates[1] = 2.0 * g_effects_rate / refreshes;
    g_effects_clock->fixed = static_cast<float>(count) / static_cast<float>(g_effects_rate);
}

/// The refresh rate changed: the step's constants, and the number of refreshes in 1/60 s that most of
/// the game's effects and cameras divide theirs by.
void SetRaceRate(u32 rate) {
    g_race_rate = rate;
    g_step_seconds = 1.001f / rate;
    *g_since_tick = 0;
    for (const u64 at : kStepConstants) {
        DWORD old = 0;
        if (VirtualProtect(g_game + At(at), 4, PAGE_EXECUTE_READWRITE, &old)) {
            std::memcpy(g_game + At(at), &g_step_seconds, 4);
            VirtualProtect(g_game + At(at), 4, old, &old);
            FlushInstructionCache(GetCurrentProcess(), g_game + At(at), 4);
        }
    }
    // FIX-GT7-895: with it HeadsetUpdate sees to this number in every update, and has the pedals' table made anew.
    if (u8* const scale = *reinterpret_cast<u8**>(g_game + At(0x58faaf0)); scale && !Gt7RaceRate::HeadsetInstalled()) {
        *reinterpret_cast<float*>(scale + 0x20) = rate / 60.0f;
    }
    SetEffectsRate(Dev("fxfast") ? 60 : rate);
    Log("the race steps at %u Hz", rate);
}

#ifdef RYGT_VR_DEV
/// Word "autodrive": the game's own driver takes the player's car (0x1eab2b0, what its /race/auto_drive calls),
/// so that a test races among the other cars. Kind 0 is the player, 1 the computer.
std::atomic<bool> g_race_runs{false}; // its clock; before it, in the menu, a change of driver stops the start
bool g_drive_again = false; ///< DIAG-GT7-811: the player's car is another one now, the computer has to take it again
void AutoDrive(u8* race) {
    static int taken = -1, tries = 0;
    if (std::exchange(g_drive_again, false)) taken = -1, tries = 0;
    const bool want = Dev("autodrive");
    if (want == (taken >= 0) || (want && (!g_race_runs || ++tries % 45 != 1))) return;
    static constexpr std::array<u8, 17> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x48};
    static const bool known = Matches(g_game, 0x1eab2b0, entry, "the change of driver");
    u8* const entries = known ? *reinterpret_cast<u8**>(race + (Is173() ? 0x33b00 : 0x33608)) : nullptr;
    if (!entries) return;
    const auto change = reinterpret_cast<void(PS4_SYSV_ABI*)(u8*, int, int, bool)>(g_game + At(0x1eab2b0));
    if (!want) {
        change(race, taken, 0, false), taken = -1;
        return;
    }
    std::string kinds;
    int player = -1;
    for (int slot = 0; slot < 32; ++slot) {
        u8* const at = race + (Is173() ? 0x99f18 : 0x99cd8) + 0x20 * slot; // +4: its entry, +0x10: its object
        u8* const object = *reinterpret_cast<u8**>(at + 0x10);
        const int entry_index = *reinterpret_cast<s16*>(at + 4);
        if (!object || entry_index < 0 || entry_index >= 64) continue;
        const int kind = *reinterpret_cast<int*>(entries + 0x158 * entry_index + 0x2c);
        const auto ask = [&](int method) { return (*reinterpret_cast<bool(PS4_SYSV_ABI***)(u8*)>(object))[method / 8](object); };
        kinds += std::to_string(slot) + ":" + std::to_string(entry_index) + "=" + std::to_string(kind) +
                 (ask(0x88) ? "x" : "") + (ask(0x90) ? "+ " : "- ");
    }
    // The drivers themselves: which kind drives each slot now, and which it has.
    if (u8* const holder = *reinterpret_cast<u8**>(race + (Is173() ? 0x2560 : 0x2558))) {
        if (u8* const drivers = *reinterpret_cast<u8**>(holder + 0x90)) {
            for (int slot = 0; slot < 16; ++slot) {
                const int now = *reinterpret_cast<s8*>(drivers + 0x608 + slot);
                kinds += "| " + std::to_string(slot) + " now " + std::to_string(now) + " has ";
                for (int kind = 0; kind < 4; ++kind) {
                    kinds += *reinterpret_cast<u64*>(drivers + 8 + 0x20 * slot + 8 * kind) ? '1' : '0';
                }
                // Only the player's car has both its own driver and the computer's (kinds 0 and 1).
                if (now == 0 && *reinterpret_cast<u64*>(drivers + 8 + 0x20 * slot) &&
                    *reinterpret_cast<u64*>(drivers + 16 + 0x20 * slot)) {
                    player = slot;
                }
            }
        }
    }
    if (const char* const env = std::getenv("RYGT_VR_AUTODRIVE_SLOT")) player = std::atoi(env);
    // The menus' cars have none: no end to the tries (it once came before the race did).
    static int told = 0;
    if (player >= 0 || (kinds.find(" now 0") != std::string::npos && ++told < 20)) Log("drivers %s: the player's is %d", kinds.c_str(), player);
    if (player >= 0) change(race, taken = player, 1, false);
}
#endif

#ifdef RYGT_VR_DEV
/// DIAG-GT7-811 "cockpits": the player's car becomes the next one of a list, again and again in one race, by the game's own
/// steps of RequestChangePlayerCarOnly (0x36c7b20): the car leaves (the entry set's function at +0x2a0); the race mode's
/// callback (0x36c07d0) has the entry built anew (0x1aaa460, with the hook at 0x1aaaac6) and loaded.
/// SHADGT_COCKPIT_CARS=<file "code label">, _DONE=<file of codes>, _FAILED=<file of codes>, _MS (4000, the least time),
/// _MOST_MS (15000), _RETRY_S (240). Ends with "cockpits: all shown" or "cockpits: gives up": then the script ends the game.
void Cockpits(u8* race) {
    if (!Dev("cockpits")) return;
    static constexpr std::array<u8, 16> context_code{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x30, 0x4c};
    static constexpr std::array<u8, 16> leave_code{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x0f, 0xb6, 0x1e, 0x48, 0x83, 0xfb, 0x01, 0x77, 0x27};
    static constexpr std::array<u8, 16> retry_code{0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0xe8, 0x35, 0x9e, 0xff, 0xff, 0x48, 0x8b, 0x58, 0x28, 0x48};
    static constexpr std::array<u8, 16> done_code{0x83, 0xbf, 0xa4, 0x01, 0x00, 0x00, 0x03, 0x74, 0x01, 0xc3, 0x48, 0x8b, 0x47, 0x30, 0x48, 0x8b};
    static const bool known = Matches(g_game, 0x3943770, context_code, "the race's context") &&
                              Matches(g_game, 0x1a9a710, leave_code, "the car's leave") &&
                              Matches(g_game, 0x3949930, retry_code, "Retry") &&
                              Matches(g_game, 0x36c3420, done_code, "the car change's end");
    static bool over = false;
    if (!known || over) return;
    const auto number = [](const char* name, int other) { const char* const e = std::getenv(name); return e && *e ? std::atoi(e) : other; };
    static const u64 hold = u64(number("SHADGT_COCKPIT_MS", 4000)), most = u64(number("SHADGT_COCKPIT_MOST_MS", 15000));
    static const u64 retry_after = 1000 * u64(number("SHADGT_COCKPIT_RETRY_S", 240));
    static const char* const done_path = std::getenv("SHADGT_COCKPIT_DONE");
    static const char* const failed_path = std::getenv("SHADGT_COCKPIT_FAILED");
    const auto note = [](const char* path, s32 code) {
        if (std::FILE* const f = path ? std::fopen(path, "a") : nullptr) std::fprintf(f, "%d\n", code), std::fclose(f);
    };
    static std::vector<s32> left = [] {
        std::vector<s32> all, done;
        s32 code = 0;
        for (const char* const path : {done_path, failed_path}) {
            if (std::FILE* const f = path ? std::fopen(path, "r") : nullptr) {
                while (std::fscanf(f, "%d", &code) == 1) done.push_back(code);
                std::fclose(f);
            }
        }
        if (const char* const path = std::getenv("SHADGT_COCKPIT_CARS")) {
            if (std::FILE* const f = std::fopen(path, "r")) {
                while (std::fscanf(f, "%d %*s", &code) == 1) if (std::find(done.begin(), done.end(), code) == done.end()) all.push_back(code);
                std::fclose(f);
            }
        }
        Log("cockpits: %zu cars to show", all.size());
        return all;
    }();

    const auto at = [](u8* p, u64 where) { return p ? *reinterpret_cast<u8**>(p + where) : nullptr; };
    u8* const context = reinterpret_cast<u8*(PS4_SYSV_ABI*)()>(g_game + At(0x3943770))(); // as the game's own callers
    u8* const sequence = at(context, 0x28); // GTRaceApp::Sequence::Impl
    if (!sequence || at(at(sequence, 0xd8), 0) != race) return;
    u8* const mode = at(sequence, 0xc0); // GTRaceMode::OfflineMode::Impl
    u8* const entries = at(at(at(sequence, 0xa8), 0x18), 0); // GTRaceApp::EntrySet
    u8* const players = at(at(at(sequence, 0xa8), 0x90), 0); // +0x204: the first player's racer
    if (!mode || at(mode, 0) != g_game + At(0x550e308) || !entries || !players) return; // image offset 0x551e308
    auto& state = *reinterpret_cast<volatile int*>(mode + 0x1a4); // 3 a change runs, 4 the page before the race, 6 the race
    auto* const flags = reinterpret_cast<volatile u8*>(mode);
    const bool busy = reinterpret_cast<volatile u8*>(sequence)[0xa0] != 0;
    const u64 now = GetTickCount64();
    // The game's own wait for the car (session +0x18, +0xda) can be over before the loading has begun: that byte is still
    // set from the race's start and only cleared by the race's next update. So the racer itself is asked too.
    const auto car_there = [&] {
        u8* const session = at(race, Is173() ? 0x2560 : 0x2558);
        u8* const cars = at(at(session, 0x48), 0x19b8);
        u8* const loads = at(session, 0x18);
        const int id = *reinterpret_cast<int*>(players + 0x204);
        if (!cars || !loads || id < 0 || id >= 0x30) return false;
        u8* const racer = cars + 0x10 + 0xad0 * u64(id);
        return loads[0xda] != 0 && racer[0x10] != 0 && racer[0x2c] == 1 && racer[0x42a] != 0 && at(racer, 0x30) != nullptr;
    };

    enum { Wait, Changing, Showing };
    static int step = Wait, shown = 0;
    static s32 car = 0;
    static bool begun = false;                               // the first race ran
    static u64 since = 0, waits = 0, there = 0, quiet = 0, race_from = 0;
    const auto give_up = [&](const char* why) {
        Log("cockpits: gives up at car %d, %d shown: %s; state %d busy %d step %p", car, shown, why, int(state), int(busy),
            static_cast<void*>(at(sequence, 0x88)));
        if (car) note(failed_path, car);
        over = true;
    };
    switch (step) {
    case Wait: // the race runs for 3 s first
        if (!g_race_runs || state != 6 || busy || !car_there()) {
            since = now;
            if (!waits) waits = now;
            if (begun && now - waits > 60000) give_up("no race");
            return;
        }
        if (now - since < 3000) return;
        if (begun) g_drive_again = true;
        begun = true, race_from = now, step = Showing, since = now - most; // the race's first car has been shown
        return;
    case Changing:
        if (now - since > 30000) return give_up("the car did not come");
        if (busy || state == 3 || !car_there()) { there = 0; return; }
        if (!there) there = now;
        if (now - there < 300) return;
        state = 6; // the game may have set 4 (the page before the race); it was a race: Pause and Retry ask for that
        g_drive_again = true;
        Log("cockpits: car %d ready after %llu ms", car, static_cast<unsigned long long>(now - since));
        step = Showing, since = now, quiet = 0;
        return;
    case Showing: {
        // At least `hold`, then until no program has been built for 0.7 s (a new car's 100-200 take 3-10 s).
        if (::Vulkan::ShaderWork::building.load(std::memory_order_relaxed) != 0) quiet = 0;
        else if (!quiet) quiet = now;
        const u64 time = now - since;
        if (time < hold || (time < most && (!quiet || now - quiet < 700))) return;
        if (car) note(done_path, car), car = 0, ++shown;
        if (state != 6 || busy) { since = waits = now, step = Wait; return; } // the race ended by itself
        if (left.empty()) {
            Log("cockpits: all shown (%d)", shown);
            over = true;
            return;
        }
        if (now - race_from > retry_after) { // before the race is over: the game's own Retry
            const bool ok = reinterpret_cast<bool(PS4_SYSV_ABI*)(u8*)>(g_game + At(0x3949930))(context + 0x28);
            Log("cockpits: retry %d", int(ok));
            if (!ok) return give_up("no retry");
            step = Wait, since = waits = now;
            return;
        }
        u8* const leave = at(entries, 0x2a0); // a std::function<bool(u8)>'s object; its call is the third of its table
        if (!leave || !entries[0x3b8]) return give_up("no function to leave");
        const u8 player = 0;
        car = left.front(), left.erase(left.begin());
        Vulkan::RytyGt7SetPlayerCar(car); // before the entry is built
        // First what the callback asks for, then the leave: with another thread the callback could come before it, find
        // state 6, and the player would be gone for good. The mode's "a racer has ended" (0x36c1e70) also skips state 3.
        flags[0x1b5] = 0; // the first player
        flags[0x1b4] = 1; // only the player's car
        state = 3;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!(*reinterpret_cast<bool(PS4_SYSV_ABI***)(void*, const u8*)>(leave))[2](leave, &player)) {
            state = 6, flags[0x1b4] = 0, flags[0x1b5] = 0xff;
            return give_up("the leave was refused");
        }
        step = Changing, since = now, there = 0;
        return;
    }
    }
}

/// DIAG-GT7-809: a line when the player's car starts another lap. The game's lap record of a car (0x1f2b780): +0x74 its lap,
/// 0 before the line; +0x60 the metres along it.
void NoteLap(u8* race) {
    static int last = 0;
    const auto at = [](u8* p, u64 where) { return p ? *reinterpret_cast<u8**>(p + where) : nullptr; };
    u8* const session = at(race, Is173() ? 0x2560 : 0x2558);
    u8* const cars = at(at(session, 0x48), 0x19b8);
    u8* const players = at(at(session, 0x540), 0x310);
    if (!cars || !players) return;
    const u64 mask = *reinterpret_cast<u64*>(players + 0xc8);
    if (!mask || std::countr_zero(mask) >= 32) return;
    const int lap = *reinterpret_cast<int*>(cars + 0x10 + 0xad0 * std::countr_zero(mask) + 0x74);
    if (lap == last || lap < 0 || lap > 1000) return;
    Log("the player's lap: %d", last = lap);
}

/// FIX-GT7-895 (RYGT_TEST_STEP_COUNTS=1): once a second, how often the counters of the slipstream and of light damage went on, for
/// the car where they did most: with each of 90 steps, or with each of 60 ticks (SHADGT_VR_RACE_PHYSICS). In a car's state: +0xf8a
/// steps to the next point of its path, +0xf89 that point's number (it goes on where the steps are one), +0x113e five timers.
u8* g_counted_race = nullptr; // of the update that runs
void CountSteps(int ticks) {
    static const bool on = [] {
        const char* const env = std::getenv("RYGT_TEST_STEP_COUNTS");
        return env && env[0] == '1';
    }();
    if (!on || !g_counted_race) return;
    struct Car {
        const u8* state = nullptr;
        std::array<u8, 2> path{};
        std::array<u16, 5> damage{};
        u32 path_went = 0;
        std::array<u32, 5> damage_went{};
    };
    static std::array<Car, 64> cars;
    static u32 steps = 0, ticked = 0;
    static auto from = std::chrono::steady_clock::now();
    const auto at = [](const u8* p, u64 where) { return p ? *reinterpret_cast<u8* const*>(p + where) : nullptr; };
    const bool newer = Is173();
    const u8* const control = at(g_counted_race, newer ? 0x2568 : 0x2560); // GTVehicle::CarControl, as in gt7_race_rate.inl
    if (!control || at(control, 0) != g_game + (newer ? 0x5838790 : 0x543dc70)) return;
    const u8* const list = at(at(control, 0x1c8), 8);
    const u8* const first = at(list, 0);
    const s32 count = first ? std::clamp(*reinterpret_cast<const s32*>(list + 8), 0, s32(cars.size())) : 0;
    for (s32 n = 0; n < count; ++n) {
        const u8* const state = at(first + u64(n) * (newer ? 0x4f70 : 0x4f60), newer ? 0x4b98 : 0x4b88);
        Car& car = cars[n];
        if (!state) {
            car.state = nullptr;
            continue;
        }
        const Car before = car;
        std::memcpy(car.path.data(), state + (newer ? 0xf89 : 0xf85), sizeof(car.path));
        std::memcpy(car.damage.data(), state + (newer ? 0x113e : 0x113a), sizeof(car.damage));
        if (std::exchange(car.state, state) != state) continue; // another car: nothing to compare with
        car.path_went += car.path != before.path;
        for (size_t i = 0; i < car.damage.size(); ++i) car.damage_went[i] += u16(before.damage[i] - car.damage[i]) == 1;
    }
    ++steps, ticked += u32(std::max(ticks, 0));
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - from).count();
    if (seconds < 1.0) return;
    u32 path = 0, damage = 0, hurt = 0;
    for (Car& car : cars) {
        const u32 most = std::ranges::max(car.damage_went);
        path = std::max(path, car.path_went), damage = std::max(damage, most), hurt += most != 0;
        car.path_went = 0, car.damage_went = {};
    }
    // After a pause the second is longer: nothing was counted in it.
    if (seconds < 2.0) {
        Log("step counts: %.1f steps, %.1f ticks a second; slipstream %.1f, damage %.1f (%u cars with some)", steps / seconds,
            ticked / seconds, path / seconds, damage / seconds, hurt);
    }
    steps = ticked = 0, from = now;
}
#endif

/// 0x1ee71c0 sets up a frame's steps: their length (+0x10) and number.
void PS4_SYSV_ABI RaceStepsHook(u8* race, int steps) {
#ifdef RYGT_VR_DEV
    // DIAG-GT7-809 "carsweep" (collecting shaders): the race three times faster (SHADGT_SWEEP_SPEED), so a run sees the
    // whole lap, after 12 s at its own speed: at the start the whole field is near. Not more than four pictures' worth of
    // steps at once: the game takes any number, but a slow picture must not make the next one slower.
    const int real_steps = steps; // the headset's pictures go by these
    static const int sweep_speed = [] {
        const char* const env = std::getenv("SHADGT_SWEEP_SPEED");
        return env && *env ? std::clamp(std::atoi(env), 1, 20) : 3;
    }();
    static u64 sweep_since = 0;
    if (!g_race_runs) sweep_since = 0;
    else if (sweep_since == 0) sweep_since = GetTickCount64();
    if (g_race_runs && steps > 0 && GetTickCount64() - sweep_since > 12000 && Dev("carsweep"))
        steps = std::max(steps, std::min(steps, 4) * sweep_speed);
    if (g_race_runs) NoteLap(race);
#else
    const int real_steps = steps;
#endif
    HudSteady::NoteStep(race); // FIX-GT7-874
    Pace::NoteStep(g_steps_taken.load(std::memory_order_relaxed) + u64(std::max(real_steps, 0))); // DIAG-GT7-877
#ifdef RYGT_VR_DEV
    HudLog::NoteTotal(g_steps_taken.load(std::memory_order_relaxed) + u64(std::max(real_steps, 0)));
#endif
    g_race_steps(race, steps);
#ifdef RYGT_VR_DEV
    if (static bool fast = false; g_effects_clock && Dev("fxfast") != fast) { // the effects as before, for a comparison within a run
        fast = !fast, SetEffectsRate(fast ? 60 : g_race_rate);
        Log("effects' clock: %s", fast ? "a picture is 1/60 s" : "real");
    }
#endif
#ifdef RYGT_VR_DEV
    AutoDrive(race);
    Cockpits(race);
    if (g_race_runs) g_run_steps += u64(std::max(steps, 0));
#endif
    g_steps_taken.fetch_add(u64(std::max(real_steps, 0)), std::memory_order_relaxed);
    const u32 wanted = RaceRefreshRate();
    if ((wanted ? wanted : 60) != g_race_rate) {
        SetRaceRate(wanted ? wanted : 60);
    }
    Gt7RaceRate::HeadsetUpdate(race, g_race_rate); // FIX-GT7-895
#ifdef RYGT_VR_DEV
    g_counted_race = race;
#endif
    if (g_race_rate != 60) {
        *reinterpret_cast<float*>(*reinterpret_cast<u8**>(race + (Is173() ? 0x2e8d8 : 0x2e8b8)) + 0x10) = g_step_seconds;
    }
}

/// The clock ticks the step that ends now gives (the game: +0x7e4, always 1). +0x7e1: the race runs.
int PS4_SYSV_ABI RaceTicks(u8* session) {
#ifdef RYGT_VR_DEV
    g_race_runs = session[0x7e1] != 0;
#endif
    if (g_race_rate == 60) {
#ifdef RYGT_VR_DEV
        CountSteps(*reinterpret_cast<int*>(session + 0x7e4));
#endif
        return *reinterpret_cast<int*>(session + 0x7e4);
    }
    static u32 since = 0, rest = 0; // the time since the last tick, in 1/(60 * rate) s
    since = since % g_race_rate + 60;
    const int ticks = since >= g_race_rate ? 1 : 0;
    since -= ticks * g_race_rate;
#ifdef RYGT_VR_DEV
    CountSteps(ticks);
#endif
    // FIX-GT7-895: whether the next step gives a tick. The game asks for the ticks near the end of a step: what counts in it (the
    // referee, contacts, damage) came before, so it has to know now. That holds with several steps in an update too.
    Gt7RaceRate::HeadsetStep(since + 60 >= g_race_rate, since + 60 > g_race_rate, ticks != 0, since / 60.0f);
    if (session[0x7e1]) {
        *g_since_tick = since * 50 / g_race_rate;
    }
    // The game also counts time in whole 1/3000 s: lengths that leave nothing out.
    rest = rest % g_race_rate + 3000;
    g_step_seconds = rest / g_race_rate * (1.001f / 3000);
    *reinterpret_cast<float*>(*reinterpret_cast<u8**>(session + 0x1228) + 0x10) = g_step_seconds;
    return ticks;
}

void HookRaceSteps(Native::NearCode& code, u8* exe_base, u8* game) {
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                              0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 4> step{0x7c, 0xab, 0x88, 0x3c};
    // movsxd r14, dword ptr [rax+0x7e4]
    static constexpr u64 kTicks = 0x1f1fea2;
    static constexpr std::array<u8, 7> ticks{0x4c, 0x63, 0xb0, 0xe4, 0x07, 0x00, 0x00};
    // imul rax, qword ptr [rax+0x7c8], 50 (then / 3): the clock in milliseconds. +0x7d0 also counts
    // before the start.
    static constexpr std::array<u8, 8> race_ms{0x48, 0x6b, 0x80, 0xc8, 0x07, 0x00, 0x00, 0x32};
    static constexpr std::array<u8, 8> session_ms{0x48, 0x6b, 0x80, 0xd0, 0x07, 0x00, 0x00, 0x32};
    static constexpr std::array<u64, 11> kClocks{0x1f1d43b, 0x1f19d05, 0x1f1d407, 0x1f2dc79,
                                                 0x1f2df6c, 0x1f36230, 0x1f3657d, 0x1f3b19d,
                                                 0x1f9be62, 0x1f9c1e9, 0x2440eae};
    bool known = Matches(game, 0x1ee71c0, entry, "the race's step") &&
                 Matches(game, kTicks, ticks, "the race's clock");
    for (const u64 at : kStepConstants) {
        known = known && Matches(game, at, step, "the race's step");
    }
    for (const u64 at : kClocks) {
        known = known && Matches(game, at, at == kClocks[0] ? session_ms : race_ms, "the race's clock");
    }
    u8* const cave = known ? code.Alloc(128) : nullptr;
    if (!cave) {
        return;
    }
    // At 0 the time since the tick; at 8 and 32 the two clocks, at 64 the ticks.
    g_since_tick = reinterpret_cast<u64*>(cave);
    const auto clock = [&](u8* at, const std::array<u8, 8>& multiply) {
        // imul rax, qword ptr [rax+clock], 50; add rax, qword ptr [rip+cave]; ret
        std::memcpy(at, multiply.data(), multiply.size());
        at[8] = 0x48, at[9] = 0x03, at[10] = 0x05;
        const s32 back = s32(cave - (at + 15));
        std::memcpy(at + 11, &back, 4);
        at[15] = 0xc3;
    };
    clock(cave + 8, session_ms);
    clock(cave + 32, race_ms);
    // push rax, rdi, rsi, rdx, rcx; mov rdi, rax; mov rax, RaceTicks; call rax; movsxd r14, eax; pop; ret
    static constexpr std::array<u8, 10> before{0x50, 0x57, 0x56, 0x52, 0x51, 0x48, 0x89, 0xc7, 0x48, 0xb8};
    static constexpr std::array<u8, 11> after{0xff, 0xd0, 0x4c, 0x63, 0xf0, 0x59,
                                              0x5a, 0x5e, 0x5f, 0x58, 0xc3};
    const auto give = &RaceTicks;
    std::memcpy(cave + 64, before.data(), before.size());
    std::memcpy(cave + 74, &give, 8);
    std::memcpy(cave + 82, after.data(), after.size());
    FlushInstructionCache(GetCurrentProcess(), cave, 128);

    g_race_steps = reinterpret_cast<RaceSteps>(Hook(
        code, exe_base, 0x1ee71c0, entry, reinterpret_cast<void*>(&RaceStepsHook), "GT7 race step"));
    if (!g_race_steps) {
        return;
    }
    const auto call = [&](u64 where, size_t size, const u8* to) {
        u8* const at = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(at, size, PAGE_EXECUTE_READWRITE, &old)) {
            return;
        }
        const s32 distance = s32(to - (at + 5));
        at[0] = 0xe8;
        std::memcpy(at + 1, &distance, 4);
        std::memset(at + 5, 0x90, size - 5);
        VirtualProtect(at, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), at, size);
    };
    call(kTicks, ticks.size(), cave + 64);
    for (const u64 at : kClocks) {
        call(at, race_ms.size(), at == kClocks[0] ? cave + 8 : cave + 32);
    }
}

#ifdef RYGT_VR_DEV
// DIAG-GT7-461: logs every path the game asks its data volume (PDISTD::FileSystemMPH) for.
// The index's hash (IndexerMPH, 0x31849d0: `u32 (this, const char* key)`) sees every volume path;
// the volume's `bool lookup(this, path)` (0x317ff60) and `stat(out, this, path)` (0x3180180) are
// hooked too, for the answer and the volume object. SHADGT_MPH_LOG=<file> gets one line a call:
// "key <path>", "lookup <0|1> <path>", "stat <path>". SHADGT_MPH_PROBE=<file> names more paths, one
// a line, asked through the lookup once the volume object is known; their answers are logged as
// "probe <0|1> <path>". Diagnostics builds only.
using MphLookup = bool(PS4_SYSV_ABI*)(u8*, const char*);
using MphStat = u64(PS4_SYSV_ABI*)(u8*, u8*, const char*, u64, u64, u64);
using MphIndex = u32(PS4_SYSV_ABI*)(u8*, const char*);
MphLookup g_mph_lookup{};
MphStat g_mph_stat{};
MphIndex g_mph_index{};
std::recursive_mutex g_mph_lock; // the probes go through the hooked lookup, which hashes again
std::FILE* g_mph_log{};
u8* g_mph_volume{};
bool g_mph_probed = false;
u8* g_mph_game{};
u32 g_mph_keys = 0;
bool MphReadable(const void* at, size_t size) {
    MEMORY_BASIC_INFORMATION info{};
    return at && VirtualQuery(at, &info, sizeof info) && info.State == MEM_COMMIT &&
           !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
           static_cast<const u8*>(at) + size <= static_cast<const u8*>(info.BaseAddress) + info.RegionSize;
}
/// The volume object (PDISTD::FileSystemMPH, vtable 0x54dcd50, its indexer at +0x58): looked for
/// behind the file manager's device list (the singleton at 0x67f3980, the list at +0x20).
u8* MphFindVolume(const u8* indexer) {
    u8* const vtable = g_mph_game + At(0x54dcd50);
    const auto is_volume = [&](u8* at) {
        return MphReadable(at, 0x70) && *reinterpret_cast<u8**>(at) == vtable &&
               *reinterpret_cast<const u8**>(at + 0x58) == indexer;
    };
    u8* const manager = g_mph_game + At(0x67f3980);
    if (!MphReadable(manager, 0x40)) {
        return nullptr;
    }
    std::fprintf(g_mph_log, "# manager words:");
    for (int i = 0; i < 8; ++i) {
        std::fprintf(g_mph_log, " %#llx", (unsigned long long)reinterpret_cast<u64*>(manager)[i]);
    }
    std::fprintf(g_mph_log, "\n");
    std::vector<u8*> seen;
    std::vector<u8*> todo;
    for (int i = 2; i < 8; ++i) {
        todo.push_back(reinterpret_cast<u8**>(manager)[i]);
    }
    for (size_t n = 0; n < todo.size() && seen.size() < 400; ++n) {
        u8* const at = todo[n];
        if (!MphReadable(at, 0x100) || std::find(seen.begin(), seen.end(), at) != seen.end()) {
            continue;
        }
        seen.push_back(at);
        if (is_volume(at)) {
            return at;
        }
        for (int i = 0; i < 32; ++i) { // the words of a node or an array of pointers
            todo.push_back(reinterpret_cast<u8**>(at)[i]);
        }
    }
    return nullptr;
}
void MphProbes() { // under g_mph_lock, once the volume is known
    if (g_mph_probed || !g_mph_volume || !g_mph_lookup) {
        return;
    }
    g_mph_probed = true;
    std::fprintf(g_mph_log, "# volume object %p\n", static_cast<void*>(g_mph_volume));
    const char* const probes = std::getenv("SHADGT_MPH_PROBE");
    if (!probes || !*probes) {
        return;
    }
    if (std::FILE* const list = std::fopen(probes, "r")) {
        char line[512];
        while (std::fgets(line, sizeof line, list)) {
            line[std::strcspn(line, "\r\n")] = 0;
            if (line[0]) {
                std::fprintf(g_mph_log, "probe %d %s\n", g_mph_lookup(g_mph_volume, line) ? 1 : 0, line);
            }
        }
        std::fclose(list);
    }
}
bool PS4_SYSV_ABI MphLookupHook(u8* volume, const char* path) {
    const bool found = g_mph_lookup(volume, path);
    std::scoped_lock lock{g_mph_lock};
    g_mph_volume = volume;
    std::fprintf(g_mph_log, "lookup %d %s\n", found ? 1 : 0, path ? path : "(null)");
    MphProbes();
    std::fflush(g_mph_log);
    return found;
}
u64 PS4_SYSV_ABI MphStatHook(u8* out, u8* volume, const char* path, u64 a, u64 b, u64 c) {
    {
        std::scoped_lock lock{g_mph_lock};
        g_mph_volume = volume;
        std::fprintf(g_mph_log, "stat %s\n", path ? path : "(null)");
        MphProbes();
        std::fflush(g_mph_log);
    }
    return g_mph_stat(out, volume, path, a, b, c);
}
u32 PS4_SYSV_ABI MphIndexHook(u8* indexer, const char* key) {
    {
        std::scoped_lock lock{g_mph_lock};
        std::fprintf(g_mph_log, "key %s\n", key ? key : "(null)");
        if (++g_mph_keys == 50 && !g_mph_volume) {
            g_mph_volume = MphFindVolume(indexer);
            std::fprintf(g_mph_log, "# volume %s\n", g_mph_volume ? "found" : "not found behind the manager");
            MphProbes();
        }
        std::fflush(g_mph_log);
    }
    return g_mph_index(indexer, key);
}
void MphLookupLog(Native::NearCode& code, u8* exe_base) {
    const char* const path = std::getenv("SHADGT_MPH_LOG");
    if (!path || !*path) {
        return;
    }
    // push rbp; mov rbp, rsp; push r15; push r14; push rbx; sub rsp, 0x128
    static constexpr std::array<u8, 16> lookup{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,
                                               0x53, 0x48, 0x81, 0xec, 0x28, 0x01, 0x00, 0x00};
    // push rbp; mov rbp, rsp; push r15; push r14; push r13; push r12; push rbx
    static constexpr std::array<u8, 13> pushes{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                               0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    g_mph_game = exe_base + Native::kEbootToExe;
    g_mph_log = std::fopen(path, "w");
    if (!g_mph_log) {
        Log("DIAG-GT7-461: cannot write %s", path);
        return;
    }
    g_mph_index = reinterpret_cast<MphIndex>(Hook(
        code, exe_base, 0x31849d0, pushes, reinterpret_cast<void*>(&MphIndexHook), "GT7 volume index"));
    g_mph_stat = reinterpret_cast<MphStat>(Hook(
        code, exe_base, 0x3180180, pushes, reinterpret_cast<void*>(&MphStatHook), "GT7 volume stat"));
    g_mph_lookup = reinterpret_cast<MphLookup>(Hook(
        code, exe_base, 0x317ff60, lookup, reinterpret_cast<void*>(&MphLookupHook), "GT7 volume lookup"));
    Log("DIAG-GT7-461: volume paths to %s (index %d, stat %d, lookup %d)", path, g_mph_index != nullptr,
        g_mph_stat != nullptr, g_mph_lookup != nullptr);
}

/// Logs the large pictures the game makes and every one it could not (0x178df80).
using MakeTarget = bool(PS4_SYSV_ABI*)(u64*, u32, u32, u32, u32, u32, u32, u32, u32);
MakeTarget g_make_target{};
bool PS4_SYSV_ABI MakeTargetHook(u64* out, u32 width, u32 height, u32 format, u32 a4, u32 a5, u32 a6,
                                 u32 a7, u32 a8) {
    const bool made = g_make_target(out, width, height, format, a4, a5, a6, a7, a8);
    static std::atomic<u32> small{};
    if (((width == 480 && height == 640) || (width == 320 && height == 426) || (width == 240 && height == 320) || (width == 160 && height == 213)) && small.fetch_add(1) < 40) {
        std::string from; // DIAG-GT7-800: who asks for the small picture of spray: what looks like a return address on the stack
        const u64* const stack = static_cast<const u64*>(__builtin_frame_address(0));
        for (u32 i = 0, found = 0; i < 700 && found < 14; ++i) {
            const u8* const at = reinterpret_cast<const u8*>(stack[i]);
            if (at < g_game + 0x400000 || at >= g_game + 0x3d00000 || (at[-5] != 0xe8 && at[-2] != 0xff && at[-3] != 0xff && at[-6] != 0xff)) continue;
            char text[24];
            std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(at - g_game));
            from += text, ++found;
        }
        Log("small target %ux%u format %#x, %u %u %#x %#x %u from%s", width, height, format, a4, a5, a6, a7, a8, from.c_str());
    }
    static std::atomic<u32> logged{};
    if ((!made || width >= 1000) && logged.fetch_add(1) < 600) {
        Log("target %ux%u format %#x, %u %u %#x %#x %u: %s, from %#llx", width, height, format, a4, a5, a6,
            a7, a8, made ? "made" : "REFUSED",
            static_cast<unsigned long long>(static_cast<u8*>(__builtin_return_address(0)) - g_game));
    }
    return made;
}
#endif

#ifdef RYGT_VR_DEV
#endif

#ifdef RYGT_VR_DEV
void StartWatch(u8* game); // ryty_vr_watch.cpp
#endif
/// The mirrors take their detail from the eyes' own settings (0x1c34f20). Word 0: detail of the mirrors
/// (below 1 is coarser), 1: of the reflection cube, 2: distance of the mirrors, 3: of the cube. At 16: the settings.
float* g_side_views{};
#ifdef RYGT_VR_DEV
float* g_eye_lod{};
float* g_car_lod{};
#endif
#if defined(RYGT_VR_DEV) || defined(RYGT_PGO_TRAIN)
/// SHADGT_VR_DEV_ALL_TRACKS=1: every place and event of the world map is open, to test on them.
void OpenTracks(u8* game) {
    if (!std::getenv("SHADGT_VR_DEV_ALL_TRACKS")) return;
    static constexpr std::array<u8, 4> entry{0x55, 0x48, 0x89, 0xe5};
    static constexpr std::array<u8, 3> yes{0xb0, 0x01, 0xc3}; // mov al, 1; ret
    for (const u64 where : {0x172f5c0ull, 0x172f770ull, 0x3a0a450ull}) { // place, kind of event, event
        DWORD old = 0;
        if (!Matches(game, where, entry, "an open track") ||
            !VirtualProtect(game + At(where), yes.size(), PAGE_EXECUTE_READWRITE, &old)) continue;
        std::memcpy(game + At(where), yes.data(), yes.size());
        VirtualProtect(game + At(where), yes.size(), old, &old);
        FlushInstructionCache(GetCurrentProcess(), game + At(where), yes.size());
    }
}
#endif

/// GFX-GT7-380 (SHADGT_VR_CAR_LOD): how far away cars keep their finer models, a factor. The game divides its
/// distances by 3.4 for the headset (lodVR.discreteBase; 1 on a screen, 1.5 on a PS4 Pro in VR). 0x2570890 picks a
/// car's level, 0x25755ab does the same sums for many cars; both start from the view's number at +0x34.
/// GFX-GT7-431: only for the eyes, whose views LeanSideViews marks by that number's lowest bit. Mirrors and the
/// cars' reflections, too small and blurred to show it, keep the game's models.
/// FEAT-GT7-899: 3.4 unless set (as far as on a screen); the launcher's Graphics page has a slider for it.
float CarDetail() {
    const char* const env = std::getenv("SHADGT_VR_CAR_LOD");
    return env && *env ? std::clamp(std::strtof(env, nullptr), 0.5f, 10.0f) : 3.4f;
}
void FinerCars(Native::NearCode& code, u8* game) {
    const float factor = CarDetail();
#ifndef RYGT_VR_DEV
    if (factor == 1.0f) return;
#endif
    static constexpr std::array<u8, 5> one{0xc5, 0xfa, 0x10, 0x42, 0x34};        // vmovss xmm0, [rdx+0x34]
    static constexpr std::array<u8, 6> many{0xc4, 0xc1, 0x7a, 0x10, 0x40, 0x34}; // vmovss xmm0, [r8+0x34]
    if (!Matches(game, 0x25708e0, one, "a car's detail") || !Matches(game, 0x25755ab, many, "the cars' detail")) return;
    u8* const cave = code.Alloc(128);
    if (!cave) return;
    const std::array<float, 2> factors{factor, 1.0f}; // the eyes, other views
    std::memcpy(cave, factors.data(), sizeof(factors));
#ifdef RYGT_VR_DEV
    g_car_lod = reinterpret_cast<float*>(cave);
#endif
    const auto make = [&](u8* at, std::span<const u8> was, std::initializer_list<u8> marked) {
        const auto times = [&](const u8* by) { // vmulss xmm0, xmm0, [by]; ret
            static constexpr u8 mul[4]{0xc5, 0xfa, 0x59, 0x05};
            const s32 d = s32(by - (at + 8));
            std::memcpy(at, mul, 4), std::memcpy(at + 4, &d, 4);
            at[8] = 0xc3, at += 9;
        };
        std::memcpy(at, was.data(), was.size()), at += was.size();
        for (const u8 b : marked) *at++ = b; // test byte [the number], 1
        *at++ = 0x74, *at++ = 9;             // jz to the second
        times(cave), times(cave + 4);
    };
    make(cave + 16, one, {0xf6, 0x42, 0x34, 0x01});
    make(cave + 64, many, {0x41, 0xf6, 0x40, 0x34, 0x01});
    FlushInstructionCache(GetCurrentProcess(), cave, 128);
    const auto patch = [&](u64 where, size_t size, const u8* to) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        const s32 d = s32(to - (p + 5));
        p[0] = 0xe8, std::memcpy(p + 1, &d, 4), std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old), FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    patch(0x25708e0, one.size(), cave + 16);
    patch(0x25755ab, many.size(), cave + 64);
}
void LeanSideViews(Native::NearCode& code, u8* game) {
    static constexpr std::array<u8, 13> lod{0xc5, 0xfa, 0x11, 0x4e, 0x34, 0xc5, 0xfa, 0x10, 0x8d, 0x50, 0xfe, 0xff, 0xff};
    static constexpr std::array<u8, 5> mirror_far{0xc5, 0xfa, 0x10, 0x63, 0x38};
    static constexpr std::array<u8, 6> mirror_world{0x48, 0x8d, 0x43, 0x44, 0xeb, 0x51};
    static constexpr std::array<u8, 5> env_far{0xc5, 0xfa, 0x10, 0x6b, 0x1c};
    static constexpr std::array<u8, 7> env_world{0xc4, 0xa1, 0x7a, 0x10, 0x4c, 0x83, 0x20};
    if (!Matches(game, 0x1c35188, lod, "a view's detail") || !Matches(game, 0x1c37982, mirror_far, "the mirrors' distance") ||
        !Matches(game, 0x1c395fe, mirror_world, "the mirrors' distance") || !Matches(game, 0x1c36e18, env_far, "the cube's distance") ||
        !Matches(game, 0x1c36fc5, env_world, "the cube's distance")) return;
    u8* const cave = code.Alloc(256);
    if (!cave) return;
    g_side_views = reinterpret_cast<float*>(cave);
    const auto env = [](const char* name) { const char* v = std::getenv(name); return v && *v ? std::strtof(v, nullptr) : 1.0f; };
    g_side_views[0] = env("SHADGT_VR_MIRROR_LOD"), g_side_views[1] = env("SHADGT_VR_CUBE_LOD");
    g_side_views[2] = env("SHADGT_VR_MIRROR_FAR"), g_side_views[3] = env("SHADGT_VR_CUBE_FAR");
    u8* at = cave + 32;
    const auto put = [&](std::initializer_list<int> bytes) { for (int b : bytes) *at++ = u8(b); };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    const int cube = Is173() ? 0xac : 0x9c, object = Is173() ? 0xb0 : 0xa0; // 1.73 keeps these 0x10 nearer to rbp
    u8* const do_lod = at;
    put({0x48, 0x89, 0x1d}), rel(cave + 16);                           // mov [settings], rbx
    put({0x41, 0x83, 0xfb, 0x04, 0x75, 0x08});                         // cmp r11d, 4; jne +8
    put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave);                          // vmulss xmm1, xmm1, [word 0]
    put({0x80, 0xbd, cube, 0xfe, 0xff, 0xff, 0x00, 0x74, 0x08});       // cmp byte [rbp-0x164], 0; je +8
    put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 4);                      // vmulss xmm1, xmm1, [word 1]
#ifdef RYGT_VR_DEV
    constexpr bool live = true; // words "eyefine" and "eyemid"
    g_eye_lod = reinterpret_cast<float*>(cave + 24);
#else
    constexpr bool live = false;
#endif
    if (const float eyes = env("SHADGT_VR_EYE_LOD"); eyes != 1.0f || live) {
        std::memcpy(cave + 24, &eyes, 4);
        put({0x41, 0x83, 0xfb, 0x00, 0x75, 0x08});                     // cmp r11d, 0; jne +8
        put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 24);                 // vmulss xmm1, xmm1, [cave + 24]
    }
    // GFX-GT7-739 (SHADGT_VR_EVEN_DETAIL, 1.5 unless set, 0: off): the course's own divisor of the detail (lodVRHq.discreteBase, 0.52 to 3.9; in xmm2
    // here) counts for the eyes as this at most.
    const char* const even = std::getenv("SHADGT_VR_EVEN_DETAIL");
    if (const float limit = even ? std::strtof(even, nullptr) : 1.5f; limit > 0.0f) {
        const float inverse = 1.0f / std::clamp(limit, 0.5f, 10.0f);
        std::memcpy(cave + 28, &inverse, 4);
        put({0x45, 0x85, 0xdb, 0x75, 0x14});                   // test r11d, r11d; jne +20
        put({0xc5, 0xea, 0x59, 0x15}), rel(cave + 28);         // vmulss xmm2, xmm2, [1 / limit]
        put({0xc5, 0xea, 0x5f, 0x15}), rel(game + At(0x3d599c4));  // vmaxss xmm2, xmm2, [1.0]
        put({0xc5, 0xf2, 0x59, 0xca});                         // vmulss xmm1, xmm1, xmm2
    }
    for (u8 b : Places::Bytes(0x1c35188, lod)) *at++ = b;
    // GFX-GT7-431: the eyes' views have the number's lowest bit set, others not.
    put({0x41, 0x83, 0xfb, 0x00, 0x75, 0x0e});                         // cmp r11d, 0; jne to the and
    put({0x80, 0xbd, cube, 0xfe, 0xff, 0xff, 0x00, 0x75, 0x05});       // cmp byte [rbp-0x164], 0; jne to the and
    put({0x80, 0x4e, 0x34, 0x01, 0xc3});                               // or byte [rsi+0x34], 1; ret
    put({0x80, 0x66, 0x34, 0xfe, 0xc3});                               // and byte [rsi+0x34], 0xfe; ret
    u8* const do_mirror_far = at;
    for (u8 b : mirror_far) *at++ = b;
    put({0xc5, 0xda, 0x59, 0x25}), rel(cave + 8), put({0xc3});         // vmulss xmm4, xmm4, [word 2]; ret
    u8* const do_mirror_world = at;
    put({0xc5, 0xfa, 0x10, 0x4b, 0x44, 0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 8); // xmm1 = [rbx+0x44] * word 2
    put({0x48, 0x8b, 0xbd, object, 0xfe, 0xff, 0xff, 0xe9}), rel(game + At(0x1c36fcc)); // mov rdi, [rbp-0x160]; jmp
    u8* const do_env_far = at;
    for (u8 b : env_far) *at++ = b;
    put({0xc5, 0xd2, 0x59, 0x2d}), rel(cave + 12), put({0xc3});        // vmulss xmm5, xmm5, [word 3]; ret
    u8* const do_env_world = at;
    for (u8 b : env_world) *at++ = b;
    put({0xc5, 0xf2, 0x59, 0x0d}), rel(cave + 12), put({0xc3});        // vmulss xmm1, xmm1, [word 3]; ret
    FlushInstructionCache(GetCurrentProcess(), cave, 256);
    const auto patch = [&](u64 where, size_t size, u8 op, const u8* to) { // op: 0xe8 call, 0xe9 jmp
        u8* const p = game + At(where); DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        const s32 d = s32(to - (p + 5));
        p[0] = op; std::memcpy(p + 1, &d, 4); std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old); FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    patch(0x1c35188, 13, 0xe8, do_lod);           patch(0x1c37982, 5, 0xe8, do_mirror_far);
    patch(0x1c395fe, 6, 0xe9, do_mirror_world);   patch(0x1c36e18, 5, 0xe8, do_env_far);
    patch(0x1c36fc5, 7, 0xe8, do_env_world);
}

/// GFX-GT7-442 (SHADGT_VR_COURSE_TEXTURES, metres, 0 off): signs, walls and road show a quarter of their textures' size
/// (level 2) unless the game has loaded the rest, which it wants within 150 m and only as far as the course's left-over
/// memory goes: 118 MiB for textures of 282, always full, 35 to 89 textures asked for in vain. On a flat screen that
/// hardly shows; the sharp view has 68 pixels a degree. The pool (0x63ec920; built at 0x271c610, taken down with the course)
/// gets the pages it lacks from the direct memory the game leaves unused, and the distance grows once all of them fit.
/// Manager: +0 texture set, +8 vector of free 64 KiB pages (their direct memory offsets). Set +0x1a0: +8 count,
/// +0x48 records of 0x40, +8 (u16) all pages of a texture.
using BuildPool = void(PS4_SYSV_ABI*)(u8* manager, void* memory);
BuildPool g_build_pool{};
u8* g_pool_game{};
std::atomic<float*> g_texture_reach{};
float CourseTextures() {
    static const float metres = [] {
        const char* const env = std::getenv("SHADGT_VR_COURSE_TEXTURES");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.0f, 5000.0f) : 600.0f;
    }();
    return metres;
}
void PS4_SYSV_ABI BuildPoolHook(u8* manager, void* memory) {
    float* const reach = g_texture_reach.load();
    if (reach) *reach = 0.0f;
    g_build_pool(manager, memory);
    const auto read = []<typename T>(const u8* at, T) { T v; std::memcpy(&v, at, sizeof(v)); return v; };
    const auto pointer = [&](const u8* at) { return reinterpret_cast<u8*>(read(at, u64{})); };
    const u8* const head = pointer(pointer(manager) + 0x1a0);
    const u32 count = read(head + 8, u32{});
    const u8* const records = pointer(head + 0x48);
    u64 need = 0;
    for (u32 i = 0; i < count; ++i) need += read(records + u64{i} * 0x40 + 8, u16{});
    const u64 have = (read(manager + 0x18, u64{}) - read(manager + 0x10, u64{})) / 8;
    // The game never frees these pages: kept for the next course.
    static constexpr u64 kPage = 0x10000, kBlock = 0x200000, kMost = 1024 * 1024 * 1024 / kPage;
    static std::vector<s64> spare;
    using Allocate = s32(PS4_SYSV_ABI*)(u64 size, u64 alignment, s32 type, s64* at);
    static const auto allocate = reinterpret_cast<Allocate>( // sceKernelAllocateMainDirectMemory
        GetProcAddress(GetModuleHandleA("libkernel.prx"), "B+vc2AO2Zrc"));
    const u64 missing = std::min(need > have ? need - have : 0, kMost);
    while (allocate && spare.size() < missing) {
        s64 at = 0;
        if (allocate(kBlock, kBlock, 3, &at) != 0) break; // 3: written by the processor, read by the card
        for (u64 page = 0; page < kBlock; page += kPage) spare.push_back(at + static_cast<s64>(page));
    }
    const u64 more = std::min<u64>(missing, spare.size());
    if (more != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u8*, u64)>(g_pool_game + At(0xd62ab0))(manager + 8, have + more); // reserve
        u8* const end = pointer(manager + 0x18);
        std::memcpy(end, spare.data(), more * 8);
        const u64 now = reinterpret_cast<u64>(end) + more * 8;
        std::memcpy(manager + 0x18, &now, sizeof(now));
    }
    const bool all = have + more >= need;
    if (reach && all) *reach = CourseTextures();
    Log("course textures: %u, %llu MiB; the game's room %llu MiB, added %llu MiB%s", count, need / 16, have / 16, more / 16,
        all ? "" : ", still too little: the distance stays");
}

/// GFX-GT7-360 (SHADGT_GT7_PS5_TEXTURES: 1 both, d distance, l limit): the course's own PS5 values instead of
/// its PS4 ones. Distance: up to where textures are asked for in full (misc +0x16c -> +0x168, read at
/// 0x235ed37). Limit: the finest level kept (course +0x1abc -> +0x1ac0, read at 0x239aca2 and 0x23a3d2f).
std::atomic<u8*> g_course_misc{}, g_course_limits{};
void Ps5Textures(Native::NearCode& code, u8* game) {
    const char* const env = std::getenv("SHADGT_GT7_PS5_TEXTURES");
    const bool both = env && env[0] == '1', far_on = both || (env && env[0] == 'd'),
               limit_on = both || (env && env[0] == 'l');
#ifndef RYGT_VR_DEV
    if (!far_on && !limit_on && CourseTextures() <= 0.0f) return;
#endif
    static constexpr std::array<u8, 8> distance{0xc5, 0xfa, 0x10, 0x80, 0x6c, 0x01, 0x00, 0x00};
    static constexpr std::array<u8, 6> limit{0x8b, 0xb0, 0xbc, 0x1a, 0x00, 0x00};
    if (!Matches(game, 0x235ed37, distance, "the textures' distance") ||
        !Matches(game, 0x239aca2, limit, "the textures' limit") ||
        !Matches(game, 0x23a3d2f, limit, "the textures' limit")) {
        return;
    }
    u8* at = code.Alloc(128);
    if (!at) return;
    u8* const cave = at;
    const auto put = [&](std::span<const u8> bytes) { for (u8 b : bytes) *at++ = b; };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    static constexpr std::array<u8, 3> keep{0x48, 0x89, 0x05}; // mov [rip + rel], rax
    at += 32; // two pointers and the float of g_texture_reach
    u8* const read_distance = at;
    put(keep), rel(cave), put(distance);
    if (far_on) at[-4] = 0x68;
    put(std::to_array<u8>({0xc5, 0xfa, 0x5f, 0x05})), rel(cave + 16); // vmaxss xmm0, xmm0, [g_texture_reach]
    *at++ = 0xc3;
    u8* const read_limit = at;
    put(keep), rel(cave + 8), put(limit);
    if (limit_on) at[-4] = 0xc0;
    *at++ = 0xc3;
    FlushInstructionCache(GetCurrentProcess(), cave, 128);
    g_course_misc = cave, g_course_limits = cave + 8;
    g_texture_reach = reinterpret_cast<float*>(cave + 16);
    const auto patch = [&](u64 where, size_t size, const u8* to) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        const s32 d = s32(to - (p + 5));
        p[0] = 0xe8;
        std::memcpy(p + 1, &d, 4);
        std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    patch(0x235ed37, 8, read_distance), patch(0x239aca2, 6, read_limit), patch(0x23a3d2f, 6, read_limit);
    Log("textures: distance %s, limit %s", far_on ? "PS5" : "PS4", limit_on ? "PS5" : "PS4");
}

/// GFX-GT7-440: the game moves its camera a little in every picture for its anti-aliasing (49 places, up to 0.4 of a
/// wide view's pixel), in the eye pictures too. FrameJitter's place is written over the one its TAA would take back, so
/// the move stayed in the picture, and the sharp view enlarged it to 2 to 4 of its pixels: the headset's picture shook.
/// The view set-up reads the width of the move at 0x35835d3 (effects +0x1694) with 0 in
/// xmm0 already; for the eyes (0x62df608 = VR, 0x62df609 = a flat picture) that 0 stays. Flat pictures keep it.
u8* g_no_game_jitter{}; ///< 1: as above; 0 (word "gamejit"): the eyes are moved too
void NoGameJitter(Native::NearCode& code, u8* game) {
    static constexpr std::array<u8, 8> width{0xc5, 0xfa, 0x10, 0x80, 0x94, 0x16, 0x00, 0x00};
    if (!Matches(game, 0x35835d3, width, "the camera's jitter")) return;
    u8* at = code.Alloc(64);
    if (!at) return;
    u8* const cave = at;
    const auto put = [&](std::span<const u8> bytes) { for (u8 b : bytes) *at++ = b; };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    const auto is = [&](const u8* flag, u8 value) { // cmp byte [flag], value
        put(std::array<u8, 2>{0x80, 0x3d}), rel(flag - 1), *at++ = value;
    };
    *at++ = 1; // the switch
    at = cave + 8;
    u8* const go = at;
    is(cave, 0), put(std::array<u8, 2>{0x74, 0x12});            // je read
    is(game + kVrOn, 1), put(std::array<u8, 2>{0x75, 0x09}); // jne read
    is(game + kVrFlat, 0), put(std::array<u8, 2>{0x74, 0x08}); // je done
    put(width);                                                  // read: vmovss xmm0, [rax + 0x1694]
    *at++ = 0xe9, rel(game + At(0x35835db));                         // done: jmp back
    FlushInstructionCache(GetCurrentProcess(), cave, 64);
    u8* const p = game + At(0x35835d3);
    DWORD old = 0;
    if (!VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &old)) return;
    const s32 d = s32(go - (p + 5));
    p[0] = 0xe9;
    std::memcpy(p + 1, &d, 4);
    std::memset(p + 5, 0x90, 3);
    VirtualProtect(p, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 8);
    g_no_game_jitter = cave;
    Log("the eyes are drawn without the game's own jitter");
}

/// GFX-GT7-444: on a monitor the game blends its glow with the picture before's (currentBlendWeight); in stereo it loads
/// 1 instead (0x27b001e), so the sun's glare, which hangs on a few pixels at the roof's edge, went on and off for single
/// pictures over the whole view. Now that instruction reads this: the share of the new picture in the glow.
/// SHADGT_VR_GLOW_SHARE, 1: as the game does.
float* g_glow_share{};
float GlowShare() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_GLOW_SHARE");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.02f, 1.0f) : 0.25f;
    }();
    return wanted;
}
void SmoothGlow(Native::NearCode& code, u8* game) {
    // vmovss xmm0, [1.0]; cmp byte [0x62df609], 0
    static constexpr std::array<u8, 15> load{0xc5, 0xfa, 0x10, 0x05, 0x9e, 0x99, 0x5a, 0x01,
                                             0x80, 0x3d, 0xdc, 0xf5, 0xb2, 0x03, 0x00};
    if (GlowShare() >= 1.0f || !Matches(game, 0x27b001e, load, "the glow's share")) return;
    u8* const place = code.Alloc(16);
    u8* const at = game + At(0x27b0022);
    DWORD old = 0;
    if (!place || !VirtualProtect(at, 4, PAGE_EXECUTE_READWRITE, &old)) return;
    g_glow_share = reinterpret_cast<float*>(place);
    *g_glow_share = GlowShare();
    const s32 distance = s32(place - (at + 4));
    std::memcpy(at, &distance, 4);
    VirtualProtect(at, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 4);
    Log("the glow keeps %.0f %% of the picture before", 100.0 * (1.0 - GlowShare()));
}

/// GFX-GT7-733: other bytes in the game's code or data. False: nothing was changed.
bool Overwrite(u8* at, std::span<const u8> bytes) {
    DWORD old = 0;
    if (!VirtualProtect(at, bytes.size(), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(at, bytes.data(), bytes.size());
    VirtualProtect(at, bytes.size(), old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, bytes.size());
    return true;
}

/// GFX-GT7-733: more room in the block all of a race's pictures lie in (see SetEyeSize, which runs before this).
bool MoreRaceRoom(u8* game, u32 mib, const char* what) {
    static constexpr std::array<u64, 2> places{0x27ba9f2, 0x27baa03}; // mov ecx (a Pro), mov eax
    static constexpr std::array<u8, 2> codes{0xb9, 0xb8};
    std::array<u32, 2> sizes{};
    for (size_t i = 0; i < places.size(); ++i) {
        std::memcpy(&sizes[i], game + At(places[i]) + 1, sizeof(u32));
        if (game[At(places[i])] != codes[i] || u64{sizes[i]} + (u64{mib} << 20) > 0x7fe00000) {
            Log("no more room for the race's pictures: %s stays as it was", what);
            return false;
        }
        sizes[i] += mib << 20;
    }
    for (size_t i = 0; i < places.size(); ++i) {
        std::array<u8, 4> bytes;
        std::memcpy(bytes.data(), &sizes[i], sizeof(u32));
        if (!Overwrite(game + At(places[i]) + 1, bytes)) return false;
    }
    Log("%u MiB more for the race's pictures (%s): %u, on a Pro %u", mib, what, sizes[1] >> 20, sizes[0] >> 20);
    return true;
}

/// GFX-GT7-795: the places that give the effects their time read ours instead (see EffectsClock).
void HookEffectsClock(Native::NearCode& code, u8* game) {
    const char* const env = std::getenv("SHADGT_VR_EFFECTS_CLOCK");
    if (env && env[0] == '0') return;
    struct Place {
        u64 at; // of the distance, the instruction's last 4 bytes
        std::array<u8, 8> bytes;
        size_t member;
    };
    static constexpr std::array<Place, 8> places{{
        {0x1edc328, {0xc5, 0xfa, 0x59, 0x05, 0xc4, 0x28, 0x07, 0x02}, offsetof(EffectsClock, step)},
        {0x1ee764f, {0x00, 0x48, 0x8d, 0x15, 0x9d, 0xee, 0x05, 0x02}, offsetof(EffectsClock, rates)},
        {0x25fba54, {0xc5, 0xfa, 0x10, 0x05, 0xe8, 0x22, 0x8f, 0x01}, offsetof(EffectsClock, least)},
        {0x25fb9da, {0xc5, 0xfa, 0x10, 0x15, 0x66, 0x7a, 0x76, 0x01}, offsetof(EffectsClock, least_far)},
        {0x25fba1a, {0xc5, 0xf8, 0x2e, 0x05, 0xe2, 0x2f, 0x95, 0x01}, offsetof(EffectsClock, least_light)},
        {0x26006cb, {0xc5, 0xfa, 0x10, 0x25, 0x75, 0x2d, 0x76, 0x01}, offsetof(EffectsClock, least_far)},
        {0x25fbf67, {0xc5, 0xfa, 0x10, 0x0d, 0xd9, 0x1d, 0x8f, 0x01}, offsetof(EffectsClock, least_ground)},
        {0x25fc123, {0xc5, 0xfa, 0x10, 0x0d, 0x1d, 0x1c, 0x8f, 0x01}, offsetof(EffectsClock, least_ground)},
    }};
    static constexpr u64 kFixed = 0x349ee9d;
    static constexpr std::array<u8, 5> fixed{0xb8, 0x89, 0x88, 0x88, 0x3c}; // mov eax, 1/60
    for (const Place& place : places) {
        if (!Matches(game, place.at - 4, place.bytes, "the effects' clock")) return;
    }
    if (!Matches(game, kFixed, fixed, "the effects' clock")) return;
    u8* const cave = code.Alloc(80);
    if (!cave) return;
    u8* const start = reinterpret_cast<u8*>((reinterpret_cast<u64>(cave) + 15) & ~u64{15});
    static_assert(sizeof(EffectsClock) == 40);
    g_effects_clock = new (start) EffectsClock{};
    u8* const load = start + 48; // mov eax, [fixed]; ret
    const s32 back = static_cast<s32>(start + offsetof(EffectsClock, fixed) - (load + 6)), there = static_cast<s32>(load - (game + At(kFixed) + 5));
    load[0] = 0x8b, load[1] = 0x05, load[6] = 0xc3;
    std::memcpy(load + 2, &back, 4);
    FlushInstructionCache(GetCurrentProcess(), load, 7);
    std::array<u8, 5> call{0xe8};
    std::memcpy(call.data() + 1, &there, 4);
    if (!Overwrite(game + At(kFixed), call)) return;
    for (const Place& place : places) {
        const s32 distance = static_cast<s32>(start + place.member - (game + At(place.at) + 4));
        if (!Overwrite(game + At(place.at), std::bit_cast<std::array<u8, 4>>(distance))) return;
    }
    Log("spray, smoke and sparks go by real time");
}

/// GFX-GT7-796 (SHADGT_VR_PUDDLE_RATE, 30 or 60): a wheel in standing water throws one splash each 1/15 s, a sixth of the headset's
/// pictures. The loads of that period (and of minus it) read the game's own 1/30 or 1/60 instead; others use the constant too.
void PuddleRate(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_PUDDLE_RATE");
    const int rate = env && *env ? std::atoi(env) : 0;
    if (rate != 30 && rate != 60) return;
    struct Load {
        u64 at;
        s32 was;
        bool minus;
    };
    static constexpr std::array<Load, 6> loads{{{0x252f744, 0x019bc280, false}, {0x252f74c, 0x01a20458, true}, {0x2531d5b, 0x01a1de49, true},
                                                {0x2531d63, 0x019b9c61, false}, {0x2531dc0, 0x01a1dde4, true}, {0x2531dc8, 0x019b9bfc, false}}};
    const u64 plus = rate == 30 ? 0x3f49a68 : 0x3f4f468, minus = rate == 30 ? 0x3f4f450 : 0x3f4fbac;
    const auto value = [&](u64 at) {
        float f;
        std::memcpy(&f, game + At(at), 4);
        return f;
    };
    const float period = 1.0f / static_cast<float>(rate);
    if (std::abs(value(plus) - period) > 1e-6f || std::abs(value(minus) + period) > 1e-6f) return;
    for (const Load& load : loads) {
        if (!Matches(game, load.at, std::bit_cast<std::array<u8, 4>>(load.was), "the splashes' period")) return;
    }
    for (const Load& load : loads) {
        const s32 distance = static_cast<s32>(At(load.minus ? minus : plus) - (At(load.at) + 4));
        if (!Overwrite(game + At(load.at), std::bit_cast<std::array<u8, 4>>(distance))) return;
    }
    Log("a wheel in standing water throws %d splashes a second", rate);
}

/// GFX-GT7-802 (SHADGT_VR_CAR_CUBE_RANGE, metres): a rival within 30 m mirrors the live surroundings (256x256, with the other cars, the
/// light of now), one beyond a fixed picture of 128x128 made for that part of the track: seen sharp in a headset, plastic. The game
/// picks at 0x2598017, for each car; only its limit is changed.
#ifdef RYGT_VR_DEV
float* g_car_cube_range = nullptr;
#endif
constexpr float kCarCubeRange = 60.0f; // further, a rival still in a tunnel would shine with the light outside
float CarCubeRangeWanted() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_CAR_CUBE_RANGE");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 30.0f, 300.0f) : kCarCubeRange;
    }();
    return wanted;
}
void CarCubeRange(Native::NearCode& code, u8* game) {
    // vmovss xmm0, [0x63c5638]; vmovss xmm1, [rbp-0x210]; vmulss xmm0, xmm0, xmm0
    static constexpr std::array<u8, 20> was{0xc5, 0xfa, 0x10, 0x05, 0x19, 0xd6, 0xe2, 0x03, 0xc5, 0xfa,
                                            0x10, 0x8d, 0xf0, 0xfd, 0xff, 0xff, 0xc5, 0xfa, 0x59, 0xc0};
    if (!Matches(game, 0x2598017, was, "the cars' reflections")) return;
    u8* const cave = code.Alloc(16);
    if (!cave) return;
    const float metres = CarCubeRangeWanted();
    std::memcpy(cave, &metres, 4);
    if (Overwrite(game + At(0x259801b), std::bit_cast<std::array<u8, 4>>(static_cast<s32>(cave - (game + At(0x259801f)))))) {
        Log("cars mirror the live surroundings up to %g m", metres);
    }
#ifdef RYGT_VR_DEV
    g_car_cube_range = reinterpret_cast<float*>(cave);
#endif
}

/// GFX-GT7-797 (SHADGT_VR_CUBE_PIXELS, 256: as the game has it): the picture around the cars that paint, chrome and glass mirror, with sides of 512 pixels
/// instead of 256. The size comes in as an argument (0: the default) at 0x27baae0; the filters behind it know 512.
void FinerCube(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_CUBE_PIXELS");
    if (env && *env && std::atoi(env) != 512) return;
    if (const char* const neo = std::getenv("SHADGT_NEO"); !neo || neo[0] != '1') {
        Log("SHADGT_VR_CUBE_PIXELS needs the PS4 Pro mode: the reflections keep their size"); // the filter's room is half as large without
        return;
    }
    // test r14d, r14d; mov eax, 0x100; lea rsi, [rbp-0x4c]; cmovg eax, r14d
    static constexpr std::array<u8, 16> size{0x45, 0x85, 0xf6, 0xb8, 0x00, 0x01, 0x00, 0x00, 0x48, 0x8d, 0x75, 0xb4, 0x41, 0x0f, 0x4f, 0xc6};
    static constexpr std::array<u8, 16> finer{0xb8, 0x00, 0x02, 0x00, 0x00, 0x48, 0x8d, 0x75, 0xb4, 0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00};
    if (!Matches(game, 0x27bab16, size, "the reflections' size") || !MoreRaceRoom(game, 40, "finer reflections")) return;
    if (Overwrite(game + At(0x27bab16), finer)) Log("reflection cube of 512x512");
}

/// GFX-GT7-801 (SHADGT_VR_SPRAY_SIZE): the game draws spray, smoke and dust into a small picture an eye and picks one of six sizes anew for each
/// frame (0x34ae50a), so that what the particles cover stays below half an eye's pixels. Near a limit it went back and forth, 129 times in
/// 2,800 frames: the spray jumped as if it had few pictures a second. Now a coarser size takes 6 frames in a row that ask for it, a finer
/// one 60 with some room to spare. The sum it goes by (+0x298, made in 0x34ac050) is set to one that gives the size held.
using SortParticles = u64(PS4_SYSV_ABI*)(u8*, void*, void*, void*);
SortParticles g_sort_particles{};
constexpr std::array<float, 6> kSprayAreas{0.1875f, 0.13020833f, 0.083333333f, 0.046875f, 0.032552083f, 0.020833333f}; // of the eye: 480x640 to 160x213 of 1280x1280
int SpraySizeHeld() {                                                                                                  // 0 to 5; -1: slowly
    static const int wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SPRAY_SIZE");
        return env && env[0] >= '0' && env[0] <= '5' ? env[0] - '0' : -1;
    }();
#ifdef RYGT_VR_DEV
    static constexpr std::array<const char*, 6> words{"size0", "size1", "size2", "size3", "size4", "size5"};
    for (int i = 0; i < 6; ++i) {
        if (Dev(words[i])) return i;
    }
#endif
    return wanted;
}
float SprayBudget() { // how much of an eye's pixels the particles may cover
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_SPRAY_BUDGET");
        return env && *env ? std::clamp(std::strtof(env, nullptr), 0.1f, 16.0f) : 4.0f;
    }();
#ifdef RYGT_VR_DEV
    if (Dev("budget05")) return 0.5f;
    if (Dev("budget2")) return 2.0f;
#endif
    return wanted;
}
u64 PS4_SYSV_ABI SortParticlesHook(u8* self, void* a, void* b, void* c) {
    const u64 result = g_sort_particles(self, a, b, c);
    if (!g_game || g_game[kVrOn] != 1 || Dev("sizegame")) return result;
    struct Held {
        u8* self = nullptr;
        int size = 0;
        u32 coarser = 0, finer = 0;
    };
    static std::array<Held, 4> all{};
    static std::mutex mutex;
    float covered, budget;
    std::memcpy(&covered, self + 0x298, 4);
    std::memcpy(&budget, self + 0x2c4, 4);
    if (!(budget > 0.0f) || !(covered >= 0.0f)) return result;
    std::scoped_lock lock{mutex};
    Held* held = nullptr;
    for (Held& one : all) {
        if (one.self == self || !one.self) {
            held = &one;
            break;
        }
    }
    if (!held) held = &all[0];
    if (held->self != self) *held = {.self = self};
    if (const int fixed = SpraySizeHeld(); fixed >= 0) {
        held->size = fixed;
    } else {
        const float room = SprayBudget();
        const bool coarser = held->size < 5 && covered * kSprayAreas[held->size] > room;
        const bool finer = held->size > 0 && covered * kSprayAreas[held->size - 1] <= 0.7f * room;
        held->coarser = coarser ? held->coarser + 1 : 0, held->finer = finer ? held->finer + 1 : 0;
        if (held->coarser >= 6) {
            ++held->size, held->coarser = 0;
        } else if (held->finer >= 60) {
            --held->size, held->finer = 0;
        }
    }
    const float says = 0.999f * budget / kSprayAreas[held->size];
    std::memcpy(self + 0x298, &says, 4);
#ifdef RYGT_VR_DEV
    if (static u32 calls = 0; ++calls % 90 == 0) Log("[spray] covered %.2f eyes, size %d, budget %.2f", covered, held->size, budget);
#endif
    return result;
}
void HoldSpraySize(Native::NearCode& code, u8* exe_base, u8* game) {
    const char* const env = std::getenv("SHADGT_VR_SPRAY_SIZE");
    if (env && env[0] == 'g') return; // game
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 24> sizes{0x08, 0x02, 0x03, 0x01, 0x10, 0x0c, 0x05, 0x05, 0x04, 0x03, 0x01, 0x01,
                                              0x10, 0x04, 0x03, 0x01, 0x20, 0x18, 0x05, 0x05, 0x08, 0x06, 0x01, 0x01};
    static constexpr std::array<u8, 9> reads{0xc4, 0xc1, 0x7a, 0x10, 0x85, 0x98, 0x02, 0x00, 0x00}; // vmovss xmm0, [r13+0x298]
    if (!Matches(game, 0x5947c30, sizes, "the spray's sizes") || !Matches(game, 0x34ae3c2, reads, "the spray's size")) return;
    g_sort_particles = reinterpret_cast<SortParticles>(
        Hook(code, exe_base, 0x34ac050, entry, reinterpret_cast<void*>(&SortParticlesHook), "GT7 particles' order"));
    if (g_sort_particles) Log("the small picture of spray changes its size slowly");
}

#ifdef RYGT_VR_DEV
/// DIAG-GT7-800: once a second: the effects' time a picture (least, most, sum of the race's, the real and the fixed clock) and
/// how many puddle splashes and tyre puffs were asked for.
using EffectsPrep = u64(PS4_SYSV_ABI*)(u8*, void*, void*, void*);
EffectsPrep g_effects_prep{};
std::atomic<u64>*g_puddle_splashes{}, *g_tyre_puffs{};
u64 PS4_SYSV_ABI EffectsPrepHook(u8* self, void* a, void* b, void* c) {
    const u64 result = g_effects_prep(self, a, b, c);
    static float least = 1e9f, most = 0.0f, sums[3]{};
    static u32 pictures = 0, none = 0;
    const auto clock = [] { return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count()); }; // ns
    static u64 since = clock(), splashes = 0, puffs = 0;
    if (const u8* const state = *reinterpret_cast<u8**>(self + 0x80)) {
        const float* const steps = reinterpret_cast<const float*>(state + 0xdc);
        least = std::min(least, steps[0]), most = std::max(most, steps[0]), none += steps[0] == 0.0f, ++pictures;
        for (int i = 0; i < 3; ++i) sums[i] += steps[i];
    }
    if (const u64 now = clock(); now - since > 1'000'000'000) {
        const float seconds = static_cast<float>(now - since) * 1e-9f;
        const u64 all_splashes = g_puddle_splashes ? g_puddle_splashes->load() : 0, all_puffs = g_tyre_puffs ? g_tyre_puffs->load() : 0;
        Log("[effects] %u pictures in %.2f s: race step %.1f to %.1f ms, %u of 0; a second: %.2f s race, %.2f real, %.2f fixed; splashes %llu, tyre calls %llu",
            pictures, seconds, least * 1e3f, most * 1e3f, none, sums[0] / seconds, sums[1] / seconds, sums[2] / seconds,
            static_cast<unsigned long long>(all_splashes - splashes), static_cast<unsigned long long>(all_puffs - puffs));
        since = now, splashes = all_splashes, puffs = all_puffs, pictures = none = 0, least = 1e9f, most = 0.0f, sums[0] = sums[1] = sums[2] = 0.0f;
    }
    return result;
}
void WatchEffects(Native::NearCode& code, u8* exe_base) {
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 6> splash{0x8b, 0x8e, 0x9c, 0x00, 0x00, 0x00};
    g_puddle_splashes = Count(code, exe_base, 0x34c5c60, splash, "GT7 puddle splash");
    g_tyre_puffs = Count(code, exe_base, 0x26221b0, entry, "GT7 tyre puffs");
    g_effects_prep = reinterpret_cast<EffectsPrep>(
        Hook(code, exe_base, 0x349ebe0, entry, reinterpret_cast<void*>(&EffectsPrepHook), "GT7 effects' time"));
}
#endif

/// GFX-GT7-733 (SHADGT_VR_MIRROR_SCALE, 1.5 or 2): the size of the car's mirrors in stereo, times 1024x256 an eye. The
/// game has a factor for it, 1.0 at 0x5904e10, which only the mirrors read (0x25ac14d, 0x25af43c): pictures, view,
/// light grid and shader constants all go by it.
void LargerMirrors(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_MIRROR_SCALE");
    if (!env || !*env) return;
    const float scale = std::strtof(env, nullptr);
    if (scale == 1.0f) return;
    if (scale != 1.5f && scale != 2.0f) {
        Log("SHADGT_VR_MIRROR_SCALE takes 1, 1.5 or 2: the mirrors keep their size");
        return;
    }
    static constexpr std::array<u8, 4> one{0x00, 0x00, 0x80, 0x3f};
    static constexpr std::array<u8, 8> grid{0xc5, 0xfa, 0x10, 0x05, 0xbb, 0x8c, 0x35, 0x03};
    static constexpr std::array<u8, 9> pass{0xc4, 0xe2, 0x79, 0x18, 0x05, 0xcb, 0x59, 0x35, 0x03};
    if (!Matches(game, 0x5904e10, one, "the mirrors' scale") || !Matches(game, 0x25ac14d, grid, "the mirrors' light grid") ||
        !Matches(game, 0x25af43c, pass, "the mirrors' pictures") ||
        !MoreRaceRoom(game, scale == 2.0f ? 72 : 32, "larger mirrors")) {
        return;
    }
    if (!Overwrite(game + At(0x5904e10), std::bit_cast<std::array<u8, 4>>(scale))) return;
    mirror_width = static_cast<u32>(1024 * scale), mirror_height = static_cast<u32>(256 * scale);
    Log("car mirrors of %ux%u an eye", mirror_width, mirror_height);
}

/// GFX-GT7-733 (SHADGT_VR_BLOOM_FINE=1): in stereo the game makes its glow from a picture of half the sides a monitor
/// gets (0x27ad9db goes to the halving at 0x27b1514). Now it goes past it. The blur's radius (0x27adc35) and how far it
/// reads (r12d, used at 0x27ada07) are in pixels of that picture: both are doubled, so the glow stays as wide.
void FineBloom(Native::NearCode& code, u8* game) {
    const char* const env = std::getenv("SHADGT_VR_BLOOM_FINE");
    if (!env || env[0] != '1') return;
    static constexpr u64 kHalve = 0x27ad9d2, kJump = 0x27ad9db, kRadius = 0x27adc2f, kCave = 0x27adc35, kBack = 0x27adc3f,
                         kFull = 0x27ada03;
    static constexpr std::array<u8, 15> halve{0x75, 0x0d, 0x80, 0x3d, 0x2e, 0x1c, 0xb3, 0x03, 0x00,
                                              0x0f, 0x84, 0x33, 0x3b, 0x00, 0x00};
    static constexpr std::array<u8, 16> radius{0x75, 0x04, 0xc5, 0xfa, 0x58, 0xc0, 0x8b, 0x40,
                                               0x34, 0x4c, 0x8d, 0x8d, 0x60, 0xf2, 0xff, 0xff};
    if (!Matches(game, kHalve, halve, "the glow's size") || !Matches(game, kRadius, radius, "the glow's radius")) return;
    u8* const cave = code.Alloc(64);
    if (!cave || !MoreRaceRoom(game, 16, "a finer glow")) return;
    size_t at = 0;
    const auto put = [&](std::initializer_list<u8> bytes) {
        for (const u8 byte : bytes) cave[at++] = byte;
    };
    const auto distance = [&](const u8* to, size_t rest) { // `rest`: bytes of the instruction after the distance
        const s32 value = static_cast<s32>(to - (cave + at + 4 + rest));
        std::memcpy(cave + at, &value, 4);
        at += 4;
    };
    put({0x80, 0x3d}), distance(game + kVrOn, 1), put({0x01});   // cmp byte [stereo], 1
    put({0x75, 0x0d});                                           // jne over the addition
    put({0x80, 0x3d}), distance(game + kVrFlat, 1), put({0x00}); // cmp byte [flat picture], 0
    put({0x75, 0x04});                                           // jne over the addition
    put({0xc5, 0xfa, 0x58, 0xc0});                               // vaddss xmm0, xmm0, xmm0
    for (size_t i = 6; i < radius.size(); ++i) cave[at++] = radius[i]; // mov eax, [rax+0x34]; lea r9, [rbp-0xda0]
    put({0xe9}), distance(game + At(kBack), 0);
    u8* const reach = cave + at;       // in place of the halving; 0x27ad9db comes here in stereo only
    put({0x45, 0x01, 0xe4});           // add r12d, r12d
    put({0xe9}), distance(game + At(kFull), 0);
    FlushInstructionCache(GetCurrentProcess(), cave, at);

    std::array<u8, 10> jump{0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90};
    const s32 to = static_cast<s32>(cave - (game + At(kCave) + 5));
    std::memcpy(jump.data() + 1, &to, 4);
    std::array<u8, 6> past{0x0f, 0x84, 0, 0, 0, 0}; // je reach
    const s32 to_reach = static_cast<s32>(reach - (game + At(kJump) + 6));
    std::memcpy(past.data() + 2, &to_reach, 4);
    if (!Overwrite(game + At(kJump), past)) return;
    if (!Overwrite(game + At(kCave), jump)) { // both or neither
        Overwrite(game + At(kJump), Places::Bytes(kHalve, halve).subspan(9));
        return;
    }
    Log("the glow is made from a picture as fine as on a monitor");
}

/// GFX-GT7-733 (SHADGT_VR_FOG): in stereo with the course's vrQuality at 0 the light in the fog gets 32 slices of depth
/// instead of 48 (0x1bd66ec); the 3D pictures are made with that number (0x27e0de7). 1: always 48. Any value, 0 too:
/// what the course asks for is logged when it changes; no line: the game made no such fog.
u64(PS4_SYSV_ABI* g_fog_setup)(u8*, const u8*, const u8*){};
u64 PS4_SYSV_ABI FogSetupHook(u8* out, const u8* course, const u8* light) {
    const u64 result = g_fog_setup(out, course, light);
    u32 quality, slices;
    std::memcpy(&quality, course + 0x18, 4);
    std::memcpy(&slices, out + 0x18, 4);
    const bool stereo = g_game && g_game[kVrOn] && !g_game[kVrFlat];
    static std::atomic<u64> seen{~0ull};
    const u64 now = u64{quality} << 32 | u64{course[0x1c]} << 16 | (slices & 0xff) << 8 | (stereo ? 1 : 0);
    if (seen.exchange(now, std::memory_order_relaxed) != now) {
        Log("light in the fog: stereo %d, vrQuality %u, vrEnable %u, %u slices", stereo ? 1 : 0, quality, course[0x1c], slices);
    }
    return result;
}
void FogSlices(Native::NearCode& code, u8* exe_base, u8* game) {
    const char* const env = std::getenv("SHADGT_VR_FOG");
    if (!env || !*env) return;
    static constexpr std::array<u8, 6> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56};
    static constexpr std::array<u8, 12> count{0x83, 0xe0, 0x01, 0xc1, 0xe0, 0x04, 0x83, 0xc8, 0x20, 0x89, 0x43, 0x18};
    static constexpr std::array<u8, 9> always{0xb8, 0x30, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90, 0x90}; // mov eax, 48
    if (!Matches(game, 0x1bd6650, entry, "the fog's setup") || !Matches(game, 0x1bd6701, count, "the fog's slices")) return;
    g_fog_setup = reinterpret_cast<decltype(g_fog_setup)>(
        Hook(code, exe_base, 0x1bd6650, entry, reinterpret_cast<void*>(&FogSetupHook), "GT7 fog setup"));
    if (env[0] == '1' && MoreRaceRoom(game, 16, "finer fog") && Overwrite(game + At(0x1bd6701), always)) {
        Log("the light in the fog has 48 slices");
    }
}

/// GFX-GT7-710 (SHADGT_VR_CROWD): in stereo the game takes no more than 0.6 of the spectators a stand asks for
/// (0x33e312f) and thins them out besides (0x33da2a0), which it does not do on a monitor. 0: as the game does,
/// 1: as many as on a monitor, 2: not thinned out either.
void FullStands(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_CROWD");
    const int wanted = env && *env ? std::atoi(env) : 0;
    static constexpr std::array<u8, 6> cut{0x0f, 0x85, 0x2a, 0x1e, 0x00, 0x00};
    static constexpr std::array<u8, 9> thin{0x75, 0x07, 0x41, 0x8b, 0x96, 0xf0, 0x03, 0x00, 0x00};
    if (wanted < 1 || !Matches(game, 0x33e12ff, cut, "the crowd's share") || !Matches(game, 0x33da2a0, thin, "the crowd's thinning")) {
        return;
    }
    const auto nops = [&](u64 where, size_t size) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        std::memset(p, 0x90, size);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    nops(0x33e12ff, cut.size());
    if (wanted > 1) nops(0x33da2a0, 2);
    Log("the stands are as full as on a monitor%s", wanted > 1 ? ", and not thinned out" : "");
}

bool PutCode(u8* p, std::span<const u8> bytes) {
    DWORD old = 0;
    if (!VirtualProtect(p, bytes.size(), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(p, bytes.data(), bytes.size());
    VirtualProtect(p, bytes.size(), old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, bytes.size());
    return true;
}

/// GFX-GT7-731 (SHADGT_VR_GRASS): in stereo the game takes the course's grass_emit_coef_VR (view settings +0x154): from
/// 0 up it replaces the density of the near grass, and the bands behind get none (0x23bc4ce). On a monitor it is -1, not
/// used. 1: -1 in stereo too, where the course is updated (0x23a446f) and where its grass is loaded (0x2248e95). Above 1
/// (test, up to 1.5): that density as well; the game takes no more than 1 a patch, the room for all the blades is not known.
/// The monitor's rule has one more factor from the grass's file (0x23bb7ea): below the VR value, the near grass gets thinner.
float g_thick_grass{}; ///< the density for stereo, 0: the game's own
void FullGrass(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_GRASS");
    const float wanted = env && *env ? std::strtof(env, nullptr) : 0.0f;
    static constexpr std::array<u8, 6> update{0x0f, 0x84, 0xa7, 0x31, 0x00, 0x00};
    static constexpr std::array<u8, 6> load{0x0f, 0x84, 0xdd, 0x00, 0x00, 0x00};
    static constexpr std::array<u8, 6> nop{0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00};
    if (!(wanted >= 1.0f) || !Matches(game, 0x23a446f, update, "the grass's share") ||
        !Matches(game, 0x2248e95, load, "the loaded grass's share")) {
        return;
    }
    if (!PutCode(game + At(0x23a446f), nop) || !PutCode(game + At(0x2248e95), nop)) return;
    g_thick_grass = wanted > 1.0f ? std::min(wanted, 1.5f) : 0.0f;
    Log("the grass is as on a monitor, density %g", g_thick_grass > 0.0f ? g_thick_grass : 1.0f);
}

/// Once a picture: the density of the game's preset (0x5906d40 -> +0x184) in stereo, its own value again outside.
/// The game compares it itself and sets its grass up anew (0x23a44af).
void ThickGrass() {
    if (g_thick_grass <= 0.0f || !g_game) return;
    u8* const preset = *reinterpret_cast<u8**>(g_game + At(0x5906d40));
    if (!preset) return;
    static u8* held{};
    static float own{};
    float now;
    std::memcpy(&now, preset + 0x184, sizeof(now));
    if (InStereo()) {
        if (now == g_thick_grass) return;
        own = now, held = preset;
        std::memcpy(preset + 0x184, &g_thick_grass, sizeof(now));
    } else if (std::exchange(held, nullptr) == preset && now == g_thick_grass) {
        std::memcpy(preset + 0x184, &own, sizeof(own));
    }
}

/// GFX-GT7-731 (SHADGT_VR_TREES=1): a Pro on a 1080p screen takes the trees' distances ending in _hs (view settings +0xec,
/// +0xfc, +0x10c) where they are above 0; in stereo never (0x23a3dea). Now any Pro does. Compare two starts of the game.
void FarTrees(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_TREES");
    static constexpr std::array<u8, 4> ask{0x34, 0x01, 0x84, 0xc2}; // xor al, 1; test dl, al
    static constexpr std::array<u8, 4> yes{0xb0, 0x01, 0x31, 0xd2}; // mov al, 1; xor edx, edx
    if (!env || env[0] != '1' || !Matches(game, 0x23a3dea, ask, "the trees' distances")) return;
    if (PutCode(game + At(0x23a3dea), yes)) Log("the trees take the Pro's distances");
}

/// GFX-GT7-732 (SHADGT_VR_MIRROR_GLARE=1): the glare of lamps is left out of the car's mirrors in stereo only
/// (0x24e9630); now they have it as on a monitor, where the course wants it there (0x63c07e2).
void MirrorGlare(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_MIRROR_GLARE");
    static constexpr std::array<u8, 16> ask{0x80, 0x7c, 0x24, 0x34, 0x00, 0x74, 0x16, 0x80,
                                            0x3d, 0xca, 0x5f, 0xdf, 0x03, 0x01, 0x75, 0x0d};
    static constexpr std::array<u8, 1> always{0xeb}; // je -> jmp
    if (!env || env[0] != '1' || !Matches(game, 0x24e9630, ask, "the mirrors' glare")) return;
    if (PutCode(game + At(0x24e9635), always)) Log("the mirrors show the glare of lamps");
}

/// GFX-GT7-732 (SHADGT_VR_FAR_HEADLIGHTS=1): seen from the cockpit, other cars' headlights light the road less far (course
/// +0x1a04, +0x1a08) than seen from outside (+0x1a24, +0x1a28), and in stereo the second value may be 0 (0x235dc34).
/// Now the cockpit has the outside view's values, in stereo too.
void FarHeadlights(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_FAR_HEADLIGHTS");
    static constexpr std::array<u8, 8> first{0xc5, 0xfa, 0x10, 0x81, 0x04, 0x1a, 0x00, 0x00};
    static constexpr std::array<u8, 8> second{0xc5, 0xfa, 0x10, 0x81, 0x08, 0x1a, 0x00, 0x00};
    static constexpr std::array<u8, 6> none{0x0f, 0x84, 0x95, 0xfc, 0xff, 0xff};
    static constexpr std::array<u8, 8> far_first{0xc5, 0xfa, 0x10, 0x81, 0x24, 0x1a, 0x00, 0x00};
    static constexpr std::array<u8, 8> far_second{0xc5, 0xfa, 0x10, 0x81, 0x28, 0x1a, 0x00, 0x00};
    const std::array<u8, 6> keep{0x90, 0xe9, u8(Is173() ? 0xbc : 0x95), 0xfc, 0xff, 0xff}; // je -> jmp
    if (!env || env[0] != '1' || !Matches(game, 0x235db91, first, "the other cars' headlights") ||
        !Matches(game, 0x235db9e, second, "the other cars' headlights") ||
        !Matches(game, 0x235dc34, none, "the other cars' headlights in VR")) {
        return;
    }
    if (PutCode(game + At(0x235db91), far_first) && PutCode(game + At(0x235db9e), far_second) && PutCode(game + At(0x235dc34), keep)) {
        Log("the other cars' headlights reach as far as from outside");
    }
}

/// GFX-GT7-732 (SHADGT_VR_SMOOTH_WET=1): some courses turn their smooth road meshes off in stereo when it is wet
/// (course +0x19c2, disableSmoothMeshIfVRWet, asked in three places); now they stay.
void SmoothWet(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_SMOOTH_WET");
    static constexpr std::array<u8, 6> one{0x0f, 0x85, 0xb6, 0x02, 0x00, 0x00};
    static constexpr std::array<u8, 6> two{0x0f, 0x85, 0x3c, 0x02, 0x00, 0x00};
    static constexpr std::array<u8, 6> three{0x0f, 0x85, 0x5b, 0x03, 0x00, 0x00};
    static constexpr std::array<u8, 6> nop{0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00};
    if (!env || env[0] != '1' || !Matches(game, 0x23d73f4, one, "the wet road's meshes") ||
        !Matches(game, 0x23d786f, two, "the wet road's meshes") ||
        (!Is173() && !Matches(game, 0x276f152, three, "the wet road's meshes"))) { // 1.73 calls the second one there
        return;
    }
    if (PutCode(game + At(0x23d73f4), nop) && PutCode(game + At(0x23d786f), nop) && (Is173() || PutCode(game + At(0x276f152), nop))) {
        Log("smooth meshes in the wet too");
    }
}

/// GFX-GT7-732 (SHADGT_VR_DARK_GAIN, in stops): how far the game may brighten a dark place, Tokyo's tunnel by day, in
/// stereo. Two limits hold its gain: the exposure's maxCameraGainEV (read at 0x1bffc56), and a second one around a slower
/// gain (0x1bf4d99), for which stereo has its own range and offset (0x632f734: 1.5, 0x632f738: -1 stop). Both ceilings
/// rise by this much; the floors stay, so bright places are as before.
struct DarkGainPlace {
    float stops;        ///< added to maxCameraGainEV
    float pad[3];
    float times[4];     ///< 2^stops, for the second ceiling
    u8 *effects, *set;  ///< development builds: the post-effects and the exposure in use, when last set up
};
DarkGainPlace* g_dark_gain{};
float DarkGainWanted() {
    static const float wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_DARK_GAIN");
        const float stops = env && *env ? std::strtof(env, nullptr) : 0.0f;
        return stops > 0.0f ? std::min(stops, 4.0f) : 0.0f;
    }();
    return wanted;
}
void DarkGain(Native::NearCode& code, u8* game) {
#ifndef RYGT_VR_DEV
    if (DarkGainWanted() <= 0.0f) return;
#else
    if (DarkGainWanted() <= 0.0f && !std::getenv("SHADGT_VR_TEST")) return; // the words need it
#endif
    static constexpr std::array<u8, 7> most{0xc4, 0xc1, 0x7a, 0x10, 0x44, 0x24, 0x30}; // vmovss xmm0, [r12 + 0x30]
    static constexpr std::array<u8, 8> ceiling{0xc5, 0xe0, 0x59, 0xf8,                 // vmulps xmm7, xmm3, xmm0
                                               0xc5, 0x68, 0x59, 0xc8};                // vmulps xmm9, xmm2, xmm0
    if (!Matches(game, 0x1bffc56, most, "the exposure's limit") || !Matches(game, 0x1bf4d99, ceiling, "the gain's ceiling")) {
        return;
    }
    u8* const cave = code.Alloc(192);
    if (!cave) return;
    auto* const place = reinterpret_cast<DarkGainPlace*>(cave);
    *place = {.times = {1.0f, 1.0f, 1.0f, 1.0f}};
    u8* at = cave + 128; // away from the values, which change
    const auto put = [&](std::span<const u8> bytes) { for (u8 b : bytes) *at++ = b; };
    const auto rel = [&](const void* to) {
        const s32 d = s32(static_cast<const u8*>(to) - (at + 4));
        std::memcpy(at, &d, 4);
        at += 4;
    };
    // Neither may change the flags: the game tests them behind both places.
    const u8* const go_most = at;
#ifdef RYGT_VR_DEV
    put(std::array<u8, 3>{0x48, 0x89, 0x1d}), rel(&place->effects); // mov [effects], rbx
    put(std::array<u8, 3>{0x4c, 0x89, 0x25}), rel(&place->set);     // mov [set], r12
#endif
    put(most);
    put(std::array<u8, 4>{0xc5, 0xfa, 0x58, 0x05}), rel(&place->stops); // vaddss xmm0, xmm0, [stops]
    *at++ = 0xe9, rel(game + At(0x1bffc5d));
    const u8* const go_ceiling = at;
    put(ceiling);
    put(std::array<u8, 4>{0xc5, 0xc0, 0x59, 0x3d}), rel(place->times); // vmulps xmm7, xmm7, [times]
    *at++ = 0xe9, rel(game + At(0x1bf4da1));
    FlushInstructionCache(GetCurrentProcess(), cave, 192);
    const auto jump = [&](u64 where, size_t size, const u8* to) {
        std::array<u8, 8> bytes;
        bytes.fill(0x90);
        const s32 d = s32(to - (game + At(where) + 5));
        bytes[0] = 0xe9;
        std::memcpy(bytes.data() + 1, &d, 4);
        return PutCode(game + At(where), std::span{bytes}.first(size));
    };
    if (!jump(0x1bffc56, most.size(), go_most) || !jump(0x1bf4d99, ceiling.size(), go_ceiling)) return;
    g_dark_gain = place;
    if (DarkGainWanted() > 0.0f) Log("dark places may be %g stops brighter", DarkGainWanted());
}

#ifdef RYGT_VR_DEV
/// The word "gainlog": once a second, what holds the game's gain. Only right after the game set its effects up, so
/// their memory is still there.
void LogGain() {
    u8* const effects = std::atomic_ref{g_dark_gain->effects}.exchange(nullptr);
    u8* const set = std::atomic_ref{g_dark_gain->set}.load();
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();
    if (!effects || set < effects || set > effects + 0x4000 || !Dev("gainlog") || now - last < std::chrono::seconds(1)) return;
    last = now;
    const auto f = [](const u8* p, u32 o) { float v; std::memcpy(&v, p + o, 4); return v; };
    s32 mix;
    std::memcpy(&mix, set + 0x68, 4);
    const bool vr = g_game[kVrOn] != 0;
    const float vr_range = f(g_game, At(0x632f734)), vr_offset = f(g_game, At(0x632f738));
    const float range = vr ? vr_range : f(set, 0xa4), offset = vr ? vr_offset : f(set, 0xd0);
    Log("gain: stereo %d, %g stops more; exposure: aim %g inside %g, speed %g, gain EV %g to %g, start %g, mix %d: %g %g %g %g",
        int(InStereo()), g_dark_gain->stops, f(set, 0xc), f(set, 0x10), f(set, 0x14), f(set, 0x34), f(set, 0x30),
        f(set, 0x38), mix, f(set, 0x6c), f(set, 0x70), f(set, 0x74), f(set, 0x78));
    Log("gain, second limit: on %u, range %g (VR %g), offset %g (VR %g), aim %g, EV %g to %g, correction %g", set[0x94],
        f(set, 0xa4), vr_range, f(set, 0xd0), vr_offset, f(set, 0xb0), f(set, 0xb8), f(set, 0xb4), f(set, 0xa8));
    u8* eye{}; // the adaptation
    std::memcpy(&eye, effects + 0x1938, 8);
    if (!eye) return;
    const float slow = f(eye, 0x444);
    Log("gain in use %g; aimed at %g; second limit %g to %g around %g; light mixed %g, seen %g, for the limit %g; around %g, "
        "sun %g, near %g",
        f(effects, 0x2e50), f(eye, 0x434), slow * std::exp2(offset - range),
        slow * std::exp2(offset + range + g_dark_gain->stops), slow, f(eye, 0x454), f(eye, 0x464), f(eye, 0x478),
        f(effects, 0x2ea4), f(effects, 0x2eb0), f(effects, 0x2ebc));
}
#endif

/// Once a picture. The words "gain1" and "gain2" stand for 1 and 2 stops.
void SetDarkGain() {
    if (!g_dark_gain || !g_game) return;
    const float stops = !InStereo() ? 0.0f : Dev("gain2") ? 2.0f : Dev("gain1") ? 1.0f : DarkGainWanted();
    if (stops != g_dark_gain->stops) {
        g_dark_gain->stops = stops;
        std::ranges::fill(g_dark_gain->times, std::exp2(stops));
    }
#ifdef RYGT_VR_DEV
    LogGain();
#endif
}

/// PERF-GT7-734 (SHADGT_VR_WET_ROAD): the game's own disableSmoothMeshIfVRWet, the course's byte +0x19c2. Its three
/// readers are reached in stereo only, and in what is taken to be the wet; 1: they act as if every course had it set.
/// SHADGT_VR_SMOOTH_WET=1 (GFX-GT7-732) goes past all three: with both on, that one counts.
void WetRoad(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_WET_ROAD");
    if (!env || env[0] != '1') return;
    static constexpr std::array<u8, 13> first{0x80, 0xba, 0xc2, 0x19, 0x00, 0x00, 0x00, 0x74, 0x04, 0xc5, 0xf8, 0x28, 0xc1};
    static constexpr std::array<u8, 17> third{0x80, 0xbf, 0xc2, 0x19, 0x00, 0x00, 0x00, 0x0f, 0x84,
                                              0x81, 0xfc, 0xff, 0xff, 0xc5, 0xf8, 0x28, 0xc1};
    if (!Matches(game, 0x23d76cf, first, "the wet road (1)") || !Matches(game, 0x23d7ad0, first, "the wet road (2)") ||
        (!Is173() && !Matches(game, 0x276f4ca, third, "the wet road (3)"))) { // 1.73 calls the second one there
        return;
    }
    const auto nops = [&](u64 where, size_t size) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return false;
        std::memset(p, 0x90, size);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
        return true;
    };
    if (nops(0x23d76d6, 2) && nops(0x23d7ad7, 2) && (Is173() || nops(0x276f4d1, 6))) Log("no smooth meshes in the wet, on any course");
}

/// GFX-GT7-363 (SHADGT_VR_GAME_TAA, test): the game's own temporal anti-aliasing in VR. Its post-effect
/// setup (from 0x1bfdd80) keeps the mode at 0 in stereo (je at 0x1bfe7e8) and clears the history
/// flag, record +0x5f9 (and r12b, !VR, at 0x1bfdf9d); 1 undoes both, 2 also the flag +0x5fa (0x1bfdfa0);
/// 3 the mode only (+0x5f9 = 1 takes a scaled path without the pass: 1 and 2 lose it everywhere).
void GameTaa(u8* game) {
    const char* const env = std::getenv("SHADGT_VR_GAME_TAA");
    if (!env || env[0] < '1' || env[0] > '3') return;
    static constexpr std::array<u8, 22> mode{0x80, 0x3d, 0x2d, 0x0e, 0x6e, 0x04, 0x01, 0x8a, 0x54, 0x24, 0x4c,
                                             0x75, 0x09, 0x80, 0x3d, 0x21, 0x0e, 0x6e, 0x04, 0x00, 0x74, 0x28};
    static constexpr std::array<u8, 6> flags{0x45, 0x20, 0xfc, 0x44, 0x20, 0xf8};
    if (!Matches(game, 0x1bfe7d4, mode, "the anti-aliasing's mode") ||
        !Matches(game, 0x1bfdf9d, flags, "the anti-aliasing's flags")) {
        return;
    }
    const auto nops = [&](u64 where, size_t size) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return;
        std::memset(p, 0x90, size);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    nops(0x1bfe7e8, 2);
    if (env[0] != '3') nops(0x1bfdf9d, 3);
    if (env[0] == '2') nops(0x1bfdfa0, 3);
    Log("the game's anti-aliasing is on in VR (%c)", env[0]);
}

#ifdef RYGT_VR_DEV
/// GFX-GT7-731: the game's switches the course's values go with. hs trees: on a Pro without 4K, in stereo with SHADGT_VR_TREES=1.
void LogGameValues(const char* when) {
    if (!g_game) return;
    const u8* const preset = *reinterpret_cast<u8**>(g_game + At(0x5906d40));
    float density = -1.0f;
    if (preset) std::memcpy(&density, preset + 0x184, sizeof(density));
    Log("game values %s: stereo %d, Pro %u, 4K %u, glare %u, in mirrors %u, grass density %g row %d", when, int(InStereo()),
        g_game[At(0x62df250)], g_game[At(0x62e5518)], g_game[At(0x63c07e1)], g_game[At(0x63c07e2)], density, preset ? preset[0x188] : -1);
}

/// The course's values for both consoles, whenever the course has changed.
void LogCourseValues() {
    u8* const a = g_course_misc.load(); u8* const b = g_course_limits.load();
    if (!a || !b) return;
    u8 *misc{}, *course{};
    std::memcpy(&misc, a, 8), std::memcpy(&course, b, 8);
    static u8 *last_misc{}, *last_course{};
    static u32 later{}; // some of the game's switches are set after the course; only pictures in stereo count
    if (later != 0 && InStereo() && --later == 0) LogGameValues("600 stereo pictures on");
    if (!misc || !course || (misc == last_misc && course == last_course)) return;
    last_misc = misc, last_course = course;
    Log("course flags: +0x19c2 %u, +0x19c3 %u", course[0x19c2], course[0x19c3]); // PERF-GT7-734
    const auto f = [&](u32 o) { float v; std::memcpy(&v, misc + o, 4); return v; };
    s32 l[2]; std::memcpy(l, course + 0x1abc, 8);
    Log("course values: texture distance PS4 %g PS5 %g, aggressive %u, limit PS4 %d PS5 %d, VR Pro detail of PS4 %u, "
        "detail flat %g env %g VR %g VR Pro %g, adjust %g next-gen %g %g, smooth %g, shadow VR %g %g %g %g, shadow %g %g %g %g %g %g %g %g",
        f(0x16c), f(0x168), misc[0x170], l[0], l[1], misc[0x1a4], f(0x740), f(0x750), f(0x760), f(0x770), f(0x780),
        f(0x784), f(0x788), f(0x134), f(0x63c), f(0x640), f(0x644), f(0x648), f(0x6ac), f(0x6b0), f(0x6b4), f(0x6b8),
        f(0x6bc), f(0x6c0), f(0x6c4), f(0x6c8));
    // GFX-GT7-731: a line holds 511 characters.
    const auto c = [&](u32 o) { return u32(course[o]); };
    const auto cf = [&](u32 o) { float v; std::memcpy(&v, course + o, 4); return v; };
    Log("course grass and trees: grass VR %g; trees far %g hs %g, 1 %g, 2 %g; cube far %g hs %g, 1 %g, 2 %g; mirror far %g "
        "hs %g, 1 %g, 2 %g; fewer in the cube %u; cube near %g far %g world %g",
        f(0x154), f(0xe8), f(0xec), f(0xf0), f(0xf4), f(0xf8), f(0xfc), f(0x100), f(0x104), f(0x108), f(0x10c), f(0x110),
        f(0x114), misc[0x118], f(0x18), f(0x1c), f(0x20));
    Log("course switches: smooth meshes off in the wet %u (%u), shadow VR %u, virtual probe VR %u Pro %u, photo detail %u, "
        "reflection %u %u %u %u %u %u %u %u %u",
        c(0x19c2), c(0x19c3), c(0x1ab0), c(0x1ab1), c(0x1ab2), c(0x1ad0), c(0x18e4), c(0x18e5), c(0x18e6), c(0x18e7),
        c(0x18e8), c(0x18e9), c(0x18ea), c(0x18eb), c(0x18ec));
    Log("course car lights: %u %u %u %u; %g %g %g %g, %g %g %g %g, %g %g %g %g, %g %g %g %g", c(0x19f0), c(0x19f1),
        c(0x19f2), c(0x19f3), cf(0x19f4), cf(0x19f8), cf(0x19fc), cf(0x1a00), cf(0x1a04), cf(0x1a08), cf(0x1a0c),
        cf(0x1a10), cf(0x1a14), cf(0x1a18), cf(0x1a1c), cf(0x1a20), cf(0x1a24), cf(0x1a28), cf(0x1a2c), cf(0x1a30));
    LogGameValues("at the course");
    later = 600;
}
#endif

bool MonitorPictureDue() {
    SetDarkGain(); // GFX-GT7-732
#ifdef RYGT_VR_DEV
    LogCourseValues();
#endif
    static const int every = [] {
        const char* const env = std::getenv("SHADGT_VR_MONITOR_EVERY");
        return env && *env ? std::atoi(env) : 1;
    }();
#ifdef RYGT_VR_DEV
    if (static const bool turns = std::getenv("RYGT_TEST_MONITOR") != nullptr; turns && g_running.load(std::memory_order_relaxed) && g_game && g_game[kVrOn] != 0) {
        // DIAG-GT7-317: 3 s with the monitor's picture, 3 s as asked, the first half second of each not counted
        using Clock = std::chrono::steady_clock;
        static const auto begun = Clock::now();
        static std::array<u64, 2> counted{}, squares{}, stretches{};
        static u64 now_in = 0, last = 0;
        const double t = std::chrono::duration<double>(Clock::now() - begun).count();
        const u64 stretch = static_cast<u64>(t / 3.0);
        const u32 side = (stretch + 1) / 2 % 2; // with, without, without, with
        if (stretch != last) {
            if (last > 4 && now_in > 100) {
                const u32 was = (last + 1) / 2 % 2;
                counted[was] += now_in, squares[was] += now_in * now_in, ++stretches[was];
                if (stretch % 4 == 0 && stretches[0] > 1 && stretches[1] > 1) {
                    const auto mean = [&](u32 i) { return double(counted[i]) / stretches[i] / 2.5; };
                    const auto error = [&](u32 i) { const double n = double(stretches[i]), m = double(counted[i]) / n; return std::sqrt(std::max(0.0, double(squares[i]) / n - m * m) / n) / 2.5; };
                    std::fprintf(stderr, "[monitor] with its picture %.1f/s (+-%.1f), as asked %.1f/s (+-%.1f), %llu stretches\n", mean(0), error(0), mean(1), error(1), (unsigned long long)(stretches[0] + stretches[1]));
                }
            }
            last = stretch, now_in = 0;
        }
        if (t - double(stretch) * 3.0 > 0.5) ++now_in;
        if (side == 0) return true;
    }
#endif
    static std::atomic<u32> pictures{};
    if (every == 1 || !g_running.load(std::memory_order_relaxed) || !g_game || g_game[kVrOn] == 0) {
        return true;
    }
    return every > 0 && pictures.fetch_add(1, std::memory_order_relaxed) % u32(every) == 0;
}

/// PERF-GT7-307: on a processor with two or more level 3 caches of 16 threads each (a Ryzen with two
/// dies) the process keeps to one of them while a race is in the headset: the game, the recorder and
/// the threads behind it pass every draw along, and across the caches that took a quarter of the rate
/// (9950X3D2, race start: 64 pictures/s on the second half, 55 on the first, 52 on both).
/// SHADGT_VR_CPU_HALF: 0 off, 1, 2... that cache; else the largest, of equals the last (the first takes
/// most interrupts and other programs' threads).
/// PERF-GT7-314: the same by CPU sets, which a thread can leave: the ones that mostly spin until a time
/// comes and share nothing with a frame get the other processors. 0: as it was.
void UseCpuHalfButHelpers(DWORD_PTR half) {
    ULONG bytes = 0;
    GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    std::vector<u8> buffer(bytes);
    if (bytes == 0 || !GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), bytes,
                                                  &bytes, GetCurrentProcess(), 0)) {
        return;
    }
    g_recorder_core.LetGo();
    g_places.LetGo();
    std::vector<ULONG> ours, others;
    std::vector<std::pair<u32, ULONG>> cores; // of ours: physical core, set
    for (ULONG at = 0; at < bytes;) {
        const auto& entry = *reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + at);
        if (entry.Size == 0) {
            break;
        }
        const bool one = half >> entry.CpuSet.LogicalProcessorIndex & 1;
        (one ? ours : others).push_back(entry.CpuSet.Id);
        if (one) {
            cores.emplace_back(entry.CpuSet.CoreIndex, entry.CpuSet.Id);
        }
        at += entry.Size;
    }
    if (half == 0) {
        ours.clear(), others.clear(), cores.clear(); // no selection
    }
    std::map<u32, std::vector<ULONG>, std::greater<>> by_core; // the last core first
    for (const auto& [core, id] : cores) by_core[core].push_back(id);
    const bool places = ThreadPlaces::Wanted() && RecorderCoreMode() < 0 && by_core.size() >= 8 && cores.size() >= 16 && others.size() >= 16;
    if (places) {
        g_places.game = others, g_places.half = ours;
    }
    if (!places && RecorderCoreMode() != 0 && cores.size() >= 16) {
        const u32 last = std::ranges::max(cores).first;
        auto& plan = g_recorder_core;
        plan.all = ours;
        for (const auto& [core, id] : cores) {
            (core == last ? plan.core : plan.less).push_back(id);
        }
        if (plan.core.size() != 2) {
            plan.core.clear(); // one processor a core: nothing shares it
        }
    }
    const bool set = SetProcessDefaultCpuSets(GetCurrentProcess(), ours.empty() ? nullptr : ours.data(), ULONG(ours.size()));
    u32 moved = 0;
    Common::ForEachProcessThread(
        THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_LIMITED_INFORMATION, [&](void* thread, unsigned long) {
            // PERF-GT7-391: the last four are the renderer's: they wait for the card or the headset (the first of
            // them spinning, 74 % of a processor at a race start) and touch little of a frame's data.
            static constexpr std::array<std::wstring_view, 8> Helpers{
                L"SDLTimer", L"SceSndzAudioOutMain", L"TmBluetoothMainThread", L"FANAP",
                L"shadGT:GpuSchedPriorityPendingOpsRunner", L"shadGT:AsyncComputeFences", L"shadGT:PresentThread",
                L"shadGT:VR"};
            PWSTR name = nullptr;
            const bool named = SUCCEEDED(GetThreadDescription(thread, &name)) && name;
            const auto place = !places || !named ? ThreadPlaces::kPlaces.end()
                                                 : std::ranges::find(ThreadPlaces::kPlaces, std::wstring_view{name}, &ThreadPlaces::Place::name);
            if (place != ThreadPlaces::kPlaces.end()) {
                HANDLE own = nullptr;
                std::vector<ULONG> sets;
                u32 at = 0;
                for (const auto& [core, ids] : by_core) {
                    if (at >= place->first && at < place->first + place->count) sets.insert(sets.end(), ids.begin(), ids.end());
                    ++at;
                }
                if (DuplicateHandle(GetCurrentProcess(), thread, GetCurrentProcess(), &own, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                    g_places.threads.emplace_back(own, std::move(sets));
                }
            } else if (named &&
                std::ranges::find(Helpers, std::wstring_view{name}) != Helpers.end()) {
                moved += SetThreadSelectedCpuSets(thread, others.empty() ? nullptr : others.data(), ULONG(others.size())) != 0;
            } else if (name && std::wstring_view{name} == L"shadGT:GpuRecorder") {
                DuplicateHandle(GetCurrentProcess(), thread, GetCurrentProcess(), &g_recorder_core.recorder, 0, FALSE,
                                DUPLICATE_SAME_ACCESS);
            }
            LocalFree(name);
            return false;
        });
    if (places) {
        g_places.Set(true);
        Log("%zu threads of the renderer on cores of their own, the game on the other half", g_places.threads.size());
    } else if (half != 0 && RecorderCoreMode() != 0) { // by trial: on at first
        g_recorder_core.Set(true);
    }
    Log("CPU half %#llx by CPU sets: %s, %u helper threads %s, the recorder %s", static_cast<unsigned long long>(half),
        set ? "set" : "refused", moved, half ? "on the other one" : "let go", g_recorder_core.own ? "on a core of its own" : "among the others");
}

void UseOneCpuHalf(bool one) {
    static const std::pair<DWORD_PTR, DWORD_PTR> masks = []() -> std::pair<DWORD_PTR, DWORD_PTR> { // one, as it was
        const char* const env = std::getenv("SHADGT_VR_CPU_HALF");
        const int wanted = env && *env ? std::atoi(env) : -1;
        DWORD_PTR process = 0, system = 0;
        if (wanted == 0 || GetActiveProcessorGroupCount() != 1 ||
            !GetProcessAffinityMask(GetCurrentProcess(), &process, &system) || process != system) {
            return {}; // off, over 64 processors, or limited from outside
        }
        DWORD bytes = 0;
        GetLogicalProcessorInformationEx(RelationCache, nullptr, &bytes);
        std::vector<u8> buffer(bytes);
        if (bytes == 0 || !GetLogicalProcessorInformationEx(
                RelationCache, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &bytes)) {
            return {};
        }
        std::vector<std::pair<DWORD_PTR, DWORD>> caches;
        for (DWORD at = 0; at < bytes;) {
            const auto& entry = *reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + at);
            if (entry.Size == 0) {
                break;
            }
            if (entry.Relationship == RelationCache && entry.Cache.Level == 3) {
                caches.emplace_back(entry.Cache.GroupMask.Mask & process, entry.Cache.CacheSize);
            }
            at += entry.Size;
        }
        std::ranges::sort(caches);
        DWORD_PTR best = 0;
        DWORD size = 0;
        for (size_t i = 0; i < caches.size(); ++i) {
            if (caches.size() > 1 && std::popcount(caches[i].first) >= 16 &&
                (wanted > 0 ? i + 1 == size_t(wanted) : caches[i].second >= size)) {
                best = caches[i].first, size = caches[i].second;
            }
        }
        return {best, process};
    }();
    static bool applied = false; // the headset's thread only
    if (masks.first == 0 || one == applied) {
        return;
    }
    static const bool helpers_away = [] { // PERF-GT7-314
        const char* const env = std::getenv("SHADGT_VR_HELPERS_AWAY");
        return env && env[0] == '1';
    }();
    if (helpers_away) {
        UseCpuHalfButHelpers(one ? masks.first : 0);
        applied = one;
        return;
    }
    if (SetProcessAffinityMask(GetCurrentProcess(), one ? masks.first : masks.second)) {
        Log("the process runs on processors %#llx", static_cast<unsigned long long>(one ? masks.first : masks.second));
    }
    applied = one;
}

using DrawPass = u64(PS4_SYSV_ABI*)(void*, u8*);
DrawPass g_draw_pass{};
struct PassCount {
    std::atomic<u64> calls, ns;
};
bool g_count_passes{};
std::array<std::array<PassCount, 32>, 8> g_pass_counts{}; // by kind of view and bit of the pass
std::array<std::array<PassCount, 4>, 8> g_slice_counts{}; // the shadow pass (0x80) by kind and slice

void LogPassCounts() {
    static std::atomic<u64> last{};
    const u64 now = g_frames_begun.load(std::memory_order_relaxed);
    u64 from = last.load(std::memory_order_relaxed);
    if (now < from + 600 || !last.compare_exchange_strong(from, now)) {
        return;
    }
    const double frames = double(now - from);
    const auto line = [&](const char* what, u32 kind, u32 which, PassCount& count) {
        const u64 calls = count.calls.exchange(0), ns = count.ns.exchange(0);
        if (calls && from) { // the first time only empties the counts
            Log("passes: kind %u %s %#x: %.2f calls, %.0f us a frame", kind, what, which, calls / frames,
                ns / frames / 1000.0);
        }
    };
    for (u32 kind = 0; kind < 8; ++kind) {
        for (u32 bit = 0; bit < 32; ++bit) {
            line("pass", kind, 1u << bit, g_pass_counts[kind][bit]);
        }
        for (u32 slice = 0; slice < 4; ++slice) {
            line("shadow slice", kind, slice, g_slice_counts[kind][slice]);
        }
    }
}

std::array<std::atomic<u32>, 8> g_skip_passes{}; // by kind of view: 0 the eyes, 4 and 5 the mirrors
u64 PS4_SYSV_ABI DrawPassHook(void* handler, u8* view) {
    u32 kind, pass;
    std::memcpy(&kind, view + 0x120, 4);
    std::memcpy(&pass, view + 0x124, 4);
    if (kind < g_skip_passes.size() && (g_skip_passes[kind].load(std::memory_order_relaxed) & pass)) {
        return 0;
    }
    if (!g_count_passes || kind >= g_pass_counts.size() || !pass) {
        return g_draw_pass(handler, view);
    }
    u32 slice;
    std::memcpy(&slice, view + 0x68, 4);
    const auto begin = std::chrono::steady_clock::now();
    const u64 result = g_draw_pass(handler, view);
    const u64 ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - begin).count());
    const auto add = [ns](PassCount& count) {
        count.calls.fetch_add(1, std::memory_order_relaxed);
        count.ns.fetch_add(ns, std::memory_order_relaxed);
    };
    add(g_pass_counts[kind][std::countr_zero(pass)]);
    if (pass == 0x80 && slice < 4) {
        add(g_slice_counts[kind][slice]);
    }
    LogPassCounts();
    return result;
}

/// The eyes without the game's early depth pass (its draws go, and the opaque ones test depth as usual),
/// and the mirrors without their transparent passes.
/// PERF-GT7-316, see LateCompletion.
void CompleteFramesLate(Native::NearCode& code, u8* exe_base, u8* game) {
    const char* const env = std::getenv("SHADGT_VR_LATE_COMPLETION");
    if (!env || env[0] != '1') {
        return;
    }
    static constexpr std::array<u8, 7> end{0x4c, 0x8b, 0x25, 0x99, 0xe9, 0xb4, 0x04};
    static constexpr std::array<u8, 11> release{0x49, 0x8b, 0x44, 0x24, 0x48, 0x48, 0x3d, 0x00, 0x00, 0x01, 0x00};
    static constexpr std::array<u8, 10> after{0x41, 0xbe, 0x01, 0x00, 0x00, 0x00, 0x4c, 0x8d, 0x65, 0xac};
    static constexpr std::array<u8, 5> pop{0xe8, 0x3f, 0xb1, 0xff, 0xff};
    static constexpr std::array<u8, 10> waits{0xe8, 0xca, 0x7b, 0x74, 0xfe, 0xe8, 0xb5, 0x7d, 0x2e, 0x00};
    static constexpr std::array<u8, 10> context{0xe8, 0x41, 0x1a, 0xfd, 0xff, 0xbf, 0x03, 0x00, 0x00, 0x00};
    static constexpr std::array<u8, 9> next{0xe8, 0x69, 0x1b, 0xfd, 0xff, 0x48, 0x8b, 0x3b, 0x48};
    static constexpr std::array<u8, 13> build{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 10> tick{0xe8, 0x72, 0x07, 0x40, 0x00, 0xe9, 0xe6, 0xfe, 0xff, 0xff};
    static constexpr std::array<u8, 7> state{0xe8, 0x5d, 0x02, 0x00, 0x00, 0x84, 0xc0};
    if (!Matches(game, 0x1796c20, end, "the frame end") || !Matches(game, 0x1796c6d, release, "the frame's release") ||
        !Matches(game, 0x1796dfd, after, "the frame's release") || !Matches(game, 0x30542bc, pop, "the submit loop") ||
        !Matches(game, 0x3054331, waits, "the submit loop") || !Matches(game, 0x305436a, context, "the submit loop") ||
        !Matches(game, 0x30543a2, next, "the submit loop")) {
        return;
    }
    u8* const cave = code.Alloc(256);
    if (!cave) {
        return;
    }
    g_late.game = game;
    g_late.build = reinterpret_cast<decltype(g_late.build)>(Hook(
        code, exe_base, 0x304f4a0, build, reinterpret_cast<void*>(&LateBuildHook), "GT7 frame build"));
    if (!g_late.build) {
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
    put({0x4c, 0x8b, 0x25}), rel(game + At(0x62e55c0));             // mov r12, [the frame in flight]
    put({0x4c, 0x89, 0xe7}), host(&LateEndHook);                // mov rdi, r12
    put({0xff, 0xd0, 0xe9}), rel(game + At(0x1796c27));             // call rax; jmp
    u8* const do_release = at;
    put({0x4c, 0x89, 0xe7}), host(&LateKeepHook);
    put({0xff, 0xd0, 0x84, 0xc0, 0x0f, 0x85}), rel(game + At(0x1796dfd)); // call rax; test al, al; jne
    put({0x49, 0x8b, 0x44, 0x24, 0x48, 0xe9}), rel(game + At(0x1796c72)); // mov rax, [r12+0x48]; jmp
    u8* const do_context = at;
    put({0x48, 0x89, 0xde, 0x57, 0x48, 0x83, 0xec, 0x08}), host(&LateContextHook); // mov rsi, rbx; push rdi; sub rsp, 8
    put({0xff, 0xd0, 0x48, 0x83, 0xc4, 0x08, 0x5f});            // call rax; add rsp, 8; pop rdi
    put({0x84, 0xc0, 0x0f, 0x85}), rel(game + At(0x30543a7));       // test al, al; jne
    put({0xe8}), rel(game + At(0x3025db0)), put({0xe9}), rel(game + At(0x305436f));
    u8* const do_pop = at;
    host(&LatePopHook), put({0xff, 0xe0});                      // jmp rax
    u8* const do_wait = at;
    host(&LateWaitHook), put({0xff, 0xe0});
    u8* const do_numbers = at;
    host(&LateNumbersHook), put({0xff, 0xe0});
    u8* const do_tick = at;
    host(&SubmitTickHook), put({0xff, 0xe0});
    u8* const do_state = at;
    host(&LateStateHook), put({0xff, 0xe0});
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
    patch(0x1796c20, 7, 0xe9, do_end);      patch(0x1796c6d, 5, 0xe9, do_release);
    patch(0x30542bc, 5, 0xe8, do_pop);      patch(0x3054331, 5, 0xe8, do_wait);
    patch(0x3054336, 5, 0xe8, do_numbers);  patch(0x305436a, 5, 0xe9, do_context);
    if (Matches(game, 0x30543f9, tick, "the submit loop's tick")) {
        patch(0x30543f9, 5, 0xe8, do_tick); // PERF-GT7-425
    }
    if (Matches(game, 0x304f19e, state, "the build loop")) {
        patch(0x304f19e, 5, 0xe8, do_state); // FIX-GT7-435
    }
    g_late.ready = patched; // without it no end is early, and each hook does what the game did
    Log(patched ? "frames end early, their completion waits for the GPU" : "late completion: the code cannot be changed");
}

void SkipPasses(Native::NearCode& code, u8* exe_base, u8* game) {
    const auto wanted = [](const char* name) {
        const char* const env = std::getenv(name);
        return env && env[0] == '1';
    };
    // PERF-GT7-309: without the early pass by default (468 draws a frame at a race start, 6,500 pixels).
    const char* const keep = std::getenv("SHADGT_VR_NO_DEPTH_FILL");
    const bool fill = !(keep && keep[0] == '0'), plain = wanted("SHADGT_VR_MIRROR_PLAIN");
    const char* const skip = std::getenv("SHADGT_VR_PASS_SKIP");
    g_count_passes = wanted("SHADGT_VR_PASS_COUNT");
    if (!fill && !plain && !g_count_passes && !(skip && *skip)) {
        return;
    }
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 4> mask{0x47, 0x20, 0x08, 0x10}, all{0xff, 0xff, 0xff, 0xff};
    // Objects the early pass drew are drawn later in a state that expects their depth. Six tests choose it,
    // each skipped for the passes in this mask: with every pass in it, the state stays the usual one.
    static constexpr std::array<u64, 6> at{0x2398793, 0x23979d3, 0x2398b33, 0x3435a82, 0x20e41a2, 0x25725f1};
    for (const u64 a : at) {
        if (!Matches(game, a, mask, "the depth fill's test")) {
            return;
        }
    }
    g_draw_pass = reinterpret_cast<DrawPass>(Hook(
        code, exe_base, 0x3641e80, entry, reinterpret_cast<void*>(&DrawPassHook), "GT7 pass draw"));
    if (!g_draw_pass) {
        return;
    }
    for (const char* p = skip; p && *p;) { // kind:mask, ...
        char* end = nullptr;
        const unsigned long kind = std::strtoul(p, &end, 10);
        if (end == p || *end != ':' || kind >= g_skip_passes.size()) {
            Log("SHADGT_VR_PASS_SKIP is not understood at \"%s\"", p);
            break;
        }
        const u32 passes = u32(std::strtoul(end + 1, &end, 16));
        g_skip_passes[kind] |= passes;
        Log("kind of view %lu: passes %#x are left out", kind, passes);
        p = *end == ',' ? end + 1 : "";
    }
    if (plain) {
        g_skip_passes[4] |= 0x80003;
        g_skip_passes[5] |= 0x80003;
    }
    if (!fill) {
        return;
    }
    for (const u64 a : at) {
        DWORD old = 0;
        if (VirtualProtect(game + At(a), 4, PAGE_EXECUTE_READWRITE, &old)) {
            std::memcpy(game + At(a), all.data(), 4);
            VirtualProtect(game + At(a), 4, old, &old);
            FlushInstructionCache(GetCurrentProcess(), game + At(a), 4);
        }
    }
    g_skip_passes[0] |= 0x10000040;
}

// The game's module tasks (0x3045a60 makes them): +0 the module, +0x30 the function.
using ModuleTask = u64(PS4_SYSV_ABI*)(void**);
using WaitJobs = void(PS4_SYSV_ABI*)(void*);
WaitJobs g_wait_jobs{};
const u8* g_task_game{};
bool g_time_tasks{};
u32 g_effects_every{1};
float* g_effects_step{};                  // what the particles' time steps are multiplied by
std::atomic<void*> g_effects_resting{};   // the particle module that keeps last frame's state in this frame

struct PlaceTime {
    std::atomic<u64> place, calls, ns, start_ns;
};
std::array<PlaceTime, 512> g_task_places{}, g_wait_places{};
std::atomic<u64> g_timed_frame{}, g_timed_frame_ns{}, g_times_logged{};

u64 TimeNs() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count());
}

void LogPlaces(const char* what, std::array<PlaceTime, 512>& places, double frames) {
    struct Line {
        u64 place, calls, ns, start_ns;
    };
    std::vector<Line> lines;
    for (PlaceTime& p : places) {
        const u64 place = p.place.load(std::memory_order_relaxed);
        const Line line{place, p.calls.exchange(0), p.ns.exchange(0), p.start_ns.exchange(0)};
        if (place && line.calls) {
            lines.push_back(line);
        }
    }
    std::sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) { return a.ns > b.ns; });
    if (lines.size() > 30) {
        lines.resize(30);
    }
    for (const Line& l : lines) {
        Log("%s %#llx: %.2f calls, %.0f us a frame, begins at %.2f ms", what, static_cast<unsigned long long>(l.place),
            l.calls / frames, l.ns / frames / 1000.0, l.start_ns / double(l.calls) / 1e6);
    }
}

/// Times are counted from the first task or wait seen in the frame.
void AddPlace(std::array<PlaceTime, 512>& places, u64 place, u64 begin, u64 end) {
    for (u64 i = 0, at = place * 0x9e3779b97f4a7c15ull >> 55; i < places.size(); ++i, at = (at + 1) % places.size()) {
        u64 seen = places[at].place.load(std::memory_order_relaxed);
        if (seen != place && (seen || !places[at].place.compare_exchange_strong(seen, place)) && seen != place) {
            continue;
        }
        const u64 from = g_timed_frame_ns.load(std::memory_order_relaxed);
        places[at].calls.fetch_add(1, std::memory_order_relaxed);
        places[at].ns.fetch_add(end - begin, std::memory_order_relaxed);
        places[at].start_ns.fetch_add(begin > from ? begin - from : 0, std::memory_order_relaxed);
        return;
    }
}

void NoteFrame(u64 now_ns) {
    const u64 frame = g_frames_begun.load(std::memory_order_relaxed);
    u64 last = g_timed_frame.load(std::memory_order_relaxed);
    if (last == frame || !g_timed_frame.compare_exchange_strong(last, frame)) {
        return;
    }
    g_timed_frame_ns = now_ns;
    u64 logged = g_times_logged.load(std::memory_order_relaxed);
    if (frame >= logged + 600 && g_times_logged.compare_exchange_strong(logged, frame)) {
        LogPlaces("task", g_task_places, double(frame - logged));
        LogPlaces("wait at", g_wait_places, double(frame - logged));
    }
}

/// True for a task of the particle system in a frame that keeps the last frame's particles. All of its steps
/// rest together: each one waits for the card's answer to the one before, and the first swaps their memory.
bool EffectsRest(void** task, u64 function) {
    static const std::array<u64, 6> steps{At(0x349dbb0), At(0x349dbd0), At(0x349dcb0), At(0x349dd90), At(0x349de70), At(0x349df50)};
    static const u64 first_step = At(0x349d9b0);
    if (function == first_step) { // the first one of the frame
        static std::atomic<u32> rested{};
        const bool stereo = g_task_game[kVrOn] && !g_task_game[kVrFlat];
        const u32 before = rested.load(std::memory_order_relaxed);
        if (stereo && before + 1 < g_effects_every) {
            rested = before + 1;
            g_effects_resting = task[0];
            return true;
        }
        rested = 0;
        g_effects_resting = nullptr;
        *g_effects_step = float(std::min(before + 1, 3u));
        return false;
    }
    return std::find(steps.begin(), steps.end(), function) != steps.end() &&
           g_effects_resting.load(std::memory_order_relaxed) == task[0];
}

u64 PS4_SYSV_ABI ModuleTaskHook(void** task) {
    const auto run = reinterpret_cast<ModuleTask>(task[6]);
    const u64 function = u64(reinterpret_cast<const u8*>(task[6]) - g_task_game);
    if (g_effects_every > 1 && EffectsRest(task, function)) {
        return 0;
    }
    if (!g_time_tasks) {
        return run(task);
    }
    const u64 begin = TimeNs();
    NoteFrame(begin);
    const u64 result = run(task);
    AddPlace(g_task_places, function, begin, TimeNs());
    return result;
}

void PS4_SYSV_ABI WaitJobsHook(void* counter) {
    const u64 caller = u64(static_cast<const u8*>(__builtin_return_address(0)) - g_task_game);
    const u64 begin = TimeNs();
    NoteFrame(begin);
    g_wait_jobs(counter);
    AddPlace(g_wait_places, caller, begin, TimeNs());
}

void LeanEffects(Native::NearCode& code, u8* exe_base, u8* game) {
    const auto wanted = [](const char* name) {
        const char* const env = std::getenv(name);
        return env && env[0] == '1';
    };
    const char* const every = std::getenv("SHADGT_VR_EFFECTS_EVERY");
    const u32 rate = every ? u32(std::clamp(std::atoi(every), 1, 1000000)) : 1;
    const bool tasks = wanted("SHADGT_VR_TASK_TIMES"), waits = wanted("SHADGT_VR_WAIT_TIMES");
    g_task_game = game;
    const auto write = [](u8* p, const u8* bytes, size_t size) {
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) {
            return false;
        }
        std::memcpy(p, bytes, size);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
        return true;
    };
    const auto call = [&](u8* p, const u8* to, size_t size) {
        std::array<u8, 16> bytes;
        bytes.fill(0x90);
        const s32 d = s32(to - (p + 5));
        bytes[0] = 0xe8;
        std::memcpy(bytes.data() + 1, &d, 4);
        return write(p, bytes.data(), size);
    };
    static constexpr std::array<u8, 6> probes{0x8a, 0x91, 0xb1, 0x1a, 0x00, 0x00}; // mov dl, [rcx+0x1ab1]
    static constexpr std::array<u8, 6> no_probes{0xb2, 0x00, 0x0f, 0x1f, 0x40, 0x00};
    static constexpr std::array<u8, 6> all_probes{0xb2, 0x01, 0x0f, 0x1f, 0x40, 0x00}; // GFX-GT7-732
    if (wanted("SHADGT_VR_NO_VIRTUAL_PROBES") && Matches(game, 0x235fca1, probes, "the virtual probes' switch") &&
        write(game + At(0x235fca1), no_probes.data(), no_probes.size())) {
        Log("no virtual light probes in stereo");
    } else if (wanted("SHADGT_VR_VIRTUAL_PROBES") && Matches(game, 0x235fca1, probes, "the virtual probes' switch") &&
               write(game + At(0x235fca1), all_probes.data(), all_probes.size())) {
        Log("virtual light probes in stereo on every course");
    }
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    if (waits) {
        g_wait_jobs = reinterpret_cast<WaitJobs>(Hook(
            code, exe_base, 0x302bcb0, entry, reinterpret_cast<void*>(&WaitJobsHook), "GT7 wait for jobs"));
    }
    if (rate == 1 && !tasks) {
        return;
    }
    // mov rdi, r14 (r15); call [r14 (r15) + 0x30]: the two places that run a task.
    static constexpr std::array<u8, 7> run_1{0x4c, 0x89, 0xf7, 0x41, 0xff, 0x56, 0x30};
    static constexpr std::array<u8, 7> run_2{0x4c, 0x89, 0xff, 0x41, 0xff, 0x57, 0x30};
    // mov r14, [r13+0x80]; vmovss [rsp+0x10], xmm0: the particles' real time step; the race's is at [rsp+0x20].
    static constexpr std::array<u8, 13> step{0x4d, 0x8b, 0xb5, 0x80, 0x00, 0x00, 0x00, 0xc5, 0xfa, 0x11, 0x44, 0x24, 0x10};
    if (!Matches(game, 0x3060ac7, run_1, "a task's call") || !Matches(game, 0x3060beb, run_2, "a task's call") ||
        !Matches(game, 0x349ece8, step, "the particles' time step")) {
        return;
    }
    u8* const cave = code.Alloc(128);
    if (!cave) {
        return;
    }
    g_effects_step = reinterpret_cast<float*>(cave);
    *g_effects_step = 1.0f;
    u8* at = cave + 16;
    const auto put = [&](std::initializer_list<int> bytes) {
        for (const int b : bytes) {
            *at++ = u8(b);
        }
    };
    const auto factor = [&] { // the rip-relative address of the factor
        const s32 d = s32(cave - (at + 4));
        std::memcpy(at, &d, 4);
        at += 4;
    };
    const auto jump = [&](int modrm) {
        put({0x4c, 0x89, modrm, 0x48, 0xb8}); // mov rdi, r14 (r15); mov rax, hook
        const u64 to = reinterpret_cast<u64>(&ModuleTaskHook);
        std::memcpy(at, &to, 8);
        at += 8;
        put({0xff, 0xe0}); // jmp rax
    };
    u8* const do_1 = at;
    jump(0xf7);
    u8* const do_2 = at;
    jump(0xff);
    u8* const do_step = at; // the stack is 8 bytes lower here
    put({0x4d, 0x8b, 0xb5, 0x80, 0x00, 0x00, 0x00});  // mov r14, [r13+0x80]
    put({0xc5, 0xfa, 0x59, 0x05}), factor();          // vmulss xmm0, xmm0, [factor]
    put({0xc5, 0xfa, 0x11, 0x44, 0x24, 0x18});        // vmovss [rsp+0x18], xmm0
    put({0xc5, 0xfa, 0x10, 0x44, 0x24, 0x28});        // vmovss xmm0, [rsp+0x28]
    put({0xc5, 0xfa, 0x59, 0x05}), factor();          // vmulss xmm0, xmm0, [factor]
    put({0xc5, 0xfa, 0x11, 0x44, 0x24, 0x28, 0xc3});  // vmovss [rsp+0x28], xmm0; ret
    FlushInstructionCache(GetCurrentProcess(), cave, 128);
    if (rate > 1 && !call(game + At(0x349ece8), do_step, step.size())) {
        return;
    }
    g_time_tasks = tasks;
    g_effects_every = rate;
    call(game + At(0x3060ac7), do_1, run_1.size());
    call(game + At(0x3060beb), do_2, run_2.size());
    if (rate > 1) {
        Log("the particles are simulated every %u frames", rate);
    }
}

using DrawShadows = u64(PS4_SYSV_ABI*)(void*, u8*);
DrawShadows g_draw_shadows{};
u32 g_shadow_near{}; // slices redrawn every frame; 0: all of them

/// What the far slices were drawn with, to be read with the same values a frame later.
struct FarSlices {
    u64 frame{};  // 0: nothing to reuse
    u32 count{};
    const u8* target{};
    std::array<u8, 0x60> surface{};
    std::array<u8, 0x40> light{};            // the light's matrix, common to the slices
    std::array<std::array<u8, 8>, 4> range{}; // near and far of a slice
    std::array<std::array<u8, 0x80>, 4> matrices{};
    std::array<std::array<u8, 16>, 4> scales{};
};

/// The game's shadow drawer (0x36453d0) clears and draws slices 0 to [view+0x94]-1 of one picture with a layer per
/// slice, then gives the shaders the matrices of all [cascades+0x480] slices. With fewer in the view, the far layers
/// keep the last frame's shadows, and the matrices they were drawn with go back in.
u64 PS4_SYSV_ABI DrawShadowsHook(void* self, u8* view) {
    static std::mutex mutex;
    static FarSlices kept;
    static std::atomic<u64> reused{}, redrawn{};
    const auto get = [](const u8* at) { const u8* p; std::memcpy(&p, at, 8); return p; };
    const auto word = [](const u8* at) { u32 v; std::memcpy(&v, at, 4); return v; };
    const u64 now = g_frames_begun.load(std::memory_order_relaxed);
    const u8* const owner = get(view);
    const u8* const holder = owner ? get(owner + 0x88) : nullptr;
    u8* const cascades = holder ? const_cast<u8*>(get(holder)) : nullptr;
    const u8* const picture = get(view + 0x58);
    const u8* const target = picture ? get(picture + 0x40) : nullptr;
    const u32 count = word(view + 0x94);
    if (!cascades || !target || cascades[0x520] || word(view + 0x120) != 0) {
        return g_draw_shadows(self, view);
    }
    if (g_count_passes) {
        static std::atomic<u64> logged{};
        u64 last = logged.load();
        if (now >= last + 600 && logged.compare_exchange_strong(last, now)) {
            std::array<float, 8> split{};
            for (u32 i = 0; i < 4; ++i) {
                std::memcpy(&split[i * 2], cascades + i * 0x120, 8);
            }
            float far_end;
            std::memcpy(&far_end, view + 0x7c, 4);
            Log("eye shadows: %u slices to %.1f, %.2f-%.2f %.2f-%.2f %.2f-%.2f %.2f-%.2f; far ones reused %llu, redrawn %llu",
                count, far_end, split[0], split[1], split[2], split[3], split[4], split[5], split[6], split[7],
                static_cast<unsigned long long>(reused.load()), static_cast<unsigned long long>(redrawn.load()));
            const u8* const settings = g_side_views ? get(reinterpret_cast<const u8*>(g_side_views) + 16) : nullptr;
            if (settings) {
                std::array<float, 12> lod{};
                for (u32 i = 0; i < 4; ++i) { // lod, lodEnv, lodVR, lodVRHq
                    std::memcpy(&lod[i * 3], settings + 0x740 + i * 0x10, 12);
                }
                Log("detail: %.3f %.3f %g, cube %.3f %.3f %g, VR %.3f %.3f %g, VR Pro %.3f %.3f %g", lod[0], lod[1],
                    lod[2], lod[3], lod[4], lod[5], lod[6], lod[7], lod[8], lod[9], lod[10], lod[11]);
            }
        }
    }
    const u32 keep = g_shadow_near;
    if (!keep || count <= keep || count > 4 || word(cascades + 0x480) != count) {
        return g_draw_shadows(self, view);
    }
    std::scoped_lock lock{mutex};
    bool same = kept.frame && now == kept.frame + 1 && kept.count == count && kept.target == target &&
                std::memcmp(kept.surface.data(), target + 8, kept.surface.size()) == 0 &&
                std::memcmp(kept.light.data(), cascades + 0x570, kept.light.size()) == 0;
    for (u32 i = keep; same && i < count; ++i) {
        same = std::memcmp(kept.range[i].data(), cascades + i * 0x120, 8) == 0;
    }
    // By slice: the matrices at +0x10 and +0x50, and four numbers the shaders get (+0x698, +0x6a8, +0x6b8).
    const auto scales = [&](u32 i, bool put) {
        u8* const own = kept.scales[i].data();
        const std::array<std::array<u64, 3>, 3> parts{{{0x698 + i * 4, 0, 4}, {0x6a8 + i * 4, 4, 4}, {0x6b8 + i * 8, 8, 8}}};
        for (const auto& [at, in, size] : parts) {
            put ? std::memcpy(cascades + at, own + in, size) : std::memcpy(own + in, cascades + at, size);
        }
    };
    if (same) {
        for (u32 i = keep; i < count; ++i) {
            std::memcpy(cascades + i * 0x120 + 0x10, kept.matrices[i].data(), 0x80);
            scales(i, true);
        }
        std::memcpy(view + 0x94, &keep, 4);
        const u64 result = g_draw_shadows(self, view);
        std::memcpy(view + 0x94, &count, 4);
        reused.fetch_add(1, std::memory_order_relaxed);
        return result;
    }
    kept.frame = now;
    kept.count = count;
    kept.target = target;
    std::memcpy(kept.surface.data(), target + 8, kept.surface.size());
    std::memcpy(kept.light.data(), cascades + 0x570, kept.light.size());
    for (u32 i = keep; i < count; ++i) {
        std::memcpy(kept.range[i].data(), cascades + i * 0x120, 8);
        std::memcpy(kept.matrices[i].data(), cascades + i * 0x120 + 0x10, 0x80);
        scales(i, false);
    }
    redrawn.fetch_add(1, std::memory_order_relaxed);
    return g_draw_shadows(self, view);
}

using UpdateProbes = u64(PS4_SYSV_ABI*)(u8*, void*, void*, void*);
UpdateProbes g_update_probes{};

/// The light probes' update (0x358a170) with the game's own "0 updates a frame" on every second frame.
u64 PS4_SYSV_ABI UpdateProbesHook(u8* scene, void* a, void* b, void* c) {
    u8* probes;
    std::memcpy(&probes, scene + 0x2928, 8);
    u32 count = 0;
    if (probes) {
        std::memcpy(&count, probes + 0xbc, 4);
    }
    if (!count || !(g_frames_begun.load(std::memory_order_relaxed) & 1)) {
        return g_update_probes(scene, a, b, c);
    }
    const u32 none = 0;
    std::memcpy(probes + 0xbc, &none, 4);
    const u64 result = g_update_probes(scene, a, b, c);
    std::memcpy(probes + 0xbc, &count, 4);
    return result;
}

void LeanShadowsAndProbes(Native::NearCode& code, u8* exe_base, u8* game) {
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    static constexpr std::array<u8, 7> slices{0x45, 0x89, 0x9d, 0x94, 0x00, 0x00, 0x00}; // mov [r13+0x94], r11d
    static constexpr std::array<u8, 5> distance{0xc5, 0xfa, 0x11, 0x46, 0x7c};           // vmovss [rsi+0x7c], xmm0
    const auto number = [](const char* name) {
        const char* const env = std::getenv(name);
        return env && *env ? std::strtof(env, nullptr) : 0.0f;
    };
    g_shadow_near = u32(std::clamp(number("SHADGT_VR_SHADOW_NEAR"), 0.0f, 4.0f));
    if (g_shadow_near || g_count_passes) {
        g_draw_shadows = reinterpret_cast<DrawShadows>(Hook(
            code, exe_base, 0x36453d0, entry, reinterpret_cast<void*>(&DrawShadowsHook), "GT7 shadow slices"));
    }
    if (number("SHADGT_VR_PROBE_HALF") == 1.0f) {
        g_update_probes = reinterpret_cast<UpdateProbes>(Hook(
            code, exe_base, 0x358a170, entry, reinterpret_cast<void*>(&UpdateProbesHook), "GT7 light probes"));
    }
    const u32 most = u32(std::clamp(number("SHADGT_VR_SHADOW_SLICES"), 0.0f, 4.0f));
    const float reach = number("SHADGT_VR_SHADOW_FAR");
    if ((!most && reach <= 0.0f) || !Matches(game, 0x1c3588b, slices, "the shadow slices") ||
        !Matches(game, 0x1c3581a, distance, "the shadow distance")) {
        return;
    }
    u8* const cave = code.Alloc(128);
    if (!cave) {
        return;
    }
    std::memcpy(cave, &most, 4);
    std::memcpy(cave + 4, &reach, 4);
    u8* at = cave + 16;
    const auto put = [&](std::initializer_list<int> bytes) { for (int b : bytes) *at++ = u8(b); };
    const auto rel = [&](const u8* to) { const s32 d = s32(to - (at + 4)); std::memcpy(at, &d, 4); at += 4; };
    u8* const do_slices = at;
    put({0x45, 0x89, 0x9d, 0x94, 0x00, 0x00, 0x00});       // mov [r13+0x94], r11d
    put({0x41, 0x83, 0xbd, 0x20, 0x01, 0x00, 0x00, 0x00}); // cmp dword [r13+0x120], 0
    put({0x75, 0x14, 0x50, 0x8b, 0x05}), rel(cave);        // jne ret; push rax; mov eax, [most]
    put({0x44, 0x39, 0xd8, 0x7d, 0x07});                   // cmp eax, r11d; jge +7
    put({0x41, 0x89, 0x85, 0x94, 0x00, 0x00, 0x00});       // mov [r13+0x94], eax
    put({0x58, 0xc3});                                     // pop rax; ret
    u8* const do_distance = at;
    put({0x83, 0xbe, 0x20, 0x01, 0x00, 0x00, 0x00, 0x75, 0x08}); // cmp dword [rsi+0x120], 0; jne +8
    put({0xc5, 0xfa, 0x59, 0x05}), rel(cave + 4);          // vmulss xmm0, xmm0, [reach]
    put({0xc5, 0xfa, 0x11, 0x46, 0x7c, 0xc3});             // vmovss [rsi+0x7c], xmm0; ret
    FlushInstructionCache(GetCurrentProcess(), cave, 128);
    const auto patch = [&](u64 where, size_t size, const u8* to) {
        u8* const p = game + At(where);
        DWORD old = 0;
        if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) {
            return;
        }
        const s32 d = s32(to - (p + 5));
        p[0] = 0xe8;
        std::memcpy(p + 1, &d, 4);
        std::memset(p + 5, 0x90, size - 5);
        VirtualProtect(p, size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, size);
    };
    if (most) {
        patch(0x1c3588b, slices.size(), do_slices);
    }
    if (reach > 0.0f) {
        patch(0x1c3581a, distance.size(), do_distance);
    }
}

/// The panels of the display in the car: SHADGT_VR_HUD_STEADY, on unless 0 (FIX-GT7-874, ryty_vr_hud_steady.h) places them with one tick's car and
/// camera, RYGT_TEST_HUD_LOG=1 or 2 (DIAG-GT7-873, ryty_vr_hud_log.h) tells why one jumps.
void HookCarPanels(Native::NearCode& code, u8* exe_base) {
    bool log = false;
#ifdef RYGT_VR_DEV
    log = HudLog::Wanted();
#endif
    if (!HudSteady::Wanted() && !log) return;
    if (!Is173()) { // the offsets in the game's objects are 1.73's
        Log("FIX-GT7-874: the display's panels are only known in GT7 1.73");
        return;
    }
    if (!g_race_steps) { // it tells the snapshots' steps
        Log("FIX-GT7-874: the race's steps are not hooked: the display's panels stay as they are");
        return;
    }
    // push rbp; mov rbp, rsp; push r15; push r14; push r13; push r12; push rbx: all begin so
    static constexpr std::array<u8, 13> entry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                              0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
    void* hook = reinterpret_cast<void*>(&HudSteady::UpdateHook);
#ifdef RYGT_VR_DEV
    if (log) {
        const bool light = HudLog::Light();
        hook = light ? reinterpret_cast<void*>(&HudLog::LightUpdateHook) : reinterpret_cast<void*>(&HudLog::UpdateHook);
        void* const tick = light ? reinterpret_cast<void*>(&HudLog::LightTickHook) : reinterpret_cast<void*>(&HudLog::TickHook);
        HudLog::g_tick = reinterpret_cast<HudLog::Tick>(Hook(code, exe_base, 0x1ee7560, entry, tick, "GT7 picture's tick"));
        if (light) {
            // mov rax, qword ptr [rsi+8]; test rax, rax
            static constexpr std::array<u8, 7> car{0x48, 0x8b, 0x46, 0x08, 0x48, 0x85, 0xc0};
            HudLog::g_car_switch = reinterpret_cast<HudLog::CarSwitch>(
                Hook(code, exe_base, 0x25343f0, car, reinterpret_cast<void*>(&HudLog::CarSwitchHook), "GT7 car's snapshots"));
            HudLog::g_frame_info = reinterpret_cast<HudLog::FrameInfo>(
                Hook(code, exe_base, 0x1eea7f0, entry, reinterpret_cast<void*>(&HudLog::FrameInfoHook), "GT7 picture's info"));
            HudLog::StartLight();
        }
        Log("DIAG-GT7-873: %s log (tick %d, car's switch %d, camera's %d)", light ? "light" : "full", HudLog::g_tick != nullptr,
            HudLog::g_car_switch != nullptr, HudLog::g_frame_info != nullptr);
    }
#endif
    HudSteady::g_update = reinterpret_cast<HudSteady::Update>(Hook(code, exe_base, 0x36dbd30, entry, hook, "GT7 panels in the car"));
    HudSteady::g_steps_on = HudSteady::g_update != nullptr;
    HudSteady::g_on = HudSteady::g_update != nullptr && HudSteady::Wanted();
    Log("the display's panels: steady %s, log %s", HudSteady::g_on ? "on" : "off", log && HudSteady::g_update ? "on" : "off");
}

void InstallGamePatches(u8* exe_base) {
    if (!Requested() || !Common::IsGt7()) {
        return;
    }
    u8* const game = exe_base + Native::kEbootToExe;
    if (Places::Detect(game) == Places::Update::None) {
        Log("neither GT7 1.71 nor 1.73: VR is off");
        return;
    }
    MovePlaces();
    static constexpr std::array<u8, 20> getter{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                               0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48,
                                               0x81, 0xec, 0x48, 0x06, 0x00, 0x00};
    static constexpr std::array<u8, 10> loop{0x41, 0x8b, 0x87, 0x74, 0x01,
                                             0x00, 0x00, 0x83, 0xf8, 0x01};
    // The interface draws the second eye to the surface at +0x790 of its drawing context, which this
    // version never makes (a crash). Both eyes take the first one, +0x780.
    static constexpr std::array<u8, 7> surface_1{0x49, 0x8d, 0x86, 0x90, 0x07, 0x00, 0x00};
    static constexpr std::array<u8, 7> surface_2{0x48, 0x8b, 0xb0, 0x90, 0x07, 0x00, 0x00};
    static constexpr std::array<u64, 2> surfaces{0x1a1597a, 0x1947a56};
    // The getter, the switch and the frame loop: the code the addresses above were read from.
    if (!Matches(game, kPoseGetter, getter, "the head pose getter") ||
        !Matches(game, kSwitch, std::span{getter}.first(13), "the VR switch") ||
        !Matches(game, 0x3052973, loop, "the frame loop") ||
        !Matches(game, surfaces[0], surface_1, "the second eye's surface") ||
        !Matches(game, surfaces[1], surface_2, "the second eye's surface")) {
        return;
    }
    for (const u64 surface : surfaces) {
        u8* const offset = game + At(surface) + 3;
        DWORD old = 0;
        if (!VirtualProtect(offset, 1, PAGE_EXECUTE_READWRITE, &old)) {
            Log("the game's code cannot be changed: VR is off");
            return;
        }
        *offset = 0x80;
        VirtualProtect(offset, 1, old, &old);
        FlushInstructionCache(GetCurrentProcess(), offset, 1);
    }
    static Native::NearCode code{exe_base};
    g_pose_getter = reinterpret_cast<PoseGetter>(
        Hook(code, exe_base, kPoseGetter, std::span{getter}.first(13),
                          reinterpret_cast<void*>(&PoseHook), "GT7 head pose"));
    if (g_pose_getter) {
        SetEyeSize(game);
        SkipEmptyReflections(code, game);
        LeanInterface(game);
        HookRaceSteps(code, exe_base, game);
        HookCarPanels(code, exe_base);
        LeanSideViews(code, game);
        FinerCars(code, game);
        CarCubeRange(code, game);
#if defined(RYGT_VR_DEV) || defined(RYGT_PGO_TRAIN)
        OpenTracks(game);
#endif
        Ps5Textures(code, game);
        if (CourseTextures() > 0.0f) {
            g_pool_game = game; // (its first instructions are the pose getter's)
            g_build_pool = reinterpret_cast<BuildPool>(
                Hook(code, exe_base, 0x271c610, std::span{getter}.first(13),
                                  reinterpret_cast<void*>(&BuildPoolHook), "GT7 course textures' memory"));
        }
        GameTaa(game);
        NoGameJitter(code, game);
        SmoothGlow(code, game);
        LargerMirrors(game); // GFX-GT7-733, after SetEyeSize
        FinerCube(game);
        HookEffectsClock(code, game);
        PuddleRate(game);
        HoldSpraySize(code, exe_base, game);
#ifdef RYGT_VR_DEV
        WatchEffects(code, exe_base);
#endif
        FineBloom(code, game);
        FogSlices(code, exe_base, game);
        FullStands(game);
        WetRoad(game);
        MirrorGlare(game);
        FarHeadlights(game);
        SmoothWet(game);
        DarkGain(code, game);
        FullGrass(game);
        FarTrees(game);
    SkipPasses(code, exe_base, game);
    LeanShadowsAndProbes(code, exe_base, game);
    LeanEffects(code, exe_base, game);
    CompleteFramesLate(code, exe_base, game);
#ifdef RYGT_VR_DEV
        g_make_target = reinterpret_cast<MakeTarget>(
            Hook(code, exe_base, 0x178df80, std::span{getter}.first(6),
                              reinterpret_cast<void*>(&MakeTargetHook), "GT7 render targets"));
#endif
#ifdef RYGT_VR_DEV
        StartWatch(game);
        MphLookupLog(code, exe_base); // DIAG-GT7-461
#endif
        g_game = game;
        Log("the game's VR path is ready");
    }
}

u32 RaceRefreshRate() {
    static const u32 rate = [] {
        const char* const env = std::getenv("SHADGT_VR_RATE");
        const unsigned long value = env && *env ? std::strtoul(env, nullptr, 10) : 90;
        return value > 60 ? u32(std::min(value, 120ul)) : 0u;
    }();
    return g_race_steps && RytyGt7RaceOnTrack() ? rate : 0;
}

std::chrono::nanoseconds RaceTickShift(std::chrono::steady_clock::time_point due) {
    if (!Pace::On() || RaceRefreshRate() == 0) return {};
    return std::chrono::nanoseconds{s64(Pace::Tick(Pace::Ms(due)) * 1e6)};
}
u32 RacePictureLimit() {
    static const bool half = [] {
        const char* const env = std::getenv("SHADGT_VR_HALF_RATE");
        return env && env[0] == '1';
    }();
    return half || Dev("half") ? RaceRefreshRate() / 2 : 0;
}

void AddInstanceExtensions(std::vector<const char*>& extensions) {
    if (!g_game || !CreateInstance()) {
        return;
    }
    g_instance_extensions =
        ReadExtensions<PFN_xrGetVulkanInstanceExtensionsKHR>("xrGetVulkanInstanceExtensionsKHR");
    for (const std::string& name : g_instance_extensions) {
        if (std::ranges::none_of(extensions, [&](const char* have) { return name == have; })) {
            extensions.push_back(name.c_str());
        }
    }
}

void AddDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical_device,
                         const std::function<bool(std::string_view)>& add_extension) {
    g_device_ok = false;
    if (g_system == XR_NULL_SYSTEM_ID) {
        return;
    }
    const auto device_of = Get<PFN_xrGetVulkanGraphicsDeviceKHR>("xrGetVulkanGraphicsDeviceKHR");
    VkPhysicalDevice wanted{};
    if (!device_of ||
        !Ok(device_of(g_instance, g_system, instance, &wanted), "xrGetVulkanGraphicsDeviceKHR")) {
        return;
    }
    if (wanted != static_cast<VkPhysicalDevice>(physical_device)) {
        Log("the headset is on another graphics card than the game: VR is off");
        return;
    }
    g_device_extensions =
        ReadExtensions<PFN_xrGetVulkanDeviceExtensionsKHR>("xrGetVulkanDeviceExtensionsKHR");
    g_device_ok = true;
    for (const std::string& name : g_device_extensions) {
        if (!add_extension(name)) {
            Log("the driver lacks %s: VR is off", name.c_str());
            g_device_ok = false;
        }
    }
}

bool WantsQueue() {
    return g_device_ok;
}

void Start(const Instance& instance, u32 queue_family, u32 queue_index, u32 copy_family, u32 copy_index) {
    g_vulkan = &instance;
    FocusStart(instance.GetAllocator(), instance.GetDevice(), EyePixels(), &Dev);
    // The game ends with TerminateProcess: the thread runs until then.
    std::thread{[=] {
        Headset{queue_family, queue_index, copy_family, copy_index}.Run();
    }}.detach();
}

bool HeadsetRuns() {
    return g_running.load(std::memory_order_relaxed);
}

void AskRecentre() {
    g_recentre_asked.store(true, std::memory_order_relaxed);
}

bool InStereo() {
    return g_game && g_game[kVrOn] && !g_game[kVrFlat] && g_running.load(std::memory_order_relaxed);
}

bool SkipMirrorDraw(u32 width, u32 height) {
    // Command processor's thread only. The mirrors are one stretch of a frame's draws, about 800 among
    // 3400 others: the first one after a longer stretch of others starts a frame's mirrors.
    static u32 others = 0;
    static bool skip = false;
    if (width != mirror_width || height != mirror_height) {
        ++others;
        return false;
    }
    if (std::exchange(others, 0) > 500) {
        static const char* const env = std::getenv("SHADGT_VR_MIRROR_HALF");
        static const bool wanted = !(env && env[0] == '0');
        const bool stereo = g_game && g_game[kVrOn] && !g_game[kVrFlat] &&
                            g_running.load(std::memory_order_relaxed);
        skip = stereo && wanted && !Dev("mirrorall") && !skip;
    }
    return skip;
}

#ifdef RYGT_VR_DEV
bool SkipGlowDraw(u32 width, u32 height, u64 colour, u64 depth, u32 blend, u32 depth_control, u64 shader, u32 count) {
    // Command processor's thread only.
    if (width != EyePixels() || height != EyePixels()) {
        return false;
    }
    static u64 frame = 0, logged = 0;
    static std::vector<std::pair<std::array<u64, 4>, std::array<u64, 2>>> runs;
    const u64 now = g_frames_begun.load(std::memory_order_relaxed);
    if (now != frame) {
        if (Dev("glowlog") && !runs.empty() && now > logged + 100) {
            logged = now;
            for (const auto& [key, seen] : runs) {
                Log("glow run: %u draws, %u points, colour %llx depth %llx blend %08x depth control %08x shader %llx",
                    u32(seen[0]), u32(seen[1]), key[0], key[1], u32(key[2]), u32(key[2] >> 32), key[3]);
            }
        }
        frame = now;
        runs.clear();
    }
    const std::array<u64, 4> key{colour, depth, u64(depth_control) << 32 | blend, shader};
    auto at = std::ranges::find(runs, key, [](const auto& run) { return run.first; });
    if (at == runs.end()) {
        at = runs.insert(runs.end(), {key, {}});
    }
    ++at->second[0];
    at->second[1] += count;
    return Dev("glowall") || (Dev("glowtwo") && at != runs.begin());
}
#endif

bool TakeEarlyFrameEnd() {
    if (g_late.ready ? Dev("noearly") : !Dev("early")) {
        return false;
    }
    std::scoped_lock lock{g_ends_mutex};
    if (!std::exchange(g_end_may_be_early, false)) {
        return false;
    }
    ++g_ends_early;
    return true;
}

bool DepthReadRuns() {
    return !g_no_runs.load(std::memory_order_relaxed);
}
bool EndsAtDecode() {
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_END_AT_DECODE");
        return !(env && env[0] == '0');
    }();
    return on && g_late.ready && g_game && g_game[kVrOn] && !g_game[kVrFlat] &&
           g_running.load(std::memory_order_relaxed);
}

void FrameEndRecorded(Rasterizer& rasterizer) {
#ifdef RYGT_VR_DEV
    Ab::g_pictures.fetch_add(1, std::memory_order_relaxed);
#endif
    InPlaceWatch::Recorded();
    // FIX-GT7-763: not before the command thread is here too: it copies the frame's constants, instances and
    // vertices (PERF-GT7-304), and the next build writes over the oldest of them.
    static u64 number = 0;
    ++number;
    const u32 reads = Early::g_reads.exchange(0, std::memory_order_relaxed); // PERF-GT7-769
    const bool held = (reads & Early::Held) != 0;
#ifdef RYGT_VR_DEV
    static std::array<u64, Early::Kinds + 1> frames{};
    for (u32 kind = 0; kind < Early::Kinds; ++kind) frames[kind] += (reads >> kind) & 1;
    frames[Early::Kinds] += held;
    if (number % 600 == 0) {
        std::fprintf(stderr, "[early] of 600 frames %llu held; new mirrors %llu, gathered %llu, not copied %llu, in place by a dispatch %llu, by a draw %llu, listed %llu, copied late %llu; pages due %llu, waited %llu\n",
                     (unsigned long long)frames[Early::Kinds], (unsigned long long)frames[0], (unsigned long long)frames[1], (unsigned long long)frames[2],
                     (unsigned long long)frames[3], (unsigned long long)frames[4], (unsigned long long)frames[5], (unsigned long long)frames[Early::LateCopy], (unsigned long long)Early::g_pages_due, (unsigned long long)Early::g_page_waits);
        frames = {};
        Early::g_pages_due = Early::g_page_waits = 0;
    }
#endif
    if (!held) rasterizer.AfterReplay(&FrameEndReplayed, number); // else when the card is done with it
}

/// Frame `number` may be built over; the count goes on only as far as all before it may too.
void FrameEndReplayed(u64 number) {
    {
        std::scoped_lock lock{g_ends_mutex};
        static std::array<u64, 64> ready{};
        ready[number % ready.size()] = number;
        while (ready[(g_ends_recorded + 1) % ready.size()] == g_ends_recorded + 1) ++g_ends_recorded;
    }
    g_ends_cv.notify_all();
}

void FrameEndOnGpu() {
    InPlaceWatch::Done(BuildsEarly());
    u64 number;
    {
        std::scoped_lock lock{g_ends_mutex};
        number = ++g_ends_done;
    }
    FrameEndReplayed(number); // PERF-GT7-769: at the latest now
}

void RecordFrame(NativeRenderer& native, Scheduler& scheduler, vk::Image display, u32 width,
                 u32 height, vk::Format format, vk::Format view_format) {
    FocusFlip(g_game && g_game[kVrOn] && !g_game[kVrFlat] && g_running.load(std::memory_order_relaxed));
    ThickGrass(); // GFX-GT7-731
#ifdef RYGT_VR_DEV
    RyVr::g_compute_not_held = Dev("nohold");
    if (Dev("timesall") && !RyVr::g_times_file.load()) {
        RyVr::g_times_file = std::fopen((std::string{std::getenv("SHADGT_VR_TEST")} + ".all").c_str(), "w");
    }
    RyVr::TimesFrame(Dev("times") && !Dev("timesall"), std::getenv("SHADGT_VR_TEST"));
#endif
    if (!g_running.load(std::memory_order_relaxed) || Dev("noblit")) {
        return;
    }
    // Each frame draws its eyes into the next of three pictures; the newest one is this frame's.
    static u64 last_version = 0;
    vk::Image source = display;
    u32 layers = 1;
    Views views;
    if (g_game[kVrOn] && !g_game[kVrFlat]) {
        std::optional<NativeRenderer::LayeredPicture> eyes;
        u32 of = 0;
        for (u32 i = 0; i < 3; ++i) {
            u32 base = 0; // the address / 256
            std::memcpy(&base, g_game + kEyePictures + i * 0x40, sizeof(base));
            const auto found = base ? native.FindLayeredPicture(u64{base} << 8)
                                    : std::optional<NativeRenderer::LayeredPicture>{};
            if (found && found->version > last_version &&
                (!eyes || found->version > eyes->version)) {
                eyes = found;
                of = i;
            }
        }
        if (!eyes) {
            static u32 told = 0;
            if (told++ < 5) {
                Log("stereo is on but this frame drew no eye picture");
            }
            return; // the last one stays
        }
        last_version = eyes->version;
        source = eyes->image;
        width = eyes->width;
        height = eyes->height;
        format = eyes->format; // seen as the display is: red and blue change places there too
        layers = 2;
        {
            std::scoped_lock lock{g_views_mutex};
            views = g_drawn_with[of];
        }
        UpdateRates(scheduler, width, height);
    }
    if (width == 0 || height == 0) {
        return;
    }
    // FIX-GT7-382: before the start and in the pause menu there the game is in VR mode but draws one flat
    // picture: 1920x1080, whatever the display's size (3200x1800 as a PS4 Pro), over the corner of an old one.
    // That corner is what both the headset and the desktop window are given, over the whole picture.
    const bool corner = layers == 1 && g_game[kVrOn] && g_game[kVrFlat] && width > 1920 && height > 1080;
    if (static bool told = false; corner && !told) {
        told = true;
        Log("a flat picture in the corner of %ux%u: stretched", width, height);
    }
    static std::array<vk::Format, 2> told_format{};
    if (told_format[layers - 1] != format) {
        told_format[layers - 1] = format;
        Log("%s picture from the game: %ux%u %s, seen as %s", layers == 2 ? "eye" : "flat", width,
            height, vk::to_string(format).c_str(), vk::to_string(view_format).c_str());
    }

    std::scoped_lock lock{g_pictures_mutex};
    g_recorded = nullptr;
    u64 newest = 0;
    for (const Picture& candidate : g_pictures) {
        newest = std::max(newest, candidate.sequence);
    }
    Picture* picture = nullptr;
    for (Picture& candidate : g_pictures) {
        if (!candidate.reading && (candidate.sequence == 0 || candidate.sequence != newest) &&
            (!picture || candidate.sequence < picture->sequence)) {
            picture = &candidate;
        }
    }
    if (!picture || !MakePicture(*picture, width, height, layers, CopyFormat(format))) {
        return;
    }
    picture->sequence = ++g_sequence;
    picture->tick = 0;
    picture->views = views;
#ifdef RYGT_VR_DEV
    static std::FILE* const steps_log = [] {
        const char* const path = std::getenv("SHADGT_VR_CAMLOG");
        return path ? std::fopen((std::string(path) + ".steps").c_str(), "w") : nullptr;
    }();
    if (steps_log && layers == 2) {
        std::fprintf(steps_log, "%llu\n", static_cast<unsigned long long>(views.steps));
    }
#endif
    picture->swapped = Swapped(format, view_format);
#ifdef RYGT_VR_DEV
    if (layers == 2) {
        const s32 bit = g_code_bit.load(std::memory_order_relaxed);
        picture->code_bit = bit;
        g_code_bit = Dev("codes") ? (bit + 1) % 13 : -1;
    }
#endif
    g_recorded = picture;

    scheduler.EndRendering();
    const auto commands = scheduler.CommandBuffer();
    const vk::ImageMemoryBarrier2 target{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{picture->image},
        .subresourceRange = Range(layers),
    };
    const vk::MemoryBarrier2 written{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                 .pMemoryBarriers = &written,
                                                 .imageMemoryBarrierCount = 1,
                                                 .pImageMemoryBarriers = &target});
    const std::array<vk::Offset3D, 2> corners{
        {{.x = 0, .y = 0, .z = 0}, {.x = s32(width), .y = s32(height), .z = 1}}};
    const std::array<vk::Offset3D, 2> drawn{
        {{.x = 0, .y = 0, .z = 0}, {.x = corner ? 1920 : s32(width), .y = corner ? 1080 : s32(height), .z = 1}}};
    const vk::ImageBlit region{.srcSubresource = Layers(layers),
                               .srcOffsets = drawn,
                               .dstSubresource = Layers(layers),
                               .dstOffsets = corners};
    if (layers == 2 && SmoothingReady(*picture, width, height)) {
        commands.Invoke([picture, source, width, height](vk::CommandBuffer list) {
            SmoothedCopy(list, *picture, source, width, height);
        });
    } else {
        commands.blitImage(source, vk::ImageLayout::eGeneral, vk::Image{picture->image},
                           vk::ImageLayout::eGeneral, region, corner ? vk::Filter::eLinear : vk::Filter::eNearest);
        if (corner) {
            const vk::MemoryBarrier2 stretched{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eTransferRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eTransferRead,
            };
            commands.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &stretched});
            const vk::ImageBlit back{.srcSubresource = Layers(layers), .srcOffsets = corners,
                                     .dstSubresource = Layers(layers), .dstOffsets = corners};
            commands.blitImage(vk::Image{picture->image}, vk::ImageLayout::eGeneral, source,
                               vk::ImageLayout::eGeneral, back, vk::Filter::eNearest);
        }
    }
    picture->shown = {};
    if (layers == 2) {
        if (const auto aim = AimSharpView()) {
            // GFX-GT7-366: the sub-pixel jitter of the frame recorded next (Halton 2,3 over 8 frames),
            // set where the sharp view is aimed for it, between two frames' draws.
            std::array<float, 2> shift{};
            if (const float jitter = Jitter(); jitter > 0.0f && !Dev("nojit")) {
                static u32 step = 0;
                step = step % 8 + 1;
                // GFX-GT7-705: of the eye picture's own pixels. Over 2048 whatever its size, the 1280 wide view's
                // jitter covered 0.6 of a pixel, and its edges kept their steps. Word "smalljit": so again.
                const float across = Dev("smalljit") ? 2048.0f : float(width), high = Dev("smalljit") ? 2048.0f : float(height);
                shift = {(Halton(step, 2) - 0.5f) * jitter / across, (Halton(step, 3) - 0.5f) * jitter / high};
            }
            commands.Invoke([picture, source, aim = *aim, shift](vk::CommandBuffer list) {
                CopySharpView(list, *picture, source);
                const float own = Dev("widejit") ? 0.0f : 1.0f;
#ifdef RYGT_VR_DEV
                if (g_no_game_jitter) *g_no_game_jitter = Dev("gamejit") ? 0 : 1;
                if (g_glow_share) *g_glow_share = Dev("glownow") ? 1.0f : Dev("glow15") ? 0.15f : Dev("glow40") ? 0.4f : GlowShare();
                if (g_eye_lod) *g_eye_lod = Dev("eyefine") ? 3.4f : Dev("eyemid") ? 2.27f : 1.0f;
                if (g_car_cube_range) {
                    *g_car_cube_range = Dev("carcube30") ? 30.0f : Dev("carcube60") ? 60.0f : Dev("carcube100") ? 100.0f : Dev("carcube300") ? 300.0f : CarCubeRangeWanted();
                }
                if (g_car_lod) {
                    // "carlow": only the rougher models' borders; "carmix": those, and the full model somewhat.
                    static const float set = CarDetail(); // the setting, when no word says otherwise
                    g_car_lod[0] = Dev("carfine") ? 3.4f : Dev("carmid") ? 2.27f : Dev("carmix") ? 1.7f : Dev("cargame") ? 1.0f : set;
                    // DIAG-GT7-904 "lodpair": 3.4 and 2.2 in turn, 0.4 s each on the race's clock, for pictures of the same cars with both (SHADGT_VR_SHOOT_AT=8.38,8.78,...).
                    if (Dev("lodpair")) {
                        const double second = static_cast<double>(g_run_steps.load()) / std::max(RaceRefreshRate(), 60u);
                        g_car_lod[0] = u64(second / 0.4) & 1 ? 2.2f : 3.4f;
                    }
                    if (Dev("lodside")) g_car_lod[0] = Ab::g_side.load(std::memory_order_relaxed) ? 2.2f : 3.4f; // for a race by turns with the letter -
                    // DIAG-GT7-808 "carsweep": every model of every car in turn, whatever its distance, to collect shaders.
                    if (Dev("carsweep")) {
                        static constexpr std::array<float, 5> turns{0.1f, 0.6f, 2.0f, 6.0f, 100.0f};
                        g_car_lod[0] = g_car_lod[1] = turns[GetTickCount64() / 800 % turns.size()];
                    } else {
                        g_car_lod[1] = 1.0f;
                    }
                    const float low = Dev("carlow") ? 3.4f : Dev("carmix") ? 2.0f : 1.0f;
                    auto* const borders = reinterpret_cast<volatile float*>(g_late.game + At(0x63c5680));
                    static bool told = false;
                    if (!std::exchange(told, true)) Log("cars' borders %g %g %g", borders[0], borders[1], borders[2]);
                    borders[0] = 3.0f * low, borders[1] = 20.0f * low, borders[2] = 500.0f * low;
                }
#endif
                FocusAim(aim.x, aim.y, aim.zoom_x, aim.zoom_y, shift[0] * own, shift[1] * own, aim.dense);
                if (Dev("latejit")) g_frame_jitter_x = shift[0], g_frame_jitter_y = shift[1];
            });
            // GFX-GT7-434: the draws take it on this thread, which is ahead of the one that runs the commands. Set
            // there, the next frame's first draws could still have the last frame's, and the TAA then took back one they had
            // not. (The headset's picture shook for another reason: NoGameJitter, GFX-GT7-440.) Word "latejit": as before.
            if (!Dev("latejit")) g_frame_jitter_x = shift[0], g_frame_jitter_y = shift[1];
        }
    }
    const vk::MemoryBarrier2 copied{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer | vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderStorageWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    commands.pipelineBarrier2(
        vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
}

void FrameSubmitted(Scheduler& scheduler, u64 tick) {
    std::scoped_lock lock{g_pictures_mutex};
    if (g_recorded) {
        g_timeline = scheduler.GetWorkSemaphore()->Handle();
        g_recorded->tick = tick;
        if (Pace::On() && g_recorded->layers == 2 && g_recorded->views.steps != 0) g_finish_watch.Submitted({g_timeline, tick, g_recorded->views.steps});
        g_recorded = nullptr;
    }
}

} // namespace Vulkan::RytyVr

#endif // RYGT_OPENXR
