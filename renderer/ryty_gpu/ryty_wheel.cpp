// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-450: force feedback for direct drive wheels.
//
// libScePad plays the game's force through SDL2 and DirectInput as it comes: about 70 values a second, changes under 0.3 % of
// full force left out, with damping from single steering readings on top. On a strong base each of those steps is a click and the
// damping is grain. The game's force stays as it is; only its way to the wheel changes: the game's reports are read on their way
// to libScePad, ForceShaper makes a smooth force of them, and a thread here sets it 500 times a second on the very effect SDL2
// created (SDL2 holds the wheel for itself alone, so a second device object would get no force). SDL2's own updates of that one
// effect are left out meanwhile; springs, dampers and everything else still go through it.
//
// FIX-GT7-790: another program that opens the wheel for its forces (SDL2 always does; the launcher's wheel page did at each controller
// that came or went) takes it from the game and stops its effects. SDL2 gets the wheel back at its next force, and every set succeeds
// again, but the effect may no longer play: the wheel turned freely until the end of the race. Guard looks 20 times a second and starts it
// again; the force comes back over 0.3 s. tools/wheel/wheel_share.cpp shows it on the wheel itself, with forces of 0.
//
// RYGT_WHEEL_SMOOTH=0: off, libScePad's own handling.
// DIAG-GT7-450: RYGT_WHEEL_TRACE=<file>: every report, wheel read and force played, with its time (Record).
// DIAG-GT7-450: RYGT_WHEEL_FAKE=<file>: a driver for tests (Fake). FIX-GT7-895: RYGT_TEST_BRAKE_STEP=1: its brake jumps.
// DIAG-GT7-450: RYGT_WHEEL_DRY=1: no force can reach a wheel: every effect made in this process is a stand-in that only records.
// Once that is proven to hold, the wheel's name is given to SDL2, so the whole path can be tested with nobody at the wheel.

#define INITGUID
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <dinput.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_wheel.h"
#include "ryty_gpu/ryty_wheel_force.h"

