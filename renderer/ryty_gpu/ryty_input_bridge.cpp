// Controller input for the Ryty build: shadGT's window and input handler fill its GameController
// states (keyboard bindings and SDL gamepads), and this thread forwards them to Ryty's libScePad,
// which is what the game reads. The game's rumble and light bar requests travel back the same way.

#include <filesystem>
#include "common/ryty_config.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <nlohmann/json.hpp>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>

#include "common/logging/log.h"
#include "common/singleton.h"
#include "input/controller.h"
#include "input/input_handler.h"
#include "input/telemetry_haptics_output.h"
#include "video_core/renderdoc.h"
#include "ryty_gpu/ryty_input_bridge.h"
#include "ryty_gpu/ryty_camera.h"
#include "ryty_gpu/ryty_camera_input.h"

extern "C" void RytyReplayVideoToggle(const char* source); // GTS-015, gts_replay_video.cpp
extern "C" void RytyClipSave(const char* source);         // GTS-015

namespace {

// Mirrors Ryty's PadInputState (core/libs/prx/libScePad/include/PadState.hpp).
struct RytyPadTouchPoint {
    bool active = false;
    std::uint16_t x = 0;
    std::uint16_t y = 0;
    std::uint8_t id = 0;
};

struct RytyPadInputState {
    std::uint32_t buttons = 0;
    std::array<std::uint8_t, 4> sticks{128, 128, 128, 128};
    std::uint8_t analogButtonsL2 = 0;
    std::uint8_t analogButtonsR2 = 0;
    bool touchLeft = false;
    bool touchRight = false;
    bool hasMotion = false;
    std::array<float, 3> accel{0.0f, 9.80665f, 0.0f};
    std::array<float, 3> gyro{0.0f, 0.0f, 0.0f};
    std::array<RytyPadTouchPoint, 2> touch{};
    std::uint8_t deviceKind = 0;
};

// Mirrors Ryty's PadOutputState: what the game asked of the controller (rumble, light bar).
struct RytyPadTriggerRequest {
    bool valid = false;
    std::uint8_t effect[11]{};
    std::uint8_t fallback = 0;
    std::uint32_t mode = 0;
};

struct RytyPadOutputState {
    std::uint32_t sequence = 0;
    std::uint8_t vibrationLarge = 0;
    std::uint8_t vibrationSmall = 0;
    bool lightBarValid = false;
    std::uint8_t lightBar[3]{};
    RytyPadTriggerRequest trigger[2];
    bool triggerTouched = false;
    bool motionEnabled = true;
    int vibrationMode = 0;
};

#ifndef NDEBUG
// Test hook: RYTY_TEST_SCRIPT="50:shot;52:cross;65:shot" presses buttons and saves game-only
// screenshots at the given seconds after the renderer starts, without touching the host keyboard.
// "r2on"/"r2off" hold the accelerator (R2, fully pressed) until released.
std::atomic<std::uint32_t> g_scripted_buttons{0};
std::atomic<bool> g_scripted_r2{false};
// "steerN" holds the left stick's X axis at N (0 full left, 128 centre, 255 full right) until
// "steeroff".
std::atomic<int> g_scripted_lx{-1};

std::uint32_t ButtonFromName(std::string_view name) {
    using B = Libraries::Pad::OrbisPadButtonDataOffset;
    static const std::pair<std::string_view, B> names[] = {
        {"cross", B::Cross}, {"circle", B::Circle}, {"square", B::Square}, {"triangle", B::Triangle},
        {"options", B::Options}, {"up", B::Up}, {"down", B::Down}, {"left", B::Left}, {"right", B::Right},
        {"l1", B::L1}, {"r1", B::R1}, {"touchpad", B::TouchPad}};
    for (const auto& [key, button] : names) {
        if (key == name) return static_cast<std::uint32_t>(button);
    }
    return 0;
}

// One test-script action; `at` (seconds after the renderer started) is for the log.
void RunTestAction(const std::string& action, double at) {
        if (action == "r2on" || action == "r2off") {
            g_scripted_r2 = action == "r2on";
            LOG_INFO(Input, "Ryty test script: {} at {} s", action, at);
        } else if (action.starts_with("steer")) {
            g_scripted_lx = action == "steeroff" ? -1 : std::stoi(action.substr(5));
            LOG_INFO(Input, "Ryty test script: {} at {} s", action, at);
        } else if (action == "shot") {
            VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::GameOnly);
            LOG_INFO(Input, "Ryty test script: screenshot at {} s", at);
        } else if (action == "shotwindow") {
            // What the window shows (the splash screen, overlays), not just the game's image.
            VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::WithOverlays);
            LOG_INFO(Input, "Ryty test script: window screenshot at {} s", at);
        } else if (action.starts_with("burst") || action.starts_with("wburst")) {
            // "burstN": N screenshot requests; one is taken per frame, so N consecutive frames.
            // "wburstN" takes them of the window (splash screen and overlays included).
            const bool window = action[0] == 'w';
            const std::string count_text = action.substr(window ? 6 : 5);
            const int count = count_text.empty() ? 30 : std::stoi(count_text);
            for (int i = 0; i < count; ++i) {
                VideoCore::RequestScreenshot(window ? VideoCore::ScreenshotRequest::WithOverlays
                                                    : VideoCore::ScreenshotRequest::GameOnly);
            }
            LOG_INFO(Input, "Ryty test script: {} screenshots from {} s", count, at);
        } else if (const auto button = ButtonFromName(action); button != 0) {
            g_scripted_buttons |= button;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            g_scripted_buttons &= ~button;
            LOG_INFO(Input, "Ryty test script: pressed {} at {} s", action, at);
        }
}

