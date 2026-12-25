// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GTS-536 (SHADGT_RACE_RATE): GT Sport's races show 30 to 240 pictures a second instead of 60, at their normal
// speed and each with a race step of its own. How its pictures come about is in race_rate_frames.inl.
//
// GT Sport is the game GT7 grew out of, and what only suits its own steps is mostly what gt7_race_rate.inl tells of:
// the driveline's twisting, contacts, the turn after a hard hit with a wall, the rate a slide begins with, the pedals of
// buttons and sticks, counters, the race's clock, the replay's recorder and ghosts. This differs:
//   - GT7 asks how many steps 1/60 s has. GT Sport takes a step for 1.001/60 s, in some sixty places of its physics.
//     Those get the length of the race's steps, and how many of them a second has (kStepReads, kSecondReads);
//   - the computer's drivers count in steps throughout, for how long they watch and wait, and so do the race's rules:
//     positions, laps, flags, penalties. Both keep to 60 a second, once with each tick of the race's clock, and find
//     everything as they always did. The cars go on between two of them with what the drivers did last (DriversHook,
//     kRules);
//   - the effects get the time that a picture stands for, and go by it themselves.
//
// Everything else, menus and replays among it, keeps 60. So do online races: everyone else in them takes the game's own
// steps. The addresses are those of update 1.69; all of the code is checked before any of it changes, and another
// version is left as it is.
namespace GtsRaceRateHooks {

using namespace RaceRateFrames;

// The update loop, once per vblank.
constexpr u64 kUpdateModules = 0x1831830; // (the loop's): every module's update
constexpr u64 kWaitRefresh = 0x1c5ee30;   // (n, since): until the vblank count is n - 1 past since
constexpr u64 kRefreshes = 0x31c0238;     // that count, u64
constexpr u64 kMailboxPut = 0x1832580;    // (mailbox, packet): the update's result, for the renderer
constexpr u64 kMailboxTake = 0x1832970;   // (mailbox, packet): the render thread's next; false at the end
// The race's part of an update: (GTFramework::Organizer::Impl, steps) sets its steps up.
constexpr u64 kSetSteps = 0x634b80;
// GTRaceReplay::Recorder's part of it: writes a frame of the replay. 0 when it has nothing to do.
constexpr u64 kRecord = 0x8a3cb0;
// GTRaceReplay::Player's: (player, the update's) reads the replay on, each frame over the one before.
constexpr u64 kPlay = 0x8a7e30;

constexpr u32 kPacketNumber = 0x10;  // in a packet, u64
constexpr u32 kPacketDivisor = 0x28; // s32: the renderer leaves out what comes less than this after the last
constexpr u32 kRace = 0x25b0;        // in the Organizer's Impl, a pointer
constexpr u32 kTicksPerStep = 0x7fc; // in the race's session, s32: always 1
constexpr u32 kClocks = 0x7d8;       // two u64 of ticks: the race's clock, and one that also counts before the start
constexpr u32 kHolds[] = {0x7eb, 0x7ec, 0x7ed}; // u8: any of these holds the race's clock

// GTVehicle::CarControl, in the race, its table, and the function in it that gives a car the length of its steps
// (SetCarSteps does as it does): (this, car, share of the time).
constexpr u32 kCarControl = 0x200;
constexpr u64 kCarControlTable = 0x286e6d8;
constexpr u32 kSetCarStep = 0x170;
constexpr u64 kSetCarStepCode = 0x8f4fa0;
constexpr u32 kDynamics = 0x148;     // in the control; at +8 of it a pointer to the cars, and how many
constexpr u32 kCarSize = 0x3f20;
constexpr u32 kCarState = 0x3bd8;    // a pointer
constexpr u32 kCarKind = 3;          // in the state, u8; 4 keeps the race's own time
constexpr u32 kCarTime = 0x144;      // its share of the race's time, 1 as a rule; the length of a step, s, and the
                                     // inverse of that follow

// AIDriver::AIDriverManager: (this, the race's time, for what a driver says, the race).
constexpr u32 kDrive = 0x50; // in its table

// How far the throttle, the brake and the handbrake go in a step, for each kind of controls: two tables, made when a
// race is set up. The first is for so many hundredths of a second, one byte each.
constexpr u64 kPedals = 0x30544f4, kPedalTimes = 0x2ba1d6c;
constexpr size_t kPedalCount = 18;
// The last six of that, which begin with a second of 60 steps instead of 59.94 and are in the other table too.
constexpr u64 kLastPedals = 0x305453c, kLastPedalsToo = 0x30545a8;
constexpr u64 kLastPedalTimes[] = {0x2ba1d7e, 0x2ba1d7f, 0x2ba1d64, 0x2ba1d80, 0x2ba1d81, 0x2ba1d65};
// The other table's own have a time of their own: these, for one of the game's steps.
constexpr u64 kSoftPedals = 0x3054560;
constexpr float kSoftPedal = std::bit_cast<float>(0x3de3c879u), kSoftestPedal = std::bit_cast<float>(0x3e2ad65bu);
constexpr size_t kFirstSoftest = 9;

/// What the game's code reads in place of its constants, here with their values. In a page of its own near that code.
struct Shared {
    // Both clocks to the 1/3000 s, as ticks * 50 and the time since. The game's own threads write and read them, each in
    // one piece.
    u64 race_time = 0;
    u64 session_time = 0;
    u64 since = 0;            ///< since the clocks' last tick was due
    float step = kGameStep;   ///< the length of the race's next step, s
    float update = kGameStep; ///< the length of the update, s
    float ticks = 1;          ///< the same in ticks of 1/60 s
    float steps = 1;          ///< and how many of them a tick has
    float a_second = std::bit_cast<float>(0x426fc29fu); ///< and a second: 60/1.001
    float counts = 3000;      ///< times a step's length: a little more than the whole 1/3000 s it counts for
    float rules = 60;         ///< a second divided by the time since the rules came last, see kRules
    float most_contacts = 60; ///< steps of the contacts in a second, see kContactPlaces
    float one_less = -1;      ///< what a step takes off a number of ticks
    u32 step_counts = 50;     ///< the whole 1/3000 s that a step counts for
    u32 ticking = 1;          ///< the race's step takes its clock on by a tick; 2: it does not
    float effects = kGameStep; ///< the length of an update in the picture, s
    // Replays.
    float frame_least = 0;                                ///< the length of a frame recorded, s, is
    float frame_most = std::numeric_limits<float>::max(); ///< held between these two
    // With each step the game mixes what it shows of the throttle and of the brake: this much of the old value and that
    // much of the new one.
    float pedals_old[2] = {0.55f, 0.7f};
    float pedals_new[2] = {0.45f, 0.3f};
};
constexpr Shared kGame{};

using UpdateFn = void(PS4_SYSV_ABI*)(u8*);
using SetStepsFn = void(PS4_SYSV_ABI*)(u8*, s32);
using DriveFn = void(PS4_SYSV_ABI*)(u8*, u64, const void*, u8*);
using PlayFn = void(PS4_SYSV_ABI*)(u8*, void*);

u8* g_game = nullptr; // where the eboot's address 0 is
Shared* g_shared = nullptr;
double g_unruled = 0; ///< ticks since the rules came last, where the race's last step had none

template <typename Fn> Fn Game(u64 function) {
    return reinterpret_cast<Fn>(g_game + function);
}

/// What the replay's recorder writes of a car (RecordedCars), and what a ghost is shown from.
struct CarFrame {
    static constexpr u32 Size = 0x1eb0;
    static constexpr u32 Parts[] = {0x30, 0x760, 0x1de0}; // where the pointers at its start lead to
    static constexpr u32 Pointers = 24;
    static constexpr u32 Body = Parts[1], Rotation = Body, Place = Body + 0x10;
    static constexpr u32 EntrySize = 0x60, EntryWay = 0x5c; // the block of a car's race; in it its way round the course