namespace RytyWheel {
namespace {

using OutputReport = int PS4_SYSV_ABI (*)(u64, u64, u64, u64);
using ReadState = int PS4_SYSV_ABI (*)(int, u8*);
using ReadStates = int PS4_SYSV_ABI (*)(int, u8*, int);
OutputReport g_output{};
ReadState g_read{}, g_pad_read{};
ReadStates g_reads{}, g_pad_reads{};

constexpr int WheelHandle = 0x10;   // libScePad's PAD_WHEEL_HANDLE
constexpr size_t UniqueData = 0x6c; // PadData::device_unique_data: steering, gas, brake, 16 bits each

bool Set(const char* name) {
    const char* const value = std::getenv(name);
    return value && *value && *value != '0';
}

s64 Now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
double Seconds() {
    static const double rate = [] {
        LARGE_INTEGER r;
        QueryPerformanceFrequency(&r);
        return double(r.QuadPart);
    }();
    return double(Now()) / rate;
}

struct Record { // 32 bytes
    s64 time;
    u32 kind; ///< 0: the clock's rate, 1: force report, 3: wheel read, 7: force played (s32 of 10000, 1 if from here), 8: effect made
    u32 thread;
    u8 bytes[16];
};
std::mutex g_trace_mutex;
std::FILE* g_trace{};

void Trace(u32 kind, const void* bytes, size_t size) {
    if (!g_trace) return;
    Record r{Now(), kind, GetCurrentThreadId(), {}};
    std::memcpy(r.bytes, bytes, std::min<size_t>(size, 16));
    std::scoped_lock lock{g_trace_mutex};
    std::fwrite(&r, sizeof(r), 1, g_trace);
}

// ---- what the game sends and reads

std::mutex g_shaper_mutex;
ForceShaper g_shaper{ForceSettings{}};
std::atomic<bool> g_smooth{};   ///< this file plays the constant force
std::atomic<bool> g_reports{};  ///< the game has sent one
struct Slot {
    int level{};
    bool playing{};
};
std::array<Slot, 16> g_slots;
float g_range = 900.0f;         ///< lock to lock, as the game set it

/// The commands of a Fanatec wheel, as in libScePad's FanatecReport and DecodeFanatec; only the constant force matters here.
void Report(const u8* r, u64 length) {
    if (length < 8) return;
    const u8 first = r[1];
    if (first == 0xf8 && r[2] == 0x81) {
        const int range = r[3] | r[4] << 8;
        if (range >= 90 && range <= 2700) g_range = float(range);
        return;
    }
    if ((first & 0x0f) != 1 && (first & 0x0f) != 3) return;
    Slot& slot = g_slots[first >> 4];
    const bool was = slot.playing;
    slot.playing = !(first & 2) && r[2] == 0x08;
    slot.level = slot.playing ? (r[7] == 1 ? (r[3] | r[4] << 8) - 0x8000 : (int(r[3]) - 0x80) * 256) : 0;
    if (!was && !slot.playing) return;
    int sum = 0;
    bool playing = false;
    for (const Slot& s : g_slots) sum += s.level, playing |= s.playing;
    g_shaper.Force(Seconds(), float(std::clamp(sum, -32767, 32767)) / 32767.0f, playing);
    g_reports = true;
}

int PS4_SYSV_ABI OutputHook(u64 handle, u64 id, u64 report, u64 length) {
    if (int(handle) == WheelHandle && id == 0x30 && report > 0x10000 && length >= 2 && length <= 64) {
        const auto* const bytes = reinterpret_cast<const u8*>(report);
        Trace(1, bytes, length);
        std::scoped_lock lock{g_shaper_mutex};
        Report(bytes, length);
    }
    return g_output(handle, id, report, length);
}

/// The file holds "<gas 0-1> <brake 0-1> <degrees> <seconds a swing takes> <degrees to hold>" and is read again twice a second;
/// the wheel goes to a new swing over a second. An empty file: nobody drives.
/// FIX-GT7-895 (RYGT_TEST_BRAKE_STEP=1): the brake jumps to its new value at once, so that a recording shows how fast the game lets
/// it go; smoothed over 0.3 s like the others it is always slower than that.
void Fake(u8* data) {
    static const char* const path = std::getenv("RYGT_WHEEL_FAKE");
    if (!path || !*path) return;
    static std::mutex mutex;
    static double read, last, phase;
    static float want[5]{}, have[5]{0.0f, 0.0f, 0.0f, 4.0f, 0.0f};
    static bool there = false;
    std::scoped_lock lock{mutex};
    const double now = Seconds();
    if (now - read > 0.5) {
        read = now, there = false;
        if (std::FILE* const file = std::fopen(path, "r")) {
            float next[5];
            if (std::fscanf(file, "%f %f %f %f %f", next, next + 1, next + 2, next + 3, next + 4) == 5) std::memcpy(want, next, sizeof(want)), there = true;
            std::fclose(file);
        }
    }
    const float dt = float(std::clamp(now - last, 0.0, 0.1));
    last = now;
    if (!there) return;
    for (int i = 0; i < 5; ++i) have[i] += (want[i] - have[i]) * (1.0f - std::exp(-dt / 0.3f));
    static const bool brake_jumps = Set("RYGT_TEST_BRAKE_STEP");
    if (brake_jumps) have[1] = want[1];
    phase += dt / std::max(have[3], 0.1f);
    const float degrees = have[4] + have[2] * float(std::sin(phase * 6.283185307));
    const auto pedal = [](float v) { return u16(0xffff - u32(3276.0f + std::clamp(v, 0.0f, 1.0f) * 62259.0f)); };
    const u16 steering = u16(std::clamp(32768.0f + degrees / 450.0f * 32768.0f, 0.0f, 65535.0f)), gas = pedal(have[0]), brake = pedal(have[1]);
    std::memcpy(data, &steering, 2);
    std::memcpy(data + 2, &gas, 2);
    std::memcpy(data + 4, &brake, 2);
}

void Read(u8* data) {
    Fake(data);
    Trace(3, data, 12);
    u16 steering;
    std::memcpy(&steering, data, 2);
    std::scoped_lock lock{g_shaper_mutex};
    g_shaper.Steering(Seconds(), (float(steering) - 32768.0f) / 65536.0f * g_range);
}

/// FEAT-GT7-789: Options held for 0.7 s, on a controller or a wheel, makes where the head is the middle of the headset's view.
/// The game opens its pause menu as soon as the button goes down, so it gets a short press only once that is over, and a long one
/// not at all. Without a headset nothing changes.
void HoldOptions(int handle, u8* data) {
    constexpr u32 Options = 0x8; // PadData::buttons, the first word
    constexpr double Hold = 0.7, Tap = 0.1;
    struct Button {
        bool down = false, done = false;
        double since = 0.0, tap_until = 0.0;
    };
    static std::mutex mutex;
    static std::array<Button, 64> buttons;
    std::scoped_lock lock{mutex};
    Button& b = buttons[u32(handle) % buttons.size()];
    if (!Vulkan::RytyVr::HeadsetRuns()) {
        b = {};
        return;
    }
    u32 pressed;
    std::memcpy(&pressed, data, sizeof(pressed));
    const bool down = (pressed & Options) != 0;
    const double now = Seconds();
    if (down && !b.down) b.since = now, b.done = false;
    if (down && !b.done && now - b.since >= Hold) {
        b.done = true;
        Vulkan::RytyVr::AskRecentre();
        std::fprintf(stderr, "[wheel] Options held: the headset's view gets a new middle\n");
    }
    if (!down && b.down && !b.done) b.tap_until = now + Tap;
    b.down = down;
    pressed = now < b.tap_until ? pressed | Options : pressed & ~Options;
    std::memcpy(data, &pressed, sizeof(pressed));
}

int PS4_SYSV_ABI ReadHook(int handle, u8* data) {
    const int result = g_read(handle, data);
    if (handle == WheelHandle && result == 0 && data) Read(data + UniqueData);
    if (result == 0 && data) HoldOptions(handle, data);
    return result;
}
int PS4_SYSV_ABI ReadsHook(int handle, u8* data, int count) {
    const int result = g_reads(handle, data, count);
    if (handle == WheelHandle && result > 0 && data) Read(data + UniqueData);
    if (result > 0 && data) HoldOptions(handle, data);
    return result;
}
int PS4_SYSV_ABI PadReadHook(int handle, u8* data) {
    const int result = g_pad_read(handle, data);
    if (handle == WheelHandle && result == 0 && data) Read(data + UniqueData);
    if (result == 0 && data) HoldOptions(handle, data);
    return result;
}
int PS4_SYSV_ABI PadReadsHook(int handle, u8* data, int count) {
    const int result = g_pad_reads(handle, data, count);
    if (handle == WheelHandle && result > 0 && data) Read(data + UniqueData);
    if (result > 0 && data) HoldOptions(handle, data);
    return result;
}

/// Puts `to` wherever the game's own data holds `from` (its import table, filled by the loader).
u32 Swap(u8* exe_base, const void* from, const void* to) {
    if (!from) return 0;
    u32 count = 0;
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exe_base);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(exe_base + dos->e_lfanew);
    u8* const end = exe_base + nt->OptionalHeader.SizeOfImage;
    MEMORY_BASIC_INFORMATION info;
    for (u8* at = exe_base; at < end && VirtualQuery(at, &info, sizeof(info)); at = static_cast<u8*>(info.BaseAddress) + info.RegionSize) {
        if (info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) continue;
        u64* const words = static_cast<u64*>(info.BaseAddress);
        for (size_t i = 0; i < info.RegionSize / 8; ++i) {
            if (words[i] != reinterpret_cast<u64>(from)) continue;
            DWORD old = 0;
            if (!VirtualProtect(words + i, 8, PAGE_READWRITE, &old)) continue;
            words[i] = reinterpret_cast<u64>(to);
            VirtualProtect(words + i, 8, old, &old);
            ++count;
        }
    }
    return count;
}

// ---- the wheel's own effect

enum DeviceSlot { SetPropertySlot = 6, CreateEffectSlot = 18, SendCommandSlot = 22 };
enum EffectSlot { AddRefSlot = 1, ReleaseSlot = 2, SetParametersSlot = 6, StartSlot = 7, StopSlot = 8, StatusSlot = 9, UnloadSlot = 11 };
using CreateEffectFn = HRESULT(STDMETHODCALLTYPE*)(void*, REFGUID, const DIEFFECT*, IDirectInputEffect**, IUnknown*);
using SetPropertyFn = HRESULT(STDMETHODCALLTYPE*)(void*, const GUID&, const DIPROPHEADER*);
using SendCommandFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD);
using SetParametersFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputEffect*, const DIEFFECT*, DWORD);
using StartFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputEffect*, DWORD, DWORD);
using PlainFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputEffect*);
using CountFn = ULONG(STDMETHODCALLTYPE*)(IDirectInputEffect*);
using StatusFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputEffect*, DWORD*);

