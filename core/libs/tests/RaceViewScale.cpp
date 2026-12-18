#include "prx/libScePad/include/RaceViewScale.hpp"
#include <limits>
#include <stdexcept>
static void check(bool condition) {
    if (!condition)
        throw std::runtime_error("race view scale regression");
}
int main() {
    using Pad::RaceViewFactor;
    // The game's own view leaves the projection scale exactly as it is.
    check(RaceViewFactor(100.0f) == 1.0f);
    // A wider view shrinks the projection scale, a closer one grows it.
    check(RaceViewFactor(125.0f) == 0.8f);
    check(RaceViewFactor(50.0f) == 2.0f);
    check(RaceViewFactor(150.0f) < RaceViewFactor(125.0f));
    // Out of range values are bounded.
    check(RaceViewFactor(10.0f) == RaceViewFactor(Pad::RaceViewFovMin));
    check(RaceViewFactor(0.0f) == RaceViewFactor(Pad::RaceViewFovMin));
    check(RaceViewFactor(-80.0f) == RaceViewFactor(Pad::RaceViewFovMin));
    check(RaceViewFactor(1000.0f) == RaceViewFactor(Pad::RaceViewFovMax));
    // Not a number: the game's own view.
    check(RaceViewFactor(std::numeric_limits<float>::quiet_NaN()) == 1.0f);
    check(RaceViewFactor(std::numeric_limits<float>::infinity()) == 1.0f);
    check(RaceViewFactor(-std::numeric_limits<float>::infinity()) == 1.0f);
    return 0;
}
