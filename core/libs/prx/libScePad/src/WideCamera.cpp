// Ultrawide for GT7 (CUSA24769): the race camera's view is set up with a 16:9 aspect
// (eboot 0x1e890eb in 1.71: mov dword [rbx+0x9e894], 1.7777778f), as GT Sport's is (0x5e717f, patched by
// the renderer as GTS-009). With GPU.aspect_ratio set (the renderer then stretches the picture over
// the window), that constant becomes the window's shape so the camera sees more to the sides
// instead of the picture being stretched. The bytes are checked first: any other game or version
// is left alone. The converted executable keeps the title's layout at ELF address + 0x10000.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "GameSerial.hpp"
#include "prx/libScePad/include/PadState.hpp"
#include "prx/libScePad/include/RaceViewScale.hpp"

namespace {

// Where GT7 stores the 16:9 aspect: the instruction's bytes, and where its float is in them.
struct AspectStore {
    std::uint64_t address;
    std::uint8_t code[10];
    std::size_t size;
    std::size_t immediate;
};
// FIX-GT7-327: each update's three places, in the same order. With 1.71's alone, 1.73 drew its race
// view for 16:9 on every screen: a 16:10 one showed it stretched in height, without the taller view below.
constexpr AspectStore AspectStores[][3] = {
    {
        // 1.71. The race camera's setup: mov dword [rbx+0x9e894], 1.7777778f
        {0x1e890eb, {0xc7, 0x83, 0x94, 0xe8, 0x09, 0x00, 0x39, 0x8e, 0xe3, 0x3f}, 10, 6},
        // The view's setup every frame (0x20a78f0), which sets it again: mov dword [rdi+0x34], 1.7777778f
        {0x20a7938, {0xc7, 0x47, 0x34, 0x39, 0x8e, 0xe3, 0x3f}, 7, 3},
        // The 16:9 constant the scene's projection takes its aspect from (0x1eee849, the camera
        // code at 0x1efa937-0x1efb7e4, the aspect getter at 0x1b4c3f0, 0x2086de2, 0x2148905).
        {0x3f4f510, {0x39, 0x8e, 0xe3, 0x3f}, 4, 0},
    },
    {
        // 1.73. The race camera's setup: the field moved to +0x9ea84.
        {0x1ca47c5, {0xc7, 0x83, 0x84, 0xea, 0x09, 0x00, 0x39, 0x8e, 0xe3, 0x3f}, 10, 6},
        // The view's setup every frame (0x1e972a0), the same code.
        {0x1e972e8, {0xc7, 0x47, 0x34, 0x39, 0x8e, 0xe3, 0x3f}, 7, 3},
        // The constant (read at 0x1d0ab25, 0x1d16ff7-0x1d17eb1, 0x19bb330, 0x1e75e72, 0x1f39875).
        {0x41bf640, {0x39, 0x8e, 0xe3, 0x3f}, 4, 0},
    },
};

// A value of the runtime's settings (user\custom_configs\CUSA24769.json, GameSerial.hpp) as written, or "".
std::string ConfigValue(const char* key) {
    char exe[MAX_PATH];
    const DWORD length = GetModuleFileNameA(nullptr, exe, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return {};
    std::string path(exe, length);
    path = GameSerial::GameConfigPath(path.substr(0, path.find_last_of("\\/") + 1));
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) return {};
    std::string text;
    char chunk[4096];
    while (const std::size_t n = std::fread(chunk, 1, sizeof(chunk), file)) text.append(chunk, n);
    std::fclose(file);
    const std::string quoted = std::string("\"") + key + "\"";
    const std::size_t at = text.find(quoted);
    if (at == std::string::npos) return {};
    const std::size_t value = text.find_first_not_of(" \t\r\n:", at + quoted.size());
    if (value == std::string::npos) return {};
    if (text[value] == '"') {
        const std::size_t end = text.find('"', value + 1);
        return end == std::string::npos ? std::string() : text.substr(value + 1, end - value - 1);
    }
    const std::size_t end = text.find_first_of(",}\r\n", value);
    return text.substr(value, end == std::string::npos ? std::string::npos : end - value);
}

// The screen shape the renderer stretches the picture to (the same rules as its GTS-009): "auto"
// (the window's or screen's shape), "21:9", "32:9", width:height or a number; RYGT_ASPECT
// overrides it. 0 when the game's own 16:9 applies.
float DisplayAspect() {
    std::string value = ConfigValue("aspect_ratio");
    if (const char* env = std::getenv("RYGT_ASPECT")) value = env;
    double ratio = 0.0;
    if (value == "auto") {
        const bool full = ConfigValue("full_screen") == "true";
        const bool exclusive = ConfigValue("full_screen_mode") == "Fullscreen";
        double width = std::atof(ConfigValue("window_width").c_str());
        double height = std::atof(ConfigValue("window_height").c_str());
        if (full && !exclusive) {  // borderless: the desktop's resolution
            width = GetSystemMetrics(SM_CXSCREEN);
            height = GetSystemMetrics(SM_CYSCREEN);
        }
        ratio = height > 0.0 ? width / height : 0.0;
    } else if (const std::size_t colon = value.find(':'); colon != std::string::npos) {
        const double height = std::atof(value.substr(colon + 1).c_str());
        ratio = height > 0.0 ? std::atof(value.substr(0, colon).c_str()) / height : 0.0;
    } else {
        ratio = std::atof(value.c_str());
    }
    if (!(ratio > 0.5 && ratio < 6.0) || std::abs(ratio - 16.0 / 9.0) < 0.01) return 0.0f;
    return static_cast<float>(ratio);
}

// FEAT-GT7-202: a taller view on screens taller than 16:9 (16:10, 4:3). GT7 keeps the vertical
// field of view, so with the aspect above set to 1.6 its race camera only loses the sides (Hor-).
// The scene's camera is wrapped in a projection adjuster (vtable 0x14551bb50, projection 0x142779680)
// that scales row 0 by y * (m11 / m00) / x and row 1 by y. The race scene (0x141eee070) fills it at
// 0x1edf2b8: x = the projection's aspect, y = a per-view scale (1.0 in races). Taking
// y *= x / (16/9) keeps m00 at its 16:9 value and grows the view by the same factor in height
// (Vert+): the width seen is the 16:9 one, with more above and below. Views 16:9 or wider get
// factor 1. The two stores are moved into a stub that does this; xmm2 is free after them.
//
// FEAT-GT7-258: the same stub then multiplies y by the player's field of view factor
// (RaceViewScale.hpp), read every frame from a float PadSetRaceViewFov writes, so the renderer's
// camera overlay (F4) changes the race view while the game runs. A factor of 1 leaves y as it is.
//
// FIX-GT7-314: 1.73 has the same two stores, with the same registers and frame offsets, at 0x1cfb592.
// Its adjuster (vtable 0x145942008, projection 0x1424d3900) scales the rows in the same way.
constexpr std::uint64_t RaceViewSites[] = {0x1edf2b8, 0x1cfb592};  // 1.71, 1.73
constexpr std::uint8_t RaceViewCode[16] = {
    0xc5, 0xfa, 0x11, 0x85, 0x30, 0xf0, 0xff, 0xff,  // vmovss [rbp-0xfd0], xmm0  (x)
    0xc5, 0xfa, 0x11, 0x95, 0x34, 0xf0, 0xff, 0xff,  // vmovss [rbp-0xfcc], xmm2  (y)
};
// The stub's page of code and constants, then a page it only reads the factor from.
constexpr std::size_t StubPage = 0x1000;

std::atomic<float> g_fovFactor{1.0f};      // what the overlay last asked for
std::atomic<float*> g_fovSlot{nullptr};    // where the installed stub reads it
std::atomic<int> g_fovState{static_cast<int>(Pad::RaceViewFov::Waiting)};

// The game's render thread reads the factor while the overlay's thread writes it.
void StoreFactor(float* slot, float factor) {
    LONG bits = 0;
    std::memcpy(&bits, &factor, sizeof(bits));
    InterlockedExchange(reinterpret_cast<volatile LONG*>(slot), bits);
}

// RYGT_GT7_FOV=0 leaves the race view's field of view to the game.
bool FovSwitchOn() {
    const char* env = std::getenv("RYGT_GT7_FOV");
    return env == nullptr || env[0] != '0';
}

// The race view's two stores in the running version, or nullptr when neither version's are there.
std::uint8_t* FindRaceView(std::uint8_t* base) {
    for (const std::uint64_t site : RaceViewSites) {
        std::uint8_t* code = base + 0x10000 + site;
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery(code, &info, sizeof(info)) != 0 && info.State == MEM_COMMIT &&
            std::memcmp(code, RaceViewCode, sizeof(RaceViewCode)) == 0) {
            return code;
        }
    }
    return nullptr;
}