void RunTestScript(std::string script) {
    const auto start = std::chrono::steady_clock::now();
    std::size_t position = 0;
    while (position < script.size()) {
        const auto end = std::min(script.find(';', position), script.size());
        const std::string step = script.substr(position, end - position);
        position = end + 1;
        const auto colon = step.find(':');
        if (colon == std::string::npos) continue;
        const double at = std::stod(step.substr(0, colon));
        const std::string action = step.substr(colon + 1);
        std::this_thread::sleep_until(start + std::chrono::milliseconds(static_cast<long long>(at * 1000)));
        RunTestAction(action, at);
    }
}

// Test hook: RYTY_TEST_SCRIPT_FILE=<file> runs every line added to the file as an action as soon
// as it appears ("cross", "shot", "r2on", ...), so a test can look at the screen before choosing
// its next press. Lines already in the file when the renderer starts run first.
void RunTestScriptFile(std::string path) {
    const auto start = std::chrono::steady_clock::now();
    std::size_t consumed = 0;
    std::string pending;
    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::ifstream file{path, std::ios::binary};
        if (!file) {
            continue;
        }
        file.seekg(0, std::ios::end);
        const auto size = static_cast<std::size_t>(file.tellg());
        if (size < consumed) {
            consumed = 0; // the file was replaced
        }
        if (size == consumed) {
            continue;
        }
        file.seekg(static_cast<std::streamoff>(consumed));
        std::string text(size - consumed, '\0');
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
        consumed = size;
        pending += text;
        for (auto newline = pending.find('\n'); newline != std::string::npos;
             newline = pending.find('\n')) {
            std::string action = pending.substr(0, newline);
            pending.erase(0, newline + 1);
            std::erase_if(action, [](char c) { return c == '\r' || c == ' ' || c == '\t'; });
            if (!action.empty()) {
                const auto now = std::chrono::steady_clock::now();
                RunTestAction(action, std::chrono::duration<double>(now - start).count());
            }
        }
    }
}

#endif

