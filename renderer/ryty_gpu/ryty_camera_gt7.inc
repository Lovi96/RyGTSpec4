// FEAT-GT7-259: GT7's driving cameras in the camera menu (F4): the field of view, height and
// distance of the cockpit, chase, bumper and bonnet views, as GT Sport's menu sets its four views.
//
// GT7's driving views are built by GTCamera::Implements::Onboard (vtable 0x5387478), whose update
// (slot +0x38, 0x1af9f80) writes them into the camera state it is handed:
//   state+0x220  eye position, three doubles (y up)
//   state+0x240  rotation, quaternion x y z w in doubles (the camera looks along -z)
//   state+0x288  focal length in mm for a 24 mm high frame: vertical angle = 2 atan(12 / focal)
//   state+0x318  the camera's work; work+0x2c is its mount on the car (CameraOnboardMount,
//                table 0x5103020), the same values as GT Sport's (its cockpit view checks 0x1a)
// The angle comes from the car's own mount table (0x1afd8c0), so it differs from car to car.
// The update returns 0 when it wrote nothing (no car, or no such mount on the car).
//
// The menu's values are applied to the state after the game's update. The chase view moves from
// the position it wrote last time, so the game's own values go back into the state before its next
// update of that state: otherwise a distance would add up from frame to frame (seen in a replay).
// Checked in the saved replay of bench-replay, where RB steps through the views.
//
// The addresses above are 1.71's. 1.73 rebuilt the update (0x1964800, slot 0x5784ba8 in the vtable
// 0x5784b70) but kept the state, the work and the mount table's values, so only the addresses and
// the update's first bytes differ (FIX-GT7-314).
namespace Gt7 {
// The converted executable keeps the title's layout at its ELF addresses + 0x10000.
constexpr std::uintptr_t ElfToRva = 0x10000;
constexpr std::uintptr_t OnboardSlot = 0x53874b0 + ElfToRva, OnboardUpdate = 0x1af9f80 + ElfToRva;
inline constexpr std::array<Validation::Signature, 1> Signatures{{
    {"GT7 onboard camera update", OnboardUpdate, {
        0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xe4,
        0xe0, 0x48, 0x81, 0xec, 0xc0, 0x04, 0x00, 0x00, 0x4c, 0x8b, 0x35, 0x41, 0x4d, 0xa7, 0x03, 0x48,
        0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7c, 0x24, 0x48, 0x49, 0x89, 0xd4, 0x49, 0x8b, 0x06, 0x48,
        0x89, 0x84, 0x24, 0xa0, 0x04, 0x00, 0x00, 0x48, 0x8b, 0x9a, 0x20, 0x03, 0x00, 0x00, 0x4c, 0x8b,
    }},
}};
inline constexpr std::array<Validation::HookSite, 1> Sites{{{OnboardSlot, OnboardUpdate}}};
inline constexpr Validation::Layout Layout{Signatures, Sites, {}};
constexpr std::uintptr_t OnboardSlot173 = 0x5784ba8 + ElfToRva, OnboardUpdate173 = 0x1964800 + ElfToRva;
inline constexpr std::array<Validation::Signature, 1> Signatures173{{
    {"GT7 1.73 onboard camera update", OnboardUpdate173, {
        0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xe4,
        0xe0, 0x48, 0x81, 0xec, 0x60, 0x05, 0x00, 0x00, 0x4c, 0x8b, 0x2d, 0xd1, 0x63, 0x03, 0x04, 0x48,
        0x89, 0xbc, 0x24, 0xb8, 0x00, 0x00, 0x00, 0x49, 0x89, 0xd4, 0x48, 0x89, 0xf3, 0x49, 0x8b, 0x45,
        0x00, 0x48, 0x89, 0x84, 0x24, 0x40, 0x05, 0x00, 0x00, 0x4c, 0x8b, 0xba, 0x20, 0x03, 0x00, 0x00,
    }},
}};
inline constexpr std::array<Validation::HookSite, 1> Sites173{{{OnboardSlot173, OnboardUpdate173}}};
inline constexpr Validation::Layout Layout173{Signatures173, Sites173, {}};
constexpr std::size_t EyeOffset = 0x220, RotationOffset = 0x240, FocalOffset = 0x288;
constexpr std::size_t WorkOffset = 0x318, StateSize = 0x328, MountOffset = 0x2c;
constexpr double Pi = 3.14159265358979323846;

// The menu's view for a mount, or Count for one the menu leaves alone (the replays' passenger view,
// INCAR1, and the other mounts).
View ViewOfMount(int mount) {
    switch (mount) {
    case 26: return View::Cockpit;          // INCAR
    case 1: case 2: return View::Chase;     // CHASE, CHASE2
    case 0: return View::Bumper;            // DRIVER
    case 6: case 7: return View::Roof;      // BONNET, ROOF: the bonnet view
    default: return View::Count;
    }
}
double FocalLength(float degrees) { return 12.0 / std::tan(degrees * Pi / 360.0); }
float Degrees(double focal) { return static_cast<float>(2.0 * std::atan(12.0 / focal) * 180.0 / Pi); }

// What the menu changed in a state: the game's values and the ones written over them. The game
// updates two states a frame; a state no longer updated gives its place to the next one.
struct Change { unsigned char* state{}; std::array<double, 4> game{}, written{}; };
std::mutex changes_mutex;
std::array<Change, 8> changes{};
std::size_t next_eviction = 0;
std::array<double, 4> Values(const unsigned char* state) {
    const auto* eye = reinterpret_cast<const double*>(state + EyeOffset);
    return {eye[0], eye[1], eye[2], *reinterpret_cast<const double*>(state + FocalOffset)};
}
void Write(unsigned char* state, const std::array<double, 4>& values) {
    auto* eye = reinterpret_cast<double*>(state + EyeOffset);
    eye[0] = values[0]; eye[1] = values[1]; eye[2] = values[2];
    *reinterpret_cast<double*>(state + FocalOffset) = values[3];
}
// Puts the game's values back if the state still holds the menu's.
void Restore(unsigned char* state) {
    std::lock_guard lock(changes_mutex);
    for (auto& change : changes) {
        if (change.state != state) continue;
        if (Values(state) == change.written) Write(state, change.game);
        change.state = nullptr;
        return;
    }
}
// After Restore, so the state has no record yet.
void Remember(unsigned char* state, const std::array<double, 4>& game) {
    std::lock_guard lock(changes_mutex);
    auto slot = std::ranges::find(changes, nullptr, &Change::state);
    if (slot == changes.end()) {
        slot = changes.begin() + next_eviction;
        next_eviction = (next_eviction + 1) % changes.size();
    }
    *slot = {state, game, Values(state)};
}
// FIX-GT7-273: pass the final driving view to temporal reconstruction and interpolation.
std::mutex view_mutex;
SceneCamera latest;
std::uint64_t sample_time{};
void PublishCamera(const unsigned char* state, View view) {
    const auto values = Values(state);
    const auto* rotation = reinterpret_cast<const double*>(state + RotationOffset);
    const auto pose = SceneCamera::FromDrivingView(values.data(), rotation, values[3], int(view));
    std::lock_guard lock(view_mutex);
    latest = pose;
    sample_time = Milliseconds();
}
using Update = std::uintptr_t(__attribute__((sysv_abi)) *)(void*, void*, unsigned char*);
Update original{}; // the game's update, set when the hook is installed
std::uintptr_t __attribute__((sysv_abi)) OnboardView(void* self, void* context, unsigned char* state) {
    const bool valid = Readable(state, StateSize);
    if (valid) Restore(state);
    const auto result = original(self, context, state);
    if (!valid || static_cast<std::uint8_t>(result) == 0) return result;
    auto* work = *reinterpret_cast<unsigned char* const*>(state + WorkOffset);
    if (!Readable(work, MountOffset + sizeof(int))) return result;
    const View view = ViewOfMount(*reinterpret_cast<const int*>(work + MountOffset));
    if (view == View::Count) return result;
    ++camera_frames;
    const auto game = Values(state);
    if (!(game[3] > 0 && std::isfinite(game[3]))) return result;
    PublishView(view);
    PublishNativeFov(view, Degrees(game[3]));
    const auto settings = Presets().Effective(0, view);
    if (settings.fov == 0 && settings.height == 0 && settings.distance == 0) {
        PublishCamera(state, view);
        return result;
    }
    if (settings.fov != 0) *reinterpret_cast<double*>(state + FocalOffset) = FocalLength(settings.fov);
    Offset(reinterpret_cast<double*>(state + EyeOffset), reinterpret_cast<const double*>(state + RotationOffset),
           settings.height, view == View::Bumper ? 0.f : settings.distance);
    Remember(state, game);
    PublishCamera(state, view);
    return result;
}
// 1.73's layout where its update is in place, or else 1.71's, whose validation then names what differs.
const Validation::Layout& LayoutOf(std::uintptr_t base, Validation::Inspect inspect) {
    const auto& update = Signatures173[0];
    const bool is173 = inspect(base, base + update.rva, update.bytes.size(), true) &&
        std::memcmp(reinterpret_cast<const void*>(base + update.rva), update.bytes.data(), update.bytes.size()) == 0;
    return is173 ? Layout173 : Layout;
}
bool InstallHooks(Validation::Inspect inspect = Validation::InspectImage, const Validation::Report& report = {}) {
    const auto& layout = LayoutOf(image, inspect);
    const auto& site = layout.sites[0];
    const std::array<Patch, 1> patches{{{site.slot, site.original, reinterpret_cast<void*>(&OnboardView)}}};
    original = reinterpret_cast<Update>(image + site.original);
    return InstallPatches(layout, patches, inspect, report);
}
} // namespace Gt7
