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
// As in GT4 the screen shows a part of the map, and glides over it to the chosen place, or with the pointer
// where the game has one. The icons lie on the map, as far from each other as GT7 has them, and move with it.
// GT7 lets the D-pad choose only what is on the screen. While it searches, the icons are where GT7 put them.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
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

// ---- The map, in GT7's units: the screen has 1920x1080 of them. Change it here. ----

struct Point {
    float x = 0, y = 0;
};
constexpr Point kScreen{1920, 1080};

/// The map is as wide as the screen would be without the zoom, and higher: 4:3.
constexpr Point kMapFrom{0, -180}, kMapSize{1920, 1440};

/// A little less than in GT4, which shows 440 of its map's 1080 lines (1.84 here).
constexpr float kZoom = 1.65f;
constexpr Point kSeen{kScreen.x / kZoom, kScreen.y / kZoom};

/// The part of the way to the chosen place that the view goes in each 60th of a second: GT4's own.
constexpr float kGlide = 0.07f;

/// The middle of GT7's icons, with the cafe chosen. GT7 moves them with the island's view; on the map they lie still.
struct Place {
    std::string_view name;
    Point at;
};
constexpr Place kPlaces[] = {
    {"license", {630.6f, 356.3f}},         // License Center
    {"mission", {321.7f, 368.5f}},         // Missions
    {"brand_central", {1282.9f, 374.7f}},  // Brand Central
    {"delivery_dealer", {937.6f, 376.3f}}, // Used Cars
    {"sport", {1628.3f, 377.4f}},          // Sport
    {"scapes", {206.8f, 460.2f}},          // Scapes
    {"courses", {661.3f, 482.1f}},         // World Circuits
    {"quest", {962.4f, 517.0f}},           // the cafe
    {"gt_league", {1697.9f, 521.1f}},      // Legend Cars
    {"home", {1339.3f, 540.8f}},           // Garage
    {"discover", {507.9f, 642.6f}},        // Showcase
    {"special_events", {229.0f, 733.7f}},  // Power Pack
    {"gt_auto", {1375.8f, 738.0f}},        // GT Auto
    {"multi_play", {1789.5f, 758.0f}},     // Multiplayer
    {"tuning_shop", {939.1f, 761.5f}},     // Tuning Shop
};

// -------------------------------------------

/// The picture's name in the game's files, and on the disk below download0. Counts up when it is made differently:
/// the game must not find an older one.
constexpr char kPicture[] = "/APP_DATA/gt4_world_map_4.png";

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
constexpr u64 kCorners = 0x430, kPosition = 0xd8, kSize = 0xe0, kChanged = 0x1c4, kMenus = 0x78;
/// In what the menus share: the chosen widget; the pointer, and two flags that are set where it moves freely.
constexpr u64 kChosen = 0x2b0, kPointer = 0x368, kPointerFree = 0x458;

std::string_view NameOf(Widget* widget) {
    const Text* const name = At<const Text*>(widget, kName);
    return name ? name->View() : std::string_view{};
}

using Draw = void(PS4_SYSV_ABI*)(Widget*, void* context);
using SetPicture = void(PS4_SYSV_ABI*)(Widget*, const Text* path, u32 again);
using SetPlace = void(PS4_SYSV_ABI*)(Widget*, float* x, float* y, float* width, float* height);
/// The D-pad's search for what is next in a direction, and what it calls to choose it.
using Search = u64(PS4_SYSV_ABI*)(void* search, void* menus, u32, u32, float x, float y);
using Choose = u64(PS4_SYSV_ABI*)(void* menus, Widget*, u64, u64, u64, u64, double, double, double, double);
using OwnPicture = void**(PS4_SYSV_ABI*)(void** out, Widget*);
Draw g_draw_scene, g_draw_picture;
OwnPicture g_own_picture;
Search g_search;
Choose g_choose;
SetPicture g_set_picture;
SetPlace g_set_place;
u32 g_waited;              // frames until the picture was there
std::atomic<bool> g_world; // the world map's scene is being drawn
std::atomic<bool> g_flat;  // and GT4's map covers it

bool IsWorldMap(Widget* widget) {
    if (NameOf(widget) != "MapFace") return false;
    Widget* const parent = At<Widget*>(widget, kParent);
    return parent && NameOf(parent) == "MapViewRoot";
}

