// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-317 (SHADGT_RACE_RATE): GT7's races show 30 to 240 pictures a second instead of 60, at their normal
// speed and each with a race step of its own.
//
// How its pictures come about is in race_rate_frames.inl. Here is what of GT7 that takes: with each update the race
// takes a step of 1/59.94 s and its clock moves on by a tick of 1/60 s, and much of it only suits those.
//
// The way out is flyingkangooroo's, who made it for the 90 Hz of a headset (RyGT PR 405, commit
// a7630035 and GFX-GT7-795); the places of the race's steps, its clock and the effects are from there:
//   - a step is as long as a picture. The game is made for that: it hands the length to the race's
//     modules, and the cars, their controls and the computer's drivers read how many steps 1/60 s has;
//   - two parts of the physics are not. One is how the driveline twists between engine and wheels: with more
//     steps the driven wheels swung against the road, which was heard, the computer's cars shifted up and down
//     all the time, and at full throttle the revs swung into the limiter. It gets what it had with the game's
//     own step, and so does the turn the game gives the player's car after a hard hit with a wall ahead: with
//     more steps that spun it (kScaledPlaces);
//   - the other is what a car touches. The game works with a single point where two cars meet. With its own step
//     they are some way in each other by then, and that point is near the middle of the door: the hit pushes the
//     car aside. With shorter steps it was where they touched first, and the hit turned the car. The game also
//     parts them by a share of the depth with each step, which threw them. So contacts are looked for and solved
//     once a tick, and only the motion has every step (kContactPlaces);
//   - what counts its steps for a time goes by the clock's ticks instead (kTickPlaces). The path behind each car
//     that gives others its slipstream is one: with four times the steps it had a quarter of its length. The
//     warning about the wrong way is another. The race's referee goes back over its last steps to judge flags,
//     overtaking and hits, so it gets one a tick (RefereeHook);
//   - some of it the game works out from the length of a step when it sets a race up, and then the race has no steps
//     of its own yet. How far the pedals go in a step, which smooths what is done with buttons and sticks, is worked
//     out anew with each length (SetStepScale), and what counts down from such a number does so with the ticks;
//   - the race's clock keeps its ticks, which rules and replays count, so some steps give none. What moves by
//     the clock reads it in milliseconds, and those get the time since the last tick as well;
//   - lap times have a clock of their own, in whole 1/3000 s. The game leaves out what a step has over those: with
//     its own step nothing, with others up to four hundredths of the time, by which every lap was too short. So each
//     step now counts for as many as the race's clock moves on by. And where a car crosses the line within a step
//     is worked out from the step's real length (kConstantReads);
//   - spray, smoke and sparks, which take a picture for 1/60 s, get the time it stands for;
//   - a replay is recorded with one frame per update and played with 60 a second, so its recorder gets
//     one update per tick (ReplayFrames), and what it writes of the cars is turned back to that tick
//     (RecordedCars);
//   - a ghost is a replay played in a race, and moves on by the time an update stands for, as in slow motion.
//     Each of its frames still is one of 60 a second, and most say how fast the car was, not where: with the length
//     of a step in place of a frame's it fell behind and jumped, once a second or so (kScaledPlaces). Between
//     two frames it is shown between them (Ghosts).
//
// Each car keeps the length of its steps from its last reset on, so it gets every new one (SetCarSteps). In a
// race with boost the game works it out anew for each step, from how many of them 1/60 s has.
//
// Everything else, menus and replays among it, keeps 60. So do online races: everyone else in them
// takes the game's own steps. The addresses are those of updates 1.71 and 1.73; all of the code is
// checked before any of it changes, and another version is left as it is.
//
// FIX-GT7-895 (SHADGT_VR_RACE_PHYSICS): in a headset the steps, the race's clock and the effects are ryty_vr.cpp's, with a
// fixed 90 steps a second as a rule. What counts its steps, or only suits the game's own, was left as it is there: the
// pedals went 1.5 times too fast, light damage healed and the slipstream's path ended in two thirds of the time. So the
// headset takes those corrections from here (Parts), and tells how long the steps are (HeadsetUpdate, HeadsetStep).
namespace Gt7RaceRateHooks {

using namespace RaceRateFrames;

/// The updates of the game that are known. What differs between them, addresses above all, is there for each, in this
/// order; a place that one of them lacks is empty.
constexpr const char* kVersionNames[] = {"1.71", "1.73"};
constexpr size_t kVersions = std::size(kVersionNames);
size_t g_version = 0; // which one runs

template <typename T> const T& Here(const T (&each)[kVersions]) {
    return each[g_version];
}

// The update loop, once per vblank.
constexpr u64 kUpdateModules[] = {0x30237a0, 0x3143c40}; // every module's update
constexpr u64 kWaitRefresh[] = {0x3454b70, 0x3561ac0};   // (n, since): until the vblank count is n past since; the count
constexpr u64 kMailboxPut[] = {0x304f030, 0x316f540};    // (mailbox, packet): the update's result, for the renderer
constexpr u64 kMailboxTake[] = {0x304f400, 0x316f910};   // (mailbox, packet): the render thread's next; false at the end
// The race's part of an update: (GTFramework::Organizer::Impl, steps) sets its steps up.
constexpr u64 kSetSteps[] = {0x1ee71c0, 0x1d03630};
// GTRaceReplay::Recorder's part of it: writes a frame of the replay. 0 when it has nothing to do.
constexpr u64 kRecord[] = {0x1b6a460, 0x3669450};
// GTRaceReplay::Player's: (player, the update's) reads the replay on, each frame over the one before.
constexpr u64 kPlay[] = {0x1b6df60, 0x366ce10};
// The race's referee: (the race's parts, the length of a step), once per step.
constexpr u64 kReferee[] = {0x1f61d40, 0x1d62cc0};
// How far the throttle, the brake and the handbrake go in a step, for each kind of controls. A table that is made when
// a race is set up, and the same one each time but for the length of a step.
constexpr u64 kMakePedals[] = {0x14a5740, 0x1582c30};

constexpr u32 kPacketNumber = 0x10;   // in a packet, u64
constexpr u32 kPacketDivisor = 0x30;  // s32: the renderer leaves out what comes less than this after the last
constexpr u32 kTicksPerStep = 0x7e4;  // in the race's session, s32: always 1
constexpr u32 kClocks = 0x7c8;        // two u64 of ticks: the race's clock, and one that also counts before the start

// A pointer to where the game keeps, at +0x20, how many race steps 1/60 s has (float). All of the cars' physics go
// by it, so it has to be that of the very step.
constexpr u64 kStepScale[] = {0x58faaf0, 0x5cfe620};

// GTVehicle::CarControl, in the Organizer's Impl, its table, and the function in it that gives a car the
// length of its steps (SetCarSteps does as it does): (this, car, share of the time).
constexpr u32 kCarControl[] = {0x2560, 0x2568};
constexpr u64 kCarControlTable[] = {0x543dc70, 0x5838790};
constexpr u32 kSetCarStep = 0x1a0;
constexpr u64 kSetCarStepCode[] = {0x24fb370, 0x2225ae0};
constexpr u32 kDynamics = 0x1c8;     // in the control; at +8 of it a pointer to the cars, and how many
constexpr u32 kCarSize[] = {0x4f60, 0x4f70};
constexpr u32 kCarState[] = {0x4b88, 0x4b98}; // a pointer
constexpr u32 kCarKind = 3;          // in the state, u8; 4 keeps the race's own time
constexpr u32 kCarTime = 0x144;      // its share of the race's time, 1 as a rule; the length of a step, s,
                                     // and the inverse of that follow

/// What the game's code reads in place of its constants, here with their values. In a page of its own
/// near that code.
struct Shared {
    // Both clocks to the 1/3000 s, as ticks * 50 and the time since. The game's own threads write and
    // read them (the stubs in Install), each in one piece.
    u64 race_time = 0;
    u64 session_time = 0;
    u64 since = 0;            ///< since the clocks' last tick was due
    float step = kGameStep;   ///< the length of the race's next step, s
    float update = kGameStep; ///< the length of the update, s
    float ticks = 1;          ///< the same in ticks of 1/60 s
    float steps = 1;          ///< and how many of them a tick has
    float a_second = 60;      ///< and a second
    float counts = 3000;      ///< times a step's length: a little more than the whole 1/3000 s it counts for
    float most_contacts = 60; ///< steps of the contacts in a second, see kContactPlaces
    float in_a_second = 60;   ///< times the steps in 1/60 s, as a whole number: a second as the race's clock counts it
    float one_less = -1;      ///< what a step takes off a number of ticks
    float a_tenth = 0.1f, a_fifth = 0.2f; ///< of the way to where it is to go, with a step
    u32 ticking = 1;          ///< the race's step takes its clock on by a tick, see kTickPlaces and kContactPlaces;
                              ///< 2: it does not (compared with 1, "greater")
    // Drift trials: a step with more points than these sounds faster, and points a tick is yet to count.
    float drift_many[3] = {10, 6, 2};
    float drift_points = 0;
    // The effects, set for each picture.
    double pictures[2] = {60.0, 120.0};                 ///< in a second, and twice that
    float effects = kGameStep;                          ///< the length of an update in the picture, s
    float picture = std::bit_cast<float>(kGamePicture); ///< the length of the picture, s
    // The tyres' leave out what comes to less than these in a picture.
    float least = 0.3f, least_light = 0.1f, least_far = 0.01f, least_ground = 0.001f;
    // Replays.
    float play_ticks = 1, play_steps = 1;                 ///< `ticks` and `steps` for a player
    float frame_least = 0;                                ///< the length of a frame recorded, s, is
    float frame_most = std::numeric_limits<float>::max(); ///< held between these two
    // With each step the game mixes what it shows of the throttle and of the brake: this much of the old
    // value and that much of the new one.
    alignas(16) float pedals_old[4] = {0.55f, 0.7f};
    alignas(16) float pedals_new[4] = {0.45f, 0.3f};
};
constexpr Shared kGame{};

using StepFn = void(PS4_SYSV_ABI*)();
using SetStepsFn = void(PS4_SYSV_ABI*)(u8*, s32);
using PlayFn = void(PS4_SYSV_ABI*)(u8*, void*);
using RefereeFn = void(PS4_SYSV_ABI*)(u8*, float);

u8* g_game = nullptr; // where the eboot's address 0 is
Shared* g_shared = nullptr;
bool g_headset = false; ///< FIX-GT7-895: the headset's part of the hooks is in; g_installed stays false then
bool g_headset_replay = false; ///< FIX-GT7-906: and that of the replays (either can be in without the other)
bool g_passes_tick = false;    ///< FIX-GT7-906: the headset's next step goes on past a tick
template <typename Fn> Fn Game(const u64 (&function)[kVersions]) {
    return reinterpret_cast<Fn>(g_game + Here(function));
}

/// How many steps the race has in 1/60 s, 0: the game's own. Seen to in every update: the game may make that
/// value anew. What it is now.
float SetStepScale(float steps) {
    static float game = 1; // its own value...
    static float ours = 0; // ...and what it was made into; 0: nothing
    u8* const holder = Read<u8*>(g_game + Here(kStepScale));
    if (!holder || (steps == 0 && ours == 0)) {
        return steps;
    }
    const float now = Read<float>(holder + 0x20);
    if (now != ours) {
        game = now;
    }
    ours = game * steps;
    const float wanted = ours != 0 ? ours : game;
    if (wanted != now) {
        std::memcpy(holder + 0x20, &wanted, sizeof(wanted));
        Game<StepFn>(kMakePedals)();
    }
    return wanted;
}

/// What the replay's recorder writes of a car (RecordedCars), and what a ghost is shown from.
struct CarFrame {
    static constexpr u32 Size = 0x2180;
    static constexpr u32 Parts[] = {0x30, 0x9d0}; // where the pointers at its start lead to
    static constexpr u32 Pointers = 16;
    static constexpr u32 Body = Parts[1], Rotation = Body, Place = 0x9e0;
    static constexpr u32 EntrySize = 0x70, EntryWay = 0x68; // the block of a car's race; in it its way round the course