    // The numbers that move evenly: those that the game itself takes from two frames at once to show a car between them.
    static constexpr Run Runs[] = {{0x10, 0x18}, {0x20, 0x28}, {0x30, 0x38},   {0x40, 0x4c},   {0x58, 0x7c},
                                   {0x80, 0x90}, {0x98, 0xd8}, {0xe4, 0xe4},   {0xec, 0xec},   {0xf8, 0x104},
                                   {0x118, 0x12c}, {0x140, 0x180}, {0x1230, 0x1238}};
    // Of the driver: a rotation and a place each, and which bone it is.
    static constexpr u32 BoneCount = Parts[0] + 0x2c, Bones = Body + 0x184, BoneSize = 0x20, Bone = 0x1c;
    static constexpr Run BoneRuns[] = {{0x10, 0x18}};
    static constexpr u32 Wheels = Body + 0x1280, WheelSize = 0xc0; // a rotation, a place and more each
    static constexpr Run WheelRuns[] = {{0x10, 0x18}, {0x20, 0x28}, {0x30, 0x38}, {0x40, 0x4c},
                                        {0x54, 0x64}, {0x70, 0x74}, {0x80, 0x94}};
    static constexpr u32 Suspensions = Body + 0x1580, SuspensionSize = 0x40;
    static constexpr Run SuspensionRuns[] = {{0, 8}, {0x10, 0x24}, {0x38, 0x38}};

