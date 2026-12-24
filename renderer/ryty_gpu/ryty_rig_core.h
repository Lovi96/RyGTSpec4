// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-793: the car's data for a sim rig's programs (ryty_rig.h): the game's Simulator Interface
// packet in plain units, and the two forms RyGT sends it in: SimHub's "external sim" datagram and the
// messages of Simucube Tuner's open sc-api (telemetry for the ActivePedal's own effects). Nothing here
// needs the game or Windows (ryty_rig_tests.cpp).
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace RytyRig {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;

// GT7 1.71 and 1.73 fill this much for every update: its type "C" packet, before it is encrypted.
constexpr std::size_t PacketSize = 0x170;
using Packet = std::array<u8, PacketSize>;

template <class T>
T Read(const u8* data, std::size_t offset) {
    T value;
    std::memcpy(&value, data + offset, sizeof(value));
    return value;
}

// The player's car. Metres, seconds, radians; wheels are FL FR RL RR.
struct Car {
    bool on_track{};  // the player's race, practice or time trial; false in menus and replays
    bool paused{}, loading{};
    bool abs{}, tc{};
    u32 packet{};
    float rpm{}, shift_rpm{}, max_rpm{};
    float speed{};         // what the speedometer shows
    float ground_speed{};  // how fast the car moves
    float boost{};         // bar above the air's own pressure
    float fuel{}, fuel_max{};
    int gear{};            // -1 reverse, 0 neutral, 1..
    int laps_done{}, laps{}, place{};
    float lap_time{}, last_lap{}, best_lap{}; // 0 = none
    float throttle{}, brake{}, clutch{}, handbrake{};
    float steering{};      // + right
    float surge{}, sway{}, heave{};                 // m/s^2: + forward, + right, + up; no gravity
    float forward{}, right{}, up{};                 // the car's own velocity
    float yaw{}, pitch{}, roll{};                   // + clockwise from above, + nose up, + right side down
    float yaw_rate{}, pitch_rate{}, roll_rate{};    // the same directions
    std::array<float, 3> position{};
    std::array<float, 4> wheel{};       // rad/s, + rolling forward
    std::array<float, 4> slip{};        // 0 none, 1 complete: locked or spinning
    std::array<float, 4> lock{};        // the locked part of it
    std::array<float, 4> suspension{};  // the wheel's height against the body, m
    std::array<float, 4> suspension_speed{}; // m/s (Motion fills it)
    std::array<float, 4> tyre_heat{};   // C
    std::array<char, 4> surface{};      // T tarmac, C kerb, D dirt, G grass, S sand, s snow

    // The rig may move: the player is driving and the game runs.
    bool Driving() const { return on_track && !paused && !loading; }
};

// What the game knows of the driving aids beyond the packet (ryty_rig.cpp).
struct Aids {
    int abs = -1; // 0 off, 1 ready, 2 braking with it, -1 unknown
};

inline float Bounded(float value, float most) {
    return std::isfinite(value) ? std::clamp(value, -most, most) : 0.0f;
}

inline bool Decode(const u8* data, Car& car, const Aids& aids = {}) {
    if (Read<u32>(data, 0) != 0x47375330) return false;
    car = {};
    // The state first: without a car the game clears the flags only, the other values stay as they were.
    const u16 flags = Read<u16>(data, 0x8e);
    car.on_track = flags & 1;
    car.paused = flags & 2;
    car.loading = flags & 4;
    float speed = Read<float>(data, 0x4c), rpm = Read<float>(data, 0x3c);
    if (!std::isfinite(speed) || std::abs(speed) > 250 || !std::isfinite(rpm) || rpm < 0 || rpm > 40000) {
        if (car.Driving()) return false;
        speed = rpm = 0;
    }
    car.tc = flags & 0x800;
    car.packet = Read<u32>(data, 0x70);
    car.rpm = rpm;
    car.shift_rpm = Read<u16>(data, 0x88);
    car.max_rpm = Read<u16>(data, 0x8a);
    car.speed = std::abs(speed);
    car.boost = std::max(0.0f, Bounded(Read<float>(data, 0x50), 20) - 1);
    car.fuel = std::max(0.0f, Bounded(Read<float>(data, 0x44), 1000));
    car.fuel_max = std::max(0.0f, Bounded(Read<float>(data, 0x48), 1000));
    const int gear = data[0x90] & 15;
    car.gear = gear == 15 ? 0 : gear == 0 ? -1 : gear;
    car.laps_done = std::max<int>(0, Read<std::int16_t>(data, 0x74) - 1);
    car.laps = Read<std::int16_t>(data, 0x76);
    car.place = std::max<int>(0, Read<std::int16_t>(data, 0x84));
    const auto seconds = [&](std::size_t offset) {
        return std::max(0, Read<s32>(data, offset)) / 1000.0f;
    };
    car.best_lap = seconds(0x78);
    car.last_lap = seconds(0x7c);
    car.lap_time = seconds(0x15c);
    car.throttle = data[0x91] / 255.0f;
    car.brake = data[0x92] / 255.0f;
    car.clutch = std::clamp(Bounded(Read<float>(data, 0xf4), 1), 0.0f, 1.0f);
    car.handbrake = flags & 0x40 ? 1.0f : 0.0f;
    car.steering = Bounded(Read<float>(data, 0x128), 30);

    // Crashes and resets can give any number: more than about 10 g is of no use to a rig.
    car.surge = Bounded(Read<float>(data, 0x138), 100);
    car.sway = Bounded(Read<float>(data, 0x130), 100);
    car.heave = Bounded(Read<float>(data, 0x134), 100);

    // The car's axes are right, up and back; the quaternion (x y z w) turns them into the world's.
    const float x = Read<float>(data, 0x1c), y = Read<float>(data, 0x20), z = Read<float>(data, 0x24),
                w = Read<float>(data, 0x28);
    const float length = x * x + y * y + z * z + w * w;
    std::array<float, 3> velocity{};
    for (unsigned i = 0; i < 3; ++i) {
        velocity[i] = Bounded(Read<float>(data, 0x10 + 4 * i), 250);
        car.position[i] = Bounded(Read<float>(data, 0x04 + 4 * i), 1e6f);
    }
    car.ground_speed = std::hypot(velocity[0], velocity[1], velocity[2]);
    if (std::isfinite(length) && length > 0.5f && length < 1.5f) {
        const std::array<float, 3> right{1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w)},
            up{2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w)},
            back{2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y)};
        const auto along = [&](const std::array<float, 3>& axis) {
            return velocity[0] * axis[0] + velocity[1] * axis[1] + velocity[2] * axis[2];
        };
        car.forward = -along(back);
        car.right = along(right);
        car.up = along(up);
        car.yaw = std::atan2(-back[0], back[2]); // north is -z, east +x
        car.pitch = std::asin(std::clamp(-back[1], -1.0f, 1.0f));
        car.roll = std::atan2(-right[1], up[1]);
    }
    car.pitch_rate = Bounded(Read<float>(data, 0x2c), 50);
    car.yaw_rate = -Bounded(Read<float>(data, 0x30), 50);
    car.roll_rate = -Bounded(Read<float>(data, 0x34), 50);

    for (unsigned i = 0; i < 4; ++i) {
        const float omega = -Bounded(Read<float>(data, 0xa4 + 4 * i), 2000),
                    radius = std::clamp(Bounded(Read<float>(data, 0xb4 + 4 * i), 2), 0.0f, 2.0f);
        car.wheel[i] = omega;
        car.suspension[i] = Bounded(Read<float>(data, 0xc4 + 4 * i), 2);
        car.tyre_heat[i] = Bounded(Read<float>(data, 0x60 + 4 * i), 1000);
        car.surface[i] = static_cast<char>(data[0x158 + i]);
        if (car.speed < 3 || radius < 0.05f) continue;
        // Against the speedometer, which counts the same way as the wheels. Up to 4% is only the
        // tyre's give and the different ways round a corner.
        const float ratio = std::abs(omega) * radius / car.speed;
        car.lock[i] = std::clamp((1 - ratio - 0.04f) / 0.96f, 0.0f, 1.0f);
        car.slip[i] = std::max(car.lock[i], std::clamp((ratio - 1.04f) / 0.96f, 0.0f, 1.0f));
    }
    // The game's own state says "at work" from the first touch of the brake, so the wheels decide: at 8% slower
    // than the road (lock 0.04) the car brakes no harder any more (measured: 16 m/s2, on dry tarmac).
    car.abs = (aids.abs < 0 || aids.abs == 2) && car.brake > 0.1f && car.speed > 3 &&
              *std::max_element(car.lock.begin(), car.lock.end()) > 0.04f;
    return true;
}

