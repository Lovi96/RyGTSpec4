// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-346: the map of Gran Turismo 4's GT Mode in place of the island of GT7's world map, from the
// player's own copy of GT4; RyGT holds no picture of it.
//
// The island is drawn by one widget as large as the screen, MapFace, a scene view. GT7 derives those from
// its picture widget, so MapFace can hold a picture too and has none. It gets GT4's map, made once and kept
// where the game finds it, and draws it as pictures are drawn, after the island: over it, and under the
// places' icons, which are widgets of their own behind it in the list. Until the picture is loaded, and
// where anything is not as expected, GT7's own map is seen.
//
// The island's view moves with the chosen place and the icons follow it. On the flat map each stays at one
// spot, where GT4 has the like.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>
#include <windows.h>

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include "common/path_util.h"
#include "common/types.h"
#include "ryty_gpu/gt4_map/gt4_map_picture.h"
#include "ryty_gpu/gt4_map/gt7_world_map.h"
#include "ryty_gpu/native/entry_hook.h"

namespace Gt4Map {

namespace {

namespace fs = std::filesystem;

// ---- Where the places are, in pixels of GT4's map. Change it here. ----

struct Place {
    std::string_view name; // GT7's
    float x, y;            // the icon's middle
};
constexpr Place kPlaces[] = {
    {"home", 639, 573},            // GT4: Home
    {"license", 540, 697},         // License Center
    {"mission", 436, 854},         // Driving Missions
    {"gt_auto", 356, 644},         // GT Auto
    {"tuning_shop", 530, 962},     // Tuner Village
    {"delivery_dealer", 1003, 477}, // Used Car Showroom
    {"brand_central", 831, 346},   // the German dealers
    {"gt_league", 870, 969},       // Legend Cars: the Australian dealers
    {"scapes", 117, 199},          // Photo Travel
    {"discover", 961, 832},        // Showcase: Replay Theater
    {"quest", 747, 750},           // the cafe: Beginner Hall
    {"courses", 105, 631},         // World Circuits: Real Circuits
    {"multi_play", 187, 463},      // American Hall
    {"sport", 1278, 785},          // Professional Hall
    {"special_events", 1233, 218}, // Power Pack: Power & Speed
};
constexpr float kIcon = 64; // the icons' width and height

// -------------------------------------------

/// The picture's name in the game's files, and on the disk below download0. Counts up when it is made differently:
/// the game must not find an older one.
constexpr char kPicture[] = "/APP_DATA/gt4_world_map_2.png";

/// The game's string.
struct Text {
    u64 unused = 0;
    union {
        char inside[16];
        const char* outside;
    };
    u64 size = 0, room = 0;