    static bool Known(const u8* car) {
        return Read<const u8*>(car) == car + Parts[0] && Read<const u8*>(car + 8) == car + Parts[1] &&
               Read<const u8*>(car + 16) == car + Parts[2];
    }
    static void Turn(u8* frame, const u8* before, float back) {
        TurnBackRotation(frame, before, Rotation, back);
        TurnBack(frame, before, Body, Runs, back);
        for (u32 bone = 0; bone < (frame[BoneCount] & 0x7fu); ++bone) {
            const u32 at = Bones + bone * BoneSize;
            if (frame[at + Bone] == before[at + Bone]) {
                TurnBackRotation(frame, before, at, back);
                TurnBack(frame, before, at, BoneRuns, back);
            }
        }
        for (u32 wheel = 0; wheel < 4; ++wheel) {
            const u32 at = Wheels + wheel * WheelSize;
            TurnBackRotation(frame, before, at, back);
            TurnBack(frame, before, at, WheelRuns, back);
            TurnBack(frame, before, Suspensions + wheel * SuspensionSize, SuspensionRuns, back);
        }
    }
};
RecordedCars<CarFrame> g_cars;
Ghosts<CarFrame> g_ghosts;

u8* PS4_SYSV_ABI ReplayCar(u8* car) {
    return g_cars.AtTick(car);
}

// Where the replay's player has what a ghost is shown with, and (frame, car): what shows that car, and what shows its
// race; null without such a car.
constexpr u32 kPlayerFrame = 0xbc728, kPlayerKind = 0xbc6a0, kPlayerFree = 0xbc797, kPlayerNumber = 0xbc764,
              kPlayerRest = 0xbc770, kPlayerCar = 0xbc790;
constexpr u64 kShownCar = 0xa0ced0, kShownEntry = 0xa0ce90;

/// Gives each car the length of its steps, and how many of them a second has. It has had the game's own since its last
/// reset.
void SetCarSteps(const u8* race, float length, float a_second) {
    const u8* const control = Read<u8*>(race + kCarControl);
    if (!control || Read<u8*>(control) != g_game + kCarControlTable) {
        return;
    }
    const u8* const dynamics = Read<u8*>(control + kDynamics);
    const u8* const cars = dynamics ? Read<u8*>(dynamics + 8) : nullptr;
    const u8* const first = cars ? Read<u8*>(cars) : nullptr;
    const s32 count = first ? Read<s32>(cars + 8) : 0;
    for (s32 car = 0; car < std::min(count, 64); ++car) {
        u8* const state = Read<u8*>(first + static_cast<size_t>(car) * kCarSize + kCarState);
        if (!state) {
            continue;
        }
        const float share = state[kCarKind] == 4 ? 1 : Read<float>(state + kCarTime);
        const float steps[2] = {length * share, a_second / share};
        std::memcpy(state + kCarTime + 4, steps, sizeof(steps));
    }
}

/// The pedals' tables for so many steps in 1/60 s. The game makes them for one.
void SetPedals(float steps) {
    const auto share = [&](float hundredths, float a_second) { // of the whole way, with a step
        return std::min(100.0f / (hundredths * a_second * steps), 1.0f);
    };
    const auto put = [](u64 at, size_t n, float value) { std::memcpy(g_game + at + n * sizeof(value), &value, sizeof(value)); };
    for (size_t n = 0; n < kPedalCount; ++n) {
        put(kPedals, n, share(std::max<u8>(g_game[kPedalTimes + n], 1), kGame.a_second));
        put(kSoftPedals, n, (n < kFirstSoftest ? kSoftPedal : kSoftestPedal) / steps);
    }
    for (size_t n = 0; n < std::size(kLastPedalTimes); ++n) {
        const float last = share(g_game[kLastPedalTimes[n]], 60);
        put(kLastPedals, n, last);
        put(kLastPedalsToo, n, last);
    }
}

/// A race begins with its own rate, or the game has its own 60 again.
void RateChanges(bool own) {
    g_cars.Forget();
    g_unruled = 0;
    Shared& shared = *g_shared;
    Set<u64>(shared.since, 0);
    Set(shared.step, kGameStep);
    Set(shared.update, kGameStep);
    Set(shared.ticks, kGame.ticks);
    Set(shared.steps, kGame.steps);
    Set(shared.a_second, kGame.a_second);
    Set(shared.counts, kGame.counts);
    Set(shared.rules, kGame.rules);
    Set(shared.one_less, kGame.one_less);
    Set(shared.step_counts, kGame.step_counts);
    Set(shared.ticking, kGame.ticking);
    Set(shared.frame_least, own ? kGame.frame_least : kGameStep);
    Set(shared.frame_most, own ? kGame.frame_most : kGameStep);
    for (size_t pedal = 0; pedal < 2; ++pedal) {
        Set(shared.pedals_old[pedal], kGame.pedals_old[pedal]);
        Set(shared.pedals_new[pedal], kGame.pedals_new[pedal]);
    }
    if (own) {
        SetPedals(1);
    }
}

void PS4_SYSV_ABI UpdateHook(u8* loop) {
    if (const float steps = BeginUpdate(); steps != 0) {
        const float step = kGameStep / steps;
        Shared& shared = *g_shared;
        Set(shared.step, step);
        Set(shared.update, step);
        Set(shared.ticks, 1 / steps);
        Set(shared.steps, steps);
        Set(shared.a_second, kGame.a_second * steps);
        // The game cuts step * counts down to a whole number.
        Set(shared.counts, (static_cast<float>(g_pace.StepCounts()) + 0.5f) / step);
        Set(shared.rules, static_cast<float>(kGame.rules / (g_unruled + g_length / Tick)));
        Set(shared.one_less, kGame.one_less / steps);
        Set(shared.step_counts, g_pace.StepCounts());
        Set(shared.ticking, g_pace.Ticks() ? 1u : 2u);
        for (size_t pedal = 0; pedal < 2; ++pedal) {
            const float old = Gt7RaceRate::Decay(kGame.pedals_old[pedal], g_length);
            Set(shared.pedals_old[pedal], old);
            Set(shared.pedals_new[pedal], 1 - old);
        }
        SetPedals(steps);
    }
    Game<UpdateFn>(kUpdateModules)(loop);
}

// The race's part of the update. Its steps get their length from the game's own code (kLengthStores).
void PS4_SYSV_ABI SetStepsHook(u8* organizer, s32 steps) {
    static bool changed = false;
    const bool own = !OwnRate();
    if (!own || changed) {
        SetCarSteps(Read<u8*>(organizer + kRace), g_shared->step, g_shared->a_second);
    }
    changed = !own;
    if (!own && g_pace.PassesTick()) {
        g_cars.KeepBefore();
    }
    Game<SetStepsFn>(kSetSteps)(organizer, steps);
}

// The computer's drivers, in the middle of a step. What they work out from one of theirs to the next is right with the
// game's own length.
void PS4_SYSV_ABI DriversHook(u8* drivers, u64 time, const void* says, u8* race) {
    const auto drive = Read<DriveFn>(Read<u8*>(drivers) + kDrive);
    if (!OwnRate()) {
        drive(drivers, time, says, race);
    } else if (g_shared->ticking == kGame.ticking) {
        SetCarSteps(race, kGame.step, kGame.a_second);
        drive(drivers, time, says, race);
        SetCarSteps(race, g_shared->step, g_shared->a_second);
    }
}

// A step ends: how many ticks it gives the race's clock.
s64 PS4_SYSV_ABI StepTicks(u8* session) {
    const s32 ticks = Read<s32>(session + kTicksPerStep);
    return EndStep(Read<u64>(session + kClocks)) ? ticks : 0;
}
/// The same, in a race with a rate of its own.
void StepEnds(bool tick) {
    g_unruled = tick ? 0 : g_unruled + g_length / Tick;
    if (tick) {
        g_cars.PastTick(static_cast<float>(g_pace.PastTick()));
    }
    // The game's readers add this to whole ticks, in the 1/3000 s they count in.
    Set(g_shared->since, u64{g_pace.Counts()});
}

/// The render thread's next picture is `length` of the game's own long, and shows that many updates.
void SetPicture(float length, u32 updates) {
    // The game multiplies this with the updates since the last picture.
    Set(g_shared->effects, kGame.effects * length / static_cast<float>(updates));
}

// The game's own wait counts the refresh it is in, and does not say where the count is then.
u64 PS4_SYSV_ABI WaitRefresh(s32 refreshes, u64 since) {
    Game<void(PS4_SYSV_ABI*)(s32, u64)>(kWaitRefresh)(refreshes + 1, since);
    return std::atomic_ref<u64>{*reinterpret_cast<u64*>(g_game + kRefreshes)}.load(std::memory_order_acquire);
}

// A replay's player, another one of an update's jobs.
void PS4_SYSV_ABI PlayHook(u8* player, void* update) {
    static const Player at{kPlayerFrame, kPlayerKind, kPlayerFree,               kPlayerNumber,
                           kPlayerRest,  kPlayerCar,  Game<ShownFn>(kShownCar), Game<ShownFn>(kShownEntry)};
    g_ghosts.Update(at, player, [&] { Game<PlayFn>(kPlay)(player, update); });
}

struct Redirect {
    u64 call, target;
    const void* hook;
};
const Redirect kRedirects[] = {
    {0x1831f47, kUpdateModules, reinterpret_cast<const void*>(&UpdateHook)},
    {0x63668f, kSetSteps, reinterpret_cast<const void*>(&SetStepsHook)},
    {0x18322bf, kMailboxPut, reinterpret_cast<const void*>(&PutHook)},
    {0x183274e, kMailboxTake, reinterpret_cast<const void*>(&TakeHook)},
    {0x8a7e24, kPlay, reinterpret_cast<const void*>(&PlayHook)},
};

// The update waits for one refresh here, in code of the loop's own: `since`, and then the count, are in [rbp - 0x70].
constexpr u64 kWait = 0x183204a, kWaited = 0x1832097;
constexpr u8 kWaitCode[] = {
    0x48, 0x8d, 0x3d, 0xc7, 0xe1, 0x98, 0x01, 0xe8, 0xca, 0x6b, 0x4e, 0x00, 0x48, 0x8b, 0x05, 0xdb, 0xe1, 0x98, 0x01, 0x48,
    0x3b, 0x45, 0x90, 0x75, 0x1d, 0x48, 0x8d, 0x3d, 0xc6, 0xe1, 0x98, 0x01, 0x48, 0x8d, 0x35, 0xa7, 0xe1, 0x98, 0x01, 0xe8,
    0xda, 0x8d, 0x4e, 0x00, 0xeb, 0xde, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05, 0xb1, 0xe1, 0x98,
    0x01, 0x48, 0x89, 0x45, 0x90, 0x48, 0x8d, 0x3d, 0x86, 0xe1, 0x98, 0x01, 0xe8, 0x89, 0x6a, 0x4e, 0x00};
constexpr size_t kWaitStart = 7; // its first instruction

// The drivers' call, with what they say: lea rdx, [0x9b2180]; call [rax + kDrive].
constexpr u64 kDrivers = 0x9a8b30, kSays = 0x9b2180;
constexpr u8 kDriversCode[] = {0x48, 0x8d, 0x15, 0x49, 0x96, 0x00, 0x00, 0xff, 0x50, 0x50};

// mov rdi, [r8 + 0x48]; mov rbx, r8: the rules begin, after the cars and before the race's clock, and all of the step's
// function that follows is theirs.
constexpr Code kRules{0x9a8f54, {0x49, 0x8b, 0x78, 0x48, 0x4c, 0x89, 0xc3}, 7};
constexpr Code kRulesPassed{0x9a9f33, {0x48, 0x8b, 0x05, 0x36, 0x03, 0xfc, 0x01, 0x48, 0x8b, 0x00, 0x48, 0x3b, 0x45, 0xd0}, 14};

// mov rax, [r15 + 0x18]; movsxd rcx, [r14 + 4], at the end of a step: the race's session, and its kTicksPerStep.
constexpr u64 kLoadTicks = 0x9adb29;
constexpr u8 kLoadTicksCode[] = {0x49, 0x8b, 0x47, 0x18, 0x49, 0x63, 0x4e, 0x04};

// add [rax + kClocks], rsi; add [rax + kClocks + 8], rcx: both clocks move on, the race's by 0 where it is held.
constexpr u64 kMoveClocks = 0x9adb5a;
constexpr u8 kMoveClocksCode[] = {0x48, 0x01, 0xb0, 0xd8, 0x07, 0x00, 0x00, 0x48, 0x01, 0x88, 0xe0, 0x07, 0x00, 0x00};

constexpr ClockRead kClockReads[] = {{0x9a3b10}, {0x9a3cec}, {0x9a6840}, {0x9a687e, true}, {0x9b288e}, {0x9b3cb0},
                                     {0x9b3f1a}, {0x9b8289}, {0x9ba8cf}, {0x9bab1f},       {0x9bca18}, {0x9bdae6}};

// lea rcx, [kRecord], where the recorder's job is made.
constexpr u64 kLoadRecord = 0x8a3b95;

// vmovss [rsp + 0x7c], xmm0, in the recorder: the length of the frame. The replay's own length is the sum of them.
constexpr u64 kKeepLength = 0x8a3d4e;
constexpr u8 kKeepLengthCode[] = {0xc5, 0xfa, 0x11, 0x44, 0x24, 0x7c};

// lea r12, [rbx + rsi + 0x2130], in the recorder, where it finds a car's block.
constexpr u64 kCarRead = 0x8a4e1f;
constexpr u8 kCarReadCode[] = {0x4c, 0x8d, 0xa4, 0x33, 0x30, 0x21, 0x00, 0x00};

constexpr ScaledPlace kScaledPlaces[] = {
    // How a car's driveline twists between engine and wheels, in a function of its own and for one more way its axles can
    // be driven: what damps it has the step's length twice, and the second has to be a tick's. The share of the twisting's
    // speed that goes to the axle's with every step has to be less with a shorter one.
    {0x1245166, {0xc5, 0xd2, 0x59, 0xe8, 0xc5, 0xe2, 0x58, 0xc9}, 8, 4, 5, offsetof(Shared, steps)},
    {0x123fc74, {0xc5, 0x82, 0x59, 0xed, 0xc5, 0xd2, 0x58, 0xe4}, 8, 4, 5, offsetof(Shared, steps)},
    {0x12451b7, {0xc5, 0xf2, 0x59, 0xc8, 0xc5, 0xfa, 0x11, 0x09}, 8, 4, 1, offsetof(Shared, ticks)},
    {0x123fcba, {0xc5, 0xea, 0x5e, 0xd3, 0xc5, 0xfa, 0x59, 0xda}, 8, 8, 3, offsetof(Shared, ticks)},
    // After a hard hit with a wall ahead the game turns the player's car away from it: for a time it adds to its turning
    // with each step.
    {0x120e06e, {0xc5, 0xf2, 0x59, 0xca, 0xc4, 0xc1, 0x7a, 0x11, 0x8e, 0xf4, 0x00, 0x00, 0x00}, 13, 4, 1, offsetof(Shared, ticks)},
    // A replay's player: how long each frame that an update reads is, s, which it gets as the length of the update, how
    // many of them that moves it on by, and the updates it had to wait before its first, one frame each.
    {0x8a7f68, {0xc4, 0xc1, 0x7a, 0x10, 0xa5, 0x68, 0xc7, 0x0b, 0x00}, 9, 9, 4, offsetof(Shared, steps)},
    {0x8a7f88, {0xc5, 0xe0, 0x54, 0xd9, 0xc5, 0xfa, 0x58, 0xdb}, 8, 4, 3, offsetof(Shared, ticks)},
    {0x8a7f95, {0xc4, 0xc1, 0x52, 0x2a, 0x8d, 0x9c, 0xc7, 0x0b, 0x00}, 9, 9, 1, offsetof(Shared, ticks)},
};

// vmulss xmm1, xmm1, [rbx + 0x14c], and then it is stored: how fast the angle between where a car points and where it
// goes changes, from one step to the next. Traction control goes by it.
constexpr u32 kSlideRateField = 0xa98;
constexpr ScaledPlace kSlideRate{
    0x11e9aae, {0xc5, 0xf2, 0x59, 0x8b, 0x4c, 0x01, 0x00, 0x00, 0xc5, 0xfa, 0x11, 0x8b, 0x98, 0x0a, 0x00, 0x00}, 16, 8, 1, offsetof(Shared, ticks)};

// Collisions: a step of the engine looks for contacts, solves them and moves the bodies, and the function that calls it
// with the cars tells each what it has touched. Without a tick only the bodies move.
// mov rsi, [r9 + 0x70]; mov rdi, [r9 + 0x68], where the engine (r9) begins to look for contacts, and where it goes on
// without them: the bodies' motion. The code between keeps the engine in [rbp - 0x528].
constexpr Code kFindContacts{0x135c4c0, {0x49, 0x8b, 0x71, 0x70, 0x49, 0x8b, 0x79, 0x68}, 8};
constexpr Code kContactsPassed{0x135d837, {0x48, 0x8b, 0x3d, 0x32, 0xca, 0x60, 0x01, 0x49, 0x0f, 0xbf, 0x41, 0x40}, 12};
// What a car has touched in the last step goes.
constexpr Code kMarksGo{0x9177a9,
                        {0x41, 0xc6, 0x47, 0x57, 0x00, 0xc4, 0x41, 0x7a, 0x7f, 0x6f, 0x60, 0x4d, 0x89, 0x87, 0x80, 0x00, 0x00, 0x00},
                        18};
// mov r12, [r14 + 0x20]; mov rax, [r14 + 0x28], the first and the last of the cars, after the engine's step; and where
// they take over where they are now, which needs all of them done (r12).
constexpr Code kTellContacts{0x917fd0, {0x4d, 0x8b, 0x66, 0x20, 0x49, 0x8b, 0x46, 0x28}, 8};
constexpr Code kContactsTold{0x91816a, {0x49, 0x8b, 0x46, 0x20, 0x4c, 0x39, 0xe0, 0x0f, 0x84}, 9};
// vdivss xmm15, xmm14, [rbp - 0x5e0]: how many steps a second has, for the contacts. A share of the depth is parted in
// each.
constexpr Code kContactSteps{0x135d6b9, {0xc5, 0x0a, 0x5e, 0xbd, 0x20, 0xfa, 0xff, 0xff}, 8};
// Where a body is before it moves. The next search goes from there to see what it has passed through.
constexpr Code kPlaceBefore{0x135d914, {0xc5, 0xf8, 0x11, 0x63, 0x10, 0xc5, 0xf8, 0x11, 0x43, 0x30}, 10};
constexpr Code kContactPlaces[] = {kFindContacts, kContactsPassed, kMarksGo, kTellContacts, kContactsTold, kContactSteps, kPlaceBefore};

// movzx eax, byte ptr [rbx + r14 + 0x2c6]: how long a wheel has been back on the ground, up to a second. Where it does
// not count it is not looked at either.
constexpr Code kWheelLanded{0x11e89c1, {0x42, 0x0f, 0xb6, 0x84, 0x33, 0xc6, 0x02, 0x00, 0x00}, 9};
constexpr Code kWheelPassed{0x11e89d2, {0x48, 0x8b, 0x8d, 0x78, 0xff, 0xff, 0xff}, 7};

constexpr TickPlace kTickPlaces[] = {
    // What a car or a wheel of it still has to wait after it left the road, came back to it or hit something.
    {0x11ea85a, {0xfe, 0xc8, 0x41, 0x88, 0x82, 0x12, 0x0b, 0x00, 0x00}, 9, 0, 2},
    {0x11eadd1, {0xfe, 0xc9, 0x88, 0x8b, 0xc5, 0x02, 0x00, 0x00}, 8, 0, 2},
    {0x11eadde, {0xfe, 0xc9, 0x88, 0x8b, 0x45, 0x04, 0x00, 0x00}, 8, 0, 2},
    {0x11eadeb, {0xfe, 0xc9, 0x88, 0x8b, 0xc5, 0x05, 0x00, 0x00}, 8, 0, 2},
    {0x11eadf8, {0xfe, 0xc9, 0x88, 0x8b, 0x45, 0x07, 0x00, 0x00}, 8, 0, 2},
    {0x11eb0fa, {0xfe, 0xc9, 0x88, 0x88, 0x83, 0x02, 0x00, 0x00}, 8, 0, 2},
    {0x11eb115, {0xfe, 0xc9, 0x88, 0x88, 0x03, 0x04, 0x00, 0x00}, 8, 0, 2},
    {0x11eb130, {0xfe, 0xc9, 0x88, 0x88, 0x83, 0x05, 0x00, 0x00}, 8, 0, 2},
    {0x11eb14b, {0xfe, 0xc9, 0x88, 0x88, 0x03, 0x07, 0x00, 0x00}, 8, 0, 2},
    {0x11eb2c1, {0xfe, 0xc8, 0x41, 0x88, 0x82, 0x6a, 0x0b, 0x00, 0x00}, 9, 0, 2},
    {0x11eb48e, {0xfe, 0xc8, 0x41, 0x88, 0x82, 0x4d, 0x0b, 0x00, 0x00}, 9, 0, 2},
    {0x11eb5a8, {0xfe, 0xca, 0x88, 0x93, 0x4c, 0x0b, 0x00, 0x00}, 8, 0, 2},
    {0x11eb89d, {0xfe, 0xc8, 0x88, 0x83, 0x6b, 0x0b, 0x00, 0x00}, 8, 0, 2},
    {0x120ea82, {0x48, 0x8d, 0x8c, 0x31, 0x3c, 0x3d, 0x00, 0x00, 0xfe, 0xca, 0x88, 0x11}, 12, 8, 2},
    // How long it has been off the course and stuck, for the rules.
    {0x11eb5c7, {0xff, 0xc1, 0x66, 0x89, 0x8b, 0x48, 0x0b, 0x00, 0x00}, 9, 0, 2},
    {0x11eb5f3, {0xff, 0xc2, 0x66, 0x89, 0x11}, 5, 0, 2},
    {0x11eb612, {0xff, 0xc0, 0x66, 0x89, 0x83, 0x4e, 0x0b, 0x00, 0x00}, 9, 0, 2},
    {0x120b8e8, {0xff, 0xc0, 0x66, 0x89, 0x07}, 5, 0, 2},
    // A controller's light, above a speed and below.
    {0x11eae39, {0xfe, 0xc3, 0x80, 0xfb, 0x1d}, 5, 0, 2},
    {0x11eae75, {0xff, 0xc6, 0x66, 0x41, 0x89, 0x30}, 6, 0, 2},
    // How long light damage has yet to last: three parts of the car, and two of each wheel.
    {0x1202776, {0xff, 0xca, 0x66, 0x41, 0x89, 0x95, 0x52, 0x0b, 0x00, 0x00}, 10, 0, 2},
    {0x1202855, {0x66, 0x41, 0xff, 0xc8, 0x66, 0x45, 0x89, 0x85, 0x54, 0x0b, 0x00, 0x00}, 12, 0, 4},
    {0x12028a8, {0x66, 0x41, 0xff, 0xc8, 0x66, 0x45, 0x89, 0x85, 0x56, 0x0b, 0x00, 0x00}, 12, 0, 4},
    {0x1202f2d, {0xff, 0xcf, 0x66, 0x41, 0x89, 0x7a, 0xfc}, 7, 0, 2},
    {0x120308a, {0xff, 0xc8, 0x66, 0x43, 0x89, 0x44, 0x37, 0xfa}, 8, 0, 2},
    // The next point of a car's path, which gives others its slipstream, and the average fuel consumption.
    {0x1207020, {0xfe, 0x88, 0x22, 0x0a, 0x00, 0x00}, 6, 0, 6},
    {0x1208640, {0xfe, 0xc0, 0x3c, 0x3c, 0x41, 0x88, 0x42, 0x25}, 8, 0, 2},
    // Gear changes, nitro, the average of the last six steers, and what an automatic gearbox and clutch wait for.
    {0x12183c6, {0xfe, 0xc8, 0xba, 0xff, 0xff, 0xff, 0xff}, 7, 0, 2},
    {0x121906d, {0xfe, 0xc8, 0x41, 0x88, 0x86, 0x7c, 0x07, 0x00, 0x00}, 9, 0, 2},
    {0x12190b1, {0xfe, 0xc8, 0x41, 0x88, 0x86, 0x7c, 0x07, 0x00, 0x00}, 9, 0, 2},
    {0x12190ee, {0xfe, 0xc8, 0x41, 0x88, 0x86, 0x7c, 0x07, 0x00, 0x00}, 9, 0, 2},
    {0x123ed37, {0xfe, 0xc8, 0xba, 0xff, 0xff, 0xff, 0xff}, 7, 0, 2},
    {0x1202a8b, {0xfe, 0xc8, 0x41, 0x88, 0x80, 0xff, 0x08, 0x00, 0x00}, 9, 0, 2},
    {0x121c13b, {0x66, 0x03, 0x87, 0xfc, 0x08, 0x00, 0x00, 0xfe, 0xc9, 0x66, 0x89, 0x87, 0xfc, 0x08, 0x00, 0x00}, 16, 0, 16},
    {0x123f99d, {0x41, 0xfe, 0x8d, 0xa5, 0x08, 0x00, 0x00}, 7, 0, 7},
    {0x12403d9, {0x66, 0xff, 0xc9, 0x66, 0x41, 0x89, 0x8d, 0xf8, 0x08, 0x00, 0x00}, 11, 0, 3},
};

// add ecx, 50; mov esi, r15d: a car that is played from a record goes on by a tick's 1/3000 s.
constexpr Code kPlayedCar{0x1202721, {0x83, 0xc1, 0x32, 0x44, 0x89, 0xfe}, 6};

constexpr LengthStore kLengthStores[] = {
    {0x634c39, {0xc7, 0x40, 0x10}, 3, 0, 0x10, offsetof(Shared, step)},                // the race's steps
    {0x6386f7, {0xc7, 0x40, 0x30}, 3, 0, 0x30, offsetof(Shared, update)},              // org_race
    {0x62fa59, {0xc7, 0x43, 0x10}, 3, 3, 0x10, offsetof(Shared, update)},              // the race's frame
    {0x637c0f, {0x41, 0xc7, 0x44, 0x24, 0x10}, 5, 12, 0x10, offsetof(Shared, update)}, // the same
    {0x63b3bd, {0xc7, 0x45, 0xb4}, 3, 5, -0x4c, offsetof(Shared, update)},             // the race's sounds
};

constexpr ConstantRead kConstantReads[] = {
    // The seconds of an update for the other modules and for what shows the race, where it is not a replay's speed.
    {0x183186c, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)},
    {0x1831889, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)},
    {0x63896e, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)},
    {0x6392a6, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, update)},
    // The effects: the updates since the last picture times 1.001/60.
    {0x62ffca, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, effects)},
    // The pedals as the game shows them, smoothed with each step.
    {0x11e77f3, {0xc5, 0xf2, 0x59, 0x0d}, 4, offsetof(Shared, pedals_new)},
    {0x11e77fb, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, pedals_old)},
    {0x11e781f, {0xc5, 0xf2, 0x59, 0x0d}, 4, offsetof(Shared, pedals_new) + 4},
    {0x11e7827, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, pedals_old) + 4},
    // How long nitro has yet to last.
    {0x121cc19, {0xc5, 0xe2, 0x58, 0x1d}, 4, offsetof(Shared, one_less)},
    // A race's time in whole 1/3000 s, which lap times come from.
    {0x9a7bd1, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, counts)},
    // The part of the time since the rules came last before a car crossed a line: the finish, sectors and others.
    {0x9ffec3, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, rules)},
    {0xa0039e, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, rules)},
    {0xa0069a, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, rules)},
    {0xa017b3, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, rules)},
    {0x9f85a5, {0xc5, 0xe2, 0x5e, 0x1d}, 4, offsetof(Shared, rules)},
};