bool g_dry{};
struct DeviceTable {
    void** table{};
    CreateEffectFn create{};
    SetPropertyFn property{};
    SendCommandFn command{};
};
std::array<DeviceTable, 2> g_devices; ///< the two interfaces, A and W
void** g_effect_table{};
SetParametersFn g_set{};
StartFn g_start{};
PlainFn g_stop{}, g_unload{};
CountFn g_add{}, g_release{};
StatusFn g_status{};

std::mutex g_effect_mutex;                 ///< never held during a call into DirectInput
IDirectInputEffect* g_constant{};          ///< SDL2's constant force
std::atomic<bool> g_running{};             ///< it has been started
std::atomic<bool> g_busy{};                ///< our thread is setting it
std::atomic<bool> g_lost{};                ///< another program has the wheel (FIX-GT7-790)
std::atomic<double> g_refused{-10.0};      ///< when the wheel last refused a force from here: SDL2 then has it, and gets the wheel back

bool Patch(void** slot, void* to) {
    DWORD old = 0;
    if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) return false;
    *slot = to;
    VirtualProtect(slot, 8, old, &old);
    return true;
}

s32 Magnitude(const DIEFFECT* effect) {
    return effect && effect->cbTypeSpecificParams >= sizeof(DICONSTANTFORCE) && effect->lpvTypeSpecificParams
               ? static_cast<const DICONSTANTFORCE*>(effect->lpvTypeSpecificParams)->lMagnitude
               : 0;
}
void TracePlayed(s32 magnitude, s32 own) {
    const s32 values[2]{magnitude, own};
    Trace(7, values, sizeof(values));
}