// libScePad.prx: PadPublishInput (Microsoft ABI, exported by NID).
using PublishFn = void (*)(const RytyPadInputState&);
// libScePad.prx: PadFetchOutput (Microsoft ABI, exported by NID); true when the output changed.
using FetchOutputFn = bool (*)(std::uint32_t*, RytyPadOutputState*);
// Per player (slot 0-1) versions: PadPublishInputSlot, PadFetchOutputSlot, and PadSetConnectedSlots
// (bit N: player N+1 has a controller). libSceUserService.prx: UserServiceSetPlayers logs player 2
// in and out with the same mask.
using PublishSlotFn = void (*)(int, const RytyPadInputState&);
using FetchOutputSlotFn = bool (*)(int, std::uint32_t*, RytyPadOutputState*);
using SetMaskFn = void (*)(std::uint32_t);

// GT Sport's Split Screen is for 2 players: 2 controller ports (libScePad and libSceUserService of
// RyGT take 2 as well).
constexpr int MaxPlayers = 2;

// The in-game Controllers window (ryty_controller_overlay.cpp) is open: the game gets released
// controls meanwhile.
std::atomic<bool> g_overlay_open{false};

// The game's config next to the exe (user/custom_configs/<serial>.json, GAME-005) as text.
std::string ReadGameConfig() {
    // FIX-230: Unicode and long-path safe.
    std::string text = Common::RytyReadGameConfig();
    return text;
}

// FEAT-RT-062: the controller settings both games share (user\input_config\controller.json), as text.
std::string ReadSharedControls() {
    return Common::RytyReadSharedControls();
}

// Input.keyboard_player (the launcher's Controls page): the player the keyboard controls (its
// bindings name that player); that player is logged in without a gamepad. FEAT-RT-062: from the
// shared controller settings, else the game config (a folder the launcher has not moved yet).
int KeyboardPlayer(const std::string& text) {
    const size_t key = text.find("\"keyboard_player\"");
    if (key == std::string::npos) {
        return 0;
    }
    const size_t value = text.find_first_not_of(" \t\r\n:", key + 17);
    if (value == std::string::npos || text[value] < '1' || text[value] > '0' + MaxPlayers) {
        return 0;
    }
    return text[value] - '0';
}

int KeyboardPlayer() {
    if (const int shared = KeyboardPlayer(ReadSharedControls())) {
        return shared;
    }
    const int own = KeyboardPlayer(ReadGameConfig());
    return own != 0 ? own : 1;
}

std::uint8_t ClampAxis(s32 value) {
    return static_cast<std::uint8_t>(value < 0 ? 0 : (value > 255 ? 255 : value));
}

// FEAT-GTS-436: the launcher's HD rumble & adaptive trigger settings (Input.trigger_strength and the
// other Input::Feel keys), each 0-200 with 100 when missing. Read at most once per second, so the
// sliders can be adjusted while driving without restarting the game; the telemetry haptics read
// them through Input::Feel::Get(). FEAT-RT-062: both games share them in
// user\input_config\controller.json; a key it does not have comes from the game config's Input, as
// before (a folder the launcher has not moved yet).
void ReadFeelKeys(const std::string& text, Input::Feel::Settings& read, bool (&found)[std::size(Input::Feel::Keys)]) {
    if (text.empty()) return;
    const auto config = nlohmann::json::parse(text, nullptr, false);
    if (config.is_discarded() || !config.is_object()) return;
    const auto input = config.find("Input");
    if (input == config.end() || !input->is_object()) return;
    for (size_t i = 0; i < std::size(Input::Feel::Keys); ++i) {
        if (found[i]) continue;
        const auto& key = Input::Feel::Keys[i];
        const auto value = input->find(key.name);
        if (value == input->end() || !value->is_number_integer()) continue;
        // Clamp using a wide type before conversion, including hand-edited JSON.
        read.*key.field = value->is_number_unsigned()
                              ? static_cast<unsigned>(std::min(value->get<std::uint64_t>(), std::uint64_t{200}))
                              : Input::Feel::Clamp(value->get<std::int64_t>());
        found[i] = true;
    }
}