    std::string_view View() const {
        return {room >= sizeof(inside) ? outside : inside, size};
    }
};
static_assert(sizeof(Text) == 0x28);

/// The places in a widget of the menus that are used here (1.73).
struct Widget;
template <typename T>
T& At(Widget* widget, u64 place) {
    return *reinterpret_cast<T*>(reinterpret_cast<u8*>(widget) + place);
}
constexpr u64 kName = 0x28, kParent = 0xa0, kPicturePath = 0x470, kPictureFrom = 0x498, kPictureWanted = 0x4c8, kPictureShown = 0x4d8;

std::string_view NameOf(Widget* widget) {
    const Text* const name = At<const Text*>(widget, kName);
    return name ? name->View() : std::string_view{};
}

Widget* Child(Widget* widget, std::string_view name) {
    if (!widget) return nullptr;
    for (Widget **at = At<Widget**>(widget, 0x320), **end = At<Widget**>(widget, 0x328); at != end; ++at) {
        if (*at && NameOf(*at) == name) return *at;
    }
    return nullptr;
}

using Draw = void(PS4_SYSV_ABI*)(Widget*, void* context);
using SetPicture = void(PS4_SYSV_ABI*)(Widget*, const Text* path, u32 again);
using SetPlace = void(PS4_SYSV_ABI*)(Widget*, float* x, float* y, float* width, float* height);
using OwnPicture = void**(PS4_SYSV_ABI*)(void** out, Widget*);
Draw g_draw_scene, g_draw_picture;
OwnPicture g_own_picture;
SetPicture g_set_picture;
SetPlace g_set_place;
u32 g_waited;               // frames until the picture was there
std::atomic<bool> g_world;  // the world map's scene is being drawn
std::atomic<bool> g_flat; // GT4's map covers the scene that is being drawn

bool IsWorldMap(Widget* widget) {
    if (NameOf(widget) != "MapFace") return false;
    Widget* const parent = At<Widget*>(widget, kParent);
    return parent && NameOf(parent) == "MapViewRoot";
}

void PS4_SYSV_ABI HandleDrawScene(Widget* widget, void* context) {
    if (!IsWorldMap(widget)) return g_draw_scene(widget, context);
    if (At<Text>(widget, kPicturePath).size == 0) {
        static const Text path = [] {
            Text text;
            text.outside = kPicture;
            text.size = text.room = sizeof(kPicture) - 1;
            return text;
        }();
        // Where the game looks for it: a file, not its archives of pictures; and loaded beside the game, not at once.
        At<u8>(widget, kPictureFrom) = 1;
        At<u8>(widget, kPictureFrom + 1) = 0;
        g_set_picture(widget, &path, 1);
        g_waited = 0;
    }
    const bool flat = At<void*>(widget, kPictureShown) != nullptr;
    // For the log: whether it came, once each time the world map is loaded.
    if (constexpr u32 kPatience = 1800; g_waited <= kPatience && (flat || g_waited++ == kPatience)) {
        std::fprintf(stderr, "[gt4 map] %s\n", flat ? "shown" : At<void*>(widget, kPictureWanted) ? "the game has not loaded the picture" : "the game does not find the picture");
        g_waited = kPatience + 1;
    }
    g_flat = flat;
    g_world = true;
    g_draw_scene(widget, context);
    g_world = g_flat = false;
    if (flat) g_draw_picture(widget, context);
}

// A scene view hands its picture on to the scene in 3D. The island is to stay as it is: there is none for it.
void** PS4_SYSV_ABI HandleOwnPicture(void** out, Widget* widget) {
    if (!g_world) return g_own_picture(out, widget);
    *out = nullptr;
    return out;
}

// The scene view puts each place's icon where the place is in its picture.
void PS4_SYSV_ABI HandleSetPlace(Widget* widget, float* x, float* y, float* width, float* height) {
    if (g_flat) {
        const std::string_view name = NameOf(widget);
        const auto place = std::find_if(std::begin(kPlaces), std::end(kPlaces), [&](const Place& p) { return p.name == name; });
        if (place != std::end(kPlaces)) {
            *x = kLeft + place->x - kIcon / 2;
            *y = place->y - kIcon / 2;
            // Bit 30 is what the game's scripts set as "visible".
            if (Widget* const title = Child(Child(widget, "Icon"), "Title")) std::atomic_ref{At<u64>(title, 0x240)}.fetch_or(u64{1} << 30);
        }
    }
    g_set_place(widget, x, y, width, height);
}

// GT4's file with the map: in the folder of GT4's files or, if that is one of the music folders, beside it.
fs::path FindMap(fs::path folder) {
    std::error_code error;
    folder = fs::weakly_canonical(folder, error);
    for (int up = 0; up < 4 && !folder.empty(); ++up, folder = folder.parent_path()) {
        for (const fs::path& root : {folder, folder / "extracted"}) {
            for (fs::directory_iterator it{root / "projects" / "gtmode", error}, end; !error && it != end; it.increment(error)) {
                const fs::path file = it->path() / "TopRoot.gpb";
                std::error_code none;
                if (fs::is_regular_file(file, none)) return file;
            }
        }
    }
    return {};
}

// The folders that can be the game's /APP_DATA.
std::vector<fs::path> DataFolders() {
    std::vector<fs::path> folders;
    std::error_code error;
    const fs::path user = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const auto add = [&](const fs::path& download) {
        std::error_code none;
        if (const fs::path folder = download / "APP_DATA"; fs::is_directory(folder, none)) folders.push_back(folder);
    };
    for (fs::directory_iterator it{user / "savedata", error}, end; !error && it != end; it.increment(error)) add(it->path() / "download0");
    add(user.parent_path() / "download0");
    return folders;
}

void MakePicture(const fs::path& from, const std::vector<fs::path>& folders) {
    std::vector<u8> png;
    for (const fs::path& folder : folders) {
        std::error_code error;
        const fs::path file = folder / fs::path{kPicture}.filename();
        if (fs::exists(file, error)) continue;
        if (png.empty()) {
            std::ifstream in{from, std::ios::binary};
            const std::vector<u8> bytes{std::istreambuf_iterator<char>{in}, {}};
            const Picture picture = ReadMap(bytes);
            // With an alpha channel, like the game's own.
            std::vector<u8> pixels;
            pixels.reserve(picture.pixels.size() / 3 * 4);
            for (std::size_t i = 0; i < picture.pixels.size(); i += 3) pixels.insert(pixels.end(), {picture.pixels[i], picture.pixels[i + 1], picture.pixels[i + 2], 0xff});
            const auto write = [](void* out, void* data, int size) {
                static_cast<std::vector<u8>*>(out)->insert(static_cast<std::vector<u8>*>(out)->end(), static_cast<u8*>(data), static_cast<u8*>(data) + size);
            };
            if (!stbi_write_png_to_func(write, &png, picture.width, picture.height, 4, pixels.data(), picture.width * 4)) throw std::runtime_error{"the picture could not be made"};
        }
        fs::path part = file;
        part += ".part";
        std::ofstream out{part, std::ios::binary};
        out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
        out.close();
        if (!out) throw std::runtime_error{"the picture could not be saved"};
        fs::rename(part, file);
        // Those made by an earlier version.
        for (fs::directory_iterator it{folder, error}, end; !error && it != end; it.increment(error)) {
            std::error_code ignored;
            if (it->path().filename().string().starts_with("gt4_world_map_") && it->path() != file) fs::remove(it->path(), ignored);
        }
    }
}

// Makes the call at `call` one of `function`, through a jump near the game's code: jmp [rip+0] and the address.
void Redirect(Native::NearCode& code, u8* call, const void* function) {
    u8* const jump = code.Alloc(16);
    if (!jump) throw std::runtime_error{"no memory near the game's code"};
    constexpr u8 kJump[6] = {0xff, 0x25};
    std::memcpy(jump, kJump, sizeof(kJump));
    std::memcpy(jump + sizeof(kJump), &function, sizeof(function));
    const s32 distance = static_cast<s32>(jump - (call + 5));
    DWORD before = 0;
    if (!VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &before)) throw std::runtime_error{"the game's code cannot be changed"};
    std::memcpy(call + 1, &distance, sizeof(distance));
    VirtualProtect(call, 5, before, &before);
    FlushInstructionCache(GetCurrentProcess(), call, 5);
}

} // namespace