// A car with no data to act on: everything zero.
inline Car Still(const Car& from) {
    Car car;
    car.on_track = from.on_track;
    car.paused = from.paused;
    car.loading = from.loading;
    car.packet = from.packet;
    return car;
}

// What needs more than one packet: suspension speed, new sessions and jumps of the car.
class Motion {
public:
    u32 sessions{}; // counts up when the player gets on track
    u32 jumps{};    // counts up when the car was put somewhere else

    // now: seconds, any start.
    void Update(Car& car, double now) {
        const double gap = now - time;
        if (car.on_track && !before.on_track) {
            ++sessions;
            ++jumps;
            have = false;
        }
        if (have && car.Driving() && gap > 0 && gap < 0.25) {
            // The pictures' own unevenness is not the wheel's: the step is the usual one.
            step += (static_cast<float>(gap) - step) * (step > 0 ? 0.05f : 1.0f);
            float moved = 0;
            for (unsigned i = 0; i < 3; ++i) moved += std::pow(car.position[i] - before.position[i], 2.0f);
            const float most = 3 + 2 * static_cast<float>(gap) * std::max(car.ground_speed, before.ground_speed);
            if (std::sqrt(moved) > most) {
                ++jumps;
            } else {
                for (unsigned i = 0; i < 4; ++i)
                    car.suspension_speed[i] =
                        std::clamp((car.suspension[i] - before.suspension[i]) / std::max(step, 0.004f), -5.0f, 5.0f);
            }
        }
        have = car.Driving();
        before = car;
        time = now;
    }

private:
    Car before{};
    double time{};
    float step{};
    bool have{};
};