bool Takes(IDirectInputEffect* effect) {
    if (!g_smooth || !g_reports || Seconds() - g_refused < 1.0) return false;
    std::scoped_lock lock{g_effect_mutex};
    return effect == g_constant;
}
void Forget(IDirectInputEffect* effect) {
    {
        std::scoped_lock lock{g_effect_mutex};
        if (effect != g_constant) return;
        g_constant = nullptr;
        g_running = false;
    }
    for (int i = 0; i < 50 && g_busy; ++i) Sleep(1); // a set under way ends first; never waits for long
}

/// Starts the force again on a wheel that is back.
void Revive(IDirectInputEffect* effect) {
    {
        std::scoped_lock lock{g_shaper_mutex};
        g_shaper.FadeIn();
    }
    if (FAILED(g_start(effect, 1, 0))) {
        g_lost = true, g_refused = Seconds(); // SDL2 has the force now, and takes the wheel back with the next one
        return;
    }
    g_lost = false;
    g_refused = -10.0;
    static std::atomic<u32> told{};
    if (const u32 n = ++told; n <= 20 || n % 100 == 0) {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        std::fprintf(stderr, "[wheel] FIX-GT7-790 %02u:%02u:%02u.%03u another program had taken the wheel: the force is started again (%u)\n", unsigned(now.wHour),
                     unsigned(now.wMinute), unsigned(now.wSecond), unsigned(now.wMilliseconds), n);
    }
}

