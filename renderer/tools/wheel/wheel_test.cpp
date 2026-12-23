// wheel_test: the force output without the game and without a wheel (RYGT_WHEEL_DRY): the proof, taking over SDL2's effect, fade, giving it back
#include "ryty_gpu/ryty_wheel.cpp"
#include <timeapi.h>
using namespace RytyWheel;
static int PS4_SYSV_ABI out0(u64, u64, u64, u64) { return 0; }
static int g_steer = 32768;
static int PS4_SYSV_ABI read0(int, u8* d) { u16 v = u16(g_steer); memcpy(d + 0x6c, &v, 2); return 0; }
static void send(int level, bool stop = false) { const int v = level + 0x8000; u8 r[9]{0x30, u8(stop ? 3 : 1), 8, u8(v), u8(v >> 8), 0, 0, 1}; OutputHook(0x10, 0x30, u64(r), 8); }
int main() {
    SetEnvironmentVariableA("SDL_JOYSTICK_WHEEL_DEVICES", nullptr);
    _putenv("RYGT_WHEEL_DRY=1"); _putenv("RYGT_WHEEL_TRACE=D:/RyGT-dev/vrtest/wheel-unit.bin");
    timeBeginPeriod(1);
    Start(reinterpret_cast<u8*>(GetModuleHandleA(nullptr)));
    char v[64]{}; GetEnvironmentVariableA("SDL_JOYSTICK_WHEEL_DEVICES", v, 64); printf("named to SDL2: '%s'\n", v);
    if (!*v) return 1;
    g_output = out0; g_read = read0;
    // every joystick, both interfaces, not acquired: only the stand-in may come back
    IDirectInput8W* in; DirectInput8Create(GetModuleHandleA(0), 0x800, IID_IDirectInput8W, (void**)&in, 0);
    static int sticks = 0, stand = 0;
    in->EnumDevices(DI8DEVCLASS_GAMECTRL, [](const DIDEVICEINSTANCEW* i, void* p) -> BOOL {
        IDirectInputDevice8W* d; if (FAILED(((IDirectInput8W*)p)->CreateDevice(i->guidInstance, &d, 0))) return 1;
        ++sticks; IDirectInputEffect* e = 0; if (SUCCEEDED(d->CreateEffect(GUID_Spring, 0, &e, 0)) && dynamic_cast<StandIn*>(e)) ++stand; printf("  %ls %08lx: %s\n", i->tszProductName, i->guidProduct.Data1, e ? "stand-in" : "none"); if (e) e->Release(); d->Release(); return 1; }, in, DIEDFL_ATTACHEDONLY);
    printf("joysticks %d, stand-ins %d\n", sticks, stand);
    IDirectInputDevice8W* key; in->CreateDevice(GUID_SysKeyboard, &key, 0);
    DICONSTANTFORCE f{0}; DIEFFECT x{sizeof(DIEFFECT)}; x.cbTypeSpecificParams = 4; x.lpvTypeSpecificParams = &f; IDirectInputEffect* e = 0;
    key->CreateEffect(GUID_ConstantForce, &x, &e, 0); e->Start(1, 0);
    const double t0 = Seconds(); u8 d[256]; int n = 0; auto run = [&](double until, bool force, bool read, bool sdl) { static double nextF = 0;
        while (Seconds() - t0 < until) { const double t = Seconds() - t0; g_steer = 32768 + int(2000 * sin(t * 3)); if (read) ReadHook(0x10, d); if (force && t > nextF) { send(int(8000 * sin(t * 3 - .05))); nextF = t + (++n % 3 ? .0081 : .0162); } if (sdl) { f.lMagnitude = 777; e->SetParameters(&x, DIEP_TYPESPECIFICPARAMS); } Sleep(2); } };
    run(3, true, true, true);            // driving
    run(3.6, true, false, true);         // the game stops reading the wheel
    run(5, true, true, true); send(0, true); run(5.5, false, true, false); // driving, then the game ends the force
    // FIX-GT7-790: another program takes the wheel for 0.2 s, then SDL2 gets it back with its next force
    e->Start(1, 0); run(7, true, true, true);
    const auto playing = [&] { DWORD v = 0; return SUCCEEDED(e->GetEffectStatus(&v)) && (v & DIEGES_PLAYING); };
    const auto level = [] { std::scoped_lock l{g_shaper_mutex}; ForceShaper copy = g_shaper; return std::abs(copy.Output(Seconds())); };
    for (int way = 0; way < 2; ++way) { // 0: sets are refused; 1: nothing is refused, it only no longer plays
        if (way == 0) { StandIn::taken = true; run(Seconds() - t0 + .2, true, true, true); printf("taken: %s\n", playing() ? "playing?" : "not playing"); StandIn::taken = false; }
        else static_cast<StandIn*>(e)->playing = false;
        const double at = Seconds(); double back = -1; float first = -1, most = 0;
        while (Seconds() - at < 1.0) { run(Seconds() - t0 + .004, true, true, true); if (back < 0 && playing()) back = Seconds() - at, first = level(); most = std::max(most, level()); }
        printf("way %d: plays again after %.3f s, force then %.3f, later up to %.3f: %s\n", way, back, first, most, back >= 0 && back < .12 && first < .08f && most > .15f ? "good" : "BAD");
    }
    run(Seconds() - t0 + .3, true, true, true); send(0, true); e->Stop(); run(Seconds() - t0 + .3, false, true, false); printf("stopped by the game: %s\n", playing() ? "BAD, started again" : "good, stays so");
    e->Unload(); e->Release(); run(Seconds() - t0 + .3, true, true, false); printf("done, %s\n", g_constant ? "still held" : "given back");
}
