// FEAT-GT7-259: GT7's driving cameras as the onboard update's hook changes them. The game's update
// is played by Update below; no game code runs.
#include "ryty_gpu/ryty_camera_runtime.cpp"
#include "runtime_stubs.h"
#include <cstdio>
namespace Ryty::Camera { bool OverlayOpen() { return false; } }
using namespace Ryty::Camera;

constexpr double Pi = 3.14159265358979323846;
double Focal(double degrees) { return 12 / std::tan(degrees * Pi / 360); }
// The game's update: the chase view goes half way from the eye it wrote last time toward its
// target (so it reads back what it finds in the state); the other views go straight to it.
struct GameUpdate {
    std::array<double, 3> target{1, 2, 3};
    double focal = Focal(52);
    bool smooth = false;
    std::uintptr_t result = 1;
    unsigned calls = 0;
    std::array<double, 4> seen{}; // the eye and focal length the update found
} game;
std::uintptr_t __attribute__((sysv_abi)) Update(void*, void*, unsigned char* state) {
    ++game.calls;
    if (!state) return 0;
    game.seen = Gt7::Values(state);
    if (!game.result) return 0;
    auto* eye = reinterpret_cast<double*>(state + Gt7::EyeOffset);
    for (int i = 0; i < 3; ++i) eye[i] = game.smooth ? (eye[i] + game.target[i]) / 2 : game.target[i];
    *reinterpret_cast<double*>(state + Gt7::FocalOffset) = game.focal;
    return game.result;
}
// A camera state and its work, mounted on the car at `mount`, turned by `rotation` (x y z w).
struct State {
    alignas(16) std::array<unsigned char, Gt7::StateSize> bytes{};
    alignas(16) std::array<unsigned char, 0x40> work{};
    explicit State(int mount, std::array<double, 4> rotation = {0, 0, 0, 1}) {
        *reinterpret_cast<void**>(bytes.data() + Gt7::WorkOffset) = work.data();
        *reinterpret_cast<int*>(work.data() + Gt7::MountOffset) = mount;
        std::memcpy(bytes.data() + Gt7::RotationOffset, rotation.data(), sizeof(rotation));
    }
    std::array<double, 4> Values() const { return Gt7::Values(bytes.data()); }
    std::uintptr_t Frame() { return Gt7::OnboardView(nullptr, nullptr, bytes.data()); }
};
bool Near(const std::array<double, 4>& a, const std::array<double, 4>& b, double tolerance = 1e-9) {
    for (int i = 0; i < 4; ++i) if (!(std::abs(a[i] - b[i]) <= tolerance)) return false;
    return true;
}
Settings Preset(float fov, float height, float distance) {
    Settings s; s.fov = fov; s.height = height; s.distance = distance; return s;
}

int main() {
    int errors = 0;
    auto check = [&](bool ok, const char* name) { std::printf("%s %s\n", ok ? "PASS" : "FAIL", name); errors += !ok; };
    Common::test_title = Common::GameTitle::Gt7;
    Gt7::original = &Update;
    check(RaceFovMode() && Presets().ActiveGame() == Game::Gt7, "GT7 opens GT7's presets");

    const std::array<double, 4> native{1, 2, 3, Focal(52)};
    struct Mount { int mount; View view; };
    bool mapped = true;
    for (const auto [mount, view] : {Mount{26, View::Cockpit}, Mount{1, View::Chase}, Mount{2, View::Chase},
                                      Mount{0, View::Bumper}, Mount{6, View::Roof}, Mount{7, View::Roof}}) {
        State s(mount);
        mapped &= s.Frame() == 1 && CurrentView() == view && std::abs(NativeFov(view) - 52) < 1e-4f && Near(s.Values(), native);
    }
    check(mapped, "each GT7 mount is the menu's view, with the game's own angle and camera");

    Presets().SetGlobal(View::Cockpit, Preset(70, .3f, -.5f));
    State cockpit(26);
    cockpit.Frame();
    check(Near(cockpit.Values(), {1, 2.3, 3.5, Focal(70)}, 1e-6), "the cockpit view takes the menu's angle, height and distance");
    State passenger(28);
    passenger.Frame();
    check(Near(passenger.Values(), native) && CurrentView() == View::Cockpit, "the replays' passenger view is left alone");
    // Turned a quarter turn about the vertical: the camera's back is +x.
    const double half = std::sqrt(.5);
    State turned(26, {0, half, 0, half});
    turned.Frame();
    check(Near(turned.Values(), {1.5, 2.3, 3, Focal(70)}, 1e-6), "the distance moves the camera along its own view");

    Presets().SetGlobal(View::Bumper, Preset(0, .2f, 1));
    State bumper(0);
    bumper.Frame();
    check(Presets().ReadGlobal(View::Bumper).distance == 0 && Near(bumper.Values(), {1, 2.2, 3, native[3]}, 1e-6),
          "the bumper view moves up and down only, with the game's angle");

    Presets().SetGlobal(View::Chase, Preset(0, 0, -2));
    game.smooth = true;
    State chase(1), chase2(1);
    for (int i = 0; i < 60; ++i) { chase.Frame(); chase2.Frame(); }
    check(Near(game.seen, native, 1e-9) && Near(chase.Values(), {1, 2, 5, native[3]}, 1e-9) &&
          Near(chase2.Values(), {1, 2, 5, native[3]}, 1e-9),
          "the chase view's distance does not add up from frame to frame, two states updated in turn");
    std::array<double, 4> moved{9, 9, 9, native[3]};
    std::memcpy(chase.bytes.data() + Gt7::EyeOffset, moved.data(), 3 * sizeof(double));
    chase.Frame();
    check(Near(game.seen, moved), "a state the game has changed since is not overwritten with old values");

    for (int i = 0; i < 60; ++i) chase.Frame();
    Presets().SetGlobal(View::Chase, {});
    chase.Frame();
    check(Near(game.seen, native, 1e-9) && Near(chase.Values(), native, 1e-9),
          "the game's camera is back as soon as the menu's values are cleared");

    Presets().SetGlobal(View::Chase, Preset(60, .5f, 0));
    chase.Frame();
    game.result = 0;
    const auto calls = game.calls;
    check(chase.Frame() == 0 && game.calls == calls + 1 && Near(chase.Values(), game.seen) && Near(game.seen, native, 1e-9),
          "a camera the game did not write is left as the game found it");
    game.result = 1;

    game.focal = 0;
    chase.Frame();
    check(Near(chase.Values(), {1, 2, 3, 0}, 1e-9), "a state without an angle is left alone");
    game.focal = native[3];

    check(Gt7::OnboardView(nullptr, nullptr, nullptr) == 0 && game.calls > calls + 2, "an unreadable state goes to the game untouched");

    // The game updates two states a frame; split screen doubles that. The hook keeps eight.
    std::vector<std::unique_ptr<State>> many;
    for (int i = 0; i < 8; ++i) many.push_back(std::make_unique<State>(1));
    for (int i = 0; i < 60; ++i) for (auto& s : many) s->Frame();
    bool kept = true;
    for (auto& s : many) kept &= Near(s->Values(), {1, 2.5, 3, Focal(60)}, 1e-9);
    check(kept, "eight chase states updated in turn each get the game's own values back");
    std::printf("GT7 camera failures: %d\n", errors);
    return errors ? 1 : 0;
}