HRESULT STDMETHODCALLTYPE SetHook(IDirectInputEffect* effect, const DIEFFECT* values, DWORD flags) {
    if (Takes(effect)) return DI_OK;
    bool constant;
    {
        std::scoped_lock lock{g_effect_mutex};
        constant = effect == g_constant;
    }
    if (constant) TracePlayed(Magnitude(values), 0);
    if (!constant || !g_lost) return g_set(effect, values, flags);
    // SDL2 takes the wheel back. The force starts from 0; the thread here brings it back up.
    DIEFFECT none = *values;
    DICONSTANTFORCE zero{0};
    const bool fade = g_smooth && g_reports && values->cbTypeSpecificParams == sizeof(zero) && values->lpvTypeSpecificParams;
    if (fade) none.lpvTypeSpecificParams = &zero;
    const HRESULT result = g_set(effect, fade ? &none : values, flags);
    if (SUCCEEDED(result)) Revive(effect);
    return result;
}
HRESULT STDMETHODCALLTYPE StartHook(IDirectInputEffect* effect, DWORD iterations, DWORD flags) {
    const HRESULT result = g_start(effect, iterations, flags);
    std::scoped_lock lock{g_effect_mutex};
    if (effect == g_constant && SUCCEEDED(result)) g_running = true;
    return result;
}
HRESULT STDMETHODCALLTYPE StopHook(IDirectInputEffect* effect) {
    bool constant;
    {
        std::scoped_lock lock{g_effect_mutex};
        constant = effect == g_constant;
        if (constant) g_running = false;
    }
    if (constant) for (int i = 0; i < 50 && g_busy; ++i) Sleep(1);
    return g_stop(effect);
}
HRESULT STDMETHODCALLTYPE UnloadHook(IDirectInputEffect* effect) {
    Forget(effect);
    return g_unload(effect);
}
ULONG STDMETHODCALLTYPE ReleaseHook(IDirectInputEffect* effect) {
    Forget(effect);
    return g_release(effect);
}

/// Dry: an effect that does nothing.
class StandIn final : public IDirectInputEffect {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { return *out = nullptr, E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++count; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --count;
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE Initialize(HINSTANCE, DWORD, REFGUID) override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE GetEffectGuid(LPGUID) override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE GetParameters(LPDIEFFECT, DWORD) override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE SetParameters(LPCDIEFFECT, DWORD) override { return Answer(); }
    HRESULT STDMETHODCALLTYPE Start(DWORD, DWORD) override { return taken ? Answer() : (playing = true, DI_OK); }
    HRESULT STDMETHODCALLTYPE Stop() override { return playing = false, DI_OK; }
    HRESULT STDMETHODCALLTYPE GetEffectStatus(LPDWORD status) override { return *status = playing ? DIEGES_PLAYING : 0, Answer(); }
    HRESULT STDMETHODCALLTYPE Download() override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE Unload() override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE Escape(LPDIEFFESCAPE) override { return DI_OK; }