    // The numbers in it that move evenly, as a recorded race shows. All others are switches, counters and the like, and
    // are written as they are.
    static constexpr u32 Bones = 0xb90, BoneSize = 0x20, BoneCount = 28;    // of the driver: a rotation and a place each
    static constexpr u32 Wheels = 0x1c70, WheelSize = 0xd0, WheelCount = 4; // a rotation, a place and more each
    static constexpr Run Runs[] = {
        {0x9e0, 0x9e8},   {0x9f0, 0x9f8},   {0xa00, 0xa08},   {0xa10, 0xa1c},   {0xa28, 0xa30},   {0xa38, 0xa5c},
        {0xa68, 0xa7c},   {0xa84, 0xa84},   {0xa8c, 0xa90},   {0xa98, 0xa9c},   {0xab0, 0xab0},   {0xacc, 0xacc},
        {0xad4, 0xae4},   {0xafc, 0xafc},   {0xb04, 0xb1c},   {0x1bf0, 0x1bf0}, {0x1c0c, 0x1c10}, {0x1c18, 0x1c20},
        {0x1fb0, 0x1fb8}, {0x1fc4, 0x1fd4}, {0x1ff0, 0x1ff8}, {0x2004, 0x2014}, {0x2034, 0x2034}, {0x2044, 0x2054},
        {0x2074, 0x2074}, {0x2084, 0x2094},
    };
    static constexpr Run BoneRuns[] = {{0x10, 0x18}};
    static constexpr Run WheelRuns[] = {{0x10, 0x18}, {0x20, 0x28}, {0x30, 0x30}, {0x40, 0x4c}, {0x70, 0x74}, {0xa4, 0xa4}};

