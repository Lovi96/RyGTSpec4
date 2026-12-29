// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GTS-436: plays telemetry_haptics.h's effects on a USB DualSense's actuators.
#pragma once
#include <cstdint>

namespace Input::TelemetryHaptics {
// Called with each Simulator Interface packet (GT Sport's and GT7's telemetry hook). The first
// call starts looking for a DualSense sound card. Strength comes from the launcher's HD rumble
// settings (Input::Feel); 0 silences an effect.
void Publish(const std::uint8_t* packet);

// FIX-SGT-524: takes over the game's own rumble (0-255 each) while driving with the effects above
// playing; the DualSense's motors must then stay off, because they silence the actuators' sound.
// False when the motors have to play it.
bool PlayRumble(std::uint8_t heavy, std::uint8_t light);
} // namespace Input::TelemetryHaptics