// The physics read the length of a step from constants of 1.001/60 all over, and how many a second has from ones of
// 60/1.001: each of these is an instruction of eight bytes with a scalar and the constant's rel32 at its end.
constexpr u64 kStepReads[] = {
    0x8f4fd6,  0x8f4ffb,  0x11deabb, 0x11e2874, 0x11e2ada, 0x11e2b9d, 0x11e2beb, 0x11e2dc0, 0x11e311d, 0x11e92b3,
    0x11e9fc6, 0x11ea555, 0x11fb297, 0x11fb2a9, 0x11fcc07, 0x11fed02, 0x120cfc6, 0x120d598, 0x120e8d7, 0x120eacf,
    0x120eafd, 0x120ec2f, 0x12177ff, 0x121f541, 0x121f5ea, 0x12201a6, 0x122127c, 0x122130a, 0x1221b62, 0x1222011,
    0x1229d10, 0x123a21d, 0x123a2b7, 0x123bf7d, 0x123c053, 0x123c181, 0x123c18f, 0x123c29f, 0x123c375, 0x123c4d4,
    0x123c4e2, 0x123c619, 0x123c6eb, 0x123c849, 0x123c857, 0x1240004, 0x12579d1, 0x1257c1f};
constexpr u64 kSecondReads[] = {0x8f4fce,  0x8f4ff3,  0x11e2d61, 0x11f16cb, 0x11f40ec, 0x11fc77d, 0x11fed0a,
                                0x12177a0, 0x121f942, 0x122121d, 0x1221fb2, 0x123a215, 0x123a2af};