    static bool Known(const u8* car) {
        return Read<const u8*>(car) == car + Parts[0] && Read<const u8*>(car + 8) == car + Parts[1];
    }
    static void Turn(u8* frame, const u8* before, float back) {
        TurnBackRotation(frame, before, Rotation, back);
        TurnBack(frame, before, 0, Runs, back);
        for (u32 bone = 0; bone < BoneCount; ++bone) {
            const u32 at = Bones + bone * BoneSize;
            TurnBackRotation(frame, before, at, back);
            TurnBack(frame, before, at, BoneRuns, back);
        }
        for (u32 wheel = 0; wheel < WheelCount; ++wheel) {
            const u32 at = Wheels + wheel * WheelSize;
            TurnBackRotation(frame, before, at, back);
            TurnBack(frame, before, at, WheelRuns, back);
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
constexpr u32 kPlayerFrame[] = {0x130760, 0x1302c0};
constexpr u32 kPlayerKind[] = {0x1306d0, 0x130230};
constexpr u32 kPlayerFree[] = {0x13080f, 0x130377};
constexpr u32 kPlayerNumber[] = {0x1307dc, 0x130344};
constexpr u32 kPlayerRest[] = {0x1307e8, 0x130350};
constexpr u32 kPlayerCar[] = {0x130808, 0x130370};
constexpr u64 kShownCar[] = {0x1fb80d0, 0x377c1b0};
constexpr u64 kShownEntry[] = {0x1fb80a0, 0x377c180};

/// Gives each car the length of the race's next step. It has had the one from its last reset, which is
/// that of the rate the race had then.
void SetCarSteps(const u8* race, float length) {
    const u8* const control = Read<u8*>(race + Here(kCarControl));
    if (!control || Read<u8*>(control) != g_game + Here(kCarControlTable)) {
        return;
    }
    const u8* const dynamics = Read<u8*>(control + kDynamics);
    const u8* const cars = dynamics ? Read<u8*>(dynamics + 8) : nullptr;
    const u8* const first = cars ? Read<u8*>(cars) : nullptr;
    const s32 count = first ? Read<s32>(cars + 8) : 0;
    for (s32 car = 0; car < std::min(count, 64); ++car) {
        u8* const state = Read<u8*>(first + static_cast<size_t>(car) * Here(kCarSize) + Here(kCarState));
        if (!state) {
            continue;
        }
        const float step = state[kCarKind] == 4 ? length : length * Read<float>(state + kCarTime);
        const float steps[2] = {step, 1 / step};
        std::memcpy(state + kCarTime + 4, steps, sizeof(steps));
    }
}

/// What the counters and what is smoothed with each step get: the game's own numbers.
void SetOwnShares() {
    Shared& shared = *g_shared;
    Set(shared.ticks, kGame.ticks);
    Set(shared.steps, kGame.steps);
    Set(shared.play_ticks, kGame.play_ticks);
    Set(shared.play_steps, kGame.play_steps);
    Set(shared.a_second, kGame.a_second);
    Set(shared.in_a_second, kGame.in_a_second);
    Set(shared.one_less, kGame.one_less);
    Set(shared.a_tenth, kGame.a_tenth);
    Set(shared.a_fifth, kGame.a_fifth);
    Set(shared.ticking, kGame.ticking);
    for (size_t i = 0; i < std::size(shared.drift_many); ++i) {
        Set(shared.drift_many[i], kGame.drift_many[i]);
    }
    Set(shared.drift_points, kGame.drift_points);
    for (size_t pedal = 0; pedal < 2; ++pedal) {
        Set(shared.pedals_old[pedal], kGame.pedals_old[pedal]);
        Set(shared.pedals_new[pedal], kGame.pedals_new[pedal]);
    }
}

/// The same for steps of `length` s, of which a tick has `steps`.
void SetShares(float steps, double length) {
    Shared& shared = *g_shared;
    Set(shared.ticks, 1 / steps);
    Set(shared.steps, steps);
    Set(shared.play_ticks, 1 / steps);
    Set(shared.play_steps, steps);
    Set(shared.a_second, kGame.a_second * steps);
    // The game cuts in_a_second times the steps it has now down to a whole number.
    Set(shared.in_a_second, (kGame.in_a_second + 0.5f) / steps);
    Set(shared.one_less, kGame.one_less / steps);
    Set(shared.a_tenth, 1 - Gt7RaceRate::Decay(1 - kGame.a_tenth, length));
    // This one is of the throttle, and what a step lets go of it comes off again in each (kMakePedals): with this
    // share of a step it stays where both hold it with the game's own.
    Set(shared.a_fifth, kGame.a_fifth / (kGame.a_fifth + (1 - kGame.a_fifth) * steps));
    for (size_t i = 0; i < std::size(shared.drift_many); ++i) {
        Set(shared.drift_many[i], kGame.drift_many[i] / steps);
    }
    for (size_t pedal = 0; pedal < 2; ++pedal) {
        const float old = Gt7RaceRate::Decay(kGame.pedals_old[pedal], length);
        Set(shared.pedals_old[pedal], old);
        Set(shared.pedals_new[pedal], 1 - old);
    }
}

/// A race begins with its own rate, or the game has its own 60 again.
void RateChanges(bool own) {
    g_cars.Forget();
    Shared& shared = *g_shared;
    Set<u64>(shared.since, 0);
    Set(shared.step, kGameStep);
    Set(shared.update, kGameStep);
    Set(shared.counts, kGame.counts);
    SetOwnShares();
    Set(shared.frame_least, own ? kGame.frame_least : kGameStep);
    Set(shared.frame_most, own ? kGame.frame_most : kGameStep);
}

void PS4_SYSV_ABI UpdateHook() {
    if (const float steps = BeginUpdate(); steps != 0) {
        // The race's next step goes to the game as a float, whatever its length. The game works out a car's step
        // by dividing its own by how many there are, and so does this one: all of them get the same.
        const float step = kGameStep / SetStepScale(steps);
        Shared& shared = *g_shared;
        Set(shared.step, step);
        Set(shared.update, step);
        // The game cuts step * counts down to a whole number.
        Set(shared.counts, (static_cast<float>(g_pace.StepCounts()) + 0.5f) / step);
        SetShares(steps, g_length);
        Set(shared.ticking, g_pace.Ticks() ? 1u : 2u);
    } else {
        SetStepScale(0);
    }
    Game<StepFn>(kUpdateModules)();
}
// The race's part of the update. Its steps get their length from the game's own code (kLengthStores).
void PS4_SYSV_ABI SetStepsHook(u8* race, s32 steps) {
    static bool changed = false;
    const bool own = !OwnRate();
    if (!own || changed) {
        SetCarSteps(race, g_shared->step);
    }
    changed = !own;
    if (!own && g_pace.PassesTick()) {
        g_cars.KeepBefore();
    }
    Game<SetStepsFn>(kSetSteps)(race, steps);
}

// A step ends: how many ticks it gives the race's clock.
s64 PS4_SYSV_ABI StepTicks(u8* session) {
    const s32 ticks = Read<s32>(session + kTicksPerStep);
    return EndStep(Read<u64>(session + kClocks)) ? ticks : 0;
}
/// The same, in a race with a rate of its own.
void StepEnds(bool tick) {
    if (tick) {
        g_cars.PastTick(static_cast<float>(g_pace.PastTick()));
    }
    // The game's readers add this to whole ticks, in the 1/3000 s they count in.
    Set(g_shared->since, u64{g_pace.Counts()});
}

/// The render thread's next picture is `length` of the game's own long, and shows that many updates.
void SetPicture(float length, u32 updates) {
    Shared& shared = *g_shared;
    Set(shared.pictures[0], kGame.pictures[0] / length);
    Set(shared.pictures[1], kGame.pictures[1] / length);
    // The game multiplies this one with the updates since the last picture.
    Set(shared.effects, kGame.effects * length / static_cast<float>(updates));
    Set(shared.picture, kGame.picture * length);
    Set(shared.least, kGame.least * length);
    Set(shared.least_light, kGame.least_light * length);
    Set(shared.least_far, kGame.least_far * length);
    Set(shared.least_ground, kGame.least_ground * length);
}

// The race's referee has a step a tick, as long as the game's own.
void PS4_SYSV_ABI RefereeHook(u8* race, float length) {
    if (g_shared->ticking == kGame.ticking) {
        Game<RefereeFn>(kReferee)(race, OwnRate() ? kGameStep : length);
    }
}

// FIX-GT7-895: in a headset ryty_vr.cpp has the steps and calls these two.

/// The race's part of an update, before its steps: `rate` of them a second from now on, 60 are the game's own.
void HeadsetUpdate(const u8* race, u32 rate) {
    if (!g_headset && !g_headset_replay) {
        return;
    }
    if (g_headset_replay && g_passes_tick) {
        g_cars.KeepBefore();
    }
    const bool own = rate == NormalRate;
    const float steps = static_cast<float>(rate) / NormalRate;
    if (g_headset) {
        SetStepScale(own ? 0 : steps); // it makes the pedals' table anew where this changes
    }
    if (rate == g_rate.load(std::memory_order_relaxed)) {
        return;
    }
    const float step = kGameStep / steps;
    Set(g_shared->step, step);
    SetOwnShares(); // with them the next step counts as one with a tick: at 60 nothing sets that any more
    if (!own) {
        SetShares(steps, 1.0 / rate);
    }
    if (g_headset) {
        SetCarSteps(race, step);
    }
    if (g_headset_replay) {
        Set(g_shared->frame_least, own ? kGame.frame_least : kGameStep);
        Set(g_shared->frame_most, own ? kGame.frame_most : kGameStep);
        g_passes_tick = false;
        g_cars.Forget();
    }
    g_rate.store(rate, std::memory_order_release);
}

/// A step ends: whether the race's clock moves on by a tick with the next one, and goes on past it. `ticked`: it did
/// with this one, of which `past` came after the tick.
void HeadsetStep(bool ticks, bool passes, bool ticked, float past) {
    if (g_headset) {
        Set(g_shared->ticking, ticks ? 1u : 2u);
    }
    if (g_headset_replay) {
        if (ticked) {
            g_cars.PastTick(past);
        }
        g_passes_tick = passes;
        g_replay.Step(ticked);
    }
}

/// DIAG-GT7-908 (RYGT_TEST_GHOST_LOG=1): every 90 updates of a ghost: the frames it went on by, its way in m, the shortest and
/// longest way of an update, and the most that two updates one after the other differ by. A ghost that moves evenly has next to
/// nothing there; one whose frames are too long runs ahead and jumps back.
void TellGhost(const u8* block, const u8* before, float share, s32 number) {
    static struct {
        const u8* block;
        double last[3], way, sum, least, most, change;
        s32 first;
        u32 updates;
    } seen{};
    double place[3], way = 0;
    for (u32 n = 0; n < 3; ++n) {
        const float to = Read<float>(block + CarFrame::Place + n * 4), from = before ? Read<float>(before + CarFrame::Place + n * 4) : to;
        place[n] = from + double(to - from) * share;
        way += (place[n] - seen.last[n]) * (place[n] - seen.last[n]);
    }
    way = std::sqrt(way);
    if (seen.updates != 0) {
        seen.sum += way, seen.least = std::min(seen.least, way), seen.most = std::max(seen.most, way);
        if (seen.updates > 1) seen.change = std::max(seen.change, std::abs(way - seen.way));
    }
    std::memcpy(seen.last, place, sizeof(place));
    seen.way = way;
    if (seen.updates == 0) seen.first = number, seen.least = 1e9;
    if (++seen.updates > 90) {
        std::fprintf(stderr, "[ghost] DIAG-GT7-908: 90 updates, %d frames, %.2f m; an update %.3f to %.3f m, from one to the next %.3f at most\n",
                     number - seen.first, seen.sum, seen.least, seen.most, seen.change);
        seen.updates = 0, seen.sum = seen.most = seen.change = 0;
    }
}

// A replay's player, another one of an update's jobs.
void PS4_SYSV_ABI PlayHook(u8* player, void* update) {
    static const Player at{Here(kPlayerFrame),  Here(kPlayerKind), Here(kPlayerFree),       Here(kPlayerNumber),
                           Here(kPlayerRest),   Here(kPlayerCar),  Game<ShownFn>(kShownCar), Game<ShownFn>(kShownEntry)};
    if (g_headset_replay) {
        const bool ghost = player[at.kind] == 2 && player[at.free] == 0;
        const Gt7RaceRate::PlayerShares shares = Gt7RaceRate::HeadsetPlayer(g_rate.load(std::memory_order_relaxed), ghost);
        Set(g_shared->play_ticks, shares.ticks);
        Set(g_shared->play_steps, shares.steps);
    }
    static const bool told = std::getenv("RYGT_TEST_GHOST_LOG") != nullptr;
    g_ghosts.Update(
        at, player, [&] { Game<PlayFn>(kPlay)(player, update); },
        [&](const u8* block, const u8* before, float share) {
            if (told) {
                TellGhost(block, before, share, Read<s32>(player + at.number));
            }
        });}

struct Redirect {
    u64 call[kVersions];            // a rel32 call in the game...
    const u64 (&target)[kVersions]; // ...of this function
    const void* hook;
};
const Redirect kRedirects[] = {
    {{0x304e749, 0x316ec60}, kUpdateModules, reinterpret_cast<const void*>(&UpdateHook)},
    {{0x1ef193d, 0x1d0d4f6}, kSetSteps, reinterpret_cast<const void*>(&SetStepsHook)},
    {{0x304e989, 0x316eeff}, kWaitRefresh, reinterpret_cast<const void*>(&WaitHook)},
    {{0x304ea97, 0x316f015}, kMailboxPut, reinterpret_cast<const void*>(&PutHook)},
    {{0x304f19e, 0x316f6ae}, kMailboxTake, reinterpret_cast<const void*>(&TakeHook)},
    {{0x1b6de12, 0x366ccf2}, kPlay, reinterpret_cast<const void*>(&PlayHook)},
    {{0x1f245c4, 0x1d26539}, kReferee, reinterpret_cast<const void*>(&RefereeHook)},
};

// movsxd r14, dword ptr [rax + kTicksPerStep], at the end of a step; rax is the race's session.
constexpr u64 kLoadTicks[] = {0x1f1fea2, 0x1d21334};
constexpr u8 kLoadTicksCode[] = {0x4c, 0x63, 0xb0, 0xe4, 0x07, 0x00, 0x00};

// vmovdqu xmmword ptr [rbx + kClocks], xmm0: both clocks move on, while the race runs and while it does
// not. The zero flag still says whether the race's own counts.
constexpr u64 kStoreClocks[][kVersions] = {{0x1f1feed, 0x1d2137f}, {0x1f1ff95, 0x1d216d4}};
constexpr u8 kStoreClocksCode[] = {0xc5, 0xfa, 0x7f, 0x83, 0xc8, 0x07, 0x00, 0x00};

constexpr ClockRead kClockReads[][kVersions] = {
    {{0x1f19d05}, {0x1d1be95}},
    {{0x1f1d407}, {0x1d1f6b7}},
    {{0x1f1d43b, true}, {0x1d1f6eb, true}},
    {{0x1f2dc79, false, true}, {0x1d2f87a, false, true}},
    {{0x1f2df6c}, {0x1d2fb9e}},
    {{0x1f36230}, {0x1d376a0}},
    {{0x1f3657d}, {0x1d379f8}},
    {{0x1f3b19d}, {0x1d3c57d}},
    {{0x1f9be62}, {0x1d9c322}},
    {{0x1f9c1e9}, {0x1d9c6a9}},
    {{0x2440eae}, {0x216c54e}},
};

// lea rcx, [kRecord], where the recorder's job is made.
constexpr u64 kLoadRecord[] = {0x1b6a3e7, 0x36693d7};

// vmovss dword ptr [rbp - 0xd4], xmm0, in the recorder: the length of the frame. The replay's own length
// is the sum of them.
constexpr u64 kKeepLength[] = {0x1b6a56f, 0x366955f};
constexpr u8 kKeepLengthCode[kVersions][8] = {{0xc5, 0xfa, 0x11, 0x85, 0x2c, 0xff, 0xff, 0xff},
                                              {0xc5, 0xfa, 0x11, 0x85, 0x24, 0xff, 0xff, 0xff}};

// lea reg, [r12 + rax + 0x4450], in the recorder, where it finds a car's block, right after the code that
// multiplies the car's number with the size of one: for the frame itself, and for the player's lap.
struct CarRead {
    u64 at;
    u8 code[8];
    int reg; // as x64 numbers them
};
constexpr CarRead kCarReads[][kVersions] = {
    {{0x1fb5a68, {0x49, 0x8d, 0x84, 0x04, 0x50, 0x44, 0x00, 0x00}, 0}, {0x3779b41, {0x49, 0x8d, 0x84, 0x04, 0x50, 0x44, 0x00, 0x00}, 0}},
    {{0x1b6caa1, {0x49, 0x8d, 0x8c, 0x04, 0x50, 0x44, 0x00, 0x00}, 1}, {0x366baa3, {0x49, 0x8d, 0x8c, 0x04, 0x50, 0x44, 0x00, 0x00}, 1}},
};
constexpr u8 kCarNumberCode[] = {0x48, 0x69, 0xc0, 0x80, 0x21, 0x00, 0x00}; // imul rax, rax, CarFrame::Size

// Numbers that only suit the game's own step, scaled by how long the step is. Most are of how a car's driveline
// twists between engine and wheels. The game works that out in a function of its own and in three more places, one
// for each way its axles can be driven:
//   - the stiffness times the step's length twice is what damps the twisting, which has next to no damper of its
//     own. With a shorter step it damps less, so the second length has to be a tick's;
//   - a share of the twisting's speed goes to the axle's with every step, whatever its length. So it has to be
//     less with a shorter one.
constexpr ScaledPlace kScaledPlaces[][kVersions] = {
    {{0x14a1714, {0xc5, 0xc2, 0x59, 0xe8, 0xc5, 0xd2, 0x59, 0xe8}, 8, 8, 5, offsetof(Shared, steps)},
     {0x157ed44, {0xc5, 0xc2, 0x59, 0xe8, 0xc5, 0xd2, 0x59, 0xe8}, 8, 8, 5, offsetof(Shared, steps)}},
    {{0x1466ae2, {0xc5, 0x1a, 0x59, 0xa5, 0x40, 0xff, 0xff, 0xff}, 8, 8, 12, offsetof(Shared, steps)},
     {0x153ea9a, {0xc4, 0x41, 0x22, 0x59, 0xdd}, 5, 5, 11, offsetof(Shared, steps)}},
    {{0x1466e59, {0xc4, 0x41, 0x32, 0x59, 0xcd}, 5, 5, 9, offsetof(Shared, steps)},
     {0x15420ad, {0xc4, 0x41, 0x3a, 0x59, 0xc2}, 5, 5, 8, offsetof(Shared, steps)}},
    {{0x1466f8d, {0xc4, 0xc1, 0x3a, 0x59, 0xfd, 0xc5, 0x92, 0x59, 0xff}, 9, 9, 7, offsetof(Shared, steps)},
     {0x15421ee, {0xc4, 0xc1, 0x3a, 0x59, 0xf9, 0xc5, 0xb2, 0x59, 0xff}, 9, 9, 7, offsetof(Shared, steps)}},
    {{0x14a174c, {0xc5, 0xf2, 0x59, 0xc8, 0xc5, 0xfa, 0x11, 0x09}, 8, 4, 1, offsetof(Shared, ticks)},
     {0x157ed7c, {0xc5, 0xf2, 0x59, 0xc8, 0xc5, 0xfa, 0x11, 0x09}, 8, 4, 1, offsetof(Shared, ticks)}},
    {{0x1466b6f, {0xc4, 0x41, 0x32, 0x59, 0xc0, 0xc4, 0x21, 0x7a, 0x11, 0x44, 0xbd, 0xb0}, 12, 5, 8, offsetof(Shared, ticks)},
     {0x153eb25, {0xc5, 0xba, 0x59, 0xff, 0xc4, 0xa1, 0x7a, 0x11, 0x7c, 0x9d, 0xb0}, 11, 4, 7, offsetof(Shared, ticks)}},
    {{0x1466ea2, {0xc5, 0xd2, 0x59, 0xe4, 0xc5, 0xfa, 0x11, 0x65, 0xb0}, 9, 4, 4, offsetof(Shared, ticks)},
     {0x15420f4, {0xc5, 0xda, 0x59, 0xeb, 0xc5, 0xfa, 0x11, 0x6d, 0xb0}, 9, 4, 5, offsetof(Shared, ticks)}},
    {{0x1466fdb, {0xc5, 0xea, 0x59, 0xd9, 0xc5, 0xfa, 0x11, 0x5d, 0xb4}, 9, 4, 3, offsetof(Shared, ticks)},
     {0x154223a, {0xc5, 0xf2, 0x59, 0xd2, 0xc5, 0xfa, 0x11, 0x55, 0xb4}, 9, 4, 2, offsetof(Shared, ticks)}},
    // After a hard hit with a wall ahead the game turns the player's car away from it: for a quarter of a second it
    // adds to its turning with each step.
    {{0x14488b0, {0xc5, 0xf2, 0x59, 0xca, 0xc5, 0xfa, 0x11, 0x8b, 0x30, 0x01, 0x00, 0x00}, 12, 4, 1, offsetof(Shared, ticks)},
     {0x1528ed7, {0xc5, 0xf2, 0x59, 0xca, 0xc5, 0xfa, 0x11, 0x8b, 0x30, 0x01, 0x00, 0x00}, 12, 4, 1, offsetof(Shared, ticks)}},
    // A replay's player: how many frames an update moves it on by, how long each of them is, s, which it gets as the
    // length of the update, and the updates it had to wait before its first, one frame each.
    {{0x1b6e0c4, {0xc5, 0xf2, 0xc2, 0xd2, 0x01, 0xc5, 0xfa, 0x58, 0xc4}, 9, 0, 4, offsetof(Shared, play_ticks)},
     {0x366cf5d, {0xc5, 0xfa, 0xc2, 0xdb, 0x01, 0xc5, 0xf2, 0x58, 0xcc}, 9, 0, 4, offsetof(Shared, play_ticks)}},
    {{0x1b6e0cd, {0xc5, 0xe8, 0x54, 0xd3, 0xc5, 0xf8, 0x29, 0x95, 0x50, 0xff, 0xff, 0xff}, 12, 4, 2, offsetof(Shared, play_steps)},
     {0x366cf77, {0xc5, 0xe0, 0x54, 0xd2, 0x4c, 0x8d, 0x4b, 0x70}, 8, 4, 2, offsetof(Shared, play_steps)}},
    {{0x1b6e0d9, {0xc5, 0xd2, 0x2a, 0x93, 0x14, 0x08, 0x13, 0x00}, 8, 8, 2, offsetof(Shared, play_ticks)},
     {0x366cfa0, {0xc5, 0xd2, 0x2a, 0xd7, 0x29, 0xf9}, 6, 4, 2, offsetof(Shared, play_ticks)}},
};

// GT7's collisions: a step of its engine looks for contacts, solves them and moves the bodies, and the function
// that calls it with the cars tells each what it has touched. Without a tick only the bodies move.
enum class Contact { Find, MarksGo, Tell, Step, PlaceBefore };
constexpr Code kContactPlaces[][kVersions] = {
    // mov r15, qword ptr [rbp - 0x508] (the engine), where it begins to look for contacts. 1.73 has it in rbx, and in r9
    // from where the bodies move.
    {{0x2751c5c, {0x4c, 0x8b, 0xbd, 0xf8, 0xfa, 0xff, 0xff}, 7},
     {0x24ab65c, {0x48, 0x8b, 0x9d, 0xf8, 0xfa, 0xff, 0xff}, 7, {0x49, 0x89, 0xd9}, 3}},
    // What a car has touched in the last step goes.
    {{0x2544eee,
      {0x41, 0xc6, 0x44, 0x24, 0x59, 0x00, 0xc4, 0x41, 0x7a, 0x7f, 0x44, 0x24, 0x60, 0x4d, 0x89, 0x8c, 0x24, 0x80, 0x00, 0x00, 0x00},
      21},
     {0x226dc0e,
      {0x41, 0xc6, 0x44, 0x24, 0x59, 0x00, 0xc4, 0x41, 0x7a, 0x7f, 0x44, 0x24, 0x60, 0x4d, 0x89, 0x8c, 0x24, 0x80, 0x00, 0x00, 0x00},
      21}},
    // mov r9, qword ptr [rbp - 0xa8] (the caller's object), after the engine's step.
    {{0x25456b4, {0x4c, 0x8b, 0x8d, 0x58, 0xff, 0xff, 0xff}, 7}, {0x226e3d4, {0x4c, 0x8b, 0x8d, 0x58, 0xff, 0xff, 0xff}, 7}},
    // vdivss xmm15, xmm14, dword ptr [rbp - 0x7c0] (0x7a0 in 1.73): how many steps a second has, for the contacts. A tenth of the
    // depth is parted in each.
    {{0x275435f, {0xc5, 0x0a, 0x5e, 0xbd, 0x40, 0xf8, 0xff, 0xff}, 8}, {0x24addd3, {0xc5, 0x0a, 0x5e, 0xbd, 0x60, 0xf8, 0xff, 0xff}, 8}},
    // Where a body is before it moves. The next search goes from there to see what it has passed through.
    {{0x2754592, {0xc4, 0x41, 0x78, 0x11, 0x54, 0x24, 0x10, 0xc4, 0xc1, 0x78, 0x11, 0x4c, 0x24, 0x30}, 14},
     {0x24ae020, {0xc4, 0x41, 0x78, 0x11, 0x56, 0x10, 0xc4, 0xc1, 0x78, 0x11, 0x4e, 0x30}, 12}},
};
// Where it goes on without them: the bodies' motion, and the cars taking over where they are now, which needs all
// of the engine's cars done (r13) and a mask of signs (xmm12).
constexpr Code kContactsPassed[][kVersions] = {
    {{0x27544d7, {0x41, 0x0f, 0xb7, 0x47, 0x40, 0x66, 0x85, 0xc0}, 8}, {0x24adf5a, {0x41, 0x0f, 0xb7, 0x41, 0x40, 0x66, 0x85, 0xc0}, 8}},
    {{0x2545c2c, {0x49, 0x8b, 0x41, 0x20, 0x4c, 0x39, 0xe8, 0x0f, 0x84}, 9},
     {0x226ea79, {0x49, 0x8b, 0x41, 0x20, 0x4c, 0x39, 0xe8, 0x0f, 0x84}, 9}},
};

// Counters that take a step for 1/60 s, where the game mostly asks how many steps that has.
constexpr TickPlace kTickPlaces[][kVersions] = {
    {{0x1441144, {0xfe, 0x88, 0x86, 0x0f, 0x00, 0x00}, 6, 0, 6},
     {0x1522039, {0xfe, 0x88, 0x8a, 0x0f, 0x00, 0x00}, 6, 0, 6}}, // the next point of a car's path
    {{0x1464b01, {0x41, 0xfe, 0x8f, 0x05, 0x0b, 0x00, 0x00}, 7, 0, 7},
     {0x153e520, {0x41, 0xfe, 0x8c, 0x24, 0x09, 0x0b, 0x00, 0x00}, 8, 0, 8}}, // the average fuel consumption
    {{0x142c50a, {0xfe, 0xc8, 0x41, 0x88, 0x87, 0x0b, 0x11, 0x00, 0x00}, 9, 0, 2},
     {0x150a0ab, {0xfe, 0xc8, 0x41, 0x88, 0x87, 0x0f, 0x11, 0x00, 0x00}, 9, 0, 2}}, // a controller's rumble from the road
    {{0x142c329, {0xff, 0xc1, 0x48, 0x8d, 0x93, 0x0a, 0x11, 0x00, 0x00}, 9, 0, 2},
     {0x150a06e, {0xff, 0xc1, 0x48, 0x8d, 0x93, 0x0e, 0x11, 0x00, 0x00}, 9, 0, 2}}, // its light, above 49 km/h...
    {{0x142c682, {0x40, 0xfe, 0xc6, 0x40, 0x80, 0xfe, 0x1d}, 7, 0, 3},
     {0x150a283, {0x40, 0xfe, 0xc6, 0x40, 0x80, 0xfe, 0x1d}, 7, 0, 3}}, // ...and below
    // The wrong way: for 2.5 s or longer, then the warning; and until it goes.
    {{0x1f88a68, {0x3d, 0x2c, 0x01, 0x00, 0x00, 0x89, 0x83, 0x20, 0x03, 0x00, 0x00}, 11, 5, 6},
     {0x1d890a6, {0x3d, 0x2c, 0x01, 0x00, 0x00, 0x89, 0x83, 0x20, 0x03, 0x00, 0x00}, 11, 5, 6}},
    {{0x1f88ab7, {0x83, 0xca, 0xfe, 0x01, 0xd1, 0x89, 0x8b, 0x20, 0x03, 0x00, 0x00}, 11, 0, 5},
     {0x1d890ec, {0x83, 0xca, 0xfe, 0x01, 0xd1, 0x89, 0x8b, 0x20, 0x03, 0x00, 0x00}, 11, 0, 5}},
    // Ten seconds until a place in the race that is not settled is taken as it is, and two where that is enough. 1.73
    // has only one of the two that 1.71 has of each.
    {{0x1f25c95, {0x3d, 0x58, 0x02, 0x00, 0x00, 0x42, 0x89, 0x8c, 0x2b, 0xf0, 0x0b, 0x02, 0x00}, 13, 5, 8}, {}},
    {{0x1f928f6, {0x3d, 0x58, 0x02, 0x00, 0x00, 0x41, 0x89, 0x8c, 0x24, 0xe0, 0x04, 0x00, 0x00}, 13, 5, 8},
     {0x1d92c11, {0x3d, 0x58, 0x02, 0x00, 0x00, 0x89, 0x8f, 0xe0, 0x04, 0x00, 0x00}, 11, 5, 6}},
    {{0x1f2711e, {0x42, 0x89, 0x8c, 0x2b, 0xf0, 0x0b, 0x02, 0x00}, 8, 0, 8}, {}},
    {{0x1f92a32, {0x45, 0x89, 0xac, 0x24, 0xe0, 0x04, 0x00, 0x00}, 8, 0, 8},
     {0x1d92d5b, {0x44, 0x89, 0xa7, 0xe0, 0x04, 0x00, 0x00}, 7, 0, 7}},
    // Drift trials: the second and the two seconds after a drift. Races with Sophy: three seconds.
    {{0x3cfc501, {0xff, 0xca, 0x89, 0x93, 0xd0, 0x08, 0x00, 0x00}, 8, 0, 2},
     {0x3f5fa25, {0xff, 0xca, 0x89, 0x93, 0xd0, 0x08, 0x00, 0x00}, 8, 0, 2}},
    {{0x3cfc5b3, {0x89, 0x8b, 0xd4, 0x08, 0x00, 0x00}, 6, 0, 6}, {0x3f5fad7, {0x89, 0x8b, 0xd4, 0x08, 0x00, 0x00}, 6, 0, 6}},
    {{0x3d064f4, {0xff, 0xc1, 0x89, 0x48, 0x0c}, 5, 0, 2}, {0x3f69834, {0xff, 0xc1, 0x89, 0x48, 0x0c}, 5, 0, 2}},
    // How long a car has been off the course, in a race and in a licence test, and stuck at a wall, until it is put
    // back or has failed. The last three are the player's car's own for the same.
    {{0x1f8a4a5, {0x66, 0x89, 0x8b, 0x88, 0x04, 0x00, 0x00}, 7, 0, 7}, {0x1d8ad16, {0x66, 0x89, 0x8b, 0x88, 0x04, 0x00, 0x00}, 7, 0, 7}},
    {{0x3cf82d6, {0x88, 0x50, 0x02, 0x41, 0x8b, 0xbe, 0x00, 0x02, 0x00, 0x00}, 10, 0, 3},
     {0x3f57886, {0x88, 0x50, 0x02, 0x41, 0x8b, 0xbe, 0x44, 0x02, 0x00, 0x00}, 10, 0, 3}},
    {{0x1f8a5a9, {0xff, 0x83, 0x34, 0x01, 0x00, 0x00}, 6, 0, 6}, {0x1d8ad8a, {0xff, 0x83, 0x34, 0x01, 0x00, 0x00}, 6, 0, 6}},
    {{0x142e5d8, {0xff, 0xc1, 0x66, 0x89, 0x0a}, 5, 0, 2}, {0x150cd94, {0xff, 0xc1, 0x66, 0x89, 0x0a}, 5, 0, 2}},
    {{0x142d466, {0xff, 0xc1, 0x66, 0x89, 0x8b, 0x32, 0x11, 0x00, 0x00}, 9, 0, 2},
     {0x150aed5, {0xff, 0xc1, 0x66, 0x89, 0x8b, 0x36, 0x11, 0x00, 0x00}, 9, 0, 2}},
    {{0x142d486, {0xff, 0xc0, 0x66, 0x89, 0x83, 0x36, 0x11, 0x00, 0x00}, 9, 0, 2},
     {0x150ad06, {0xff, 0xc0, 0x66, 0x89, 0x83, 0x3a, 0x11, 0x00, 0x00}, 9, 0, 2}},
    // How long light damage has yet to last: five parts of the car, and two of each wheel.
    {{0x147db8c, {0x41, 0xff, 0xc9, 0x66, 0x44, 0x89, 0x8b, 0x3a, 0x11, 0x00, 0x00}, 11, 0, 3},
     {0x15595f1, {0x41, 0xff, 0xc8, 0x66, 0x44, 0x89, 0x83, 0x3e, 0x11, 0x00, 0x00}, 11, 0, 3}},
    {{0x147dbb4, {0xff, 0xcf, 0x66, 0x89, 0xbb, 0x3c, 0x11, 0x00, 0x00}, 9, 0, 2},
     {0x1559615, {0xff, 0xce, 0x66, 0x89, 0xb3, 0x40, 0x11, 0x00, 0x00}, 9, 0, 2}},
    {{0x147dbdc, {0x41, 0xff, 0xc8, 0x66, 0x44, 0x89, 0x83, 0x3e, 0x11, 0x00, 0x00}, 11, 0, 3},
     {0x155963c, {0xff, 0xcf, 0x66, 0x89, 0xbb, 0x42, 0x11, 0x00, 0x00}, 9, 0, 2}},
    {{0x147d539, {0x66, 0xff, 0xcf, 0x66, 0x89, 0xbb, 0x40, 0x11, 0x00, 0x00}, 10, 0, 3},
     {0x155725d, {0x66, 0xff, 0xce, 0x66, 0x89, 0xb3, 0x44, 0x11, 0x00, 0x00}, 10, 0, 3}},
    {{0x147d580, {0x66, 0xff, 0xcf, 0x66, 0x89, 0xbb, 0x42, 0x11, 0x00, 0x00}, 10, 0, 3},
     {0x15572a7, {0x66, 0xff, 0xce, 0x66, 0x89, 0xb3, 0x46, 0x11, 0x00, 0x00}, 10, 0, 3}},
    {{0x147ebd8, {0x41, 0xff, 0xca, 0x66, 0x44, 0x89, 0x56, 0xfc}, 8, 0, 3},
     {0x1557363, {0x41, 0xff, 0xc9, 0x66, 0x44, 0x89, 0x4e, 0xfc}, 8, 0, 3}},
    {{0x147ed57, {0x41, 0xff, 0xc9, 0x66, 0x44, 0x89, 0x4a, 0xfa}, 8, 0, 3}, {0x155b320, {0xff, 0xc8, 0x66, 0x89, 0x41, 0xfa}, 6, 0, 2}},
    // Two seconds that a computer's driver holds on to something, new in 1.73. Their other waits go by the step.
    {{}, {0x1463f7b, {0xfe, 0xc8, 0x41, 0x88, 0x45, 0x56}, 6, 0, 2}},
};

// vcvttss2si eax, xmm0; mov ecx, dword ptr [rbx + 0x7a0]: the points of a step in a drift trial as a whole number, and
// those of the drift so far. A part is left out every time, so they are added up for a tick, as with the game's own step.
constexpr u64 kDriftPoints[] = {0x3cfc35b, 0x3f5f87f};
constexpr u8 kDriftPointsCode[] = {0xc5, 0xfa, 0x2c, 0xc0, 0x8b, 0x8b, 0xa0, 0x07, 0x00, 0x00};

// vmulss xmm5, xmm5, dword ptr [rbx + 0x14c], and then it is stored (1.73 has another instruction before that): how fast
// the angle between where a car points and where it goes changes, from one step to the next. Traction control takes the
// throttle away where that is too fast. What a contact does to a car comes all at once, though, and with a shorter step
// that looked like a spin beginning, all along a wall. So this is spread over a tick.
constexpr ScaledPlace kSlideRate[] = {
    {0x142a2f0, {0xc5, 0xd2, 0x59, 0xab, 0x4c, 0x01, 0x00, 0x00, 0xc5, 0xfa, 0x11, 0xab, 0x20, 0x10, 0x00, 0x00}, 16, 8, 5, offsetof(Shared, ticks)},
    {0x150803e, {0xc5, 0xd2, 0x59, 0xab, 0x4c, 0x01, 0x00, 0x00, 0xc5, 0xf8, 0x29, 0x8d, 0xc0, 0xfe, 0xff, 0xff}, 16, 8, 5, offsetof(Shared, ticks)},
};
constexpr u32 kSlideRateField[] = {0x1020, 0x1024};

constexpr LengthStore kLengthStores[][kVersions] = {
    {{0x1ee7225, {0xc7, 0x41, 0x10}, 3, 1, 0x10, offsetof(Shared, step)},
     {0x1d03698, {0xc7, 0x41, 0x10}, 3, 1, 0x10, offsetof(Shared, step)}}, // the race's steps
    {{0x1e9a634, {0xc7, 0x47, 0x50}, 3, 7, 0x50, offsetof(Shared, update)},
     {0x1cb6725, {0xc7, 0x47, 0x50}, 3, 7, 0x50, offsetof(Shared, update)}}, // org_race
    {{0x1edc10e, {0x41, 0xc7, 0x47, 0x10}, 4, 15, 0x10, offsetof(Shared, update)},
     {0x1cf7f32, {0x41, 0xc7, 0x47, 0x10}, 4, 15, 0x10, offsetof(Shared, update)}}, // the race's frame
    {{0x1eedf64, {0x41, 0xc7, 0x46, 0x10}, 4, 14, 0x10, offsetof(Shared, update)},
     {0x1d09047, {0x41, 0xc7, 0x46, 0x10}, 4, 14, 0x10, offsetof(Shared, update)}}, // the same
};

// Constants of the game's code, and what it gets instead.
constexpr ConstantRead kConstantReads[][kVersions] = {
    // The seconds of an update for what shows the race, and the last times a replay's speed.
    {{0x1e99121, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)},
     {0x1cb4935, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)}},
    {{0x1e9915b, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)},
     {0x1cb6500, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)}},
    {{0x1e99177, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)}, {}},
    {{0x1e994d6, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, update)},
     {0x1cb4d4d, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, update)}},
    // The effects: the updates since the last picture times 1.001/60, pictures by 60 or 120, and what
    // is too little to show.
    {{0x1edc324, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, effects)},
     {0x1cf8314, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, effects)}},
    {{0x1ee764c, {0x48, 0x8d, 0x15}, 3, offsetof(Shared, pictures), 16},
     {0x1d03aec, {0x48, 0x8d, 0x15}, 3, offsetof(Shared, pictures), 16}},
    {{0x25fba50, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, least)}, {0x2327ae5, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, least)}},
    {{0x25fba16, {0xc5, 0xf8, 0x2e, 0x05}, 4, offsetof(Shared, least_light)},
     {0x2327ab0, {0xc5, 0xf8, 0x2e, 0x05}, 4, offsetof(Shared, least_light)}},
    {{0x25fb9d6, {0xc5, 0xfa, 0x10, 0x15}, 4, offsetof(Shared, least_far)},
     {0x2327a75, {0xc5, 0xfa, 0x10, 0x15}, 4, offsetof(Shared, least_far)}},
    {{0x26006c7, {0xc5, 0xfa, 0x10, 0x25}, 4, offsetof(Shared, least_far)},
     {0x232cabd, {0xc5, 0xfa, 0x10, 0x25}, 4, offsetof(Shared, least_far)}},
    {{0x25fbf63, {0xc5, 0xfa, 0x10, 0x0d}, 4, offsetof(Shared, least_ground)},
     {0x232801d, {0xc5, 0xfa, 0x10, 0x0d}, 4, offsetof(Shared, least_ground)}},
    {{0x25fc11f, {0xc5, 0xfa, 0x10, 0x0d}, 4, offsetof(Shared, least_ground)},
     {0x23281dd, {0xc5, 0xfa, 0x10, 0x0d}, 4, offsetof(Shared, least_ground)}},
    // The pedals as the game shows them, smoothed with each step.
    {{0x1425947, {0xc5, 0xf8, 0x59, 0x05}, 4, offsetof(Shared, pedals_old), 16},
     {0x15051a7, {0xc5, 0xf8, 0x59, 0x05}, 4, offsetof(Shared, pedals_old), 16}},
    {{0x142594f, {0xc5, 0xf0, 0x59, 0x0d}, 4, offsetof(Shared, pedals_new), 16},
     {0x15051af, {0xc5, 0xf0, 0x59, 0x0d}, 4, offsetof(Shared, pedals_new), 16}},
    // How long light damage lasts, worked out when a race is set up and then counted in ticks (kTickPlaces), and nitro
    // that lasts for a time.
    {{0x142fb93, {0xc5, 0xfa, 0x10, 0x0d}, 4, offsetof(Shared, in_a_second)},
     {0x150f4d3, {0xc5, 0xfa, 0x10, 0x0d}, 4, offsetof(Shared, in_a_second)}},
    {{0x146e3d1, {0xc5, 0xfa, 0x58, 0x05}, 4, offsetof(Shared, one_less)},
     {0x154b9a2, {0xc5, 0xfa, 0x58, 0x05}, 4, offsetof(Shared, one_less)}},
    {{0x146e4de, {0xc5, 0xe2, 0x58, 0x1d}, 4, offsetof(Shared, one_less)},
     {0x154bba5, {0xc5, 0xe2, 0x58, 0x1d}, 4, offsetof(Shared, one_less)}},
    // Smoothed with each step: an angle a computer's driver goes by, and the throttle that the game gives when the
    // player's car stands in gear or rolls the wrong way.
    {{0x1388b28, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, a_tenth)},
     {0x145e182, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, a_tenth)}},
    {{0x14ac994, {0xc5, 0xea, 0x59, 0x15}, 4, offsetof(Shared, a_fifth)},
     {0x1589d94, {0xc5, 0xea, 0x59, 0x15}, 4, offsetof(Shared, a_fifth)}},
    // A race's time in whole 1/3000 s, which lap times come from.
    {{0x1f230fa, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, counts)},
     {0x1d24fba, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, counts)}},
    // The part of a step before a car crosses a line, by the steps in a second: the finish, sectors and others.
    // The last is how much of a penalty a step at a low speed takes off.
    {{0x1f88a12, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, a_second)},
     {0x1d8903b, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, a_second)}},
    {{0x1f88d0b, {0xc5, 0xe2, 0x5e, 0x05}, 4, offsetof(Shared, a_second)},
     {0x1d893fe, {0xc5, 0xe2, 0x5e, 0x05}, 4, offsetof(Shared, a_second)}},
    {{0x1f89479, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, a_second)},
     {0x1d897f5, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, a_second)}},
    {{0x1f89ad6, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, a_second)},
     {0x1d8a2ac, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, a_second)}},
    {{0x1f8ae58, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, a_second)},
     {0x1d8b62a, {0xc5, 0xfa, 0x5e, 0x05}, 4, offsetof(Shared, a_second)}},
    {{0x1f8becc, {0xc5, 0xea, 0x5e, 0x15}, 4, offsetof(Shared, a_second)},
     {0x1d8c4a8, {0xc5, 0xea, 0x5e, 0x15}, 4, offsetof(Shared, a_second)}},
    // Drift trials: how many points a second, for the marks, and how many a step, for the sound.
    {{0x3cfc49c, {0xc5, 0xf2, 0x5e, 0x0d}, 4, offsetof(Shared, step)}, {0x3f5f9c0, {0xc5, 0xf2, 0x5e, 0x0d}, 4, offsetof(Shared, step)}},
    {{0x3cfc383, {0xc5, 0xf8, 0x2e, 0x05}, 4, offsetof(Shared, drift_many)},
     {0x3f5f8a7, {0xc5, 0xf8, 0x2e, 0x05}, 4, offsetof(Shared, drift_many)}},
    {{0x3cfc392, {0xc5, 0xf8, 0x2e, 0x05}, 4, offsetof(Shared, drift_many) + 4},
     {0x3f5f8b6, {0xc5, 0xf8, 0x2e, 0x05}, 4, offsetof(Shared, drift_many) + 4}},
    {{0x3cfc3a1, {0xc5, 0xf8, 0x2e, 0x05}, 4, offsetof(Shared, drift_many) + 8},
     {0x3f5f8c5, {0xc5, 0xf8, 0x2e, 0x05}, 4, offsetof(Shared, drift_many) + 8}},
};

