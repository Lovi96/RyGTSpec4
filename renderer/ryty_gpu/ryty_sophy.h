// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-464: Gran Turismo Sophy drives the computer cars of the PS4 game (GT7 1.71 or 1.73).
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace RytySophy {

inline constexpr int kMaxCars = 20;
inline constexpr size_t kStateSize = 0x2c4;   ///< one car's state, the same layout in both games
inline constexpr size_t kSpecSize = 0x294;    ///< one car's data in the PS4 game: the start of the PS5 record
inline constexpr size_t kCommandSize = 0x24;  ///< one car's command, the same layout in both games

/// A track line as the game keeps it: x, y, z and the distance along the track for each point.
using TrackLine = std::vector<std::array<float, 4>>;

struct Track {
    TrackLine right;  ///< the edge with side 0
    TrackLine left;   ///< the edge with side 1
    TrackLine centre;
    float length = 0.0f;
    int course = -1;  ///< the game's number for this track (and layout), -1 if it could not be read
    int course_other = -1; ///< the same number from the race's second place (FIX-GT7-466)
};

/// The part that knows nothing of the running PS4 game: the PS5 program's Sophy code, loaded from the
/// player's own PS5 copy and run as it is, and the network between its input and its output code.
/// One thread at a time may use it.
class Core {
public:
    Core();
    ~Core();

    /// `ps5` is a folder with three files of the PS5 game, laid out as there: eboot.bin, contents\0\8\PMRUT and
    /// contents\9\M\6JKA3. False with `error` set if one is missing, is not the version this was written for, or
    /// cannot be read.
    bool Load(const std::filesystem::path& ps5, std::string& error);

    /// After Load: whether the agent's description lists this track (the tracks Sophy was trained on).
    bool Knows(int course) const;

    /// A new race: the track and a fresh agent.
    bool StartRace(const Track& track, std::string& error);

    /// One decision. `states`: `cars` records `state_stride` apart, `specs`: `cars` records of kSpecSize,
    /// `drive`: the cars Sophy decides for. `commands` gets one record of kCommandSize for each of them.
    bool Step(const std::uint8_t* states, size_t state_stride, const std::uint8_t* specs, int cars,
              const std::vector<int>& drive, std::uint8_t* commands, std::string& error);

    /// The network's two outputs for car `drive[i]` of the last step: steering change and pedal, -1 to 1.
    std::array<float, 2> LastOutput(size_t i) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

/// FEAT-GT7-468: how many cars Sophy drives right now, 0 with the game's own drivers. Any thread.
int DrivenCars();

/// Once, when the game's patches are applied. Does nothing unless SHADGT_GT7_SOPHY=1.
void Install(std::uint8_t* exe_base);

} // namespace RytySophy