constexpr u32 kPhysicsCode = 0x8f3e281a; // the first four bytes of all of these, one after the other (FNV-1a)

/// One of these as what it is, with the bytes the game has there.
ConstantRead PhysicsRead(u64 at, size_t member) {
    ConstantRead read{GameCode{g_game}.Moved(at), {}, 4, member};
    std::memcpy(read.code, g_game + read.at, sizeof(read.code));
    return read;
}
bool KnownPhysicsReads() {
    u32 code = 0x811c9dc5;
    const auto known = [&](u64 at, size_t member) {
        if (!ReadableRange(g_game + at, 8)) {
            return false;
        }
        const ConstantRead read = PhysicsRead(at, member);
        for (const u8 byte : read.code) {
            code = (code ^ byte) * 0x01000193;
        }
        return GameCode{g_game}.Has(read, kGame);
    };
    return std::ranges::all_of(kStepReads, [&](u64 at) { return known(at, offsetof(Shared, step)); }) &&
           std::ranges::all_of(kSecondReads, [&](u64 at) { return known(at, offsetof(Shared, a_second)); }) &&
           code == kPhysicsCode;
}

// The function that gives a car the length of its steps: where it finds the car, and what it writes.
constexpr Code kCarCode[] = {
    {0x8f4fa0, {0x48, 0x8b, 0x87, 0x48, 0x01, 0x00, 0x00}, 7},                                  // mov rax, [rdi + kDynamics]
    {0x8f4faa, {0x48, 0x69, 0xc9, 0x20, 0x3f, 0x00, 0x00}, 7},                                  // imul rcx, rcx, kCarSize
    {0x8f4fb1, {0x48, 0x8b, 0x40, 0x08, 0x48, 0x8b, 0x00}, 7},                                  // mov rax, [rax + 8]; mov rax, [rax]
    {0x8f4fb8, {0x48, 0x8b, 0x84, 0x08, 0xd8, 0x3b, 0x00, 0x00}, 8},                            // mov rax, [rax + rcx + kCarState]
    {0x8f4fc0, {0xc5, 0xfa, 0x11, 0x80, 0x44, 0x01, 0x00, 0x00, 0x80, 0x78, 0x03, 0x04}, 12},   // [rax + kCarTime], kCarKind
    {0x8f4fe2, {0xc5, 0xfa, 0x11, 0x88, 0x48, 0x01, 0x00, 0x00, 0xc5, 0xfa, 0x11, 0x80, 0x4c, 0x01, 0x00, 0x00}, 16},
};