// The function that gives a car the length of its steps: where it finds the car, and what it writes.
constexpr Code kCarCode[][kVersions] = {
    {{0x24fb370, {0x48, 0x8b, 0x87, 0xc8, 0x01, 0x00, 0x00}, 7},
     {0x2225ae0, {0x48, 0x8b, 0x87, 0xc8, 0x01, 0x00, 0x00}, 7}},                         // mov rax, [rdi + kDynamics]
    {{0x24fb37e, {0x48, 0x8b, 0x40, 0x08}, 4}, {0x2225aee, {0x48, 0x8b, 0x40, 0x08}, 4}}, // mov rax, [rax + 8]
    {{0x24fb38a, {0x48, 0x8b, 0x00}, 3}, {0x2225afa, {0x48, 0x8b, 0x00}, 3}},             // mov rax, [rax]
    {{0x24fb39e, {0x48, 0x69, 0xc9, 0x60, 0x4f, 0x00, 0x00}, 7},
     {0x2225b0e, {0x48, 0x69, 0xc9, 0x70, 0x4f, 0x00, 0x00}, 7}}, // imul rcx, rcx, kCarSize
    {{0x24fb3a5, {0x48, 0x8b, 0x9c, 0x08, 0x88, 0x4b, 0x00, 0x00}, 8},
     {0x2225b15, {0x48, 0x8b, 0x9c, 0x08, 0x98, 0x4b, 0x00, 0x00}, 8}}, // mov rbx, [rax + rcx + kCarState]
    {{0x24fb3ad, {0xc5, 0xf9, 0x7e, 0x83, 0x44, 0x01, 0x00, 0x00}, 8},
     {0x2225b1d, {0xc5, 0xf9, 0x7e, 0x83, 0x44, 0x01, 0x00, 0x00}, 8}},                   // vmovd [rbx + kCarTime], xmm0
    {{0x24fb3bc, {0x44, 0x8a, 0x73, 0x03}, 4}, {0x2225b2c, {0x44, 0x8a, 0x73, 0x03}, 4}}, // mov r14b, [rbx + kCarKind]
    {{0x24fb3ff, {0xc5, 0xfa, 0x11, 0x83, 0x48, 0x01, 0x00, 0x00}, 8},
     {0x2225b6f, {0xc5, 0xfa, 0x11, 0x83, 0x48, 0x01, 0x00, 0x00}, 8}}, // vmovss [rbx + kCarTime + 4], xmm0
    {{0x24fb437, {0xc5, 0xfa, 0x11, 0x83, 0x4c, 0x01, 0x00, 0x00}, 8},
     {0x2225ba7, {0xc5, 0xfa, 0x11, 0x83, 0x4c, 0x01, 0x00, 0x00}, 8}}, // vmovss [rbx + kCarTime + 8], xmm0
};

