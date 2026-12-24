// wheel_real: FIX-GT7-790 on the wheel itself, with every force 0 (the strength is 0): the renderer's own hooks and threads hold an effect as
// SDL2 does, while another program takes the wheel (start ryty-wheel-probe.exe, or wheel_share open). wheel_real <seconds>
#include "ryty_gpu/ryty_wheel.cpp"
#include <timeapi.h>
using namespace RytyWheel;
static int PS4_SYSV_ABI out0(u64, u64, u64, u64) { return 0; }
static void send(int level) { const int v = level + 0x8000; u8 r[9]{0x30, 1, 8, u8(v), u8(v >> 8), 0, 0, 1}; OutputHook(0x10, 0x30, u64(r), 8); }
int main(int argc, char** argv) {
    _putenv("RYGT_WHEEL_DRY="); timeBeginPeriod(1);
    Start(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    { std::scoped_lock l{g_shaper_mutex}; g_shaper.settings.gain = 0.0f; g_shaper.settings.damping = 0.0f; }
    g_output = out0; const double secs = argc > 1 ? atof(argv[1]) : 5;
    IDirectInput8W* in; DirectInput8Create(GetModuleHandleA(0), 0x800, IID_IDirectInput8W, (void**)&in, 0);
    static GUID id; static bool have = false;
    in->EnumDevices(DI8DEVCLASS_GAMECTRL, [](const DIDEVICEINSTANCEW* i, void*) -> BOOL { if (i->guidProduct.Data1 == 0x0d6616d0) id = i->guidInstance, have = true; return !have; }, 0, DIEDFL_ATTACHEDONLY);
    if (!have) return printf("no Simucube\n"), 1;
    const HWND w = CreateWindowExW(0, L"STATIC", L"wheel_real", 0, 0, 0, 1, 1, 0, 0, GetModuleHandleW(0), 0);
    IDirectInputDevice8W* d; in->CreateDevice(id, &d, 0); const auto take = [&] { d->Unacquire(); d->SetCooperativeLevel(w, DISCL_EXCLUSIVE | DISCL_BACKGROUND); return d->Acquire(); };
    d->SetDataFormat(&c_dfDIJoystick2); take();
    DWORD axis[1]{DIJOFS_X}; LONG dir[1]{1}; DICONSTANTFORCE f{0}; DIEFFECT x{sizeof(DIEFFECT)};
    x.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS; x.dwDuration = INFINITE; x.dwGain = 10000; x.dwTriggerButton = DIEB_NOTRIGGER; x.cAxes = 1; x.rgdwAxes = axis; x.rglDirection = dir; x.cbTypeSpecificParams = sizeof(f); x.lpvTypeSpecificParams = &f;
    IDirectInputEffect* e = 0; if (FAILED(d->CreateEffect(GUID_ConstantForce, &x, &e, 0))) return printf("no effect\n"), 1;
    e->Start(1, 0); const double t0 = Seconds(); double gone = -1, longest = 0; int losses = 0, n = 0;
    while (Seconds() - t0 < secs) {
        send(int(3000 * sin(Seconds() * 3))); // the game's; times the strength of 0
        f.lMagnitude = 0; if (e->SetParameters(&x, DIEP_TYPESPECIFICPARAMS) == DIERR_NOTEXCLUSIVEACQUIRED) take(), e->SetParameters(&x, DIEP_TYPESPECIFICPARAMS);
        DWORD s = 0; const bool plays = SUCCEEDED(e->GetEffectStatus(&s)) && (s & DIEGES_PLAYING); const double t = Seconds() - t0; ++n;
        if (!plays && gone < 0) gone = t, ++losses; if (plays && gone >= 0) longest = std::max(longest, t - gone), printf("  silent from %.3f for %.0f ms\n", gone, (t - gone) * 1000), gone = -1;
        Sleep(4);
    }
    printf("%d looks, silent %d times, longest %.0f ms, at the end %s\n", n, losses, longest * 1000, gone < 0 ? "playing" : "NOT PLAYING");
    e->Stop(); e->Unload(); e->Release(); d->Unacquire(); d->Release();
}
