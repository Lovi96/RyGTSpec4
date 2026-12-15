// FEAT-GT7-256: GT7's own adaptive trigger requests, as the PS5 version sends them.
//
// GT7 builds a pad output message for each controller (rumble, light bar and, from message version
// 0xf, the trigger request) and hands it to its pad object (vtable slot +0x18). On PS5 (PPSA01317
// 1.71, eboot 0x1b6a0) the pad object keeps the ten trigger bytes and its output thread (0x3703a0)
// turns them into scePadSetTriggerEffect (0x3706a2). The PS4 version (CUSA24769 1.71) builds the
// same message, version 0x11 with the trigger fields (converter at ELF 0x3371f90), but its pad
// object (handler at ELF 0x3350030) drops them. Decode() does what the PS5 pad object and output
// thread do with them, so the result is the command PS5 GT7 would send.
//
// The message: +0x00 u16 version, +0x02/+0x04 rumble, +0x06..+0x0c light bar and flags, then from
// +0x0e ten u16 whose low bytes are the request: for L2 then R2, mode, position, end position,
// strength (amplitude for vibration) and frequency. PS5 sends both triggers every time (mask 3),
// and the request is cleared after each send, so an absent request is "off".
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace Gt7TriggerRequest {

// scePadSetTriggerEffect's per-trigger command: u32 mode, 4 reserved bytes, 48 bytes of parameters.
constexpr std::size_t CommandSize = 56;
constexpr std::uint16_t MinVersion = 0xf;    // the first message version with the trigger fields
constexpr std::size_t FieldsOffset = 0x0e;   // ten u16 from here
constexpr std::size_t MessageSize = 0x24;    // what the message holds up to its last field

struct Request {
    std::uint8_t bytes[10]{};  // L2: mode, position, end, strength, frequency; then R2
    bool Active() const { return bytes[0] != 0 || bytes[5] != 0; }
    bool operator==(const Request& other) const { return std::memcmp(bytes, other.bytes, 10) == 0; }
    bool operator!=(const Request& other) const { return !(*this == other); }
};

// The request in a message, or false when the message is older than the trigger fields.
inline bool Read(const std::uint8_t* message, Request& request) {
    std::uint16_t version = 0;
    std::memcpy(&version, message, sizeof(version));
    if (version < MinVersion) return false;
    for (int i = 0; i < 10; ++i) request.bytes[i] = message[FieldsOffset + 2 * i];
    return true;
}

// One trigger's command as PS5 GT7's output thread builds it (0x370628..0x370ab5): modes 1
// (feedback), 2 (weapon) and 3 (vibration) with its clamps; anything else is mode 0 (off).
inline void Command(const std::uint8_t* side, std::uint8_t command[CommandSize]) {
    std::memset(command, 0, CommandSize);
    const std::uint8_t mode = side[0], position = side[1], end = side[2], strength = side[3],
                       frequency = side[4];
    std::uint8_t* data = command + 8;
    switch (mode) {
    case 1:  // feedback: start position 0-9, strength 1-8
        data[0] = std::min<std::uint8_t>(position, 9);
        data[1] = std::min<std::uint8_t>(strength, 8);
        break;
    case 2:  // weapon: start 2-7, end, strength
        data[0] = std::min<std::uint8_t>(position, 7);
        data[1] = std::min<std::uint8_t>(end, 8);
        data[2] = std::min<std::uint8_t>(strength, 8);
        break;
    case 3:  // vibration: position 0-9, amplitude 1-8, frequency as given
        data[0] = std::min<std::uint8_t>(position, 9);
        data[1] = std::min<std::uint8_t>(strength, 8);
        data[2] = frequency;
        break;
    default:
        return;  // mode 0: off
    }
    const std::uint32_t mode32 = mode;
    std::memcpy(command, &mode32, sizeof(mode32));
}

// Both commands (L2 first) for a request.
inline void Commands(const Request& request, std::uint8_t left[CommandSize],
                     std::uint8_t right[CommandSize]) {
    Command(request.bytes, left);
    Command(request.bytes + 5, right);
}

}  // namespace Gt7TriggerRequest