// The making of the pedals' table: where the game has it done, when it sets a race up, and the function, which takes
// nothing but the steps in 1/60 s.
constexpr Code kPedalCode[][kVersions] = {
    {{0x1435f35, {0xe8, 0x06, 0xf8, 0x06, 0x00}, 5}, {0x1515b15, {0xe8, 0x16, 0xd1, 0x06, 0x00}, 5}}, // call kMakePedals
    {{0x14a5740, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xe4, 0xe0}, 17},
     {0x1582c30, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xe4, 0xe0}, 17}},
    {{0x14a5775, {0x48, 0x8b, 0x3d, 0x74, 0x53, 0x45, 0x04}, 7},
     {0x1582c65, {0x48, 0x8b, 0x3d, 0xb4, 0xb9, 0x77, 0x04}, 7}}, // mov rdi, [kStepScale]
};

// Where the game has what PlayHook works with.
constexpr Code kGhostCode[][kVersions] = {
    {{0x1e99751, {0x48, 0x8b, 0x88, 0x60, 0x07, 0x13, 0x00}, 7},
     {0x1cb4b25, {0x4c, 0x8b, 0xb8, 0xc0, 0x02, 0x13, 0x00}, 7}}, // mov rcx, [rax + kPlayerFrame]
    // mov al, [rdi + kPlayerKind]; xor al, 2; or al, [rdi + kPlayerFree]
    {{0x1b6df8a, {0x8a, 0x87, 0xd0, 0x06, 0x13, 0x00, 0x34, 0x02, 0x0a, 0x87, 0x0f, 0x08, 0x13, 0x00}, 14},
     {0x366ce3a, {0x8a, 0x87, 0x30, 0x02, 0x13, 0x00, 0x34, 0x02, 0x0a, 0x87, 0x77, 0x03, 0x13, 0x00}, 14}},
    {{0x1b6e37f, {0x89, 0x83, 0xdc, 0x07, 0x13, 0x00}, 6},
     {0x366d25a, {0x89, 0x83, 0x44, 0x03, 0x13, 0x00}, 6}}, // mov [rbx + kPlayerNumber], eax
    {{0x1b6e44c, {0xc5, 0xfa, 0x11, 0x83, 0xe8, 0x07, 0x13, 0x00}, 8},
     {0x366d34f, {0xc5, 0xfa, 0x11, 0x83, 0x50, 0x03, 0x13, 0x00}, 8}}, // vmovss [rbx + kPlayerRest], xmm0
    {{0x1e99789, {0x8b, 0x80, 0x08, 0x08, 0x13, 0x00}, 6},
     {0x1cb5bca, {0x44, 0x8b, 0xaf, 0x70, 0x03, 0x13, 0x00}, 7}}, // mov eax, [rax + kPlayerCar]
    // kShownEntry and kShownCar: where they look for the car (0 to 47), and in the frame.
    {{0x1fb80a0, {0x83, 0xfe, 0x2f, 0x77, 0x26, 0x48, 0x8b, 0x4f, 0x40, 0x48, 0x85, 0xc9, 0x74, 0x1d}, 14},
     {0x377c180, {0x83, 0xfe, 0x2f, 0x77, 0x26, 0x48, 0x8b, 0x4f, 0x40, 0x48, 0x85, 0xc9, 0x74, 0x1d}, 14}},
    {{0x1fb80c1, {0x48, 0x8d, 0x4c, 0x37, 0x70, 0x48, 0x0f, 0x45, 0xc1, 0xc3}, 10},
     {0x377c1a1, {0x48, 0x8d, 0x4c, 0x37, 0x70, 0x48, 0x0f, 0x45, 0xc1, 0xc3}, 10}},
    {{0x1fb80d0, {0x83, 0xfe, 0x2f, 0x77, 0x29, 0x48, 0x8b, 0x4f, 0x40, 0x48, 0x85, 0xc9, 0x74, 0x20}, 14},
     {0x377c1b0, {0x83, 0xfe, 0x2f, 0x77, 0x29, 0x48, 0x8b, 0x4f, 0x40, 0x48, 0x85, 0xc9, 0x74, 0x20}, 14}},
    {{0x1fb80f1, {0x48, 0x8d, 0x8c, 0x37, 0x70, 0x06, 0x00, 0x00, 0x48, 0x0f, 0x45, 0xc1, 0xc3}, 13},
     {0x377c1d1, {0x48, 0x8d, 0x8c, 0x37, 0x70, 0x06, 0x00, 0x00, 0x48, 0x0f, 0x45, 0xc1, 0xc3}, 13}},
    // kCarShares: the body's two pointers and shares, those of a wheel and of a suspension, and where the car has them.
    {{0x251abc0,
      {0x48, 0x8b, 0x47, 0x20, 0x48, 0x8b, 0x4f, 0x28, 0xc4, 0xe2, 0x79, 0x18, 0x47, 0x30, 0xc4, 0xe2, 0x79, 0x18, 0x4f, 0x34},
      20},
     {0x2243600,
      {0x48, 0x8b, 0x47, 0x20, 0x48, 0x8b, 0x4f, 0x28, 0xc4, 0xe2, 0x79, 0x18, 0x47, 0x30, 0xc4, 0xe2, 0x79, 0x18, 0x4f, 0x34},
      20}},
    {{0x251ea40, {0x48, 0x8b, 0x47, 0x08, 0x48, 0x8b, 0x4f, 0x10, 0xc4, 0xe2, 0x79, 0x18, 0x47, 0x18}, 14},
     {0x22474c0, {0x48, 0x8b, 0x47, 0x08, 0x48, 0x8b, 0x4f, 0x10, 0xc4, 0xe2, 0x79, 0x18, 0x47, 0x18}, 14}},
    {{0x1fa01d0, {0x48, 0x8b, 0x47, 0x08, 0x48, 0x8b, 0x4f, 0x10}, 8}, {0x1da0680, {0x48, 0x8b, 0x47, 0x08, 0x48, 0x8b, 0x4f, 0x10}, 8}},
    {{0x251add0, {0x48, 0x63, 0xc6, 0x48, 0x8d, 0x04, 0x40, 0x48, 0xc1, 0xe0, 0x04, 0x48, 0x8d, 0x44, 0x07, 0x38}, 16},
     {0x2243840, {0x48, 0x63, 0xc6, 0x48, 0x8d, 0x04, 0x40, 0x48, 0xc1, 0xe0, 0x04, 0x48, 0x8d, 0x44, 0x07, 0x38}, 16}},
    {{0x251adf0, {0x48, 0x63, 0xc6, 0x48, 0x8d, 0x04, 0x80, 0x48, 0x8d, 0x84, 0xc7, 0xf8, 0x00, 0x00, 0x00}, 15},
     {0x2243860, {0x48, 0x63, 0xc6, 0x48, 0x8d, 0x04, 0x80, 0x48, 0x8d, 0x84, 0xc7, 0xf8, 0x00, 0x00, 0x00}, 15}},
    // kEntryShares and kEntryWay.
    {{0x1ff7329, {0x48, 0x8b, 0x4f, 0x10, 0xc5, 0xfa, 0x10, 0x40, 0x68, 0xc5, 0xfa, 0x59, 0x47, 0x18}, 14},
     {0x1de87a9, {0x48, 0x8b, 0x4f, 0x10, 0xc5, 0xfa, 0x10, 0x40, 0x68, 0xc5, 0xfa, 0x59, 0x47, 0x18}, 14}},
};