// Where the pedals' tables are made, and the first two of the other's own.
constexpr Code kPedalCode[] = {
    {0x11ef9df, {0xc5, 0xf8, 0x13, 0x35, 0x0d, 0x4b, 0xe6, 0x01}, 8}, // vmovlps [kPedals], xmm6
    {0x11efc48, {0xc5, 0xf8, 0x11, 0x1d, 0xec, 0x48, 0xe6, 0x01}, 8}, // vmovups [kLastPedals], xmm3
    {0x11efd1f, {0xc5, 0xfc, 0x11, 0x05, 0x39, 0x48, 0xe6, 0x01}, 8}, // vmovups [kSoftPedals], ymm0
    {0x11efd42, {0xc7, 0x05, 0x34, 0x48, 0xe6, 0x01, 0x79, 0xc8, 0xe3, 0x3d}, 10}, // its ninth: kSoftPedal
    {0x11efd4c, {0xc7, 0x05, 0x4e, 0x48, 0xe6, 0x01, 0x5b, 0xd6, 0x2a, 0x3e}, 10}, // its last: kSoftestPedal
};

// Where the game has what PlayHook and the recorder's cars work with.
constexpr Code kGhostCode[] = {
    {0x8a7e58, {0x80, 0xbf, 0xa0, 0xc6, 0x0b, 0x00, 0x02}, 7},                   // cmp [rdi + kPlayerKind], 2
    {0x8a7e64, {0x41, 0x80, 0xbd, 0x97, 0xc7, 0x0b, 0x00, 0x00}, 8},             // cmp [r13 + kPlayerFree], 0
    {0x8a8055, {0xc4, 0xc1, 0x7a, 0x11, 0x8d, 0x70, 0xc7, 0x0b, 0x00}, 9},       // vmovss [r13 + kPlayerRest], xmm1
    {0x8a821c, {0x49, 0x89, 0x85, 0x28, 0xc7, 0x0b, 0x00}, 7},                   // mov [r13 + kPlayerFrame], rax
    {0x8a825b, {0x41, 0x89, 0x85, 0x64, 0xc7, 0x0b, 0x00}, 7},                   // mov [r13 + kPlayerNumber], eax
    {0x638d9c, {0x8b, 0x90, 0x90, 0xc7, 0x0b, 0x00}, 6},                         // mov edx, [rax + kPlayerCar]
    // kShownEntry and kShownCar: where they look for the car (0 to 47), and in the frame.
    {0xa0ce90, {0x83, 0xfe, 0x2f, 0x77, 0x2a, 0x48, 0x8b, 0x4f, 0x58, 0x48, 0x85, 0xc9, 0x74, 0x21}, 14},
    {0xa0ceb2, {0x48, 0x8d, 0x8c, 0x37, 0x80, 0x00, 0x00, 0x00, 0x48, 0x0f, 0x45, 0xc1, 0xc3}, 13},
    {0xa0ced0, {0x83, 0xfe, 0x2f, 0x77, 0x2a, 0x48, 0x8b, 0x4f, 0x58, 0x48, 0x85, 0xc9, 0x74, 0x21}, 14},
    {0xa0cef2, {0x48, 0x8d, 0x8c, 0x37, 0x80, 0x06, 0x00, 0x00, 0x48, 0x0f, 0x45, 0xc1, 0xc3}, 13},
    // The body's two pointers and shares, those of a wheel and of a suspension, and where the car has them.
    {0x907120, {0x48, 0x8b, 0x47, 0x20, 0x48, 0x8b, 0x4f, 0x28, 0xc4, 0xe2, 0x79, 0x18, 0x47, 0x30, 0xc4, 0xe2, 0x79, 0x18, 0x4f, 0x34}, 20},
    {0x909220, {0x48, 0x8b, 0x47, 0x08, 0x48, 0x8b, 0x4f, 0x10, 0xc4, 0xe2, 0x79, 0x18, 0x47, 0x18}, 14},
    {0xa05e70, {0x48, 0x8b, 0x47, 0x08, 0x48, 0x8b, 0x4f, 0x10}, 8},
    {0x907360, {0x48, 0x63, 0xc6, 0x48, 0x8d, 0x04, 0x40, 0x48, 0xc1, 0xe0, 0x04, 0x48, 0x8d, 0x44, 0x07, 0x38}, 16},
    {0x907380, {0x48, 0x63, 0xc6, 0x48, 0x8d, 0x04, 0x80, 0x48, 0x8d, 0x84, 0xc7, 0xf8, 0x00, 0x00, 0x00}, 15},
    // A car's race: its shares and its way round the course.
    {0xa05a19, {0x48, 0x8b, 0x4f, 0x10, 0xc5, 0xfa, 0x10, 0x40, 0x5c, 0xc5, 0xfa, 0x59, 0x47, 0x18}, 14},
    // A car's block: where its parts begin, and how many bones its driver has.
    {0x579d43, {0x48, 0x8d, 0x47, 0x30, 0x48, 0x8d, 0x97, 0xe0, 0x1d, 0x00, 0x00}, 11},
    {0x579d6b, {0x48, 0x8d, 0x8f, 0x60, 0x07, 0x00, 0x00}, 7},
    {0x908560, {0x48, 0x8b, 0x47, 0x10, 0x8b, 0x40, 0x2c, 0x83, 0xe0, 0x7f}, 10},
};