bool InstallRaceViewScale(std::uint8_t* base, bool taller, bool fov) {
    std::uint8_t* code = FindRaceView(base);
    if (code == nullptr) {
        std::fprintf(stderr, "[patch] FEAT-GT7-202/258 GT7 race view: code not found, left alone\n");
        std::fflush(stderr);
        return false;
    }
    auto* stub = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, 2 * StubPage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (stub == nullptr) return false;
    // x of 0 means "no aspect" to the adjuster (it then scales by y alone), so x at or below 0.25,
    // or NaN, skips the taller view's factor. The next original instruction is a vucomiss, so
    // flags are free.
    const std::uint8_t body[] = {
        0xc5, 0xfa, 0x11, 0x85, 0x30, 0xf0, 0xff, 0xff,  // 00 vmovss [rbp-0xfd0], xmm0
        0xc5, 0xfa, 0x11, 0x95, 0x34, 0xf0, 0xff, 0xff,  // 08 vmovss [rbp-0xfcc], xmm2
        0xc5, 0xf8, 0x2e, 0x05, 0x40, 0x00, 0x00, 0x00,  // 10 vucomiss xmm0, [0x58] (0.25)
        0x76, 0x18,                                      // 18 jbe 0x32 (x <= 0.25 or NaN)
        0xc5, 0xfa, 0x59, 0x15, 0x2e, 0x00, 0x00, 0x00,  // 1a vmulss xmm2, xmm0, [0x50] (9/16)
        0xc5, 0xea, 0x5d, 0x15, 0x2a, 0x00, 0x00, 0x00,  // 22 vminss xmm2, xmm2, [0x54] (1)
        0xc5, 0xea, 0x59, 0x95, 0x34, 0xf0, 0xff, 0xff,  // 2a vmulss xmm2, xmm2, [rbp-0xfcc]
        0xc5, 0xea, 0x59, 0x15, 0xc6, 0x0f, 0x00, 0x00,  // 32 vmulss xmm2, xmm2, [0x1000] (factor)
        0xc5, 0xfa, 0x11, 0x95, 0x34, 0xf0, 0xff, 0xff,  // 3a vmovss [rbp-0xfcc], xmm2
        0xff, 0x25, 0x00, 0x00, 0x00, 0x00,              // 42 jmp [rip] -> back after the stores
    };
    static_assert(sizeof(body) + 8 <= 0x50, "stub code runs into its constants");
    static_assert(0x3a + 0xfc6 == StubPage, "the factor is the first float of the second page");
    std::memcpy(stub, body, sizeof(body));
    const std::uint64_t back = reinterpret_cast<std::uint64_t>(code + sizeof(RaceViewCode));
    std::memcpy(stub + sizeof(body), &back, 8);
    // Without the taller view its factor is min(1, x * large) = 1 for every aspect.
    const float constants[3] = {taller ? 9.0f / 16.0f : 1.0e6f, 1.0f, 0.25f};
    std::memcpy(stub + 0x50, constants, sizeof(constants));
    auto* slot = reinterpret_cast<float*>(stub + StubPage);
    *slot = 1.0f;
    DWORD old = 0;
    if (!VirtualProtect(stub, StubPage, PAGE_EXECUTE_READ, &old)) return false;
    FlushInstructionCache(GetCurrentProcess(), stub, StubPage);

    std::uint8_t jump[16] = {0xff, 0x25, 0x00, 0x00, 0x00, 0x00};  // jmp [rip] -> stub, 2 nops
    const std::uint64_t target = reinterpret_cast<std::uint64_t>(stub);
    std::memcpy(jump + 6, &target, 8);
    jump[14] = 0x90;
    jump[15] = 0x90;
    if (!VirtualProtect(code, sizeof(jump), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(code, jump, sizeof(jump));
    VirtualProtect(code, sizeof(jump), old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, sizeof(jump));
    if (fov) {
        // The slot first, then the value: PadSetRaceViewFov stores its value before it looks for
        // the slot, so one of the two writes the latest factor.
        g_fovSlot.store(slot);
        StoreFactor(slot, g_fovFactor.load());
    }
    std::fprintf(stderr, "[patch] FEAT-GT7-202/258 GT7 race view: taller view %s, field of view by F4 %s\n",
        taller ? "on (keeps the 16:9 width)" : "off", fov ? "on" : "off (RYGT_GT7_FOV=0)");
    std::fflush(stderr);
    return true;
}

}

// FEAT-GT7-258: the race view's field of view in percent of the game's own (RaceViewScale.hpp),
// from the renderer's camera overlay. Kept until GT7 sets up its pad when called before that.
extern "C" int PadSetRaceViewFov_nid_postfix(float percent) {
    const float factor = Pad::RaceViewFactor(percent);
    g_fovFactor.store(factor);
    if (float* slot = g_fovSlot.load()) StoreFactor(slot, factor);
    return g_fovState.load();
}

namespace Pad {

void InstallWideCamera() {
    static bool done = false;
    if (done) return;
    done = true;
    auto* base = reinterpret_cast<std::uint8_t*>(GetModuleHandleA(nullptr));
    const float aspect = base != nullptr ? DisplayAspect() : 0.0f;
    int patched = 0;
    if (aspect > 0.0f) {
        for (const auto& update : AspectStores) {
            for (const AspectStore& store : update) {
                std::uint8_t* code = base + 0x10000 + store.address;
                MEMORY_BASIC_INFORMATION info;
                // GT Sport's program ends before the constants' places: what is there may not be readable.
                if (VirtualQuery(code, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT ||
                    (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 ||
                    std::memcmp(code, store.code, store.size) != 0) {
                    continue;  // not this update (GT Sport's camera is the renderer's GTS-009)
                }
                DWORD old = 0;
                if (!VirtualProtect(code + store.immediate, 4, PAGE_EXECUTE_READWRITE, &old)) continue;
                std::memcpy(code + store.immediate, &aspect, 4);
                VirtualProtect(code + store.immediate, 4, old, &old);
                FlushInstructionCache(GetCurrentProcess(), code, store.size);
                ++patched;
            }
            if (patched > 0) break;  // the running update
        }
        std::fprintf(stderr, "[patch] GT7 ultrawide: aspect %.3f at %d of %d places\n", aspect, patched,
            static_cast<int>(sizeof(AspectStores[0]) / sizeof(AspectStores[0][0])));
        std::fflush(stderr);
    }
    const bool taller = patched > 0 && aspect < 16.0f / 9.0f;
    const bool fov = base != nullptr && GameSerial::RunningGt7() && FovSwitchOn();
    const bool installed = (taller || fov) && InstallRaceViewScale(base, taller, fov);
    g_fovState.store(static_cast<int>(installed && fov ? RaceViewFov::Active : RaceViewFov::Unavailable));
}

}