Input::Feel::Settings FeelSettings() {
    static auto next = std::chrono::steady_clock::time_point{};
    static Input::Feel::Settings settings;
    const auto now = std::chrono::steady_clock::now();
    if (now < next) return settings;
    next = now + std::chrono::seconds(1);
    Input::Feel::Settings read;
    bool found[std::size(Input::Feel::Keys)] = {};
    ReadFeelKeys(ReadSharedControls(), read, found);
    ReadFeelKeys(ReadGameConfig(), read, found);
    settings = read;
    Input::Feel::Set(settings);
    return settings;
}

void ForwardInput() {
    HMODULE pad = GetModuleHandleA("libScePad.prx");
    const auto publish = pad ? reinterpret_cast<PublishFn>(GetProcAddress(pad, "MCBKDgnIVB8")) : nullptr;
    if (publish == nullptr) {
        LOG_ERROR(Input, "Ryty: libScePad.prx has no PadPublishInput; controller input is disabled");
        return;
    }
    const auto fetch_output =
        reinterpret_cast<FetchOutputFn>(GetProcAddress(pad, "FDjxaWJZf9Y"));
    const auto publish_slot = reinterpret_cast<PublishSlotFn>(GetProcAddress(pad, "bzBgHlPTQcw"));
    const auto fetch_output_slot =
        reinterpret_cast<FetchOutputSlotFn>(GetProcAddress(pad, "oEbP2t18XtY"));
    const auto set_pad_mask = reinterpret_cast<SetMaskFn>(GetProcAddress(pad, "WeP2kdNeVQs"));
    HMODULE user_service = GetModuleHandleA("libSceUserService.prx");
    const auto set_players =
        user_service ? reinterpret_cast<SetMaskFn>(GetProcAddress(user_service, "pupOOOgZWjs"))
                     : nullptr;
    // Players 2-4 need the per-player exports; without them only player 1 is forwarded.
    const int players = publish_slot && fetch_output_slot && set_pad_mask ? MaxPlayers : 1;
    LOG_INFO(Input, "Ryty: forwarding {} player(s){}", players,
             set_players ? "" : " (no player logins: libSceUserService.prx is older)");
    auto* controllers = Common::Singleton<Input::GameControllers>::Instance();
    std::array<RytyPadInputState, MaxPlayers> last{};
    std::array<bool, MaxPlayers> first{};
    first.fill(true);
    std::array<std::uint32_t, MaxPlayers> output_seen{};
    std::array<RytyPadOutputState, MaxPlayers> last_output{};
    std::array<u8, MaxPlayers> sent_heavy{}, sent_light{};
    std::uint32_t last_mask = ~0u;
    const int keyboard_player = players > 1 ? KeyboardPlayer() : 1;
    if (keyboard_player > 1) {
        LOG_INFO(Input, "Ryty: the keyboard controls player {}", keyboard_player);
    }
    // Holding Share/View and Options/Menu together on a controller for 0.6 s opens or closes the
    // in-game Controllers window (as F3 does).
    std::chrono::steady_clock::time_point combo_since{};
    bool combo_latched = false;
    // GTS-015, as the PS4's Share button: a short press of Share/Create alone starts or stops a
    // video recording, holding it for a second saves the last minutes as a clip.
    bool share_was_down = false;
    bool share_in_combo = false;
    std::chrono::steady_clock::time_point share_since{};
    while (true) {
        // Player 1 always plays (keyboard and first gamepad); player 2 while shadGT has a gamepad
        // in their slot (the user folder's users.json lists who player 2 is).
        std::uint32_t mask = 1u | (1u << (keyboard_player - 1));
        for (int slot = 1; slot < players; ++slot) {
            if ((*controllers)[slot]->m_sdl_gamepad != nullptr) {
                mask |= 1u << slot;
            }
        }
        if (mask != last_mask) {
            if (set_pad_mask) set_pad_mask(mask);
            if (set_players) set_players(mask);
            if (last_mask != ~0u) {
                LOG_INFO(Input, "Ryty: players with a controller: {:#x}", mask);
            }
            last_mask = mask;
        }
        bool combo = false;
        for (int slot = 0; slot < MaxPlayers; ++slot) {
            if (SDL_Gamepad* pad = (*controllers)[slot]->m_sdl_gamepad) {
                combo |= SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK) &&
                         SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START);
            }
        }
        const auto now = std::chrono::steady_clock::now();
        bool share = false;
        for (int slot = 0; slot < MaxPlayers; ++slot) {
            if (SDL_Gamepad* pad = (*controllers)[slot]->m_sdl_gamepad) {
                share |= SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK);
            }
        }
        if (share && !share_was_down) {
            share_since = now;
            share_in_combo = false;
        }
        share_in_combo |= combo;
        if (share && !share_in_combo && now - share_since >= std::chrono::milliseconds{1000}) {
            share_in_combo = true; // held: saved once, and no recording toggle on release
            RytyClipSave("Share button held");
        }
        if (!share && share_was_down && !share_in_combo &&
            now - share_since < std::chrono::milliseconds{600}) {
            RytyReplayVideoToggle("Share button");
        }
        share_was_down = share;
        if (!combo) {
            combo_since = {};
            combo_latched = false;
        } else if (combo_since == std::chrono::steady_clock::time_point{}) {
            combo_since = now;
        } else if (!combo_latched && now - combo_since >= std::chrono::milliseconds{600}) {
            combo_latched = true;
            Ryty::ToggleControllerOverlay();
        }
        const bool released = g_overlay_open.load(std::memory_order_relaxed);
        for (int slot = 0; slot < players; ++slot) {
            if (slot > 0 && (mask >> slot & 1u) == 0) {
                continue;
            }
            auto& controller = *(*controllers)[slot];
            // Rumble and light bar requests go to that player's controller, as shadGT's pad
            // library would send them (SetVibration takes the small motor first).
            RytyPadOutputState output;
            const bool changed = players > 1
                                     ? fetch_output_slot(slot, &output_seen[slot], &output)
                                     : fetch_output && fetch_output(&output_seen[slot], &output);
            if (changed) {
                auto& previous = last_output[slot];
                if (output.lightBarValid &&
                    std::memcmp(output.lightBar, previous.lightBar, sizeof(output.lightBar)) != 0) {
                    controller.SetLightBarRGB(output.lightBar[0], output.lightBar[1],
                                              output.lightBar[2]);
                }
                previous = output;
            }
            u8 heavy = last_output[slot].vibrationLarge, light = last_output[slot].vibrationSmall;
            // FIX-SGT-524: motor rumble would silence a DualSense's telemetry haptics.
            if (slot == 0 && controller.m_sdl_gamepad &&
                SDL_GetGamepadType(controller.m_sdl_gamepad) == SDL_GAMEPAD_TYPE_PS5 &&
                Input::TelemetryHaptics::PlayRumble(heavy, light)) {
                heavy = light = 0;
            }
            if (heavy != sent_heavy[slot] || light != sent_light[slot]) {
                sent_heavy[slot] = heavy;
                sent_light[slot] = light;
                const bool sent = controller.SetVibration(light, heavy);
                static int logged = 0;
                if (logged++ < 10) {
                    LOG_INFO(Input, "Ryty: player {} rumble large {} small {} -> controller ({})",
                             slot + 1, heavy, light,
                             controller.m_sdl_gamepad ? (sent ? "sent" : "refused")
                                                      : "no gamepad");
                }
            }
            // Telemetry describes the locally driven car (player 1 only). Explicit
            // game trigger commands take priority, including an explicit release.
            // SHADGT_ADAPTIVE_TRIGGERS=1 forces the effects on even with the slider at 0%.
            static const bool forced = [] {
                const char* env = std::getenv("SHADGT_ADAPTIVE_TRIGGERS");
                return env && env[0] == '1';
            }();
            auto feel = FeelSettings();
            const unsigned slider = feel.trigger;
            const unsigned strength = forced && slider == 0 ? 100 : slider;
            feel.trigger = strength;
            const auto feedback = slot == 0 ? Input::TriggerFeedback::CurrentOutput(feel)
                                           : Input::TriggerFeedback::Output{};
            u8 left_rumble = feedback.left_rumble, right_rumble = feedback.right_rumble;
            auto left = feedback.left, right = feedback.right;
            const auto& saved = last_output[slot];
            if (saved.triggerTouched) {
                std::copy_n(saved.trigger[0].effect, 11, left.begin());
                std::copy_n(saved.trigger[1].effect, 11, right.begin());
                // An untouched side is a release rather than an all-zero vendor command.
                if (!saved.trigger[0].valid) left = Input::TriggerFeedback::Vibration(0);
                if (!saved.trigger[1].valid) right = Input::TriggerFeedback::Vibration(0);
                left = Input::TriggerFeedback::ScaleEffect(left, strength);
                right = Input::TriggerFeedback::ScaleEffect(right, strength);
                left_rumble = Input::TriggerFeedback::Scale(saved.trigger[0].fallback, strength);
                right_rumble = Input::TriggerFeedback::Scale(saved.trigger[1].fallback, strength);
            }
            const char* triggers = std::getenv("SHADGT_ADAPTIVE_TRIGGERS");
            if ((triggers && triggers[0] == '0') || Input::TriggerFeedback::stopping) {
                left = right = Input::TriggerFeedback::Vibration(0);
                left_rumble = right_rumble = 0;
            }
            controller.SetTriggerFeedback(left, right, left_rumble, right_rumble);
            {
                // (diagnosis) SHADGT_ADAPTIVE_TRIGGERS_LOG=1: the trigger effects sent, at each change.
                static const bool log = [] {
                    const char* env = std::getenv("SHADGT_ADAPTIVE_TRIGGERS_LOG");
                    return env && env[0] == '1';
                }();
                static Input::TriggerFeedback::Effect logged_left{}, logged_right{};
                if (log && slot == 0 && (left != logged_left || right != logged_right)) {
                    logged_left = left;
                    logged_right = right;
                    std::fprintf(stderr,
                                 "[triggers] slot 0: L %02x %02x %02x %02x  R %02x %02x %02x %02x  "
                                 "rumble %u/%u strength %u%%%s\n",
                                 left[0], left[1], left[2], left[3], right[0], right[1], right[2],
                                 right[3], left_rumble, right_rumble, strength,
                                 saved.triggerTouched ? " (game's own command)" : "");
                }
            }
            const auto state = controller.ReadState();
            if (slot == 0) {
                DWORD foreground_pid{};
                GetWindowThreadProcessId(GetForegroundWindow(), &foreground_pid);
                Ryty::Camera::PublishStick(Ryty::Camera::NormalizeOrbitAxis(ClampAxis(state.axes[2])), Ryty::Camera::NormalizeOrbitAxis(ClampAxis(state.axes[3])), foreground_pid == GetCurrentProcessId());
            }
            RytyPadInputState input{};
            input.buttons = static_cast<std::uint32_t>(state.buttonsState);
            input.sticks = {ClampAxis(state.axes[0]), ClampAxis(state.axes[1]),
                            ClampAxis(state.axes[2]), ClampAxis(state.axes[3])};
            input.analogButtonsL2 = ClampAxis(state.axes[4]);
            input.analogButtonsR2 = ClampAxis(state.axes[5]);
            // FIX-SGT-294
            if (SDL_Gamepad* pad = controller.m_sdl_gamepad;
                pad && last_output[slot].motionEnabled &&
                SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL) &&
                SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO) &&
                SDL_GamepadSensorEnabled(pad, SDL_SENSOR_ACCEL) &&
                SDL_GamepadSensorEnabled(pad, SDL_SENSOR_GYRO)) {
                input.hasMotion = true;
                input.accel = {state.acceleration.x, state.acceleration.y, state.acceleration.z};
                input.gyro = {state.angularVelocity.x, state.angularVelocity.y,
                              state.angularVelocity.z};
            }
