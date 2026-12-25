#include "common/game_title.h"
#include "ryty_gpu/ryty_camera.h"
#include "ryty_gpu/ryty_scene_camera.h"
#include "ryty_gpu/ryty_camera_validation.h"
#include "ryty_gpu/ryty_taller_view.h"
#include "ryty_gpu/ryty_vr.h"
#include <windows.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <fstream>
#include <cstdio>
#include <sstream>
#include <vector>
#include <utility>

namespace Vulkan {
float RytyDisplayAspect(); // ryty_game_patch.cpp (GTS-009)
bool RytyWideScene();      // WIDE-001
bool RytyTallScreen();     // FEAT-SGT-203
int RytyGtsMenuScreen();   // WIDE-020: 2 = Home
}

namespace Ryty::Camera {
namespace {
#include "ryty_camera_car_catalog.h"
#include "camera_math/orbit_ground_apply.inc"
#include "camera_math/roof_apply.inc"
using Clock = std::chrono::steady_clock;
std::uint64_t Milliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}
std::atomic<std::uint32_t> current_car{};
std::atomic<std::uint64_t> car_updated{};
std::atomic<std::uint64_t> camera_frames{};
std::atomic<std::uint32_t> observed_car_id{};
std::atomic<std::uint64_t> native_samples{};
std::atomic<View> current_view{View::Count};
std::atomic<std::uint64_t> view_updated{};
// Set only on the game's camera thread, from the native prepare-view context.
thread_local void* active_control{};
thread_local void* active_camera{};
thread_local std::uint64_t active_updated{};
std::mutex identity_mutex;
std::uint32_t candidate_car{};
unsigned candidate_count{};
std::mutex input_mutex;
struct Stick { float x{}, y{}; bool focused{}; std::uint64_t updated{}; } stick;
std::mutex runtime_mutex;
std::string status = "Camera integration is starting.";
std::uintptr_t image{};
std::atomic<bool> runtime_ready{};
std::mutex request_mutex;
std::atomic<bool> request_pending{};
struct ViewRequest { int view = -1; std::uint32_t car{}; std::uint64_t timestamp{}; } request;
struct Hook {
    std::uintptr_t slot, original;
    std::atomic<float> native_fov{}, minimum{-5};
    std::mutex mutex;
    alignas(16) std::array<unsigned char, 256> data{};
    std::uint32_t car{};
    std::uint64_t last_frame{};
};
std::array<Hook, 4> hooks{{{0x2878ab8, 0x86b030}, {0x2878918, 0x8688e0},
                         {0x28789e8, 0x869620}, {0x2878848, 0x8683f0}}};
// These final-view methods use five integer/pointer arguments (SysV RDI,RSI,RDX,RCX,R8).
// The original common method at RVA 0x8a6320 reads the fifth argument before building the view.
using ViewFunction = std::uintptr_t(__attribute__((sysv_abi)) *)(void*, void*, void*, float*, std::uintptr_t);
bool Readable(const void* address, std::size_t bytes) {
    MEMORY_BASIC_INFORMATION info{};
    if (!address || !VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    const auto at = reinterpret_cast<std::uintptr_t>(address);
    return bytes <= info.RegionSize && at >= reinterpret_cast<std::uintptr_t>(info.BaseAddress) &&
        at - reinterpret_cast<std::uintptr_t>(info.BaseAddress) <= info.RegionSize - bytes;
}
unsigned char* Pointer(const void* p) {
    return Readable(p, 8) ? *reinterpret_cast<unsigned char* const*>(p) : nullptr;
}
void PublishIdentity(std::uint32_t id) {
    const bool known = std::any_of(std::begin(CarCatalog), std::end(CarCatalog),
                                  [id](const auto& entry) { return entry.id == id; });
    std::lock_guard lock(identity_mutex);
    if (!known) { current_car.store(0); candidate_car = 0; candidate_count = 0; return; }
    if (id != candidate_car) { candidate_car = id; candidate_count = 1; current_car.store(0); }
    else if (candidate_count < 3) ++candidate_count;
    if (candidate_count >= 3) { current_car.store(id); car_updated.store(Milliseconds()); }
}
std::uintptr_t NativeMethod(void* object, unsigned offset) {
    auto* table = Pointer(object);
    if (!Readable(table, offset + 8)) return 0;
    const auto fn = *reinterpret_cast<const std::uintptr_t*>(table + offset);
    return fn >= image + 0x10000 && fn < image + 0x1d00000 ? fn : 0;
}
// Wall-clock time for the race-state log lines (RACE-002, WIDE-047).
void LogWall(char* out, std::size_t size) {
    SYSTEMTIME now;
    GetLocalTime(&now);
    std::snprintf(out, size, "%02d:%02d:%02d.%03d", now.wHour, now.wMinute, now.wSecond,
                  now.wMilliseconds);
}

// RACE-002: when the race is over, so its results keep the game's 16:9 layout.
// - race+0x9c: 1 while a race (arcade, custom race) runs, 0 when it ends (RACE-001 logs:
//   0 -> 1 at the start, 1 -> 0 as the results come up).
// - race+0x30 (RACE-003): in a time trial 0x9c stays 0; 0x30 went 1 -> 0 as the results' second
//   page (the lap times) came up. The first page is already kept whole by its darkening.
//   It also turns 0 on Retry (the HUD then stayed in the middle until the start line), so
//   RACE-005: a time trial counts as over only while race+0x1294 is 0 too, for 600 ms: after
//   Exit it went 0 and stayed 0; after a Retry it was back to 1 within about 200 ms (RACE-004
//   logs: two retries, one exit).
// Finished = one of them was 1 and is 0 now. Both are forgotten when the race camera has
// stopped for a second (a new race), so nothing changes before a flag turns 1.
std::atomic<bool> race_finished{};
// WIDE-047: a replay is on screen. RACE-006 logs (race, replay, time trial, drift trial): a
// replay's driving cameras run on a race object of their own, on which 0x30 is already 1 and
// 0x9c 0 the first time it is seen. A race starts with both 0, a time trial with 0x30 0 (it
// turns 1 at the start line). Decided when the race object changes; a replay is checked
// again after any break of its cameras (TV cameras), so the next race clears it. A paused
// time trial (same object, 0x30 1) keeps its verdict.
std::atomic<bool> replay_view{};
// WIDE-051: set when the race session ends (a menu is shown): the next camera start checks for
// a replay again, even on the same race object (a replay watched a second time).
std::atomic<bool> replay_recheck{};
struct RaceFlag {
    const char* name;
    std::size_t offset;
    std::size_t hold_offset; // 0: none; else this value must be 0 as well, for 600 ms
    bool seen = false;
    int last = -1;
    std::uint64_t since = 0;
    bool reported = false;
};
void TrackRaceFinished(unsigned char* race) {
    static unsigned char* tracked = nullptr;
    static std::uint64_t last_call = 0;
    static RaceFlag flags[] = {{"race end (0x9c)", 0x9c, 0}, {"time trial end (0x30)", 0x30, 0x1294}};
    if (!Readable(race, 0x1298)) return;
    const auto now = Milliseconds();
    const bool new_object = race != tracked;
    const bool fresh = new_object || now - last_call > 1000;
    if (fresh && (new_object || replay_view.load(std::memory_order_relaxed) ||
                  replay_recheck.exchange(false, std::memory_order_relaxed))) { // WIDE-047/051
        const bool replay = *reinterpret_cast<const std::uint32_t*>(race + 0x30) != 0 &&
                            *reinterpret_cast<const std::uint32_t*>(race + 0x9c) == 0;
        if (replay != replay_view.load(std::memory_order_relaxed)) {
            char wall[16];
            LogWall(wall, sizeof(wall));
            std::fprintf(stderr, "[race-state] %s WIDE-047 replay: %s (race %p)\n", wall,
                         replay ? "yes" : "no", static_cast<void*>(race));
            replay_view.store(replay, std::memory_order_relaxed);
        }
    }
    last_call = now;
    tracked = race;
    bool finished = false;
    for (auto& flag : flags) {
        if (fresh) { flag.seen = false; flag.last = -1; flag.since = 0; flag.reported = false; }
        const int on = *reinterpret_cast<const std::uint32_t*>(race + flag.offset) != 0;
        if (on) flag.seen = true;
        bool over = flag.seen && !on;
        if (over && flag.hold_offset) {
            const bool held = *reinterpret_cast<const std::uint32_t*>(race + flag.hold_offset) == 0;
            if (!held) {
                flag.since = 0;
                over = false;
            } else {
                if (flag.since == 0) flag.since = now;
                over = now - flag.since >= 600;
            }
        } else if (!over) {
            flag.since = 0;
        }
        finished = finished || over;
        char wall[16];
        if (on != flag.last) {
            LogWall(wall, sizeof(wall));
            std::fprintf(stderr, "[race-state] %s RACE-002 %s: %s (race %p)\n", wall, flag.name,
                         on ? "on" : flag.seen ? "off" : "off (not started)",
                         static_cast<void*>(race));
            flag.last = on;
        }
        if (over != flag.reported) {
            LogWall(wall, sizeof(wall));
            std::fprintf(stderr, "[race-state] %s RACE-002 %s: %s\n", wall, flag.name,
                         over ? "FINISHED (results keep 16:9)" : "running again");
            flag.reported = over;
        }
    }
    race_finished.store(finished, std::memory_order_relaxed);
}

void ObserveContext(void* camera, float* view, void* context) {
    // BaseCamera::prepare (8a5560) uses context+8 as IRaceStatus and
    // view+bc as the viewed car index. The context is a stack structure:
    // 85d75d/85d765 writes Impl+48 to context+28. Impl+98 is the owner
    // back-pointer (85ca30). Neither address comes from a script global.
    auto* ctx = static_cast<unsigned char*>(context);
    if (!Readable(ctx, 0x30) || !Readable(view, 0xe0)) return;
    const auto member = *reinterpret_cast<const std::uintptr_t*>(ctx + 0x28);
    auto* impl = member >= 0x48 ? reinterpret_cast<unsigned char*>(member - 0x48) : nullptr;
    auto* control = Readable(impl, 0xa0) ? *reinterpret_cast<unsigned char**>(impl + 0x98) : nullptr;
    if (!Readable(control, 16) || *reinterpret_cast<std::uintptr_t*>(control) != image + 0x2877ae8 ||
        *reinterpret_cast<unsigned char**>(control + 8) != impl) return;
    if (*reinterpret_cast<int*>(reinterpret_cast<unsigned char*>(view) + 0xc4) != 0) return;
    active_control = control; active_camera = camera; active_updated = Milliseconds();
    auto* race = *reinterpret_cast<unsigned char**>(ctx + 8);
    const int index = *reinterpret_cast<int*>(reinterpret_cast<unsigned char*>(view) + 0xbc);
    auto* race_table = Pointer(race);
    if (!Readable(race_table, 0x60)) { PublishIdentity(0); return; }
    const auto get_status = *reinterpret_cast<std::uintptr_t*>(race_table + 0x58);
    const auto get_count = *reinterpret_cast<std::uintptr_t*>(race_table + 0x28);
    using Count = int(__attribute__((sysv_abi)) *)(void*);
    using Status = void*(__attribute__((sysv_abi)) *)(void*, int);
    using Code = std::uint32_t(__attribute__((sysv_abi)) *)(void*);
    if (get_status < image + 0x10000 || get_status >= image + 0x1d00000 ||
        get_count < image + 0x10000 || get_count >= image + 0x1d00000 ||
        index < 0 || index >= 128) { PublishIdentity(0); return; }
    const auto count = reinterpret_cast<Count>(get_count)(race);
    if (count <= index || count > 128) { PublishIdentity(0); return; }
    auto* car = reinterpret_cast<Status>(get_status)(race, index);
    const auto get_code = NativeMethod(car, 0xd8);
    if (!get_code) { PublishIdentity(0); return; }
    const auto id = reinterpret_cast<Code>(get_code)(car);
    ++native_samples; observed_car_id.store(id);
    PublishIdentity(id);
    TrackRaceFinished(race); // RACE-002
}
using PrepareFunction = std::uintptr_t(__attribute__((sysv_abi)) *)(void*, float*, void*, void*, float);
std::uintptr_t __attribute__((sysv_abi)) PrepareView(void* camera, float* view, void* context, void* input, float dt) {
    const auto result = reinterpret_cast<PrepareFunction>(image + 0x8a5560)(camera, view, context, input, dt);
    if (result) ObserveContext(camera, view, context);
    return result;
}
bool TerrainAvailable() {
    auto global = reinterpret_cast<void***>(image + 0x2bf5e48);
    if (!Readable(global, 8) || !Readable(*global, 8) || !Readable(**global, 0x25b8)) return false;
    auto* root = reinterpret_cast<unsigned char*>(**global);
    if (*reinterpret_cast<std::uintptr_t*>(root) != image + 0x2854348) return false;
    auto* course = *reinterpret_cast<unsigned char**>(root + 0x25b0);
    return Readable(course, 0x670) && *reinterpret_cast<std::uintptr_t*>(course + 0x660) == image + 0x2896278;
}
void ProcessViewRequest() {
    if (!request_pending.load(std::memory_order_acquire)) return;
    ViewRequest pending;
    { std::lock_guard lock(request_mutex); pending = request; request.view = -1; request_pending.store(false, std::memory_order_relaxed); }
    if (pending.view < 0 || pending.view >= 4 || !runtime_ready ||
        (pending.car && CurrentCar() != pending.car) || Milliseconds() - pending.timestamp > 2000) return;
    // Use the owner observed in this camera thread, not the general script reference.
    auto ptr = Pointer;
    auto* control = static_cast<unsigned char*>(active_control);
    if (Milliseconds() - active_updated > 250) return;
    if (!Readable(control, 16) || *reinterpret_cast<std::uintptr_t*>(control) != image + 0x2877ae8) return;
    auto* implementation = ptr(control + 8);
    auto* data = Readable(implementation, 0xe8) ? ptr(implementation + 0xe0) : nullptr;
    if (!Readable(data, 16) || reinterpret_cast<std::uintptr_t>(ptr(data)) != image + 0x28785f8) return;
    auto* data_impl = ptr(data + 8);
    auto* switcher = Readable(data_impl, 0x48) ? ptr(data_impl + 0x40) : nullptr;
    // +40 points to plain per-window state records (stride 0x88), not a polymorphic object.
    if (!Readable(switcher, 0x88)) return;
    // Scenario names and view types are defined in camera_util.ad's onboard_list.
    constexpr const char* scenarios[] = {"incar", "chase", "driver", "bonnet"};
    using NameCode = std::uint64_t(__attribute__((sysv_abi)) *)(const char*);
    using Select = void(__attribute__((sysv_abi)) *)(void*, int, std::uint64_t, bool);
    const auto code = reinterpret_cast<NameCode>(image + 0x866320)(scenarios[pending.view]);
    // Validate a matching scenario before calling the native selector; no guessed indices.
    auto* list = ptr(switcher + 0x30);
    auto* begin = Readable(list, 0x18) ? ptr(list + 8) : nullptr;
    auto* end = Readable(list, 0x18) ? ptr(list + 0x10) : nullptr;
    const auto first = reinterpret_cast<std::uintptr_t>(begin), last = reinterpret_cast<std::uintptr_t>(end);
    if (!first || last < first || last - first > 0x10000 || (last - first) % 32 || !Readable(begin, last - first)) return;
    bool found = false;
    for (auto at = first; at < last; at += 32) if (*reinterpret_cast<std::uint64_t*>(at) == code) found = true;
    if (found) reinterpret_cast<Select>(image + 0x8657b0)(switcher, 0, code, true);
}
void ResetData(Hook& hook) {
    hook.data.fill(0);
    auto* b = hook.data.data(); auto* p = reinterpret_cast<float*>(b);
    p[11] = p[13] = p[17] = p[19] = 1; p[49] = 0.45f;
    *reinterpret_cast<std::uintptr_t*>(b + 200) = image + 0x2bf5e48;
    *reinterpret_cast<std::uintptr_t*>(b + 208) = image + 0x2854348;
    *reinterpret_cast<std::uintptr_t*>(b + 216) = image + 0x2896278;
    *reinterpret_cast<std::uintptr_t*>(b + 224) = image + 0xa91990;
    *reinterpret_cast<QueryClock*>(b + 128) = reinterpret_cast<QueryClock>(&QueryPerformanceCounter);
    QueryPerformanceFrequency(reinterpret_cast<LARGE_INTEGER*>(b + 136));
    hook.minimum.store(-5, std::memory_order_relaxed);
}
// Moves a camera up by height and forward along its view: its rotation (quaternion x y z w) turns
// +z to the back. GT Sport keeps floats, GT7 doubles (FEAT-GT7-259).
template <typename T>
void Offset(T* position, const T* rotation, float height, float forward) {
    const T x = rotation[0], y = rotation[1], z = rotation[2], w = rotation[3], backward = -forward;
    position[0] += 2 * (x*z + w*y) * backward;
    position[1] += 2 * (y*z - w*x) * backward + height;
    position[2] += (1 - 2 * (x*x + y*y)) * backward;
}
void Offset(float* view, float height, float forward) { Offset(view, view + 4, height, forward); }
// The driving view on screen (CurrentView) and the angle the game gave it (NativeFov), for the menu.
void PublishView(View view) {
    current_view.store(view, std::memory_order_relaxed);
    view_updated.store(Milliseconds(), std::memory_order_release);
}
void PublishNativeFov(View view, float degrees) {
    if (std::isfinite(degrees) && degrees > 0 && degrees < 180)
        hooks[static_cast<unsigned>(view)].native_fov.store(degrees);
}
// WIDE-003: when a race camera last built its view (the race picture is then shot by a camera the
// renderer can show full width), and a probe of that view for a 16:9 aspect.
std::atomic<std::uint64_t> race_view_ms{};
// WIDE-005: the race is paused when the camera's position and orientation stay bit-identical
// (a running simulation always moves them a little, even standing still).
std::atomic<unsigned> frozen_views{};
// WIDE-005: when the car last moved (view[8..10], its velocity), to keep the HUD whole while it
// stands still (the pit stop's screen, with black bars across the whole width).
std::atomic<std::uint64_t> last_moving_ms{};
void WideProbe(float* view, unsigned camera, std::uintptr_t flags, bool shown) {
    race_view_ms.store(Milliseconds(), std::memory_order_relaxed);
    // Horizontal speed over 0.5 m/s: the jacks lifting the car during a tyre change, or a
    // twitch while it stands, don't count as moving.
    if (std::hypot(view[8], view[10]) > 0.5f) {
        last_moving_ms.store(Milliseconds(), std::memory_order_relaxed);
    }
    {
        static std::mutex mutex;
        static float last[8]{};
        static unsigned last_camera = ~0u;
        std::lock_guard lock(mutex);
        if (camera == last_camera && std::memcmp(last, view, sizeof(last)) == 0) {
            frozen_views.fetch_add(1, std::memory_order_relaxed);
        } else {
            frozen_views.store(0, std::memory_order_relaxed);
        }
        std::memcpy(last, view, sizeof(last));
        last_camera = camera;
    }
    (void)flags;
    (void)shown;
    if (!Vulkan::RytyWideScene()) return;
    const float aspect = Vulkan::RytyDisplayAspect();
    for (int i = 0; i < 56; ++i) {
        if (std::fabs(view[i] - 16.0f / 9.0f) < 1e-4f) {
            static std::atomic<std::uint64_t> logged{};
            if (!(logged.fetch_or(1ull << i) & (1ull << i)))
                std::fprintf(stderr, "[wide] camera view[%d] was 16:9; set to %.3f\n", i, double(aspect));
            view[i] = aspect;
        }
    }
}
// FEAT-SGT-207: on a screen taller than 16:9 with FEAT-SGT-203's picture, the screen's aspect
// for a taller race view; 0 otherwise. The camera aspect there is the screen's (GTS-009,
// WIDE-002/004) and GT Sport keeps each camera's vertical angle, so the view lost its sides
// (Hor-). The driving cameras' angle is opened up instead, to keep their 16:9 width and show
// more above and below (as GT7's FEAT-GT7-202 does). Only these four cameras: the replay's TV and
// track cameras keep theirs. RYGT_TALLER_VIEW=0 leaves the angles alone.
float TallerViewAspect() {
    static const float aspect = [] {
        const char* env = std::getenv("RYGT_TALLER_VIEW");
        if (!Vulkan::RytyWideScene() || !Vulkan::RytyTallScreen() || (env && env[0] == '0')) {
            return 0.0f;
        }
        const float value = Vulkan::RytyDisplayAspect();
        std::fprintf(stderr, "[camera] FEAT-SGT-207: taller race view for aspect %.3f (chase "
                             "52 -> %.1f degrees)\n",
                     double(value), double(TallerViewFov(52.0f, value)));
        return value;
    }();
    return aspect;
}
template<View camera>
std::uintptr_t __attribute__((sysv_abi)) CameraView(void* a, void* b, void* c, float* view, std::uintptr_t flags) {
    constexpr unsigned index = static_cast<unsigned>(camera);
    auto& hook = hooks[index];
    const auto car = CurrentCar();
    const auto settings = Presets().Effective(car, camera);
    const bool valid = Readable(view, 0xe0);
    std::array<float, 4> anchor{};
    std::array<unsigned char, 8> look_back{};
    if (valid) std::memcpy(anchor.data(), view, 16);
    if constexpr (camera == View::Chase) {
        if (valid && settings.orbit) {
            // Suppress only this chase invocation's native look-back, then restore its flags.
            std::memcpy(look_back.data(), reinterpret_cast<unsigned char*>(view) + 0xd8, 8);
            std::memset(reinterpret_cast<unsigned char*>(view) + 0xd8, 0, 8);
        }
    }
    const auto result = reinterpret_cast<ViewFunction>(image + hook.original)(a, b, c, view, flags);
    if constexpr (camera == View::Chase) {
        if (valid && settings.orbit) std::memcpy(reinterpret_cast<unsigned char*>(view) + 0xd8, look_back.data(), 8);
    }
    if (!valid) return result;
    WideProbe(view, index, flags, a == active_camera && Milliseconds() - active_updated <= 250);
    if (a == active_camera && Milliseconds() - active_updated <= 250) PublishView(camera);
    ++camera_frames;
    // The native onboard callback establishes that there is an active camera. Identity is
    // needed only for per-car presets, not for global edits or camera selection. Delay the
    // selector until this callback has finished and released the camera state lock.
    struct DispatchRequest { void* object; ~DispatchRequest() { if (object == active_camera) ProcessViewRequest(); } } dispatch{a};
    PublishNativeFov(camera, view[22]);
    if (settings.fov != 0) view[22] = settings.fov;
    // FEAT-SGT-207: the camera writes its angle every frame (0x86b030: 52 or 40 degrees for the
    // chase view), so it is opened up from that each time, a preset's angle included.
    if (const float tall = TallerViewAspect(); tall > 0.0f) view[22] = TallerViewFov(view[22], tall);
    if constexpr (camera == View::Cockpit) {
        Offset(view, settings.height, settings.distance);
    } else {
        std::lock_guard lock(hook.mutex);
        if constexpr (camera == View::Bumper || camera == View::Roof) {
            // Default views pass through without terrain work while the UI is closed.
            // Opening the UI still refreshes the live minimum-height slider limit.
            if (settings.height == 0 && settings.distance == 0 && !OverlayOpen()) return result;
        }
        if constexpr (camera == View::Chase) {
            // With no position/orbit override the original chase view must pass through
            // unchanged. Avoid a terrain query or correction of the native camera.
            if (!settings.orbit && settings.height == 0 && settings.distance == 0) {
                if (hook.data[100]) ResetData(hook);
                return result;
            }
        }
        const auto now = Milliseconds();
        if (hook.car != car || now - hook.last_frame > 250) { ResetData(hook); hook.car = car; }
        hook.last_frame = now;
        auto* data = hook.data.data(); auto* p = reinterpret_cast<float*>(data);
        data[0] = 0; // FOV is applied separately; keep native FOV observation independent.
        data[12] = settings.height != 0 || settings.distance != 0;
        p[4] = settings.height; p[5] = camera == View::Bumper ? 0 : settings.distance;
        if constexpr (camera == View::Chase) {
            float native[8]; std::memcpy(native, view, sizeof(native));
            data[192] = 1;
            if (!TerrainAvailable()) return result;
            Offset(view, settings.height, settings.distance);
            data[40] = data[65] = data[100] = settings.orbit;
            Stick input;
            { std::lock_guard input_lock(input_mutex); input = stick; }
            p[26] = input.x; p[27] = input.y; p[28] = OrbitDegreesPerSecond(settings.sensitivity);
            p[29] = settings.smoothing_ms; p[30] = settings.return_seconds;
            data[124] = settings.auto_return; data[125] = settings.invert_x; data[126] = settings.invert_y;
            data[127] = input.focused && now - input.updated < 200;
            QueryPerformanceCounter(reinterpret_cast<LARGE_INTEGER*>(data + 176));
            // Disabling orbit also resets previous angles, so enabling it again starts behind the car.
            if (!settings.orbit) { p[38] = p[39] = p[40] = p[41] = p[42] = 0; *reinterpret_cast<i64*>(data + 144) = 0; }
            orbit_apply(view, data, anchor.data(), native);
        } else {
            if (!TerrainAvailable()) return result;
            roof_apply(view, data);
            if (data[193] >= 2 && std::isfinite(p[8])) hook.minimum.store(p[8]);
        }
    }
    return result;
}
std::filesystem::path GamePath() {
    std::wstring file(32768, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, file.data(), static_cast<DWORD>(file.size()));
    if (!length || length >= file.size()) throw std::runtime_error("Cannot locate the game executable.");
    file.resize(length); return std::filesystem::path(file);
}
struct Patch { std::uintptr_t slot, original; void* replacement; };
// Validates a game's camera hooks (Validation::Layout), then replaces every slot or none: a slot that
// cannot be replaced puts the ones before it back (FEAT-GT7-259: GT Sport's hooks and GT7's).
bool InstallPatches(const Validation::Layout& layout, std::span<const Patch> patches,
                    Validation::Inspect inspect, const Validation::Report& report) {
    std::vector<Validation::HookSite> sites;
    for (const auto& patch : patches) sites.push_back({patch.slot, patch.original});
    const auto count = std::to_string(patches.size());
    const auto validation = Validation::Validate(layout, image, sites, inspect, report);
    if (!validation.empty()) {
        status = validation;
        if (report) report("VALIDATION FAILED: " + validation + " No camera hooks were installed.");
        return false;
    }
    if (report) report("VALIDATION SUCCESS: all " + count + "/" + count + " hook slots passed; installing hooks.");
    unsigned installed = 0;
    std::string failure;
    for (const auto& hook : patches) {
        auto* slot = reinterpret_cast<void**>(image + hook.slot); DWORD protection{};
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &protection)) {
            failure = Validation::At("Cannot make camera hook writable", hook.slot) +
                " (Windows error " + std::to_string(GetLastError()) + ")."; break;
        }
        const auto expected = reinterpret_cast<void*>(image + hook.original);
        const auto observed = InterlockedCompareExchangePointer(slot, hook.replacement, expected);
        DWORD ignored{};
        const bool restored = VirtualProtect(slot, sizeof(void*), protection, &ignored) != 0;
        const DWORD restore_error = restored ? 0 : GetLastError();
        if (observed != expected) {
            failure = Validation::At("Camera hook changed during installation", hook.slot); break;
        }
        ++installed;
        if (!restored) {
            failure = Validation::At("Cannot restore camera hook protection", hook.slot) +
                " (Windows error " + std::to_string(restore_error) + ")."; break;
        }
        if (report) report(Validation::At(("HOOK INSTALLED " + std::to_string(installed) + "/" + count).c_str(), hook.slot));
    }
    if (failure.empty()) {
        if (report) report("INSTALLATION SUCCESS: all " + count + "/" + count + " camera hooks installed.");
        return true;
    }
    unsigned incomplete = 0;
    while (installed) {
        const auto& hook = patches[--installed];
        auto* slot = reinterpret_cast<void**>(image + hook.slot); DWORD protection{};
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &protection)) { ++incomplete; continue; }
        const auto original = reinterpret_cast<void*>(image + hook.original);
        const auto observed = InterlockedCompareExchangePointer(slot, original, hook.replacement);
        DWORD ignored{};
        if (!VirtualProtect(slot, sizeof(void*), protection, &ignored) ||
            (observed != hook.replacement && observed != original)) ++incomplete;
    }
    status = failure + (incomplete ? " Rollback incomplete for " + std::to_string(incomplete) + " slot(s)." : " Installed camera hooks rolled back.");
    if (report) report("INSTALLATION FAILED: " + status);
    return false;
}
bool InstallCameraHooks(Validation::Inspect inspect = Validation::InspectImage, const Validation::Report& report = {}) {
    constexpr ViewFunction functions[] = {&CameraView<View::Cockpit>, &CameraView<View::Chase>, &CameraView<View::Bumper>, &CameraView<View::Roof>};
    std::array<Patch, 8> patches{};
    for (unsigned i = 0; i < hooks.size(); ++i) {
        patches[i] = {hooks[i].slot, hooks[i].original, reinterpret_cast<void*>(functions[i])};
        patches[i + 4] = {hooks[i].slot - 0x50, 0x8a5560, reinterpret_cast<void*>(&PrepareView)};
    }
    for (auto& hook : hooks) ResetData(hook);
    return InstallPatches(Validation::GtSport, patches, inspect, report);
}
#include "ryty_gpu/ryty_camera_gt7.inc"
}
// FIX-GT7-273: reject stale driving camera samples older than 100 ms.
SceneCamera ReadDrivingView() {
    std::lock_guard lock(Gt7::view_mutex);
    const auto now = Milliseconds();
    if (Gt7::sample_time == 0 || now < Gt7::sample_time || now - Gt7::sample_time > 100)
        return {};
    return Gt7::latest;
}
Store& Presets() {
    static Store store(GamePath().parent_path() / L"user" / L"camera_presets.json",
                       RaceFovMode() ? Game::Gt7 : Game::Gts);
    return store;
}
bool CameraHooksReady() { return runtime_ready.load(); }
void RequestView(View view) {
    std::lock_guard lock(request_mutex); request = {static_cast<int>(view), CurrentCar(), Milliseconds()};
    request_pending.store(true, std::memory_order_release);
}
std::uint32_t CurrentCar() { return Milliseconds() - car_updated.load() <= 1500 ? current_car.load() : 0; }
View CurrentView() {
    return Milliseconds() - view_updated.load(std::memory_order_acquire) <= 1500
        ? current_view.load(std::memory_order_relaxed) : View::Count;
}
std::string CarName(std::uint32_t id) {
    for (const auto& entry : CarCatalog) if (entry.id == id) return std::string(entry.name) + " (ID " + std::to_string(id) + ")";
    return "Unknown vehicle";
}
void PublishStick(float x, float y, bool focused) {
    std::lock_guard lock(input_mutex); stick = {x, y, focused, Milliseconds()};
}
bool RaceViewActive() { return Milliseconds() - race_view_ms.load(std::memory_order_relaxed) < 250; } // WIDE-003
bool RaceFinished() { return RaceViewActive() && race_finished.load(std::memory_order_relaxed); } // RACE-002
// WIDE-051: a replay is running, whatever its camera (TV cameras included): known from its last
// driving camera, until the race session ends (EndReplay) or 5 minutes without one.
bool ReplayOn() {
    return replay_view.load(std::memory_order_relaxed) &&
           Milliseconds() - race_view_ms.load(std::memory_order_relaxed) < 300000;
}
void EndReplay() {
    if (replay_view.exchange(false, std::memory_order_relaxed)) {
        char wall[16];
        LogWall(wall, sizeof(wall));
        std::fprintf(stderr, "[race-state] %s WIDE-051 replay over (menu)\n", wall);
    }
    replay_recheck.store(true, std::memory_order_relaxed);
}
bool RaceViewFrozen() { return frozen_views.load(std::memory_order_relaxed) >= 10; } // WIDE-005
bool RaceCarStopped() { // WIDE-005: standing still for more than a second
    return Milliseconds() - last_moving_ms.load(std::memory_order_relaxed) > 1000;
}
// WIDE-005: one of the driving cameras is the one on screen (not a pit stop or other scene camera).
bool RaceCameraShown() {
    return Milliseconds() - view_updated.load(std::memory_order_acquire) <= 250;
}
float NativeFov(View view) { return hooks[static_cast<unsigned>(view)].native_fov.load(); }
// FEAT-SGT-316
bool RaceFovMode() { return Common::IsGt7(); }
namespace {
std::atomic<RaceFovStatus> race_fov_status{RaceFovStatus::Waiting};
// FIX-GT7-900: the race view's field of view by the renderer, for a libScePad from before 1.73: it knows 1.71's place only and
// answers Unavailable. The same patch as its InstallRaceViewScale (WideCamera.cpp, FIX-GT7-314) without the taller view. Not with a
// headset asked for: its picture comes from the headset's own angles.
bool OwnRaceFov(float percent) {
    static const auto slot = []() -> volatile LONG* {
        const char* const env = std::getenv("RYGT_GT7_FOV");
        if ((env && env[0] == '0') || !Common::IsGt7() || Vulkan::RytyVr::Requested()) return nullptr;
        static constexpr std::array<u8, 16> stores{0xc5, 0xfa, 0x11, 0x85, 0x30, 0xf0, 0xff, 0xff,  // vmovss [rbp-0xfd0], xmm0
                                                   0xc5, 0xfa, 0x11, 0x95, 0x34, 0xf0, 0xff, 0xff}; // vmovss [rbp-0xfcc], xmm2
        u8* const code = reinterpret_cast<u8*>(GetModuleHandleW(nullptr)) + 0x10000 + 0x1cfb592; // GT7 1.73
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(code, &info, sizeof(info)) || info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
            static_cast<u8*>(info.BaseAddress) + info.RegionSize < code + stores.size() || std::memcmp(code, stores.data(), stores.size()) != 0) {
            return nullptr;
        }
        u8* const stub = static_cast<u8*>(VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!stub) return nullptr;
        std::memcpy(stub, stores.data(), stores.size());
        static constexpr std::array<u8, 22> scale{0xc5, 0xea, 0x59, 0x15, 0xe8, 0x0f, 0x00, 0x00,  // 10 vmulss xmm2, xmm2, [0x1000]
                                                  0xc5, 0xfa, 0x11, 0x95, 0x34, 0xf0, 0xff, 0xff,  // 18 vmovss [rbp-0xfcc], xmm2
                                                  0xff, 0x25, 0x00, 0x00, 0x00, 0x00};             // 20 jmp [rip]: back after the stores
        std::memcpy(stub + 0x10, scale.data(), scale.size());
        const u64 back = reinterpret_cast<u64>(code + stores.size());
        std::memcpy(stub + 0x26, &back, sizeof(back));
        const float one = 1.0f;
        std::memcpy(stub + 0x1000, &one, sizeof(one));
        DWORD old = 0;
        if (!VirtualProtect(stub, 0x1000, PAGE_EXECUTE_READ, &old)) return nullptr;
        FlushInstructionCache(GetCurrentProcess(), stub, 0x1000);
        std::array<u8, 16> jump{0xff, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x90, 0x90};
        const u64 target = reinterpret_cast<u64>(stub);
        std::memcpy(jump.data() + 6, &target, sizeof(target));
        if (!VirtualProtect(code, jump.size(), PAGE_EXECUTE_READWRITE, &old)) return nullptr;
        std::memcpy(code, jump.data(), jump.size());
        VirtualProtect(code, jump.size(), old, &old);
        FlushInstructionCache(GetCurrentProcess(), code, jump.size());
        std::fprintf(stderr, "[patch] FIX-GT7-900 applied (GT7 1.73): the race view's field of view by the renderer\n");
        return reinterpret_cast<volatile LONG*>(stub + 0x1000);
    }();
    if (!slot) return false;
    const float factor = 100.0f / std::clamp(percent, 50.0f, 150.0f);
    LONG bits = 0;
    std::memcpy(&bits, &factor, sizeof(bits));
    InterlockedExchange(slot, bits);
    return true;
}
// libScePad's PadSetRaceViewFov (FEAT-GT7-258), found by its export name as the input bridge finds
// the pad exports: it keeps the value until the game has set up its pad.
RaceFovStatus HandRaceFov(float percent) {
    using SetFov = int (*)(float);
    static std::atomic<SetFov> set{};
    auto function = set.load(std::memory_order_relaxed);
    if (!function) {
        const HMODULE pad = GetModuleHandleA("libScePad.prx");
        if (!pad) return RaceFovStatus::Waiting;
        function = reinterpret_cast<SetFov>(GetProcAddress(pad, "epstNbquECA"));
        if (!function) return RaceFovStatus::NoRuntime;
        set.store(function, std::memory_order_relaxed);
    }
    const int answer = function(percent);
    if (answer == 0) return RaceFovStatus::Waiting;
    return answer == 1 || OwnRaceFov(percent) ? RaceFovStatus::Active : RaceFovStatus::Unavailable;
}
void PushRaceFov() { race_fov_status.store(HandRaceFov(Presets().ReadRaceFov())); }
}
RaceFovStatus SyncRaceFov() {
    if (race_fov_status.load(std::memory_order_relaxed) == RaceFovStatus::Waiting) PushRaceFov();
    return race_fov_status.load(std::memory_order_relaxed);
}
void SetRaceFov(float percent) { Presets().SetRaceFov(percent); PushRaceFov(); }
float MinimumHeight(View view) { return hooks[static_cast<unsigned>(view)].minimum.load(); }
std::string RuntimeStatus() { std::lock_guard lock(runtime_mutex); return status; }
std::string RuntimeDiagnostics() {
    return "Camera callbacks: " + std::to_string(camera_frames.load()) +
        " | Native vehicle samples: " + std::to_string(native_samples.load()) +
        " | Raw ID: " + std::to_string(observed_car_id.load());
}
void InitializeRuntime() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::lock_guard lock(runtime_mutex);
        std::ofstream log;
        try {
            const auto directory = GamePath().parent_path() / L"logs" / std::string(Common::CurrentGameSerial()); // logs\<serial>
            std::error_code error;
            std::filesystem::create_directories(directory, error);
            log.open(directory / L"camera-validation.log", std::ios::app);
        } catch (const std::exception&) {}
        const Validation::Report report = [&log](const std::string& message) {
            if (!log.is_open()) return;
            SYSTEMTIME now{}; GetLocalTime(&now);
            char timestamp[64]{};
            std::snprintf(timestamp, sizeof(timestamp), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                unsigned(now.wYear), unsigned(now.wMonth), unsigned(now.wDay), unsigned(now.wHour),
                unsigned(now.wMinute), unsigned(now.wSecond), unsigned(now.wMilliseconds));
            log << '[' << timestamp << "] " << message << '\n';
            log.flush();
        };
        report("SESSION START: Camera executable validation; process " + std::to_string(GetCurrentProcessId()));
        try {
            std::string error;
            const bool loaded = Presets().Load(error);
            image = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
            // FEAT-SGT-316: GT7's race view takes its saved field of view, whatever becomes of
            // its camera hooks.
            const bool gt7 = RaceFovMode();
            if (gt7) PushRaceFov();
            // GT Sport 1.69's eight hooks, or GT7's driving cameras (FEAT-GT7-259).
            if (!(gt7 ? Gt7::InstallHooks(Validation::InspectImage, report)
                      : InstallCameraHooks(Validation::InspectImage, report))) return;
            status = loaded ? "Camera controls ready." : "Camera controls ready. Presets could not be loaded: " + error;
            runtime_ready.store(true);
            report("RUNTIME READY: " + status);
            if (!log) status += " Validation log could not be written to logs/camera-validation.log.";
        } catch (const std::exception& e) { status = e.what(); report("INITIALIZATION FAILED: " + status); }
    });
}
} // namespace Ryty::Camera