// mov eax, 1.0f / 60: the length of a picture for the particles.
constexpr u64 kLoadPicture[] = {0x349ee9d, 0x35ac23d};

/// Which of the hooks: all three for the flat screen. A headset (FIX-GT7-895) has its own steps, clocks and effects.
struct Parts {
    bool flat = false;     ///< what only the flat screen's way has
    bool counters = false; ///< what counts its steps, the pedals, the referee, and what is smoothed with each step
    bool motion = false;   ///< the driveline, and what a car touches
    bool replay = false;   ///< FIX-GT7-906: what records replays and ghosts, and plays them
};

constexpr size_t kReplayScaled = 9; // the places of kScaledPlaces from here on are a replay's player's

/// Whether these parts have the constant. Of a headset's, `update` is left as it is: what shows the race reads it, and
/// what that does there with another one is not known.
constexpr bool Has(const Parts& parts, const ConstantRead& read) {
    switch (read.member) {
    case offsetof(Shared, update):
    case offsetof(Shared, counts):
    case offsetof(Shared, effects):
    case offsetof(Shared, pictures):
    case offsetof(Shared, least):
    case offsetof(Shared, least_light):
    case offsetof(Shared, least_far):
    case offsetof(Shared, least_ground):
        return parts.flat;
    default:
        return parts.counters;
    }
}
bool Has(const Parts& parts, const Redirect& redirect) {
    return &redirect.target == &kReferee ? parts.counters : &redirect.target == &kPlay ? parts.replay : parts.flat;
}

