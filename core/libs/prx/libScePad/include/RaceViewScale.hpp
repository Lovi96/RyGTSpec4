// FEAT-GT7-258: GT7's race view field of view, as a share of the game's own.
#pragma once
#include <algorithm>
#include <cmath>

namespace Pad {

// What the renderer's camera overlay (F4) hands PadSetRaceViewFov: 100 is the game's own view,
// more sees more of the scene (wider), less sees less (closer).
constexpr float RaceViewFovGame = 100.0f;
constexpr float RaceViewFovMin = 50.0f;
constexpr float RaceViewFovMax = 150.0f;

// What PadSetRaceViewFov answers.
enum class RaceViewFov : int {
    Waiting = 0,      // the game has not set up its pad yet: the value is kept for then
    Active = 1,       // the race view follows the value
    Unavailable = 2,  // not GT7's code, or RYGT_GT7_FOV=0
};

// The factor for the race scene's projection scale. A projection scale of 1/2 shows twice the
// width and height at a given distance, so a view of percent % takes 100 / percent. Out of range
// values are bounded; anything that is not a number is the game's own view.
inline float RaceViewFactor(float percent) {
    if (!std::isfinite(percent)) return 1.0f;
    return RaceViewFovGame / std::clamp(percent, RaceViewFovMin, RaceViewFovMax);
}

}