/// Whether this is the game, and as it was before anything of it changed.
bool KnownCode() {
    const GameCode game{g_game};
    const auto known = [&](const auto& place) { return game.Has(place); };
    const auto called = [&](const Redirect& call) { return game.Calls(call.call, call.target); };
    const auto clock_read = [&](const ClockRead& read) { return game.Has(read, kClocks); };
    const auto constant = [&](const ConstantRead& read) { return game.Has(read, kGame); };
    const u8* const car_step = g_game + kSetCarStepCode;
    return std::ranges::all_of(kRedirects, called) && game.Has(kWait, kWaitCode, sizeof(kWaitCode)) &&
           game.Has(kDrivers, kDriversCode, sizeof(kDriversCode)) && game.Has(kRules) && game.Has(kRulesPassed) &&
           game.Has(kLoadTicks, kLoadTicksCode, sizeof(kLoadTicksCode)) &&
           game.Has(kMoveClocks, kMoveClocksCode, sizeof(kMoveClocksCode)) && std::ranges::all_of(kClockReads, clock_read) &&
           game.Loads(kLoadRecord, kRecord) && game.Has(kKeepLength, kKeepLengthCode, sizeof(kKeepLengthCode)) &&
           game.Has(kCarRead, kCarReadCode, sizeof(kCarReadCode)) && std::ranges::all_of(kScaledPlaces, known) &&
           game.Has(kSlideRate) && std::ranges::all_of(kContactPlaces, known) && game.Has(kWheelLanded) &&
           game.Has(kWheelPassed) && std::ranges::all_of(kTickPlaces, known) && game.Has(kPlayedCar) &&
           std::ranges::all_of(kLengthStores, known) && std::ranges::all_of(kConstantReads, constant) &&
           KnownPhysicsReads() && std::ranges::all_of(kCarCode, known) && std::ranges::all_of(kPedalCode, known) &&
           std::ranges::all_of(kGhostCode, known) &&
           game.Has(kCarControlTable + kSetCarStep, &car_step, sizeof(car_step));
}