// What is at `place` of `object`, or nothing where no memory is: the chosen widget can be any, or be gone.
template <typename T>
bool Peek(const void* object, u64 place, T& value) {
    return object && ReadProcessMemory(GetCurrentProcess(), static_cast<const u8*>(object) + place, &value, sizeof(value), nullptr);
}

const Place* FindPlace(std::string_view name) {
    const auto place = std::ranges::find(kPlaces, name, &Place::name);
    return place == std::end(kPlaces) ? nullptr : &*place;
}

// The place that is chosen, by its icon or a part of it.
const Place* ChosenPlace(const void* menus) {
    const void* widget = nullptr;
    if (!Peek(menus, kChosen, widget)) return nullptr;
    for (int up = 0; up < 6 && widget; ++up) {
        const void* name = nullptr;
        // Every place's name fits inside the string.
        if (Text text; Peek(widget, kName, name) && Peek(name, 0, text) && text.room < 16 && text.size < 16) {
            if (const Place* const place = FindPlace(text.View())) return place;
        }
        if (!Peek(widget, kParent, widget)) break;
    }
    return nullptr;
}

// The part of the map that is on the screen.
class View {
public:
    void Restart() { *this = {}; }

    /// The D-pad has chosen a place. GT7 takes the pointer there, which is not the player's hand.
    static void ChosenByPad() { by_pad_ = true; }

    void Move(Widget* map) {
        const auto now = Clock::now();
        const float seconds = std::clamp(std::chrono::duration<float>(now - moved_).count(), 0.0f, 0.1f);
        moved_ = now;

        // What the menus share is known to the widgets above the map.
        const Place* chosen = nullptr;
        Widget* above = At<Widget*>(map, kParent);
        for (int up = 0; up < 6 && above && !chosen; ++up, above = At<Widget*>(above, kParent)) {
            const void* const menus = At<const void*>(above, kMenus);
            chosen = ChosenPlace(menus);
            if (chosen || !menus_) menus_ = menus;
        }
        u8 free[2]{};
        Point pointer;
        const bool has_pointer = Peek(menus_, kPointerFree, free) && free[0] && free[1] && Peek(menus_, kPointer, pointer) && std::isfinite(pointer.x) && std::isfinite(pointer.y);
        const bool pointed = has_pointer && had_pointer_ && std::hypot(pointer.x - pointer_.x, pointer.y - pointer_.y) > 1;
        // Choosing a place can put the pointer there at once: only one that moves on picture after picture is led by hand.
        if (by_pad_.exchange(false)) {
            led_ = false;
            pad_at_ = now;
        }
        steps_ = pointed && now - pad_at_ > std::chrono::milliseconds{1500} ? steps_ + 1 : 0;
        if (steps_ >= 3) {
            if (!led_) std::fprintf(stderr, "[gt4 map] the view follows the pointer\n");
            led_ = true;
            led_at_ = now;
        } else if (led_ && (!has_pointer || (chosen != chosen_ && now - led_at_ > std::chrono::milliseconds{700}))) {
            // The map gliding on under a still pointer can choose a place as well, hence the wait.
            led_ = false;
        }
        if (!told_ || (!told_chosen_ && chosen)) std::fprintf(stderr, "[gt4 map] chosen: %s, pointer: %d %d at %.0f %.0f\n", chosen ? chosen->name.data() : "none", free[0], free[1], pointer.x, pointer.y);
        told_ = true;
        told_chosen_ |= chosen != nullptr;
        chosen_ = chosen;
        pointer_ = pointer;
        had_pointer_ = has_pointer;

        if (led_) {
            // The pointer at the screen's edge shows the map's.
            to_ = {kMapFrom.x + std::clamp(pointer.x / kScreen.x, 0.0f, 1.0f) * (kMapSize.x - kSeen.x), kMapFrom.y + std::clamp(pointer.y / kScreen.y, 0.0f, 1.0f) * (kMapSize.y - kSeen.y)};
        } else if (chosen) {
            to_ = Around(chosen->at);
        }
        const float part = first_ ? 1.0f : 1 - std::pow(1 - kGlide, seconds * 60);
        at_ = {at_.x + (to_.x - at_.x) * part, at_.y + (to_.y - at_.y) * part};
        // At once to the first place that is known.
        if (chosen || led_) first_ = false;
    }