    static inline std::atomic<bool> taken{}; ///< wheel_test: another program has the wheel
    std::atomic<bool> playing{};

private:
    HRESULT Answer() { return taken ? (playing = false, DIERR_NOTEXCLUSIVEACQUIRED) : DI_OK; }
    std::atomic<ULONG> count{1};
};

template <int A>
HRESULT STDMETHODCALLTYPE CreateHook(void* device, REFGUID guid, const DIEFFECT* values, IDirectInputEffect** out, IUnknown* outer) {
    HRESULT result = DI_OK;
    if (g_dry) {
        if (!out) return E_POINTER;
        *out = new StandIn;
    } else {
        result = g_devices[A].create(device, guid, values, out, outer);
    }
    const u32 made[2]{guid.Data1, u32(result)};
    Trace(8, made, sizeof(made));
    if (FAILED(result) || !out || !*out || !IsEqualGUID(guid, GUID_ConstantForce)) return result;
    void** const table = *reinterpret_cast<void***>(*out);
    if (!g_effect_table) {
        g_set = reinterpret_cast<SetParametersFn>(table[SetParametersSlot]);
        g_start = reinterpret_cast<StartFn>(table[StartSlot]);
        g_stop = reinterpret_cast<PlainFn>(table[StopSlot]);
        g_unload = reinterpret_cast<PlainFn>(table[UnloadSlot]);
        g_add = reinterpret_cast<CountFn>(table[AddRefSlot]);
        g_release = reinterpret_cast<CountFn>(table[ReleaseSlot]);
        g_status = reinterpret_cast<StatusFn>(table[StatusSlot]);
        if (Patch(table + SetParametersSlot, reinterpret_cast<void*>(&SetHook)) && Patch(table + StartSlot, reinterpret_cast<void*>(&StartHook)) &&
            Patch(table + StopSlot, reinterpret_cast<void*>(&StopHook)) && Patch(table + UnloadSlot, reinterpret_cast<void*>(&UnloadHook)) &&
            Patch(table + ReleaseSlot, reinterpret_cast<void*>(&ReleaseHook))) {
            g_effect_table = table;
            std::fprintf(stderr, "[wheel] FEAT-GT7-450: the constant force is %s\n", g_smooth ? "smoothed here" : "left as it is");
        }
    }
    if (g_effect_table == table) {
        std::scoped_lock lock{g_effect_mutex};
        g_constant = *out;
        g_running = false;
    }
    TracePlayed(Magnitude(values), 0);
    return result;
}
template <int A>
HRESULT STDMETHODCALLTYPE PropertyHook(void* device, const GUID& property, const DIPROPHEADER* value) { // dry only
    const auto number = reinterpret_cast<uintptr_t>(&property);
    if (number == reinterpret_cast<uintptr_t>(&DIPROP_AUTOCENTER) || number == reinterpret_cast<uintptr_t>(&DIPROP_FFGAIN)) return DI_OK;
    return g_devices[A].property(device, property, value);
}
template <int A>
HRESULT STDMETHODCALLTYPE CommandHook(void*, DWORD) { // dry only
    return DI_OK;
}

template <int A, typename Interface>
bool HookDevices(HMODULE dinput, REFIID iid) {
    using Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
    const auto create = reinterpret_cast<Create>(GetProcAddress(dinput, "DirectInput8Create"));
    Interface* input = nullptr;
    if (!create || FAILED(create(GetModuleHandleA(nullptr), DIRECTINPUT_VERSION, iid, reinterpret_cast<void**>(&input), nullptr))) return false;
    std::remove_pointer_t<decltype([](Interface* i) {
        if constexpr (A == 0) return static_cast<IDirectInputDevice8A*>(nullptr);
        else return static_cast<IDirectInputDevice8W*>(nullptr);
    }(nullptr))>* device = nullptr;
    bool good = false;
    if (SUCCEEDED(input->CreateDevice(GUID_SysKeyboard, &device, nullptr))) { // every device shares the table; the keyboard is always there
        DeviceTable& t = g_devices[A];
        t.table = *reinterpret_cast<void***>(device);
        t.create = reinterpret_cast<CreateEffectFn>(t.table[CreateEffectSlot]);
        t.property = reinterpret_cast<SetPropertyFn>(t.table[SetPropertySlot]);
        t.command = reinterpret_cast<SendCommandFn>(t.table[SendCommandSlot]);
        good = Patch(t.table + CreateEffectSlot, reinterpret_cast<void*>(&CreateHook<A>));
        if (g_dry) {
            good = good && Patch(t.table + SetPropertySlot, reinterpret_cast<void*>(&PropertyHook<A>)) &&
                   Patch(t.table + SendCommandSlot, reinterpret_cast<void*>(&CommandHook<A>));
            // Proof on every joystick there is, none of them acquired: its table is the one that was changed.
            struct Check {
                Interface* input;
                void** table;
                bool good;
            } check{input, t.table, good};
            input->EnumDevices(DI8DEVCLASS_GAMECTRL,
                               [](auto instance, void* p) -> BOOL {
                                   Check& c = *static_cast<Check*>(p);
                                   decltype(device) stick = nullptr;
                                   if (FAILED(c.input->CreateDevice(instance->guidInstance, &stick, nullptr))) return c.good = false, DIENUM_STOP;
                                   c.good = c.good && *reinterpret_cast<void***>(stick) == c.table;
                                   stick->Release();
                                   return DIENUM_CONTINUE;
                               },
                               &check, DIEDFL_ATTACHEDONLY);
            IDirectInputEffect* effect = nullptr; // a keyboard has no effects: only the stand-in can come back
            good = check.good && SUCCEEDED(device->CreateEffect(GUID_Spring, nullptr, &effect, nullptr)) && effect;
            if (effect) effect->Release();
        }
        device->Release();
    }
    input->Release();
    return good;
}

/// Sets the force 500 times a second.
void Play() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    SetThreadDescription(GetCurrentThread(), L"RyGT wheel force");
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    s32 played = 0x7fffffff;
    IDirectInputEffect* before = nullptr;
    double next = Seconds(), took = 0.0, worst = 0.0, told = next;
    u32 sets = 0, refused = 0;
    for (;;) {
        // A wheel slow to take a force gets fewer: never busy more than half of the time.
        next = std::max(next + std::max(0.002, took * 2.0), Seconds() - 0.002);
        LARGE_INTEGER due;
        due.QuadPart = -std::max<s64>(1, s64((next - Seconds()) * 1e7));
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 100);
        else Sleep(2);