// ---- SimHub: its "external sim" interface (manual.simhubdash.com/external-sim-integration) ----

inline u32 Crc32(std::string_view text) {
    u32 crc = ~0u;
    for (const char c : text) {
        crc ^= static_cast<u8>(c);
        for (int i = 0; i < 8; ++i) crc = crc >> 1 ^ (crc & 1 ? 0xedb88320u : 0);
    }
    return ~crc;
}

namespace SimHub {

// This game's name in SimHub, for good. The launcher's definition file (loader/RigPrograms.cs) has the same.
constexpr std::string_view Id = "b6d0a3b4-5a0e-4c0c-9d5b-7a1f5e7c1071";
constexpr u16 DefaultPort = 33760;
constexpr std::size_t HeaderSize = 55;

enum class Type { U8 = 2, U16 = 4, S32 = 5, U32 = 6, F32 = 8, F64 = 9, Text8 = 10 };

// SimHub's standard fields: name in the definition file, its number, its type.
struct Field {
    const char* name;
    int id;
    Type type;
};
inline constexpr Field Fields[] = {
    {"YawDegrees", 0, Type::F32},
    {"PitchDegrees", 1, Type::F32},
    {"RollDegrees", 2, Type::F32},
    {"YawRateDegreesPerSecond", 3, Type::F32},
    {"PitchRateDegreesPerSecond", 4, Type::F32},
    {"RollRateDegreesPerSecond", 5, Type::F32},
    {"LocalSurgeMs2", 6, Type::F32},
    {"LocalSwayMs2", 7, Type::F32},
    {"LocalHeaveMs2", 8, Type::F32},
    {"LocalVelocityForwardMps", 9, Type::F32},
    {"LocalVelocityLateralMps", 10, Type::F32},
    {"LocalVelocityUpMps", 11, Type::F32},
    {"SpeedKmh", 16, Type::F32},
    {"GroundSpeedKmh", 17, Type::F32},
    {"EngineStarted", 24, Type::U8},
    {"EngineRpm", 25, Type::F32},
    {"EngineMaxRpm", 26, Type::F32},
    {"EngineShiftRpm", 27, Type::F32},
    {"TurboPressureBar", 29, Type::F32},
    {"Throttle", 31, Type::F32},
    {"Brake", 32, Type::F32},
    {"Clutch", 33, Type::F32},
    {"SteeringWheelAngleDegrees", 137, Type::F32},
    {"Handbrake", 34, Type::F32},
    {"Gear", 38, Type::Text8},
    {"CompletedLaps", 49, Type::U32},
    {"TotalLaps", 50, Type::S32},
    {"RacePosition", 51, Type::S32},
    {"CurrentLapTime", 52, Type::F64},
    {"LastLapTimeSeconds", 53, Type::F64},
    {"BestLapTimeSeconds", 54, Type::F64},
    {"Fuel", 61, Type::F32},
    {"MaxFuel", 62, Type::F32},
    {"WheelSlipFrontLeft", 71, Type::F32},
    {"WheelSlipFrontRight", 72, Type::F32},
    {"WheelSlipRearLeft", 73, Type::F32},
    {"WheelSlipRearRight", 74, Type::F32},
    {"SuspensionVelocityFrontLeftMps", 75, Type::F32},
    {"SuspensionVelocityFrontRightMps", 76, Type::F32},
    {"SuspensionVelocityRearLeftMps", 77, Type::F32},
    {"SuspensionVelocityRearRightMps", 78, Type::F32},
    {"TyreContactSurfaceFrontLeft", 83, Type::U16},
    {"TyreContactSurfaceFrontRight", 84, Type::U16},
    {"TyreContactSurfaceRearLeft", 85, Type::U16},
    {"TyreContactSurfaceRearRight", 86, Type::U16},
    {"TyreTemperatureFrontLeft", 95, Type::F32},
    {"TyreTemperatureFrontRight", 96, Type::F32},
    {"TyreTemperatureRearLeft", 97, Type::F32},
    {"TyreTemperatureRearRight", 98, Type::F32},
    {"AbsActive", 115, Type::U8},
    {"TcActive", 117, Type::U8},
    {"WheelLockFrontLeft", 132, Type::F32},
    {"WheelLockFrontRight", 133, Type::F32},
    {"WheelLockRearLeft", 134, Type::F32},
    {"WheelLockRearRight", 135, Type::F32},
};

// SimHub makes both numbers from the definition file and takes no datagram with others.
inline u32 GameSignature() { return Crc32(Id); }
inline u32 TelemetrySignature() {
    std::string text = "ProtocolVersion:1";
    for (const Field& field : Fields) {
        text += "|Standard;" + std::to_string(field.id) + ";";
        text += field.type == Type::Text8 ? std::string("s:8")
                                          : "n:" + std::to_string(static_cast<int>(field.type));
    }
    return Crc32(text);
}

inline u16 Surface(char kind) {
    switch (kind) {
    case 'T': case 's': return 1; // its usual road; snow has no number of its own
    case 'C': return 2;
    case 'G': return 4;
    case 'D': case 'S': return 8;
    default: return 0;
    }
}

struct Session {
    u64 emitter{}, id{};
    u64 packets{};
    double seconds{};
    u32 jumps{};
};

inline std::vector<u8> Datagram(const Car& real, const Session& session) {
    std::vector<u8> out;
    out.reserve(320);
    const auto put = [&](auto value) {
        const auto* bytes = reinterpret_cast<const u8*>(&value);
        out.insert(out.end(), bytes, bytes + sizeof(value));
    };
    static const u32 game = GameSignature(), telemetry = TelemetrySignature();
    put(game);
    put(telemetry);
    put(u16{1}); // the definition's LayoutMajorVersion and LayoutMinorVersion
    put(u16{0});
    put(session.emitter);
    put(u8{0});
    put(session.packets);
    put(u8{real.on_track && !real.loading});
    put(u8{real.paused});
    put(session.id);
    put(u8{0});            // a replay
    put(u8{real.on_track}); // the player drives
    put(u8{0});            // the computer drives
    put(u8{0});            // a spectator
    put(session.seconds);
    put(session.jumps);

    const Car car = real.Driving() ? real : Still(real);
    constexpr float Degrees = 57.29577951f;
    const float heading = car.yaw * Degrees;
    put(heading < 0 ? heading + 360 : heading);
    put(-car.pitch * Degrees); // SimHub: + nose down
    put(car.roll * Degrees);
    put(car.yaw_rate * Degrees);
    put(-car.pitch_rate * Degrees);
    put(car.roll_rate * Degrees);
    put(car.surge);
    put(car.sway);
    put(car.heave);
    put(car.forward);
    put(car.right);
    put(car.up);
    put(car.speed * 3.6f);
    put(car.ground_speed * 3.6f);
    put(u8{car.rpm > 0});
    put(car.rpm);
    put(car.max_rpm);
    put(car.shift_rpm);
    put(car.boost);
    put(car.throttle);
    put(car.brake);
    put(car.clutch);
    put(car.steering * Degrees);
    put(car.handbrake);
    std::array<char, 8> gear{};
    const std::string name = car.gear < 0 ? "R" : car.gear == 0 ? "N" : std::to_string(car.gear);
    std::copy_n(name.begin(), std::min<std::size_t>(name.size(), 7), gear.begin());
    put(gear);
    put(static_cast<u32>(car.laps_done));
    put(s32{car.laps > 0 ? car.laps : -1});
    put(s32{car.place});
    put(double{car.lap_time});
    put(double{car.last_lap});
    put(double{car.best_lap});
    put(car.fuel);
    put(car.fuel_max);
    for (const float v : car.slip) put(v);
    for (const float v : car.suspension_speed) put(v);
    for (const char v : car.surface) put(Surface(v));
    for (const float v : car.tyre_heat) put(v);
    put(u8{car.abs});
    put(u8{car.tc});
    for (const float v : car.lock) put(v);
    return out;
}

} // namespace SimHub