    Point OnScreen(Point map) const { return {(map.x - at_.x) * kZoom, (map.y - at_.y) * kZoom}; }

    // The corners of the picture's part, as the picture widget has them: from the top left, clockwise.
    void SetCorners(Widget* widget) const {
        const float left = (at_.x - kMapFrom.x) / kMapSize.x, right = left + kSeen.x / kMapSize.x;
        const float top = (at_.y - kMapFrom.y) / kMapSize.y, bottom = top + kSeen.y / kMapSize.y;
        const Point corners[4] = {{left, top}, {right, top}, {right, bottom}, {left, bottom}};
        for (u64 i = 0; i < 4; ++i) At<Point>(widget, kCorners + i * 16) = corners[i];
    }

private:
    using Clock = std::chrono::steady_clock;

    static Point Around(Point middle) {
        return {std::clamp(middle.x - kSeen.x / 2, kMapFrom.x, kMapFrom.x + kMapSize.x - kSeen.x), std::clamp(middle.y - kSeen.y / 2, kMapFrom.y, kMapFrom.y + kMapSize.y - kSeen.y)};
    }

    Point at_ = Around({kScreen.x / 2, kScreen.y / 2}), to_ = at_;
    bool first_ = true, told_ = false, told_chosen_ = false;
    Clock::time_point moved_{}, led_at_{}, pad_at_{};
    const Place* chosen_ = nullptr;
    const void* menus_ = nullptr;
    Point pointer_;
    bool had_pointer_ = false, led_ = false;
    int steps_ = 0;
    static inline std::atomic<bool> by_pad_;
};
View g_view;

// The places' icons in the latest picture, and where GT7 wanted them.
struct Icon {
    Widget* widget;
    Point top_left, position;
};
std::mutex g_icons_lock;
std::vector<Icon> g_icons;
std::chrono::steady_clock::time_point g_drawn;
std::vector<Icon> g_moved; // those that are at GT7's places while the D-pad searches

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
        g_view.Restart();
    }
    const bool flat = At<void*>(widget, kPictureShown) != nullptr;
    // For the log: whether it came, once each time the world map is loaded.
    if (constexpr u32 kPatience = 1800; g_waited <= kPatience && (flat || g_waited++ == kPatience)) {
        std::fprintf(stderr, "[gt4 map] %s\n", flat ? "shown" : At<void*>(widget, kPictureWanted) ? "the game has not loaded the picture" : "the game does not find the picture");
        g_waited = kPatience + 1;
    }
    if (flat) {
        g_view.Move(widget);
        g_view.SetCorners(widget);
    }
    {
        const std::scoped_lock lock{g_icons_lock};
        g_icons.clear();
        g_drawn = std::chrono::steady_clock::now();
    }
    g_flat = flat;
    g_world = true;
    g_draw_scene(widget, context);
    g_world = false;
    g_flat = false;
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
        if (const Place* const place = FindPlace(NameOf(widget))) {
            {
                const std::scoped_lock lock{g_icons_lock};
                g_icons.push_back({widget, {*x, *y}, {}});
            }
            const Point middle = g_view.OnScreen(place->at), size = At<Point>(widget, kSize);
            *x = middle.x - size.x / 2;
            *y = middle.y - size.y / 2;
        }
    }
    g_set_place(widget, x, y, width, height);
}

void MoveBack() {
    for (const Icon& icon : g_moved) {
        At<Point>(icon.widget, kPosition) = icon.position;
        // As the game marks a widget that was moved.
        std::atomic_ref{At<u32>(icon.widget, kChanged)}.fetch_or(3);
    }
    g_moved.clear();
}

u64 PS4_SYSV_ABI HandleSearch(void* search, void* menus, u32 a, u32 b, float x, float y) {
    if (!g_moved.empty()) return g_search(search, menus, a, b, x, y);
    {
        const std::scoped_lock lock{g_icons_lock};
        // Only while the world map is there: its widgets are gone with it.
        if (std::chrono::steady_clock::now() - g_drawn < std::chrono::milliseconds{250}) g_moved = g_icons;
    }
    const bool world = !g_moved.empty();
    for (Icon& icon : g_moved) {
        icon.position = At<Point>(icon.widget, kPosition);
        g_set_place(icon.widget, &icon.top_left.x, &icon.top_left.y, nullptr, nullptr);
    }
    const u64 found = g_search(search, menus, a, b, x, y);
    MoveBack();
    if (world) {
        if (found & 0xff) g_view.ChosenByPad();
        if (static int told = 0; told < 20) {
            ++told;
            const Place* const chosen = ChosenPlace(menus);
            std::fprintf(stderr, "[gt4 map] d-pad %.1f %.1f: %s, %s\n", x, y, found & 0xff ? "moved" : "nothing there", chosen ? chosen->name.data() : "no place");
        }
    }
    return found;
}