/// Whether the game has the code of the version that is set, at all places of these parts.
bool KnownCode(const Parts& parts) {
    const GameCode game{g_game};
    const auto known = [&](const auto& each) { return game.Has(Here(each)); };
    const auto called = [&](const Redirect& call) { return !Has(parts, call) || game.Calls(Here(call.call), Here(call.target)); };
    const auto clock_stored = [&](const auto& at) { return game.Has(Here(at), kStoreClocksCode, sizeof(kStoreClocksCode)); };
    const auto clock_read = [&](const auto& each) { return game.Has(Here(each), kClocks); };
    const auto car_read = [&](const auto& each) {
        const CarRead& read = Here(each);
        return game.Has(read.at, read.code, sizeof(read.code)) &&
               game.Has(read.at - sizeof(kCarNumberCode), kCarNumberCode, sizeof(kCarNumberCode));
    };
    const auto constant = [&](const auto& each) { return !Has(parts, Here(each)) || game.Has(Here(each), kGame); };
    const std::span scaled{kScaledPlaces};
    if (!std::ranges::all_of(kRedirects, called) || !std::ranges::all_of(kConstantReads, constant)) {
        return false;
    }
    if (parts.motion && (!std::ranges::all_of(scaled.first(kReplayScaled), known) || !std::ranges::all_of(kContactPlaces, known) ||
                         !std::ranges::all_of(kContactsPassed, known) || !known(kSlideRate))) {
        return false;
    }
    const u8* const car_step = g_game + Here(kSetCarStepCode);
    if (parts.counters && (!std::ranges::all_of(kTickPlaces, known) || !std::ranges::all_of(kCarCode, known) ||
                           !std::ranges::all_of(kPedalCode, known) ||
                           !game.Has(Here(kDriftPoints), kDriftPointsCode, sizeof(kDriftPointsCode)) ||
                           !game.Has(Here(kCarControlTable) + kSetCarStep, &car_step, sizeof(car_step)) ||
                           !ReadableRange(g_game + Here(kStepScale), 8))) {
        return false;
    }
    if (parts.replay && (!game.Has(Here(kKeepLength), Here(kKeepLengthCode), sizeof(kKeepLengthCode[0])) ||
                         !game.Loads(Here(kLoadRecord), Here(kRecord)) || !std::ranges::all_of(kCarReads, car_read) ||
                         !std::ranges::all_of(scaled.subspan(kReplayScaled), known) || !std::ranges::all_of(kGhostCode, known))) {
        return false;
    }
    const u8 mov_eax = 0xb8;
    return !parts.flat ||
           (game.Has(Here(kLoadTicks), kLoadTicksCode, sizeof(kLoadTicksCode)) &&
            std::ranges::all_of(kStoreClocks, clock_stored) && std::ranges::all_of(kClockReads, clock_read) &&
            std::ranges::all_of(kLengthStores, known) && game.Has(Here(kLoadPicture), &mov_eax, 1) &&
            game.Has(Here(kLoadPicture) + 1, &kGamePicture, 4));
}

/// SHADGT_VR_RACE_PHYSICS: 0 (or unset) nothing, 1 the counters, 2 the motion too.
u32 HeadsetPhysics() {
    static const u32 wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_RACE_PHYSICS");
        return env && (env[0] == '1' || env[0] == '2') && env[1] == 0 ? static_cast<u32>(env[0] - '0') : 0u;
    }();
    return wanted;
}