#ifndef NDEBUG
            if (slot == 0) {
                input.buttons |= g_scripted_buttons.load();
                if (const int lx = g_scripted_lx.load(); lx >= 0) {
                    input.sticks[0] = static_cast<std::uint8_t>(lx);
                }
                if (g_scripted_r2) {
                    input.buttons |=
                        static_cast<std::uint32_t>(Libraries::Pad::OrbisPadButtonDataOffset::R2);
                    input.analogButtonsR2 = 255;
                }
            }
#endif
            if (released) {
                input = RytyPadInputState{}; // the Controllers window is open: nothing pressed
            }
            auto& previous = last[slot];
            if (first[slot] || input.buttons != previous.buttons ||
                input.sticks != previous.sticks ||
                input.analogButtonsL2 != previous.analogButtonsL2 ||
                input.analogButtonsR2 != previous.analogButtonsR2 ||
                // FIX-SGT-294
                input.hasMotion != previous.hasMotion ||
                input.accel != previous.accel || input.gyro != previous.gyro) {
                if (players > 1) {
                    publish_slot(slot, input);
                } else {
                    publish(input);
                }
                previous = input;
                first[slot] = false;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

// Input.controller_ports (the launcher's Controller ports window): "vvvv:pppp#n" per player,
// comma separated, empty for any: the n-th connected controller with USB vendor id vvvv and
// product id pppp (hex) plays as that player.
struct PortChoice {
    int vendor = -1;
    int product = -1;
    int nth = 0;
};
std::array<PortChoice, MaxPlayers> g_ports{};
// The ports change from the in-game Controllers window while the window thread assigns gamepads.
std::mutex g_ports_mutex;

std::string PortKey(const PortChoice& port) {
    if (port.vendor < 0) {
        return {};
    }
    char key[32];
    std::snprintf(key, sizeof(key), "%04x:%04x#%d", port.vendor, port.product, port.nth);
    return key;
}

PortChoice ParsePortKey(const std::string& entry) {
    unsigned vendor = 0, product = 0;
    int nth = 0;
    if (std::sscanf(entry.c_str(), "%x:%x#%d", &vendor, &product, &nth) >= 2) {
        return {static_cast<int>(vendor), static_cast<int>(product), nth};
    }
    return {};
}

int PreferredSlot(u16 vendor, u16 product, int nth) {
    std::scoped_lock lock{g_ports_mutex};
    for (int slot = 0; slot < MaxPlayers; ++slot) {
        const auto& port = g_ports[slot];
        if (port.vendor == vendor && port.product == product && port.nth == nth) {
            return slot;
        }
    }
    return -1;
}

} // namespace

