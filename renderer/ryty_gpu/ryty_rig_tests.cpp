// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-793: checks of ryty_rig_core.h, without the game or a rig. A standalone C++20 program:
//   clang++ -std=c++20 renderer/ryty_gpu/ryty_rig_tests.cpp -o rig_tests && rig_tests
#include "ryty_rig_core.h"

#include <cstdio>
#include <cstdlib>
#include <numbers>

using namespace RytyRig;

namespace {
int g_failed = 0;
void Check(bool good, const char* what) {
    if (!good) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}
bool Near(float a, float b, float by = 0.01f) { return std::abs(a - b) <= by; }

template <class T>
void Put(Packet& p, std::size_t at, T value) { std::memcpy(p.data() + at, &value, sizeof(value)); }

// 30 m/s straight to the north (-z), level.
Packet Straight() {
    Packet p{};
    Put(p, 0, u32{0x47375330});
    Put(p, 0x10, std::array<float, 3>{0, 0, -30});
    Put(p, 0x1c, std::array<float, 4>{0, 0, 0, 1});
    Put(p, 0x3c, 6500.0f);
    Put(p, 0x44, 40.0f);
    Put(p, 0x48, 100.0f);
    Put(p, 0x4c, 30.0f);
    Put(p, 0x50, 1.8f);
    Put(p, 0x70, u32{100});
    Put(p, 0x74, std::int16_t{2});
    Put(p, 0x76, std::int16_t{5});
    Put(p, 0x78, s32{-1});
    Put(p, 0x7c, s32{92345});
    Put(p, 0x84, std::int16_t{3});
    Put(p, 0x88, u16{7000});
    Put(p, 0x8a, u16{7600});
    Put(p, 0x8e, u16{0x9});
    p[0x90] = 0xf4;
    p[0x91] = 255;
    for (unsigned i = 0; i < 4; ++i) {
        Put(p, 0xa4 + 4 * i, -100.0f);
        Put(p, 0xb4 + 4 * i, 0.3f);
        Put(p, 0xc4 + 4 * i, 0.05f);
        p[0x158 + i] = 'T';
    }
    return p;
}

void Decoding() {
    Packet p = Straight();
    Car car;
    Check(Decode(p.data(), car), "a good packet is read");
    Check(car.Driving() && Near(car.speed, 30) && Near(car.forward, 30) && Near(car.right, 0) && Near(car.up, 0),
          "straight on: all of the speed is forward");
    Check(car.gear == 4 && car.laps_done == 1 && car.laps == 5 && car.place == 3, "gear, laps, place");
    Check(car.best_lap == 0 && Near(car.last_lap, 92.345f), "no best lap is 0");
    Check(Near(car.boost, 0.8f), "boost is over the air's own pressure");
    Check(car.wheel[0] == 100 && car.slip[0] == 0 && !car.abs, "rolling wheels don't slip");
    p[0x90] = 0xf0;
    Check(Decode(p.data(), car) && car.gear == -1, "reverse");
    p[0x90] = 0xff;
    Check(Decode(p.data(), car) && car.gear == 0, "neutral");

    // A quarter turn to the right about the up axis: the car points and moves east (+x).
    const float s = std::sin(std::numbers::pi_v<float> / 4), c = std::cos(std::numbers::pi_v<float> / 4);
    Put(p, 0x1c, std::array<float, 4>{0, -s, 0, c});
    Put(p, 0x10, std::array<float, 3>{30, 0, 0});
    Decode(p.data(), car);
    Check(Near(car.yaw, std::numbers::pi_v<float> / 2) && Near(car.forward, 30), "east is 90 degrees clockwise");
    Put(p, 0x10, std::array<float, 3>{30, 0, 5});
    Decode(p.data(), car);
    Check(Near(car.right, 5) && Near(car.forward, 30), "south is on its right");
    // Nose up by 0.1 rad about the right axis; right side down about the back axis.
    Put(p, 0x1c, std::array<float, 4>{std::sin(0.05f), 0, 0, std::cos(0.05f)});
    Decode(p.data(), car);
    Check(Near(car.pitch, 0.1f) && Near(car.roll, 0), "nose up is a positive pitch");
    Put(p, 0x1c, std::array<float, 4>{0, 0, -std::sin(0.05f), std::cos(0.05f)});
    Decode(p.data(), car);
    Check(Near(car.roll, 0.1f) && Near(car.pitch, 0), "right side down is a positive roll");

    p = Straight();
    p[0x92] = 200;
    Put(p, 0xa4, -60.0f); // the left front turns at 18 m/s
    Decode(p.data(), car);
    Check(car.lock[0] > 0.3f && car.lock[1] == 0 && car.abs, "a wheel that locks under braking");
    Decode(p.data(), car, {1});
    Check(!car.abs, "no ABS effect while the game says it is not at work");
    Decode(p.data(), car, {2});
    Check(car.abs, "braking with ABS on, and a wheel slips");
    Put(p, 0xa4, -95.0f);
    Decode(p.data(), car, {2});
    Check(!car.abs, "5% is no ABS yet, whatever the game says");
    Put(p, 0xa4, -90.0f);
    Decode(p.data(), car, {2});
    Check(car.abs, "10% is");
    Put(p, 0xa4, -200.0f);
    Decode(p.data(), car);
    Check(car.slip[0] > 0.9f && car.lock[0] == 0, "a wheel that spins");

    Put(p, 0x130, std::numeric_limits<float>::quiet_NaN());
    Put(p, 0x138, -5000.0f);
    Check(Decode(p.data(), car) && car.sway == 0 && car.surge == -100, "wild numbers are held");
    Put(p, 0x4c, std::numeric_limits<float>::infinity());
    Check(!Decode(p.data(), car), "an impossible speed is no packet");
    Put(p, 0x8e, u16{0});
    Check(Decode(p.data(), car) && !car.Driving() && car.speed == 0, "but the menu after it is known, at rest");
    p[0] = 0;
    Check(!Decode(p.data(), car), "a wrong start is no packet");
}

void Moving() {
    Motion motion;
    Packet p = Straight();
    Car car;
    double now = 10;
    const auto next = [&](float z, float height, double gap) {
        Put(p, 0x0c, z);
        Put(p, 0xc4, height);
        Decode(p.data(), car);
        motion.Update(car, now += gap);
    };
    next(0, 0.05f, 1.0 / 90);
    Check(motion.sessions == 1 && motion.jumps == 1 && car.suspension_speed[0] == 0, "a session begins still");
    next(-0.333f, 0.051f, 1.0 / 90);
    Check(Near(car.suspension_speed[0], 0.09f, 0.002f) && car.suspension_speed[1] == 0, "suspension speed");
    next(-500, 0.2f, 1.0 / 90);
    Check(motion.jumps == 2 && car.suspension_speed[0] == 0, "a car put elsewhere is no bump");
    next(-501, 0.3f, 2.0);
    Check(car.suspension_speed[0] == 0, "nor is a long gap");
    Put(p, 0x8e, u16{0});
    next(-501, 0.3f, 0.01);
    Put(p, 0x8e, u16{1});
    next(-501, 0.3f, 0.01);
    Check(motion.sessions == 2, "back on track is a new session");
}

void SimHubSide() {
    Check(Crc32("123456789") == 0xcbf43926, "CRC-32");
    // tools/rig/simhub_check.ps1 has SimHub's own code read the definition and a datagram.
    Check(SimHub::GameSignature() == 2695780948u, "the game's signature");
    Check(SimHub::TelemetrySignature() == 3450655225u, "the fields' signature, as in the launcher's definition file");
    std::size_t size = SimHub::HeaderSize;
    std::size_t speed = 0, gear = 0, lock = 0;
    for (const auto& f : SimHub::Fields) {
        if (std::string_view(f.name) == "SpeedKmh") speed = size;
        if (std::string_view(f.name) == "Gear") gear = size;
        if (std::string_view(f.name) == "WheelLockFrontLeft") lock = size;
        switch (f.type) {
        case SimHub::Type::U8: size += 1; break;
        case SimHub::Type::U16: size += 2; break;
        case SimHub::Type::F64: case SimHub::Type::Text8: size += 8; break;
        default: size += 4;
        }
    }
    Packet p = Straight();
    Put(p, 0xa4, -60.0f);
    Car car;
    Decode(p.data(), car);
    SimHub::Session session{0x1122334455667788, 9, 7, 1.5, 3};
    auto d = SimHub::Datagram(car, session);
    Check(d.size() == size, "the datagram has the fields' size");
    Check(Read<u32>(d.data(), 0) == SimHub::GameSignature() && Read<u64>(d.data(), 12) == session.emitter &&
              Read<u64>(d.data(), 21) == 7 && Read<u32>(d.data(), 51) == 3,
          "the header");
    Check(d[29] == 1 && d[30] == 0 && d[40] == 1, "a running race");
    Check(Near(Read<float>(d.data(), speed), 108) && d[gear] == '4' && d[gear + 1] == 0 &&
              Read<float>(d.data(), lock) == car.lock[0],
          "each value is at its field's place");
    Put(p, 0x8e, u16{3});
    Decode(p.data(), car);
    d = SimHub::Datagram(car, session);
    Check(d[29] == 1 && d[30] == 1 && Read<float>(d.data(), speed) == 0, "paused: no wind");
    Put(p, 0x8e, u16{8}); // a replay
    Decode(p.data(), car);
    d = SimHub::Datagram(car, session);
    Check(d[29] == 0 && Read<float>(d.data(), speed) == 0, "a replay moves nothing");
}

void TunerSide() {
    // A block as Tuner lays it out, with other values between and one of a wrong type.
    std::vector<u8> block(32);
    std::vector<ScApi::Definition> made{{1, 1, "physics_running"}, {2, 1, "telemetry_emulation"}, {5, 1, "abs_active"},
                                        {40, 9, "engine_rpm"},     {90, 9, "speed"},              {7, 9, "tc_active"},
                                        {60, 4, "engine_max_rpm"}, {61, 2, "transmission_gear"}};
    for (const auto& d : made) {
        std::array<u8, 48> entry{};
        std::memcpy(entry.data(), &d.id, 2);
        std::memcpy(entry.data() + 4, &d.type, 2);
        std::memcpy(entry.data() + 12, d.name.data(), d.name.size());
        block.insert(block.end(), entry.begin(), entry.end());
    }
    const u32 offset = 32, stride = 48, count = static_cast<u32>(made.size());
    std::memcpy(block.data() + 12, &offset, 4);
    std::memcpy(block.data() + 16, &stride, 4);
    std::memcpy(block.data() + 20, &count, 4);
    const auto definitions = ScApi::Definitions(block.data(), block.size());
    Check(definitions.size() == made.size() && definitions[3].name == "engine_rpm" && definitions[3].id == 40,
          "Tuner's list");
    Check(ScApi::Definitions(block.data(), 100).size() == 1, "a cut list is read only as far as it goes");

    ScApi::Group group;
    group.Set(definitions);
    Check(group.Count() == 6, "only known names of the right type");
    const auto reg = group.Register(77);
    const u16 ids[] = {1, 5, 40, 90, 60, 61};
    Check(reg.size() == 8 + 6 + 12 && Read<u16>(reg.data(), 0) == 77 && Read<u16>(reg.data(), 4) == 0x1000 &&
              Read<u16>(reg.data(), 6) == reg.size() && Read<u16>(reg.data(), 10) == 6 &&
              std::memcmp(reg.data() + 14, ids, 12) == 0,
          "the registration, by size and then by id");
    // As sc-api's client counts: bools in whole 8 bytes, then the rest; the message has 4 more.
    const u16 expected = 8 + 2 * 4 + 2 + 1;
    Check(Read<u16>(reg.data(), 12) == expected, "the size it promises");

    Packet p = Straight();
    p[0x92] = 200;
    Put(p, 0xa4, -60.0f);
    Car car;
    Decode(p.data(), car);
    auto set = group.Update(77, car);
    Check(set.size() == 8u + 4 + expected && Read<u16>(set.data(), 4) == 0x1001 && Read<u16>(set.data(), 6) == set.size(),
          "an update has that size");
    Check(Read<u32>(set.data(), 12) == 3 && Read<float>(set.data(), 16) == 6500 && Read<float>(set.data(), 20) == 30 &&
              Read<std::int16_t>(set.data(), 24) == 7600 && set[26] == 4,
          "running, ABS, revs, speed, most revs, gear");
    Put(p, 0x8e, u16{3});
    Decode(p.data(), car);
    set = group.Update(77, car);
    Check(Read<u32>(set.data(), 12) == 0 && Read<float>(set.data(), 16) == 0 && set[26] == 0, "paused: a pedal at rest");
    const auto gone = ScApi::Group::Remove(77);
    Check(gone.size() == 14 && Read<u16>(gone.data(), 10) == 0 && Read<u16>(gone.data(), 12) == 0, "the end");

    const auto command = ScApi::RegisterCommand();
    Check(Read<s32>(command.data(), 0) == static_cast<s32>(command.size()) && command.back() == 0, "the command is whole");
    ScApi::Registered echo;
    Check(ScApi::Walk(command.data(), command.size(), echo) && echo.telemetry, "and well formed");
    ScApi::Document answer;
    answer.Add("00type", s32{2});
    answer.Add("result", s32{0});
    answer.Begin("data");
    answer.Begin("register");
    answer.Add("controller_id", s32{321});
    answer.Begin("control", true);
    answer.Add("0", "telemetry");
    const auto bytes = answer.Finish();
    ScApi::Registered got;
    Check(ScApi::Walk(bytes.data(), bytes.size(), got) && got.result == 0 && got.controller == 321 && got.telemetry,
          "Tuner's answer");
    for (std::size_t cut = 0; cut < bytes.size(); ++cut) {
        ScApi::Registered part;
        if (ScApi::Walk(bytes.data(), cut, part)) Check(false, "a cut answer is refused");
    }
    // Whatever stands in the answer, reading it stays inside.
    std::srand(1);
    for (int i = 0; i < 200000; ++i) {
        std::vector<u8> wild(bytes);
        for (int k = 0; k < 3; ++k) wild[std::rand() % wild.size()] = static_cast<u8>(std::rand());
        ScApi::Registered part;
        ScApi::Walk(wild.data(), wild.size(), part);
    }
}
} // namespace

int main(int argc, char** argv) {
    if (argc > 1) { // for simhub_check: one datagram into a file
        Packet p = Straight();
        Car car;
        Decode(p.data(), car);
        const auto d = SimHub::Datagram(car, {5, 6, 7, 1.5, 3});
        if (std::FILE* f = std::fopen(argv[1], "wb")) {
            std::fwrite(d.data(), 1, d.size(), f);
            std::fclose(f);
        }
        std::printf("%zu bytes, game %u, telemetry %u\n", d.size(), SimHub::GameSignature(), SimHub::TelemetrySignature());
        return 0;
    }
    Decoding();
    Moving();
    SimHubSide();
    TunerSide();
    std::printf(g_failed ? "%d FAILED\n" : "all good\n", g_failed);
    return g_failed != 0;
}