// What the search found is chosen where it is seen.
u64 PS4_SYSV_ABI HandleChoose(void* menus, Widget* widget, u64 a, u64 b, u64 c, u64 d, double e, double f, double g, double h) {
    MoveBack();
    return g_choose(menus, widget, a, b, c, d, e, f, g, h);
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
    constexpr u64 kDrawScene = 0xc2b0e0, kOwnPictureCall = 0xc2b18a, kOwnPicture = 0x1691ce0, kDrawPicture = 0x168bed0, kSetPicture = 0x1694150, kSetPlaceCall = 0xc2c783, kSetPlace = 0x174ef30;
    constexpr u64 kSearch = 0x1788c40, kChooseCall = 0x178989e, kChoose = 0x1715250;
    constexpr std::array<u8, 20> kDrawSceneCode{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0xe8, 0x02, 0x00, 0x00};
    constexpr std::array<u8, 5> kOwnPictureCallCode{0xe8, 0x51, 0x6b, 0xa6, 0x00};
    constexpr std::array<u8, 5> kSetPlaceCallCode{0xe8, 0xa8, 0x27, 0xb2, 0x00};
    constexpr std::array<u8, 5> kChooseCallCode{0xe8, 0xad, 0xb9, 0xf8, 0xff};
    constexpr std::array<u8, 20> kSearchCode{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x98, 0x00, 0x00, 0x00};
    constexpr std::array<u8, 20> kDrawPictureCode{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x58, 0x4c, 0x8b, 0x25};
    constexpr std::array<u8, 20> kSetPictureCode{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x38, 0x4c, 0x8b, 0x25};
    u8* const base = reinterpret_cast<u8*>(GetModuleHandleW(nullptr));
    const auto is = [&](u64 rva, std::span<const u8> code) {
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(base + rva, &info, sizeof(info)) && info.State == MEM_COMMIT && !std::memcmp(base + rva, code.data(), code.size());
    };
    if (!is(kDrawScene, kDrawSceneCode) || !is(kOwnPictureCall, kOwnPictureCallCode) || !is(kSetPlaceCall, kSetPlaceCallCode) || !is(kSearch, kSearchCode) || !is(kChooseCall, kChooseCallCode) || !is(kDrawPicture, kDrawPictureCode) || !is(kSetPicture, kSetPictureCode)) {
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
        g_own_picture = reinterpret_cast<OwnPicture>(base + kOwnPicture);
        g_set_place = reinterpret_cast<SetPlace>(base + kSetPlace);
        g_choose = reinterpret_cast<Choose>(base + kChoose);
        static Native::NearCode code{base};
        g_search = reinterpret_cast<Search>(Native::HookEntry(code, base, kSearch - Native::kEbootToExe, std::span{kSearchCode}.first(6), reinterpret_cast<void*>(&HandleSearch), "GT4's map, D-pad"));
        if (!g_search) throw std::runtime_error{"the D-pad's search cannot be changed"};
        Redirect(code, base + kChooseCall, reinterpret_cast<const void*>(&HandleChoose));
        Redirect(code, base + kSetPlaceCall, reinterpret_cast<const void*>(&HandleSetPlace));
        Redirect(code, base + kOwnPictureCall, reinterpret_cast<const void*>(&HandleOwnPicture));
        g_draw_scene = reinterpret_cast<Draw>(Native::HookEntry(code, base, kDrawScene - Native::kEbootToExe, std::span{kDrawSceneCode}.first(6), reinterpret_cast<void*>(&HandleDrawScene), "GT4's map"));
        if (g_draw_scene) std::fprintf(stderr, "[gt4 map] on\n");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gt4 map] off: %s\n", e.what());
    }
}

} // namespace Gt4Map
