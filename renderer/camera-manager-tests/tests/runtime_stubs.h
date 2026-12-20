// FIX-SGT-317: the game and display queries the camera runtime calls, for the tests that build it
// without the rest of the renderer. Include once per test program, after the runtime.
#pragma once
#include <string_view>
#include "common/game_title.h"
namespace Common {
// The game the runtime runs for. Set it before the runtime's first use: the presets keep the game
// they were opened for.
inline GameTitle test_title = GameTitle::GtSport;
GameTitle CurrentGameTitle() { return test_title; }
std::string_view CurrentGameSerial() { return test_title == GameTitle::Gt7 ? "CUSA24769" : "CUSA03220"; }
} // namespace Common
namespace Vulkan {
float RytyDisplayAspect() { return 16.f / 9.f; }
bool RytyWideScene() { return false; }
bool RytyTallScreen() { return false; }
} // namespace Vulkan