void Install() {
    const char* const on = std::getenv("SHADGT_GT7_GT4_MAP");
    const wchar_t* const gt4 = _wgetenv(L"SHADGT_GT7_GT4_MUSIC_DIR");
    if (!on || std::strcmp(on, "1") || !gt4 || !*gt4) return;

    // GT7 1.73.
    constexpr u64 kDrawScene = 0xc2b0e0, kOwnPictureCall = 0xc2b18a, kOwnPicture = 0x1691ce0, kPlaceCall = 0xc2c783, kSetPlace = 0x174ef30, kDrawPicture = 0x168bed0, kSetPicture = 0x1694150;
    constexpr std::array<u8, 20> kDrawSceneCode{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xe8, 0x02, 0x00, 0x00};
    constexpr std::array<u8, 5> kOwnPictureCallCode{0xe8, 0x51, 0x6b, 0xa6, 0x00};
    constexpr std::array<u8, 5> kPlaceCallCode{0xe8, 0xa8, 0x27, 0xb2, 0x00};
    constexpr std::array<u8, 17> kSetPlaceCode{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28};
    constexpr std::array<u8, 20> kDrawPictureCode{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x58, 0x4c, 0x8b, 0x25};
    constexpr std::array<u8, 20> kSetPictureCode{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x38, 0x4c, 0x8b, 0x25};
    u8* const base = reinterpret_cast<u8*>(GetModuleHandleW(nullptr));
    const auto is = [&](u64 rva, std::span<const u8> code) {
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(base + rva, &info, sizeof(info)) && info.State == MEM_COMMIT && !std::memcmp(base + rva, code.data(), code.size());
    };
    if (!is(kDrawScene, kDrawSceneCode) || !is(kOwnPictureCall, kOwnPictureCallCode) || !is(kPlaceCall, kPlaceCallCode) || !is(kSetPlace, kSetPlaceCode) || !is(kDrawPicture, kDrawPictureCode) || !is(kSetPicture, kSetPictureCode)) {
        std::fprintf(stderr, "[gt4 map] off: not GT7 1.73\n");
        return;
    }
    try {
        const fs::path map = FindMap(gt4);
        if (map.empty()) throw std::runtime_error{"no projects\\gtmode\\<region>\\TopRoot.gpb in GT4's folder"};
        const std::vector<fs::path> folders = DataFolders();
        if (folders.empty()) throw std::runtime_error{"the game has no APP_DATA folder yet, it is there at the next start"};
        MakePicture(map, folders);

        g_draw_picture = reinterpret_cast<Draw>(base + kDrawPicture);
        g_set_picture = reinterpret_cast<SetPicture>(base + kSetPicture);
        g_set_place = reinterpret_cast<SetPlace>(base + kSetPlace);
        g_own_picture = reinterpret_cast<OwnPicture>(base + kOwnPicture);
        static Native::NearCode code{base};
        Redirect(code, base + kOwnPictureCall, reinterpret_cast<const void*>(&HandleOwnPicture));
        Redirect(code, base + kPlaceCall, reinterpret_cast<const void*>(&HandleSetPlace));
        g_draw_scene = reinterpret_cast<Draw>(Native::HookEntry(code, base, kDrawScene - Native::kEbootToExe, std::span{kDrawSceneCode}.first(6), reinterpret_cast<void*>(&HandleDrawScene), "GT4's map"));
        if (g_draw_scene) std::fprintf(stderr, "[gt4 map] on\n");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gt4 map] off: %s\n", e.what());
    }
}

} // namespace Gt4Map