/// SHADGT_VR_REPLAY_60 (FIX-GT7-906; 0: off): replays and ghosts of a headset's races are recorded with the 60 frames a second
/// that the game plays them with, not with one for each of its 90 steps.
bool HeadsetReplay() {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_REPLAY_60");
        return !(env && env[0] == '0');
    }();
    return wanted;
}

void Install(u8* base) {
    g_wanted = Gt7RaceRate::ParseRate(std::getenv("SHADGT_RACE_RATE"));
    // A headset has a race rate of its own, at the same places in the game's code (ryty_vr.cpp, HookRaceSteps), and takes
    // only the parts that has nothing for. This comes before its patches, so the code is still the game's.
    const bool headset = Vulkan::RytyVr::Requested();
    if (!Common::IsGt7() || (headset ? HeadsetPhysics() == 0 && !HeadsetReplay() : g_wanted == NormalRate)) {
        return;
    }
    const bool physics = headset && HeadsetPhysics() != 0;
    const char* const name = !headset ? "FEAT-GT7-317" : physics ? "FIX-GT7-895" : "FIX-GT7-906";
    const char* const asked = !headset ? "SHADGT_RACE_RATE" : physics ? "SHADGT_VR_RACE_PHYSICS" : "SHADGT_VR_REPLAY_60";
    Parts parts{.flat = !headset, .counters = !headset || physics, .motion = !headset, .replay = !headset || !physics};
    if (!headset && (!g_gt7_race_hook_installed.load(std::memory_order_relaxed) || !RaceStartSignalOn())) {
        std::fprintf(stderr, "[patch] FEAT-GT7-317: SHADGT_RACE_RATE not applied, it needs GT7's race "
                             "signal (GAME-002 and GAME-006)\n");
        return;
    }
    g_game = base + kTextRvaShift;
    for (g_version = 0; g_version < kVersions && !KnownCode(parts);) {
        ++g_version;
    }
    if (g_version == kVersions) {
        g_version = 0;
        std::fprintf(stderr, "[patch] %s: this is neither GT7 1.71's code nor 1.73's, %s not applied\n", name, asked);
        return;
    }
    if (headset && HeadsetPhysics() == 2) {
        parts.motion = KnownCode({.motion = true});
        if (!parts.motion) {
            std::fprintf(stderr, "[patch] FIX-GT7-895: the code of the driveline and the contacts is not the known one, they "
                                 "stay as they are\n");
        }
    }
    if (physics && HeadsetReplay()) {
        parts.replay = KnownCode({.replay = true});
        if (!parts.replay) {
            std::fprintf(stderr, "[patch] FIX-GT7-906: the code of the replays is not the known one, they stay as they are\n");
        }
    }
    // Apart from each other: writing next to code that runs is slow.
    u8* const data = AllocNear(base);
    u8* const page = data ? AllocNear(base, CodeChanges::kRoom) : nullptr;
    if (!page) {
        std::fprintf(stderr, "[patch] %s: no memory near the game's code, %s not applied\n", name, asked);
        return;
    }
    g_shared = new (data) Shared{};
    g_cars.Prepare();
    g_ghosts.Prepare();
    g_frames = {.feature = "FEAT-GT7-317",
                .wait = Game<WaitFn>(kWaitRefresh),
                .put = Game<PutFn>(kMailboxPut),
                .take = Game<TakeFn>(kMailboxTake),
                .record = Game<RecordFn>(kRecord),
                .packet_number = kPacketNumber,
                .packet_divisor = kPacketDivisor,
                .module_frames = &g_gt7_org_race_calls,
                .on_the_track = &g_gt7_offline_race,
                .rate_changes = &RateChanges,
                .step_ends = &StepEnds,
                .picture = &SetPicture};

    CodeChanges changes{g_game, page, data, offsetof(Shared, ticking)};
    Xbyak::CodeGenerator& code = changes.code;
    const auto shared = [&](size_t member) { return changes.Shared(member); };
    const auto apply = [&](const auto& each) { changes.Apply(Here(each)); };

    for (const Redirect& redirect : kRedirects) {
        if (Has(parts, redirect)) {
            changes.Call(Here(redirect.call), redirect.hook);
        }
    }

    if (parts.flat) { // a headset has its own of these (ryty_vr.cpp, HookRaceSteps)
        // r14 = StepTicks(rax). The game calls a function right after, so its vector registers hold nothing it still needs.
        changes.Replace(Here(kLoadTicks), sizeof(kLoadTicksCode), CodeChanges::kJump);
        Xbyak::Label step_ticks;
        changes.CallWith(step_ticks, code.rax, code.r14);
        changes.GoOn();
        changes.Address(step_ticks, reinterpret_cast<const void*>(&StepTicks));

        // The clocks to the 1/3000 s are written before the game's own, in one piece each. A thread that reads them
        // (kClockReads) in between finds the old ticks and the new time, never a time that goes back. rax is free here.
        for (const auto& at : kStoreClocks) {
            changes.Replace(Here(at), sizeof(kStoreClocksCode), CodeChanges::kJump);
            Xbyak::Label held;
            const auto note = [&](size_t member) {
                code.imul(code.rax, code.rax, 50);
                code.add(code.rax, code.qword[shared(offsetof(Shared, since))]);
                code.mov(code.qword[shared(member)], code.rax);
            };
            code.jne(held);
            code.vmovq(code.rax, code.xmm0);
            note(offsetof(Shared, race_time));
            code.L(held);
            code.vpextrq(code.rax, code.xmm0, 1);
            note(offsetof(Shared, session_time));
            code.vmovdqu(code.ptr[code.rbx + kClocks], code.xmm0);
            changes.GoOn();
        }
        for (const auto& each : kClockReads) {
            changes.Apply(Here(each), kClocks, offsetof(Shared, race_time), offsetof(Shared, session_time));
        }
    }

    if (parts.replay) {
        changes.Load(Here(kLoadRecord), reinterpret_cast<const void*>(&RecordHook));
        changes.Hold(Here(kKeepLength), Here(kKeepLengthCode), sizeof(kKeepLengthCode[0]), offsetof(Shared, frame_least),
                     offsetof(Shared, frame_most));

        // A car's block for the recorder: reg = ReplayCar(reg). The game calls functions before it uses a vector register
        // again.
        Xbyak::Label replay_car;
        for (const auto& each : kCarReads) {
            const CarRead& read = Here(each);
            changes.Replace(read.at, sizeof(read.code), CodeChanges::kJump);
            code.db(read.code, sizeof(read.code));
            changes.CallWith(replay_car, Xbyak::Reg64(read.reg), Xbyak::Reg64(read.reg));
            changes.GoOn();
        }
        changes.Address(replay_car, reinterpret_cast<const void*>(&ReplayCar));
    }

    for (size_t n = 0; n < std::size(kScaledPlaces); ++n) {
        if (n < kReplayScaled ? parts.motion : parts.replay) {
            apply(kScaledPlaces[n]);
        }
    }
    if (parts.counters) {
        std::ranges::for_each(kTickPlaces, apply);
        changes.Replace(Here(kDriftPoints), sizeof(kDriftPointsCode), CodeChanges::kJump);
        Xbyak::Label held;
        code.vaddss(code.xmm1, code.xmm0, code.dword[shared(offsetof(Shared, drift_points))]);
        code.xor_(code.eax, code.eax);
        changes.HasTick();
        code.jne(held);
        code.vcvttss2si(code.eax, code.xmm1);
        code.vxorps(code.xmm1, code.xmm1, code.xmm1);
        code.L(held);
        code.vmovss(code.dword[shared(offsetof(Shared, drift_points))], code.xmm1);
        code.db(kDriftPointsCode + 4, sizeof(kDriftPointsCode) - 4);
        changes.GoOn();
    }

    if (parts.motion) {
        changes.Spread(Here(kSlideRate), code.dword[code.rbx + Here(kSlideRateField)]);
    }
    for (size_t n = 0; n < std::size(kContactPlaces) && parts.motion; ++n) {
        const Code& place = Here(kContactPlaces[n]);
        switch (const auto what = static_cast<Contact>(n)) {
        case Contact::Step:
            changes.Replace(place.at, place.size, CodeChanges::kJump);
            code.db(place.code, place.size);
            code.vminss(code.xmm15, code.xmm15, code.dword[shared(offsetof(Shared, most_contacts))]);
            changes.GoOn();
            break;
        case Contact::MarksGo:
        case Contact::PlaceBefore:
            changes.LeaveOutWithoutTick(place);
            break;
        case Contact::Find:
        case Contact::Tell:
            changes.OnlyWithTick(place, Here(kContactsPassed[what == Contact::Tell]).at, [&] {
                if (what == Contact::Tell) {
                    code.mov(code.r13, code.qword[code.r9 + 0x28]);
                    code.vpcmpeqd(code.xmm12, code.xmm12, code.xmm12);
                    code.vpslld(code.xmm12, code.xmm12, 31);
                }
                code.db(place.then, place.then_size);
            });
            break;
        }
    }

    if (parts.flat) {
        std::ranges::for_each(kLengthStores, apply);
        changes.Replace(Here(kLoadPicture), 5, CodeChanges::kJump);
        code.mov(code.eax, code.dword[shared(offsetof(Shared, picture))]);
        changes.GoOn();
    }
    for (const auto& each : kConstantReads) {
        if (Has(parts, Here(each))) {
            apply(each);
        }
    }
    if (const DWORD error = changes.GoIn(); error != 0) {
        std::fprintf(stderr,
                     "[patch] %s: the game's code cannot be changed (error %lu), %s not applied\n",
                     name, error, asked);
        return;
    }
    if (headset) {
        g_headset = physics; // not g_installed: the refresh clock (VideoOut) stays the headset's
        g_headset_replay = parts.replay;
        if (parts.replay) {
            std::fprintf(stderr, "[patch] FIX-GT7-906 applied (GT7 %s): replays and ghosts of the headset's races have 60 frames a "
                                 "second, %zu places in all\n", Here(kVersionNames), changes.Count());
        }
        if (!physics) {
            return;
        }
        std::fprintf(stderr,
                     "[patch] FIX-GT7-895 applied (GT7 %s): in the headset the race's pedals, damage, slipstream, referee and "
                     "other counters go by 1/60 s%s, %zu places\n",
                     Here(kVersionNames), parts.motion ? ", its driveline and contacts too" : "", changes.Count());
        return;
    }
    g_installed = true;
    std::fprintf(stderr,
                 "[patch] FEAT-GT7-317 applied (GT7 %s): its races show up to %u pictures a second, each with "
                 "race steps of its own\n",
                 Here(kVersionNames), g_wanted);
}

} // namespace Gt7RaceRateHooks
