// FEAT-GT7-256: GT7's pad output message to the scePadSetTriggerEffect commands PS5 GT7 sends.
#include "prx/libScePad/include/Gt7TriggerRequest.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>

static void check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "GT7 trigger request: %s\n", what);
        throw std::runtime_error(what);
    }
}

// A version 0x11 message with the ten trigger fields (u16 each, from +0x0e).
static void Message(std::uint8_t (&message)[Gt7TriggerRequest::MessageSize], std::uint16_t version,
                    const std::uint8_t (&fields)[10]) {
    std::memset(message, 0xcc, sizeof(message));
    std::memcpy(message, &version, 2);
    for (int i = 0; i < 10; ++i) {
        message[0x0e + 2 * i] = fields[i];
        message[0x0e + 2 * i + 1] = 0;
    }
}

static std::uint32_t Mode(const std::uint8_t* command) {
    std::uint32_t mode = 0;
    std::memcpy(&mode, command, 4);
    return mode;
}

int main() {
    using namespace Gt7TriggerRequest;
    std::uint8_t message[MessageSize];
    Request request;

    // Older messages carry no trigger fields.
    Message(message, 0x0e, {1, 2, 0, 3, 0, 1, 2, 0, 3, 0});
    check(!Read(message, request), "version 0xe read as having triggers");

    // Feedback on L2 (position 2, strength 5), vibration on R2 (position 3, amplitude 6, 30 Hz).
    Message(message, 0x11, {1, 2, 0, 5, 0, 3, 3, 0, 6, 30});
    check(Read(message, request), "version 0x11 not read");
    check(request.Active(), "request not active");
    std::uint8_t left[CommandSize], right[CommandSize];
    Commands(request, left, right);
    check(Mode(left) == 1 && left[8] == 2 && left[9] == 5 && left[10] == 0, "feedback command");
    check(Mode(right) == 3 && right[8] == 3 && right[9] == 6 && right[10] == 30, "vibration command");
    for (std::size_t i = 4; i < 8; ++i) check(left[i] == 0 && right[i] == 0, "reserved bytes");

    // Weapon (start, end, strength), clamped as PS5's output thread clamps it: 7, 8, 8.
    Message(message, 0x11, {2, 9, 12, 15, 99, 0, 0, 0, 0, 0});
    check(Read(message, request), "weapon not read");
    Commands(request, left, right);
    check(Mode(left) == 2 && left[8] == 7 && left[9] == 8 && left[10] == 8, "weapon clamps");
    check(Mode(right) == 0 && right[8] == 0, "R2 off");

    // Feedback and vibration clamp position to 9 and strength to 8; frequency is passed through.
    Message(message, 0x11, {1, 200, 0, 200, 0, 3, 200, 0, 200, 250});
    check(Read(message, request), "clamp message not read");
    Commands(request, left, right);
    check(left[8] == 9 && left[9] == 8, "feedback clamps");
    check(right[8] == 9 && right[9] == 8 && right[10] == 250, "vibration clamps");

    // Unknown modes are off; an all-zero request is not active.
    Message(message, 0x11, {7, 1, 1, 1, 1, 0, 0, 0, 0, 0});
    check(Read(message, request), "unknown mode message not read");
    Commands(request, left, right);
    check(Mode(left) == 0 && left[8] == 0, "unknown mode not off");
    Message(message, 0x11, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    check(Read(message, request) && !request.Active(), "all off is active");
    std::puts("GT7 trigger request: ok");
    return 0;
}
