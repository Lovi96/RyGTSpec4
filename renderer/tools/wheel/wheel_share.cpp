// wheelshare: what happens to one program's effect on the Simucube (16d0:0d66) when another opens the wheel as SDL2 does.
// Every effect here has the strength 0: no force. "hold <s>": makes and starts one, tells its state every 0.2 s, with the result of
// setting it (always 0). "open <s>": SDL2's way to open a joystick (exclusive, background, acquire, reset), kept open for <s> and read every 50 ms.
#define INITGUID
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <dinput.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
static IDirectInput8W* in; static GUID found; static bool have;
int main(int argc, char** argv) {
    const char* what = argc > 1 ? argv[1] : "hold"; const double secs = argc > 2 ? atof(argv[2]) : 4;
    const HWND w = CreateWindowExW(0, L"STATIC", L"wheelshare", 0, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    DirectInput8Create(GetModuleHandleW(nullptr), 0x800, IID_IDirectInput8W, (void**)&in, nullptr);
    in->EnumDevices(DI8DEVCLASS_GAMECTRL, [](const DIDEVICEINSTANCEW* i, void*) -> BOOL {
        if (i->guidProduct.Data1 == 0x0d6616d0) { found = i->guidInstance; have = true; return DIENUM_STOP; } return DIENUM_CONTINUE; }, nullptr, DIEDFL_ATTACHEDONLY);
    if (!have) { printf("no Simucube\n"); return 1; }
    IDirectInputDevice8W* d; in->CreateDevice(found, &d, nullptr);
    const ULONGLONG t0 = GetTickCount64(); auto now = [&] { return (GetTickCount64() - t0) / 1000.0; };
    printf("%s: cooperative %08lx", what, d->SetCooperativeLevel(w, DISCL_EXCLUSIVE | DISCL_BACKGROUND));
    printf(", format %08lx", d->SetDataFormat(&c_dfDIJoystick2)); printf(", acquire %08lx\n", d->Acquire()); fflush(stdout);
    if (!strcmp(what, "open")) {
        printf("open: reset %08lx\n", d->SendForceFeedbackCommand(DISFFC_RESET)); printf("open: unacquire %08lx\n", d->Unacquire()); fflush(stdout);
        while (now() < secs) { DIJOYSTATE2 s; HRESULT r = d->GetDeviceState(sizeof(s), &s); if (r == DIERR_INPUTLOST || r == DIERR_NOTACQUIRED) { r = d->Acquire(); static int n = 0; if (n++ < 3) printf("open: read again, acquire %08lx\n", r), fflush(stdout); } Sleep(50); }
        d->Unacquire(); d->Release(); printf("open: closed\n"); return 0;
    }
    DWORD axis[1]{DIJOFS_X}; LONG dir[1]{1}; DICONSTANTFORCE f{0}; DIEFFECT x{sizeof(DIEFFECT)};
    x.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS; x.dwDuration = INFINITE; x.dwGain = 10000; x.dwTriggerButton = DIEB_NOTRIGGER; x.cAxes = 1; x.rgdwAxes = axis; x.rglDirection = dir;
    x.cbTypeSpecificParams = sizeof(f); x.lpvTypeSpecificParams = &f;
    IDirectInputEffect* e = nullptr; HRESULT r = d->CreateEffect(GUID_ConstantForce, &x, &e, nullptr); printf("hold: effect %08lx", r); if (!e) { printf("\n"); return 1; }
    auto state = [&](const char* when) { DWORD v = 99; const HRESULT h = e->GetEffectStatus(&v); printf("%s: %08lx %s\n", when, h, v & DIEGES_PLAYING ? "playing" : "NOT PLAYING"); fflush(stdout); };
    auto back = [&] { d->Unacquire(); d->SetCooperativeLevel(w, DISCL_EXCLUSIVE | DISCL_BACKGROUND); d->Acquire(); return e->SetParameters(&x, DIEP_TYPESPECIFICPARAMS); };
    if (!strcmp(what, "flags")) { // can the status be trusted?
        printf("\n"); state("made, never started"); back(); Sleep(60); state("never started, lost and set again"); e->Start(1, 0); Sleep(60); state("started"); e->Stop(); Sleep(60); state("stopped");
        back(); Sleep(60); state("stopped, lost and set again"); e->Start(1, 0); Sleep(60); back(); Sleep(60); state("started, lost and set again"); e->Stop(); e->Release(); d->Unacquire(); d->Release(); return 0;
    }
    if (!strcmp(what, "cost")) { // how long the question for the status takes, and a set
        e->Start(1, 0); LARGE_INTEGER q, a, b; QueryPerformanceFrequency(&q); double st = 0, worst = 0, se = 0; for (int i = 0; i < 100; ++i) { DWORD v; QueryPerformanceCounter(&a); e->GetEffectStatus(&v); QueryPerformanceCounter(&b); const double t = 1000.0 * (b.QuadPart - a.QuadPart) / q.QuadPart; st += t; if (t > worst) worst = t;
            QueryPerformanceCounter(&a); e->SetParameters(&x, DIEP_TYPESPECIFICPARAMS); QueryPerformanceCounter(&b); se += 1000.0 * (b.QuadPart - a.QuadPart) / q.QuadPart; Sleep(5); }
        printf("\nstatus %.3f ms (worst %.3f), set %.3f ms\n", st / 100, worst, se / 100); e->Stop(); e->Release(); d->Unacquire(); d->Release(); return 0;
    }
    if (!strcmp(what, "fight")) { // as libScePad: set at each new value (12 ms), SDL2's way back when refused
        printf(", start %08lx\n", e->Start(1, 0)); int sets = 0, lost = 0; double first = 0, lastLost = 0;
        while (now() < secs) { ++sets; if (e->SetParameters(&x, DIEP_TYPESPECIFICPARAMS) == DIERR_NOTEXCLUSIVEACQUIRED) { if (!lost++) first = now(); lastLost = now(); back(); } Sleep(12); }
        printf("fight: %d sets, the wheel was lost %d times, from %.1f to %.1f s\n", sets, lost, first, lastLost); state("at the end"); e->Stop(); e->Release(); d->Unacquire(); d->Release(); return 0;
    }
    printf(", start %08lx\n", e->Start(1, 0));
    char last[200] = "";
    while (now() < secs) {
        DWORD s = 99; const HRESULT a = e->GetEffectStatus(&s), b = e->SetParameters(&x, DIEP_TYPESPECIFICPARAMS); DWORD ff = 0; const HRESULT c = d->GetForceFeedbackState(&ff);
        char line[200]; snprintf(line, 200, "status %08lx %s, set %08lx, device %08lx %lx", a, s & DIEGES_PLAYING ? "playing" : "NOT PLAYING", b, c, ff);
        if (strcmp(line, last)) printf("hold %.1f s: %s\n", now(), line), strcpy(last, line), fflush(stdout);
        Sleep(20);
    }
    // SDL2's way back: give up, ask again, acquire, set. Without a start.
    d->Unacquire(); d->SetCooperativeLevel(w, DISCL_EXCLUSIVE | DISCL_BACKGROUND); const HRESULT q = d->Acquire(), z = e->SetParameters(&x, DIEP_TYPESPECIFICPARAMS); Sleep(100);
    DWORD m = 0; e->GetEffectStatus(&m); printf("hold: SDL2's way back: acquire %08lx, set %08lx, then %s\n", q, z, m & DIEGES_PLAYING ? "playing" : "NOT PLAYING");
    const HRESULT again = e->Start(1, 0); Sleep(100); DWORD s = 0; e->GetEffectStatus(&s); printf("hold: started again %08lx, then %s\n", again, s & DIEGES_PLAYING ? "playing" : "NOT PLAYING");
    e->Stop(); e->Release(); d->Unacquire(); d->Release(); return 0;
}