namespace Ryty {

void InstallControllerPorts() {
    const std::string text = ReadGameConfig();
    const size_t key = text.find("\"controller_ports\"");
    if (key == std::string::npos) {
        return;
    }
    const size_t open = text.find('"', text.find(':', key) + 1);
    const size_t close = open == std::string::npos ? open : text.find('"', open + 1);
    if (close == std::string::npos) {
        return;
    }
    const std::string list = text.substr(open + 1, close - open - 1);
    size_t position = 0;
    for (int slot = 0; slot < MaxPlayers && position <= list.size(); ++slot) {
        const size_t end = std::min(list.find(',', position), list.size());
        const PortChoice port = ParsePortKey(list.substr(position, end - position));
        position = end + 1;
        if (port.vendor >= 0) {
            std::scoped_lock lock{g_ports_mutex};
            g_ports[slot] = port;
            LOG_INFO(Input, "Ryty: player {} is controller {:04x}:{:04x} #{}", slot + 1,
                     port.vendor, port.product, port.nth);
        }
    }
    // Always: the in-game Controllers window can give ports later.
    Input::g_preferred_controller_slot = PreferredSlot;
}

bool ControllerOverlayOpen() {
    return g_overlay_open.load(std::memory_order_relaxed);
}

void ToggleControllerOverlay() {
    g_overlay_open = !g_overlay_open.load();
}

std::vector<ConnectedController> ListControllers() {
    std::vector<ConnectedController> list;
    auto* controllers = Common::Singleton<Input::GameControllers>::Instance();
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    if (!ids) {
        return list;
    }
    std::map<std::uint32_t, int> seen;
    for (int i = 0; i < count; ++i) {
        const u16 vendor = SDL_GetGamepadVendorForID(ids[i]);
        const u16 product = SDL_GetGamepadProductForID(ids[i]);
        const int nth = seen[(std::uint32_t{vendor} << 16) | product]++;
        ConnectedController entry;
        entry.key = PortKey({vendor, product, nth});
        const char* name = SDL_GetGamepadNameForID(ids[i]);
        entry.name = name && *name ? name : "Controller";
        for (int slot = 0; slot < MaxPlayers; ++slot) {
            SDL_Gamepad* pad = (*controllers)[slot]->m_sdl_gamepad;
            if (pad && SDL_GetGamepadID(pad) == ids[i]) {
                entry.port = slot;
            }
        }
        list.push_back(std::move(entry));
    }
    SDL_free(ids);
    // Same names get a number, as in the launcher.
    std::map<std::string, int> names;
    for (const auto& entry : list) {
        ++names[entry.name];
    }
    std::map<std::string, int> numbered;
    for (auto& entry : list) {
        if (names[entry.name] > 1) {
            entry.name += " (" + std::to_string(++numbered[entry.name]) + ")";
        }
    }
    return list;
}

std::array<std::string, 2> ControllerPortChoices() {
    std::scoped_lock lock{g_ports_mutex};
    return {PortKey(g_ports[0]), PortKey(g_ports[1])};
}

int KeyboardPlayerSetting() {
    return KeyboardPlayer();
}

void SetControllerPortChoice(int player, const std::string& key) {
    if (player < 0 || player >= MaxPlayers) {
        return;
    }
    std::string joined;
    {
        std::scoped_lock lock{g_ports_mutex};
        const PortChoice choice = ParsePortKey(key);
        // A controller plays as one player: choosing it here frees it elsewhere.
        for (int slot = 0; slot < MaxPlayers; ++slot) {
            if (slot != player && choice.vendor >= 0 && PortKey(g_ports[slot]) == key) {
                g_ports[slot] = {};
            }
        }
        g_ports[player] = choice;
        for (int slot = 0; slot < MaxPlayers; ++slot) {
            joined += (slot ? "," : "") + PortKey(g_ports[slot]);
        }
    }
    LOG_INFO(Input, "Ryty: controller ports changed in game: {}", joined);
    // Kept for the next start and the launcher (Input.controller_ports).
    if (const std::wstring file = Common::RytyGameConfigPathW(); !file.empty()) { // FIX-230
        auto config = nlohmann::json::parse(ReadGameConfig(), nullptr, false);
        if (config.is_discarded() || !config.is_object()) {
            config = nlohmann::json::object();
        }
        if (!config["Input"].is_object()) {
            config["Input"] = nlohmann::json::object();
        }
        config["Input"]["controller_ports"] = joined;
        std::ofstream out{std::filesystem::path{file}, std::ios::binary | std::ios::trunc};
        out << config.dump();
    }
    // The window thread puts every gamepad in its new port.
    SDL_Event event{};
    event.type = SDL_EVENT_CHANGE_CONTROLLER;
    SDL_PushEvent(&event);
}

void StartInputBridge() {
    std::thread(ForwardInput).detach();
#ifndef NDEBUG
    if (const char* script = std::getenv("RYTY_TEST_SCRIPT"); script != nullptr && *script != 0) {
        std::thread(RunTestScript, std::string(script)).detach();
    }
    if (const char* file = std::getenv("RYTY_TEST_SCRIPT_FILE"); file != nullptr && *file != 0) {
        std::thread(RunTestScriptFile, std::string(file)).detach();
    }
#endif
}

} // namespace Ryty