// ---- Simucube Tuner's sc-api (github.com/Simucube/sc-api, MIT; written from its protocol headers) ----

namespace ScApi {

constexpr const char* CoreName = "$sc-api-core$";
constexpr std::size_t CoreSize = 4096;
constexpr u32 TelemetryBlock = 0x78d38efb;
constexpr u32 Active = 2, SessionActive = 1;

enum class Type : u8 { Bool = 1, I8 = 2, I16 = 4, F32 = 9 };

inline float Rpm(float rpm) { return std::clamp(rpm, 0.0f, 32767.0f); }

// The values sent, by Tuner's own names; those it doesn't have are left out.
struct Value {
    const char* name;
    Type type;
    float (*of)(const Car&);
};
inline constexpr Value Values[] = {
    {"physics_running", Type::Bool, [](const Car& c) { return c.Driving() ? 1.0f : 0.0f; }},
    {"engine_running", Type::Bool, [](const Car& c) { return c.rpm > 0 ? 1.0f : 0.0f; }},
    {"abs_active", Type::Bool, [](const Car& c) { return c.abs ? 1.0f : 0.0f; }},
    {"tc_active", Type::Bool, [](const Car& c) { return c.tc ? 1.0f : 0.0f; }},
    {"engine_rpm", Type::F32, [](const Car& c) { return c.rpm; }},
    {"speed", Type::F32, [](const Car& c) { return c.speed; }},
    {"throttle_input", Type::F32, [](const Car& c) { return c.throttle; }},
    {"brake_input", Type::F32, [](const Car& c) { return c.brake; }},
    {"wheel_ang_vel_fl", Type::F32, [](const Car& c) { return c.wheel[0]; }},
    {"wheel_ang_vel_fr", Type::F32, [](const Car& c) { return c.wheel[1]; }},
    {"wheel_ang_vel_rl", Type::F32, [](const Car& c) { return c.wheel[2]; }},
    {"wheel_ang_vel_rr", Type::F32, [](const Car& c) { return c.wheel[3]; }},
    // Forward, left, up.
    {"local_velocity_x", Type::F32, [](const Car& c) { return c.forward; }},
    {"local_velocity_y", Type::F32, [](const Car& c) { return -c.right; }},
    {"local_velocity_z", Type::F32, [](const Car& c) { return c.up; }},
    {"local_acceleration_x", Type::F32, [](const Car& c) { return c.surge; }},
    {"local_acceleration_y", Type::F32, [](const Car& c) { return -c.sway; }},
    {"local_acceleration_z", Type::F32, [](const Car& c) { return c.heave; }},
    {"local_rotation_yaw", Type::F32, [](const Car& c) { return c.yaw < 0 ? c.yaw + 6.2831853f : c.yaw; }},
    {"local_rotation_pitch", Type::F32, [](const Car& c) { return c.pitch; }},
    {"local_rotation_roll", Type::F32, [](const Car& c) { return c.roll; }},
    {"local_angular_velocity_yaw", Type::F32, [](const Car& c) { return c.yaw_rate; }},
    {"local_angular_velocity_pitch", Type::F32, [](const Car& c) { return c.pitch_rate; }},
    {"local_angular_velocity_roll", Type::F32, [](const Car& c) { return c.roll_rate; }},
    {"engine_max_rpm", Type::I16, [](const Car& c) { return Rpm(c.max_rpm); }},
    {"shift_light_start_rpm", Type::I16, [](const Car& c) { return Rpm(c.shift_rpm); }},
    {"shift_light_end_rpm", Type::I16, [](const Car& c) { return Rpm(c.max_rpm); }},
    {"transmission_gear", Type::I8, [](const Car& c) { return static_cast<float>(c.gear); }},
};

struct Definition {
    u16 id{};
    u16 type{};
    std::string name;
};

// The values both sides know, in the order the protocol wants: by size (bools, 32, 16, 8 bits), then id.
class Group {
public:
    void Set(const std::vector<Definition>& definitions) {
        entries.clear();
        for (const Value& value : Values)
            for (const Definition& d : definitions)
                if (d.id && d.name == value.name && d.type == static_cast<u16>(value.type)) {
                    entries.push_back({d.id, &value});
                    break;
                }
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
            const int x = Order(a.value->type), y = Order(b.value->type);
            return x != y ? x < y : a.id < b.id;
        });
    }
    std::size_t Count() const { return entries.size(); }

    std::vector<u8> Register(u16 controller) const {
        const std::size_t size = Payload({}).size() - 4;
        std::vector<u8> out;
        Put(out, u16{GroupId});
        Put(out, static_cast<u16>(entries.size()));
        Put(out, static_cast<u16>(entries.empty() ? 0 : size));
        for (const Entry& e : entries) Put(out, e.id);
        return Action(controller, 0x1000, out);
    }
    std::vector<u8> Update(u16 controller, const Car& real) const {
        return Action(controller, 0x1001, Payload(real.Driving() ? real : Still(real)));
    }
    static std::vector<u8> Remove(u16 controller) { return Group{}.Register(controller); }