        float force;
        {
            std::scoped_lock lock{g_shaper_mutex};
            force = g_shaper.Output(Seconds());
        }
        if (!g_reports || Seconds() - g_refused < 1.0) continue;
        const s32 magnitude = s32(std::lround(force * 10000.0f));
        IDirectInputEffect* effect;
        {
            std::scoped_lock lock{g_effect_mutex};
            effect = g_running ? g_constant : nullptr;
            if (effect) g_add(effect), g_busy = true;
        }
        if (!effect) {
            before = nullptr;
            continue;
        }
        if (effect != before || magnitude != played) {
            DICONSTANTFORCE value{magnitude};
            DIEFFECT change{};
            change.dwSize = sizeof(change);
            change.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
            change.cbTypeSpecificParams = sizeof(value);
            change.lpvTypeSpecificParams = &value;
            const double begin = Seconds();
            // The value alone: with any other part a driver sends a second report, or starts the effect again.
            const HRESULT result = g_set(effect, &change, DIEP_TYPESPECIFICPARAMS);
            const double spent = Seconds() - begin;
            took += (spent - took) * 0.05, worst = std::max(worst, spent), ++sets;
            if (SUCCEEDED(result)) {
                played = magnitude;
                before = effect;
                TracePlayed(magnitude, 1);
            } else {
                g_refused = Seconds(); // SDL2's next update asks for the wheel again
                g_lost = true;
                before = nullptr;
                if (++refused <= 5) std::fprintf(stderr, "[wheel] the wheel refused a force: %08lx\n", static_cast<unsigned long>(result));
            }
        }
        g_busy = false;
        g_release(effect);
        if (Seconds() - told > 60.0) {
            std::fprintf(stderr, "[wheel] %.0f forces a second, %.2f ms each (worst %.1f), %u refused\n", sets / (Seconds() - told), took * 1000.0, worst * 1000.0, refused);
            told = Seconds(), sets = 0, worst = 0.0;
        }
    }
}

/// FIX-GT7-790: sees to it that the constant force plays while it should, whoever sets it.
void Guard() {
    SetThreadDescription(GetCurrentThread(), L"RyGT wheel guard");
    for (;; Sleep(50)) {
        IDirectInputEffect* effect;
        {
            std::scoped_lock lock{g_effect_mutex};
            effect = g_running ? g_constant : nullptr;
            if (effect) g_add(effect);
        }
        if (!effect) continue;
        DWORD status = 0;
        const HRESULT result = g_status(effect, &status);
        if (FAILED(result)) {
            g_lost = true, g_refused = Seconds();
        } else if (!(status & DIEGES_PLAYING)) {
            bool wanted;
            {
                std::scoped_lock lock{g_effect_mutex};
                wanted = g_running && g_constant == effect; // not one the game has just stopped
            }
            if (wanted) Revive(effect);
        } else {
            g_lost = false;
        }
        g_release(effect);
    }
}