void Install(u8* base) {
    g_wanted = Gt7RaceRate::ParseRate(std::getenv("SHADGT_RACE_RATE"));
    if (g_wanted == NormalRate || Common::IsGt7()) {
        return;
    }
    if (!g_gts_race_hook_installed) {
        std::fprintf(stderr, "[patch] FEAT-GTS-536: SHADGT_RACE_RATE not applied, it needs GT Sport's race signal "
                             "(GAME-006)\n");
        return;
    }
    g_game = base + kTextRvaShift;
    if (!KnownCode()) {
        std::fprintf(stderr, "[patch] FEAT-GTS-536: this is not GT Sport 1.69's code, SHADGT_RACE_RATE not applied\n");
        return;
    }
    // Apart from each other: writing next to code that runs is slow.
    u8* const data = AllocNear(base);
    u8* const page = data ? AllocNear(base, CodeChanges::kRoom) : nullptr;
    if (!page) {
        std::fprintf(stderr, "[patch] FEAT-GTS-536: no memory near the game's code, SHADGT_RACE_RATE not applied\n");
        return;
    }
    g_shared = new (data) Shared{};
    g_cars.Prepare();
    g_ghosts.Prepare();
    g_frames = {.feature = "FEAT-GTS-536",
                .wait = &WaitRefresh,
                .put = Game<PutFn>(kMailboxPut),
                .take = Game<TakeFn>(kMailboxTake),
                .record = Game<RecordFn>(kRecord),
                .packet_number = kPacketNumber,
                .packet_divisor = kPacketDivisor,
                .module_frames = &g_gts_org_race_calls,
                .on_the_track = &g_gts_offline_race,
                .rate_changes = &RateChanges,
                .step_ends = &StepEnds,
                .picture = &SetPicture};

    CodeChanges changes{g_game, page, data, offsetof(Shared, ticking)};
    Xbyak::CodeGenerator& code = changes.code;
    const auto apply = [&](const auto& place) { changes.Apply(place); };

    for (const Redirect& redirect : kRedirects) {
        changes.Call(redirect.call, redirect.hook);
    }

    // The loop's own wait: the count = WaitHook(1, since). It calls functions here anyway.
    changes.Replace(kWait, kWaitStart, CodeChanges::kJump);
    Xbyak::Label wait;
    code.mov(code.edi, 1);
    code.mov(code.rsi, code.qword[code.rbp - 0x70]);
    code.call(code.ptr[code.rip + wait]);
    code.mov(code.qword[code.rbp - 0x70], code.rax);
    code.jmp(g_game + kWaited, Xbyak::CodeGenerator::T_NEAR);
    changes.Address(wait, reinterpret_cast<const void*>(&WaitHook));

    changes.Replace(kDrivers, sizeof(kDriversCode), CodeChanges::kJump);
    Xbyak::Label drivers;
    code.lea(code.rdx, code.ptr[code.rip + static_cast<const void*>(g_game + kSays)]);
    code.call(code.ptr[code.rip + drivers]);
    changes.GoOn();
    changes.Address(drivers, reinterpret_cast<const void*>(&DriversHook));

    changes.OnlyWithTick(kRules, kRulesPassed.at, [] {});

    // rcx = StepTicks(rax). The game has called a function right before, so its vector registers hold nothing.
    changes.Replace(kLoadTicks, sizeof(kLoadTicksCode), CodeChanges::kJump);
    Xbyak::Label step_ticks;
    code.db(kLoadTicksCode, 4);
    changes.CallWith(step_ticks, code.rax, code.rcx);
    changes.GoOn();
    changes.Address(step_ticks, reinterpret_cast<const void*>(&StepTicks));

    // The clocks to the 1/3000 s are written before the game's own, in one piece each. A thread that reads them
    // (kClockReads) in between finds the old ticks and the new time, never a time that goes back. rdi is free here.
    changes.Replace(kMoveClocks, sizeof(kMoveClocksCode), CodeChanges::kJump);
    {
        Xbyak::Label held;
        const auto note = [&](u32 clock, const Xbyak::Reg64& ticks, size_t member) {
            code.mov(code.rdi, code.qword[code.rax + clock]);
            code.add(code.rdi, ticks);
            code.imul(code.rdi, code.rdi, 50);
            code.add(code.rdi, code.qword[changes.Shared(offsetof(Shared, since))]);
            code.mov(code.qword[changes.Shared(member)], code.rdi);
        };
        note(kClocks + 8, code.rcx, offsetof(Shared, session_time));
        code.mov(code.dil, code.byte[code.rax + kHolds[0]]);
        code.or_(code.dil, code.byte[code.rax + kHolds[1]]);
        code.or_(code.dil, code.byte[code.rax + kHolds[2]]);
        code.jne(held);
        note(kClocks, code.rsi, offsetof(Shared, race_time));
        code.L(held);
        code.db(kMoveClocksCode, sizeof(kMoveClocksCode));
        changes.GoOn();
    }
    for (const ClockRead& read : kClockReads) {
        changes.Apply(read, kClocks, offsetof(Shared, race_time), offsetof(Shared, session_time));
    }

    changes.Load(kLoadRecord, reinterpret_cast<const void*>(&RecordHook));
    changes.Hold(kKeepLength, kKeepLengthCode, sizeof(kKeepLengthCode), offsetof(Shared, frame_least),
                 offsetof(Shared, frame_most));

    // A car's block for the recorder: r12 = ReplayCar(r12). The game calls functions before it uses a vector register.
    changes.Replace(kCarRead, sizeof(kCarReadCode), CodeChanges::kJump);
    Xbyak::Label replay_car;
    code.db(kCarReadCode, sizeof(kCarReadCode));
    changes.CallWith(replay_car, code.r12, code.r12);
    changes.GoOn();
    changes.Address(replay_car, reinterpret_cast<const void*>(&ReplayCar));

    std::ranges::for_each(kScaledPlaces, apply);
    changes.Spread(kSlideRate, code.dword[code.rbx + kSlideRateField]);
    std::ranges::for_each(kTickPlaces, apply);
    changes.OnlyWithTick(kWheelLanded, kWheelPassed.at, [] {});

    changes.OnlyWithTick(kFindContacts, kContactsPassed.at, [&] { code.mov(code.qword[code.rbp - 0x528], code.r9); });
    changes.LeaveOutWithoutTick(kMarksGo);
    changes.OnlyWithTick(kTellContacts, kContactsTold.at, [&] { code.mov(code.r12, code.rax); });
    changes.LeaveOutWithoutTick(kPlaceBefore);
    changes.Replace(kContactSteps.at, kContactSteps.size, CodeChanges::kJump);
    code.db(kContactSteps.code, kContactSteps.size);
    code.vminss(code.xmm15, code.xmm15, code.dword[changes.Shared(offsetof(Shared, most_contacts))]);
    changes.GoOn();

    changes.Replace(kPlayedCar.at, kPlayedCar.size, CodeChanges::kJump);
    code.add(code.ecx, code.dword[changes.Shared(offsetof(Shared, step_counts))]);
    code.db(kPlayedCar.code + 3, kPlayedCar.size - 3);
    changes.GoOn();

    std::ranges::for_each(kLengthStores, apply);
    std::ranges::for_each(kConstantReads, apply);
    for (const u64 at : kStepReads) {
        changes.Apply(PhysicsRead(at, offsetof(Shared, step)));
    }
    for (const u64 at : kSecondReads) {
        changes.Apply(PhysicsRead(at, offsetof(Shared, a_second)));
    }
    if (const DWORD error = changes.GoIn(); error != 0) {
        std::fprintf(stderr,
                     "[patch] FEAT-GTS-536: the game's code cannot be changed (error %lu), SHADGT_RACE_RATE not applied\n",
                     error);
        return;
    }
    g_installed = true;
    std::fprintf(stderr,
                 "[patch] FEAT-GTS-536 applied (GT Sport 1.69): its races show up to %u pictures a second, each with race "
                 "steps of its own\n",
                 g_wanted);
}

} // namespace GtsRaceRateHooks