private:
    static constexpr u16 GroupId = 1;
    struct Entry {
        u16 id;
        const Value* value;
    };
    std::vector<Entry> entries;

    static int Order(Type type) {
        return type == Type::Bool ? 0 : type == Type::F32 ? 2 : type == Type::I16 ? 3 : 4;
    }
    template <class T>
    static void Put(std::vector<u8>& out, T value) {
        const auto* bytes = reinterpret_cast<const u8*>(&value);
        out.insert(out.end(), bytes, bytes + sizeof(value));
    }
    static std::vector<u8> Action(u16 controller, u16 action, const std::vector<u8>& payload) {
        std::vector<u8> out;
        Put(out, controller);
        Put(out, u16{0});
        Put(out, action);
        Put(out, static_cast<u16>(8 + payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    }
    std::vector<u8> Payload(const Car& car) const {
        std::vector<u8> out;
        Put(out, u16{GroupId});
        Put(out, u16{0});
        u32 word = 0;
        unsigned bits = 0;
        for (const Entry& e : entries)
            if (e.value->type == Type::Bool) word |= (e.value->of(car) != 0 ? 1u : 0u) << bits++;
        if (bits) Put(out, word); // fewer than 32
        while (out.size() % 8) out.push_back(0);
        for (const Entry& e : entries) {
            const float v = e.value->of(car);
            if (e.value->type == Type::F32) Put(out, v);
            else if (e.value->type == Type::I16) Put(out, static_cast<std::int16_t>(v));
            else if (e.value->type == Type::I8) Put(out, static_cast<std::int8_t>(v));
        }
        // sc-api's own client sends four bytes more than it fills, and registers that size.
        out.resize(out.size() + 4);
        return out;
    }
};

// Just enough BSON for the one command RyGT sends.
class Document {
public:
    Document() { Open(); }
    void Add(std::string_view key, std::string_view value) {
        Key(2, key);
        Number(static_cast<s32>(value.size() + 1));
        Text(value);
    }
    void Add(std::string_view key, s32 value) { Key(16, key); Number(value); }
    void Add(std::string_view key, std::int64_t value) { Key(18, key); Number(value); }
    void Begin(std::string_view key, bool array = false) { Key(array ? 4 : 3, key); Open(); }
    void End() {
        out.push_back(0);
        const s32 size = static_cast<s32>(out.size() - starts.back());
        std::memcpy(out.data() + starts.back(), &size, 4);
        starts.pop_back();
    }
    std::vector<u8> Finish() {
        while (!starts.empty()) End();
        return std::move(out);
    }

private:
    std::vector<u8> out;
    std::vector<std::size_t> starts;
    void Open() { starts.push_back(out.size()); Number(s32{0}); }
    void Text(std::string_view text) { out.insert(out.end(), text.begin(), text.end()); out.push_back(0); }
    void Key(u8 type, std::string_view key) { out.push_back(type); Text(key); }
    template <class T> void Number(T value) {
        const auto* bytes = reinterpret_cast<const u8*>(&value);
        out.insert(out.end(), bytes, bytes + sizeof(value));
    }
};

inline std::vector<u8> RegisterCommand() {
    Document d;
    d.Add("00type", s32{1});
    d.Add("service", "core");
    d.Begin("cmd");
    d.Begin("register");
    d.Add("id", "rygt");
    d.Add("name", "Gran Turismo 7 (RyGT)");
    d.Add("protocol_version", std::int64_t{0x00010000});
    d.Add("core_version_major", s32{0}); // the sc-api version this was written from
    d.Add("core_version_minor", s32{3});
    d.Add("core_version_patch", s32{0});
    d.Begin("metadata");
    d.Add("type", "simulator");
    d.End();
    d.Begin("control", true);
    d.Add("0", "telemetry");
    d.End();
    return d.Finish();
}

// The answer to it: {result: 0, data: {register: {controller_id, control: [..]}}}.
struct Registered {
    s32 result = -1;
    s32 controller{};
    bool telemetry{};
};
inline bool Walk(const u8* data, std::size_t size, Registered& out, int depth = 0) {
    if (size < 5 || depth > 8) return false;
    const s32 total = Read<s32>(data, 0);
    if (total < 5 || static_cast<std::size_t>(total) > size) return false;
    const std::size_t end = static_cast<std::size_t>(total) - 1;
    std::size_t at = 4;
    while (at < end) {
        const u8 type = data[at++];
        const auto* stop = static_cast<const u8*>(std::memchr(data + at, 0, end - at));
        if (!stop) return false;
        const std::string_view key(reinterpret_cast<const char*>(data + at), stop - (data + at));
        at = static_cast<std::size_t>(stop - data) + 1;
        const std::size_t left = end - at;
        std::size_t length = 0;
        switch (type) {
        case 1: case 17: case 18: length = 8; break;
        case 8: length = 1; break;
        case 10: break;
        case 16: length = 4; break;
        case 2: case 3: case 4: case 5: {
            if (left < 4) return false;
            const s32 n = Read<s32>(data, at);
            if (n < 0 || static_cast<std::size_t>(n) > left) return false;
            length = type == 2 ? 4 + static_cast<std::size_t>(n) : type == 5 ? 5 + static_cast<std::size_t>(n)
                                                                            : static_cast<std::size_t>(n);
            break;
        }
        default: return false;
        }
        if (length > left) return false;
        if (type == 3 || type == 4) {
            if (!Walk(data + at, length, out, depth + 1)) return false;
        } else if (type == 16 || type == 18) {
            const s32 n = Read<s32>(data, at);
            if (key == "result" && depth == 0) out.result = n;
            if (key == "controller_id") out.controller = n;
        } else if (type == 2 && length > 4) {
            if (std::string_view(reinterpret_cast<const char*>(data + at + 4), length - 5) == "telemetry")
                out.telemetry = true;
        }
        at += length;
    }
    return at == end;
}

// Tuner's telemetry definitions out of its shared block.
inline std::vector<Definition> Definitions(const u8* block, std::size_t size) {
    std::vector<Definition> all;
    if (size < 32) return all;
    const u32 offset = Read<u32>(block, 12), stride = Read<u32>(block, 16), count = Read<u32>(block, 20);
    if (stride < 48 || stride > 4096 || offset > size) return all;
    const std::size_t most = std::min<std::size_t>({count, (size - offset) / stride, 4096});
    for (std::size_t i = 0; i < most; ++i) {
        const u8* d = block + offset + i * stride;
        const auto* name = reinterpret_cast<const char*>(d + 12);
        std::size_t length = 0;
        while (length < 35 && name[length]) ++length;
        all.push_back({Read<u16>(d, 0), Read<u16>(d, 4), std::string(name, length)});
    }
    return all;
}

} // namespace ScApi
} // namespace RytyRig