/// The wheel's settings, from the file libScePad reads (the launcher's wheel page).
ForceSettings Settings() {
    ForceSettings result;
    char path[MAX_PATH]{};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string folder = path;
    folder.resize(folder.find_last_of("\\/") + 1);
    std::ifstream file;
    for (const char* const name : {"CUSA24769.ryty-wheel.ini", "ryty-wheel.ini"}) {
        file.open(folder + name);
        if (file) break;
        file.clear();
    }
    bool invert = false;
    std::string line;
    while (std::getline(file, line)) {
        line = line.substr(0, line.find_first_of("#;"));
        const size_t equals = line.find('=');
        if (equals == std::string::npos) continue;
        std::string key;
        for (const char c : line.substr(0, equals))
            if (!std::isspace(u8(c))) key += char(std::tolower(u8(c)));
        const int value = std::atoi(line.c_str() + equals + 1);
        if (key == "ffbgain") result.gain = float(std::clamp(value, 0, 200)) / 100.0f;
        else if (key == "ffbinvert") invert = value != 0;
        else if (key == "ffbdamping") result.damping = float(std::clamp(value, 0, 100)) / 100.0f;
        else if (key == "ffbdetail") result.detail = float(std::clamp(value, 0, 200)) / 100.0f;
        else if (key == "ffbsmoothing") result.smoothing = float(std::clamp(value, 0, 100)) / 100.0f;
    }
    std::fprintf(stderr, "[wheel] strength %.0f %%, damping %.0f %%, road detail %.0f %%, smoothing %.0f %%%s\n", result.gain * 100, result.damping * 100,
                 result.detail * 100, result.smoothing * 100, invert ? ", reversed" : "");
    if (invert) result.gain = -result.gain;
    return result;
}

} // namespace

void Start(u8* exe_base) {
    const char* const off = std::getenv("RYGT_WHEEL_SMOOTH");
    const bool smooth = !(off && *off == '0');
    const char* const path = std::getenv("RYGT_WHEEL_TRACE");
    g_dry = Set("RYGT_WHEEL_DRY");
    if (!smooth && !g_dry && !(path && *path)) return;
    if (path && *path && (g_trace = std::fopen(path, "wb"))) {
        LARGE_INTEGER rate;
        QueryPerformanceFrequency(&rate);
        Trace(0, &rate, 8);
    }
    g_shaper.settings = Settings();
    const HMODULE dinput = LoadLibraryExA("dinput8.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const bool narrow = dinput && HookDevices<0, IDirectInput8A>(dinput, IID_IDirectInput8A);
    const bool wide = dinput && HookDevices<1, IDirectInput8W>(dinput, IID_IDirectInput8W);
    if (g_dry) {
        if (narrow && wide) {
            SetEnvironmentVariableA("SDL_JOYSTICK_WHEEL_DEVICES", "0x16d0/0x0d66");
            std::fprintf(stderr, "[wheel] dry: no force can reach a wheel\n");
        } else {
            SetEnvironmentVariableA("SDL_JOYSTICK_WHEEL_DEVICES", nullptr);
            std::fprintf(stderr, "[wheel] dry: not proven (%d %d), so the wheel stays without force\n", narrow, wide);
        }
    }
    g_smooth = smooth && narrow && wide;
    if (g_smooth) std::thread(Play).detach();
    if (narrow || wide) std::thread(Guard).detach();
    std::thread([exe_base] {
        // The loader fills the game's table while this looks: one part was there and the other not, and the smooth force stayed off
        // for a whole drive (FIX-GT7-790). So it looks on until it has both, and a few times more for the rest of them.
        u32 reads = 0, outputs = 0, more = 0;
        for (u32 i = 0; i < 600; ++i, Sleep(100)) {
            const HMODULE pad = GetModuleHandleA("libScePad.prx");
            if (!pad) continue;
            const auto hook = [&](const char* nid, auto& original, auto* mine) {
                original = reinterpret_cast<std::remove_reference_t<decltype(original)>>(GetProcAddress(pad, nid));
                return Swap(exe_base, reinterpret_cast<void*>(original), reinterpret_cast<void*>(mine));
            };
            reads += hook("5Wf4q349s+Q", g_read, &ReadHook) + hook("QjwkT2Ycmew", g_reads, &ReadsHook) + // scePadReadStateExt, ReadExt
                              hook("YndgXqQVV7c", g_pad_read, &PadReadHook) + hook("q1cHNfGycLI", g_pad_reads, &PadReadsHook); // ReadState, Read
            outputs += hook("DrUu8cPrje8", g_output, &OutputHook); // scePadOutputReport
            if (outputs && reads && ++more == 5) {
                std::fprintf(stderr, "[wheel] the game's wheel functions: %u to read, %u to send\n", reads, outputs);
                return;
            }
        }
        if (outputs && reads) return;
        g_smooth = false;
        std::fprintf(stderr, "[wheel] the game's wheel functions were not found: the force stays as it is\n");
    }).detach();
}

} // namespace RytyWheel
