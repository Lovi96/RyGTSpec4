// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-317 (SHADGT_RACE_RATE): GT7's races take more than 60 steps a second, each as much
// shorter, so that more than 60 different pictures a second come out at the normal speed.
//
// GT7's clock is the vblank event. Its update loop runs once per vblank, and in it the race takes a
// step of 1/59.94 s and its clock moves on by a tick of 1/60 s. So 60 Hz was the most it could show,
// and a faster vblank only sped the race up (120 Hz doubled it).
//
// The way out is flyingkangooroo's, who made it for the 90 Hz of a headset (RyGT PR 405, commit
// a7630035 and GFX-GT7-795); the places of the race's steps, its clock and the effects are from
// there. While a race is on the track, the vblank comes 120, 180 or 240 times a second and
//   - a step is one vblank long. The game is made for that: it hands the length to the race's
//     modules, and the computer's drivers and the cars' controls read how many steps 1/60 s has;
//   - the race's clock keeps its ticks, which lap times, rules and replays count, so some steps give
//     none. What moves by the clock reads it in milliseconds, and those get the time since the last
//     tick as well;
//   - spray, smoke and sparks, which take a picture for 1/60 s, get the time it stands for;
//   - a replay is recorded with one frame per update and played with 60 a second, so its recorder gets
//     one update per tick (ReplayFrames), and every tick is the end of a step (ParseRate). A ghost is a
//     replay played in a race: it moves on by the time an update stands for, as in slow motion.
//
// In a headset nearly every refresh has its picture. On a screen the renderer is often slower than
// the race, and holds the update up for a moment with each picture it begins, so here
//   - an update that comes late takes a step for each vblank since the one before (StepPlan). The
//     game takes one whatever has passed, and the race would lose that time;
//   - a picture stands for all the steps since the one before it (PictureSteps), and there may be fewer
//     of them than steps (PictureLimit);
//   - what shows the race is told how long its update was, too;
//   - a race the PC cannot keep up with goes on with fewer steps, down to the game's own 60 (RateGuard).
//
// Everything else, menus and replays among it, keeps 60. So do online races: everyone else in them
// takes the game's own steps. The addresses are update 1.71's; all of the code is checked before any
// of it changes, and another version is left as it is.
namespace Gt7RaceRateHooks {

using Gt7RaceRate::NormalRate;
using Gt7RaceRate::StepSeconds;

// The update loop, once per vblank.
constexpr u64 kUpdateModules = 0x30237a0; // every module's update
constexpr u64 kWaitRefresh = 0x3454b70;   // (n, since): until the vblank count is n past since; the count
constexpr u64 kMailboxPut = 0x304f030;    // (mailbox, packet): the update's result, for the renderer
constexpr u64 kMailboxTake = 0x304f400;   // (mailbox, packet): the render thread's next; false at the end
// The race's part of an update: (GTFramework::Organizer::Impl, steps) sets its steps up.
constexpr u64 kSetSteps = 0x1ee71c0;
// GTRaceReplay::Recorder's part of it: writes a frame of the replay. 0 when it has nothing to do.
constexpr u64 kRecord = 0x1b6a460;

constexpr u32 kPacketNumber = 0x10;   // in a packet, u64
constexpr u32 kPacketDivisor = 0x30;  // s32: the renderer leaves out what comes less than this after the last
constexpr u32 kTicksPerStep = 0x7e4;  // in the race's session, s32: always 1
constexpr u32 kStepSettings = 0x1228; // a pointer; the length of its steps at +0x10
constexpr u32 kClocks = 0x7c8;        // two u64 of ticks: the race's clock, and one that also counts before the start

// A pointer to where the game keeps, at +0x20, how many race steps 1/60 s has (float).
constexpr u64 kStepScale = 0x58faaf0;

constexpr float kGameStep = std::bit_cast<float>(0x3c88ab7cu); // 1.001/60
constexpr u32 kGamePicture = 0x3c888889;                       // 1/60, as the code has it

/// What the game's code reads in place of its constants, here with their values. In a page of its own
/// near that code.
struct Shared {
    // Both clocks to the 1/3000 s, as ticks * 50 and the time since. The game's own threads write and
    // read them (the stubs in Install), each in one piece.
    u64 race_time = 0;
    u64 session_time = 0;
    u64 since = 0;            ///< since the clocks' last tick
    float step = kGameStep;   ///< the length of the race's next step, s
    float update = kGameStep; ///< the length of the update, s
    // The effects, set for each picture.
    double pictures[2] = {60.0, 120.0};                 ///< in a second, and twice that
    float effects = kGameStep;                          ///< the length of an update in the picture, s
    float picture = std::bit_cast<float>(kGamePicture); ///< the length of the picture, s
    // The tyres' leave out what comes to less than these in a picture.
    float least = 0.3f, least_light = 0.1f, least_far = 0.01f, least_ground = 0.001f;
    // Replays.
    float play = 1;                                       ///< frames of 1/60 s an update plays
    float frame_least = 0;                                ///< the length of a frame recorded, s, is
    float frame_most = std::numeric_limits<float>::max(); ///< held between these two
};
constexpr Shared kGame{};

using StepFn = void(PS4_SYSV_ABI*)();
using WaitFn = u64(PS4_SYSV_ABI*)(s32, u64);
using PutFn = void(PS4_SYSV_ABI*)(u8*, u8**);
using TakeFn = bool(PS4_SYSV_ABI*)(u8*, u8**);
using SetStepsFn = void(PS4_SYSV_ABI*)(u8*, s32);
using RecordFn = s32(PS4_SYSV_ABI*)(void*);

u8* g_game = nullptr; // where the eboot's address 0 is
Shared* g_shared = nullptr;
Gt7RaceRate::Rate g_wanted;
bool g_installed = false;
/// The refreshes a second VideoOut has to give; 0: the settings'.
std::atomic<u32> g_refresh_rate{0};
std::atomic<u32> g_rate{NormalRate}; ///< race steps a second
Gt7RaceRate::PictureSteps g_pictures;
Gt7RaceRate::ReplayFrames g_replay;

// The update's own. The race's steps may run on another thread, but within the update.
Gt7RaceRate::StepClock g_clock;
Gt7RaceRate::StepPlan g_plan;
Gt7RaceRate::RateGuard g_guard;
u64 g_refreshes = 1;   // since the update before
u32 g_steps_due = 1;   // for each step the game wants
u64 g_steps_taken = 0; // by the race, in all

// With a limit of pictures: how far the race is in the newest packet, in steps. While it stands still,
// each update counts as one.
std::mutex g_newest_mutex;
std::condition_variable g_newest_arrived;
u64 g_newest = 0;

template <typename Fn> Fn Game(u64 function) {
    return reinterpret_cast<Fn>(g_game + function);
}

template <typename T> T Read(const u8* from) {
    T value;
    std::memcpy(&value, from, sizeof(value));
    return value;
}

/// The race module says whether a race is on the track in each of its frames, and has none any more
/// once the race is left.
bool OnTrack() {
    static u64 seen = 0;
    static u32 quiet = 0;
    const u64 frames = g_gt7_org_race_calls.load(std::memory_order_relaxed);
    quiet = frames != seen ? 0 : quiet + 1;
    seen = frames;
    return quiet < 30 && g_gt7_offline_race.load(std::memory_order_relaxed);
}

/// How many steps the race has in 1/60 s, for the computer's drivers and the cars' controls. Seen to in
/// every update: the game may make that value anew.
void SetStepScale(u32 rate) {
    static float game = 1; // its own value...
    static float ours = 0; // ...and what it was made into; 0: nothing
    u8* const holder = Read<u8*>(g_game + kStepScale);
    if (!holder || (rate == NormalRate && ours == 0)) {
        return;
    }
    const float now = Read<float>(holder + 0x20);
    if (now != ours) {
        game = now;
    }
    ours = rate == NormalRate ? 0 : game * (static_cast<float>(rate) / NormalRate);
    if (const float wanted = ours != 0 ? ours : game; wanted != now) {
        std::memcpy(holder + 0x20, &wanted, sizeof(wanted));
    }
}

void SetRate(u32 rate) {
    g_clock.Start(rate);
    g_plan.Start();
    g_shared->since = 0;
    g_shared->step = g_shared->update = rate == NormalRate ? kGameStep : StepSeconds(rate);
    g_shared->play = kGame.play;
    g_shared->frame_least = rate == NormalRate ? kGame.frame_least : kGameStep;
    g_shared->frame_most = rate == NormalRate ? kGame.frame_most : kGameStep;
    g_rate.store(rate, std::memory_order_release);
    g_refresh_rate.store(rate == NormalRate ? 0 : rate, std::memory_order_release);
}

#ifdef SHADGT_DIAGNOSTICS
/// SHADGT_DIAG_RACE_RATE=<seconds>: on the track, the wanted rate and the game's own 60 take turns,
/// that long each, and a line for every turn goes to stderr. 0: no turns, a line every ten seconds.
/// The race's clock has to read 1.000 s a second in both.
struct Turns {
    using Clock = std::chrono::steady_clock;
    Clock::duration length{};
    bool alternate{}, own{};
    Clock::time_point began{}, update_began{};
    u64 updates{}, late{}, refreshes{}, lost{}, steps{};
    u64 clock{}, clock_began{}; // the race's own, in ticks
    double busy{}, longest{};
    std::atomic<u32> pictures{};

    static bool On() {
        static const bool on = Common::DiagEnv("SHADGT_DIAG_RACE_RATE") != nullptr;
        return on;
    }
    /// An update begins, at `rate` if it is up to the race.
    u32 Rate(u32 rate) {
        const auto now = Clock::now();
        update_began = now;
        if (began == Clock::time_point{} || rate == NormalRate) {
            const long seconds = std::strtol(Common::DiagEnv("SHADGT_DIAG_RACE_RATE"), nullptr, 10);
            alternate = seconds > 0;
            length = std::chrono::seconds(alternate ? seconds : 10);
            Begin(now); // off the track nothing is counted
            own = false;
            return rate;
        }
        if (now - began >= length) {
            const double seconds = std::chrono::duration<double>(now - began).count();
            const auto per_second = [&](u64 count) { return static_cast<double>(count) / seconds; };
            std::fprintf(stderr,
                         "[patch] DIAG-GT7-317 %s: %.1f s, race clock %.3f s/s, %.1f steps/s, "
                         "%.1f refreshes/s, %.1f pictures/s, %.1f updates/s of %.2f ms (longest "
                         "%.2f), %.1f/s late, %.2f refreshes/s not made up\n",
                         own ? "the game's own 60" : "the wanted rate", seconds,
                         static_cast<double>(static_cast<s64>(clock - clock_began)) / NormalRate / seconds, per_second(steps),
                         per_second(refreshes), per_second(pictures.load(std::memory_order_relaxed)), per_second(updates),
                         updates ? busy / static_cast<double>(updates) : 0.0, longest, per_second(late), per_second(lost));
            Begin(now);
            own = alternate && !own;
        }
        return own ? NormalRate : rate;
    }
    void Begin(Clock::time_point now) {
        began = now;
        clock_began = clock;
        updates = late = refreshes = lost = steps = 0;
        busy = longest = 0;
        pictures.store(0, std::memory_order_relaxed);
    }
    /// Its work is done, only the wait for the next vblank is left.
    void Worked() {
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - update_began).count();
        busy += ms;
        longest = std::max(longest, ms);
    }
    void Waited(u64 passed) { // the plan's losses are those of the update before
        lost += own ? passed - 1 : g_plan.Lost();
        ++updates;
        refreshes += passed;
        late += passed > 1;
    }
    void Stepped(const u8* session) {
        ++steps;
        clock = Read<u64>(session + kClocks);
    }
} g_turns;
#endif

// The update loop, in the order of its pass.

void PS4_SYSV_ABI UpdateHook() {
    static u32 most = g_wanted.steps; // what the PC keeps up with, for all we know
    const bool on_track = OnTrack();
    if (!on_track) {
        most = g_wanted.steps; // the next race may try again
        g_guard.Start();
    }
    u32 rate = on_track ? most : NormalRate;
#ifdef SHADGT_DIAGNOSTICS
    if (Turns::On()) {
        rate = g_turns.Rate(rate);
    }
#endif
    // From one rate above 60 to another only at a tick: until then the race's clock would go back.
    if (const u32 now = g_rate.load(std::memory_order_relaxed); rate != now) {
        if (rate == NormalRate || g_clock.AtTick()) {
            SetRate(rate);
        } else {
            rate = now;
        }
    }
    SetStepScale(rate);
    g_steps_due = 1;
    if (rate != NormalRate) {
        g_steps_due = g_plan.Update(g_refreshes, g_clock.ToTick(), rate);
        g_shared->update = StepSeconds(rate) * static_cast<float>(g_steps_due);
        g_shared->play = static_cast<float>(g_steps_due * NormalRate) / static_cast<float>(rate);
        if (!g_guard.Holds(g_refreshes, g_plan.Lost(), rate)) {
            g_guard.Start();
            most = rate - NormalRate; // from the next update on
            std::fprintf(stderr, "[patch] FEAT-GT7-317: this PC does not keep up with %u race steps a second; "
                                 "this race goes on with %u\n", rate, most);
        }
    }
    Game<StepFn>(kUpdateModules)();
}

// How many steps the race takes in this update. The game asks for one, as a rule.
void PS4_SYSV_ABI SetStepsHook(u8* race, s32 steps) {
    steps *= static_cast<s32>(g_steps_due);
    g_steps_taken += static_cast<u64>(std::max(steps, 0));
    Game<SetStepsFn>(kSetSteps)(race, steps);
}

// A step ends: how many ticks it gives the race's clock. Its settings also hold the length of the next
// one, which may belong to the same update.
s32 PS4_SYSV_ABI StepTicks(u8* session) {
    s32 ticks = Read<s32>(session + kTicksPerStep);
    if (g_rate.load(std::memory_order_relaxed) != NormalRate) {
        const auto step = g_clock.Next();
        g_shared->since = step.since;
        g_shared->step = step.length;
        std::memcpy(Read<u8*>(session + kStepSettings) + 0x10, &step.length, sizeof(step.length));
        ticks = step.tick ? ticks : 0;
    }
    g_replay.Step(ticks != 0);
#ifdef SHADGT_DIAGNOSTICS
    if (Turns::On()) {
        g_turns.Stepped(session);
    }
#endif
    return ticks;
}

u64 PS4_SYSV_ABI WaitHook(s32 refreshes, u64 since) {
#ifdef SHADGT_DIAGNOSTICS
    if (Turns::On()) {
        g_turns.Worked();
    }
#endif
    const u64 now = Game<WaitFn>(kWaitRefresh)(refreshes, since);
    g_refreshes = now - since;
#ifdef SHADGT_DIAGNOSTICS
    if (Turns::On()) {
        g_turns.Waited(g_refreshes);
    }
#endif
    return now;
}

void PS4_SYSV_ABI PutHook(u8* mailbox, u8** packet) {
    g_pictures.Packet(Read<u64>(*packet + kPacketNumber), g_steps_taken);
    Game<PutFn>(kMailboxPut)(mailbox, packet);
    if (g_wanted.pictures != 0) {
        static u64 before = 0;
        {
            std::scoped_lock lock{g_newest_mutex};
            g_newest += std::max<u64>(g_steps_taken - before, 1);
        }
        g_newest_arrived.notify_one();
        before = g_steps_taken;
    }
}

// The render thread. It alone sets the effects' times.
bool PS4_SYSV_ABI TakeHook(u8* mailbox, u8** packet) {
    if (const u32 rate = g_rate.load(std::memory_order_acquire); g_wanted.pictures != 0 && rate != NormalRate) {
        // Before it takes a packet it holds nobody up. It only waits so long: the game's own wait for a
        // packet is the one that also ends when the game does.
        static Gt7RaceRate::PictureLimit limit;
        std::unique_lock lock{g_newest_mutex};
        g_newest_arrived.wait_for(lock, std::chrono::milliseconds{50}, [&] { return limit.Due(g_newest, g_wanted.pictures); });
        limit.Began(g_newest, rate, g_wanted.pictures);
    }
    if (!Game<TakeFn>(kMailboxTake)(mailbox, packet)) {
        return false;
    }
    const auto share =
        g_pictures.Picture(Read<u64>(*packet + kPacketNumber), static_cast<u64>(std::max(Read<s32>(*packet + kPacketDivisor), 0)));
    if (!share) {
        return true;
    }
#ifdef SHADGT_DIAGNOSTICS
    g_turns.pictures.fetch_add(1, std::memory_order_relaxed);
#endif
    static u32 set_for = NormalRate;
    const u32 rate = g_rate.load(std::memory_order_acquire);
    if (rate == NormalRate && set_for == NormalRate) {
        return true;
    }
    set_for = rate;
    // How long the picture is, in the game's own.
    const float length = rate == NormalRate ? 1.0f : static_cast<float>(share->steps * NormalRate) / static_cast<float>(rate);
    Shared& shared = *g_shared;
    shared.pictures[0] = kGame.pictures[0] / length;
    shared.pictures[1] = kGame.pictures[1] / length;
    // The game multiplies this one with the updates since the last picture.
    shared.effects = rate == NormalRate ? kGame.effects : kGame.effects * length / static_cast<float>(share->packets);
    shared.picture = kGame.picture * length;
    shared.least = kGame.least * length;
    shared.least_light = kGame.least_light * length;
    shared.least_far = kGame.least_far * length;
    shared.least_ground = kGame.least_ground * length;
    return true;
}

// The replay's recorder, one of the jobs of an update.
s32 PS4_SYSV_ABI RecordHook(void* job) {
    return g_replay.Due() ? Game<RecordFn>(kRecord)(job) : 0;
}

struct Redirect {
    u64 call;   // a rel32 call in the game...
    u64 target; // ...of this function
    const void* hook;
};
const Redirect kRedirects[] = {
    {0x304e749, kUpdateModules, reinterpret_cast<const void*>(&UpdateHook)},
    {0x1ef193d, kSetSteps, reinterpret_cast<const void*>(&SetStepsHook)},
    {0x304e989, kWaitRefresh, reinterpret_cast<const void*>(&WaitHook)},
    {0x304ea97, kMailboxPut, reinterpret_cast<const void*>(&PutHook)},
    {0x304f19e, kMailboxTake, reinterpret_cast<const void*>(&TakeHook)},
};

// movsxd r14, dword ptr [rax + kTicksPerStep], at the end of a step; rax is the race's session.
constexpr u64 kLoadTicks = 0x1f1fea2;
constexpr u8 kLoadTicksCode[] = {0x4c, 0x63, 0xb0, 0xe4, 0x07, 0x00, 0x00};

// vmovdqu xmmword ptr [rbx + kClocks], xmm0: both clocks move on, while the race runs and while it does
// not. The zero flag still says whether the race's own counts.
constexpr u64 kStoreClocks[] = {0x1f1feed, 0x1f1ff95};
constexpr u8 kStoreClocksCode[] = {0xc5, 0xfa, 0x7f, 0x83, 0xc8, 0x07, 0x00, 0x00};

// imul rax, qword ptr [rax + clock], 50, then a division by 3: a clock in milliseconds. What follows
// overwrites rdx, except in one place that has the divisor there and overwrites rcx.
struct ClockRead {
    u64 at;
    bool session = false;
    bool rdx_in_use = false;
};
constexpr ClockRead kClockReads[] = {
    {0x1f19d05}, {0x1f1d407}, {0x1f1d43b, true}, {0x1f2dc79, false, true}, {0x1f2df6c}, {0x1f36230}, {0x1f3657d}, {0x1f3b19d},
    {0x1f9be62}, {0x1f9c1e9}, {0x2440eae},
};
constexpr u8 kReadClockCode[] = {0x48, 0x6b, 0x80, 0xc8, 0x07, 0x00, 0x00, 0x32};
constexpr u32 kReadClockField = 3; // the byte that tells the clocks apart

// lea rcx, [kRecord], where the recorder's job is made.
constexpr u64 kLoadRecord = 0x1b6a3e7;
constexpr u8 kLoadRecordCode[] = {0x48, 0x8d, 0x0d};

// vmovss dword ptr [rbp - 0xd4], xmm0, in the recorder: the length of the frame. The replay's own length
// is the sum of them.
constexpr u64 kKeepLength = 0x1b6a56f;
constexpr u8 kKeepLengthCode[] = {0xc5, 0xfa, 0x11, 0x85, 0x2c, 0xff, 0xff, 0xff};

// vcmpltss xmm2, xmm1, xmm2; vaddss xmm0, xmm0, xmm4, in the player: xmm4 is how many frames it moves on
// by, 1 unless in slow or fast motion. The flags are in use.
constexpr u64 kPlay = 0x1b6e0c4;
constexpr u8 kPlayCode[] = {0xc5, 0xf2, 0xc2, 0xd2, 0x01, 0xc5, 0xfa, 0x58, 0xc4};

// mov dword ptr [register + field], 1.001f / 60.
struct LengthStore {
    u64 at;
    u8 code[4];
    u32 code_size;
    int reg; // as x64 numbers them
    u32 field;
    size_t member;
};
constexpr LengthStore kLengthStores[] = {
    {0x1ee7225, {0xc7, 0x41, 0x10}, 3, 1, 0x10, offsetof(Shared, step)},          // the race's steps
    {0x1e9a634, {0xc7, 0x47, 0x50}, 3, 7, 0x50, offsetof(Shared, update)},        // org_race
    {0x1edc10e, {0x41, 0xc7, 0x47, 0x10}, 4, 15, 0x10, offsetof(Shared, update)}, // the race's frame
    {0x1eedf64, {0x41, 0xc7, 0x46, 0x10}, 4, 14, 0x10, offsetof(Shared, update)},
};

// Instructions that read a constant, up to its rel32, and what they get instead.
struct ConstantRead {
    u64 at;
    u8 code[4];
    u32 code_size;
    size_t member;
    u32 size = 4;
};
constexpr ConstantRead kConstantReads[] = {
    // The seconds of an update for what shows the race, and the last times a replay's speed.
    {0x1e99121, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)},
    {0x1e9915b, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)},
    {0x1e99177, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, update)},
    {0x1e994d6, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, update)},
    // The effects: the updates since the last picture times 1.001/60, pictures by 60 or 120, and what
    // is too little to show.
    {0x1edc324, {0xc5, 0xfa, 0x59, 0x05}, 4, offsetof(Shared, effects)},
    {0x1ee764c, {0x48, 0x8d, 0x15}, 3, offsetof(Shared, pictures), 16},
    {0x25fba50, {0xc5, 0xfa, 0x10, 0x05}, 4, offsetof(Shared, least)},
    {0x25fba16, {0xc5, 0xf8, 0x2e, 0x05}, 4, offsetof(Shared, least_light)},
    {0x25fb9d6, {0xc5, 0xfa, 0x10, 0x15}, 4, offsetof(Shared, least_far)},
    {0x26006c7, {0xc5, 0xfa, 0x10, 0x25}, 4, offsetof(Shared, least_far)},
    {0x25fbf63, {0xc5, 0xfa, 0x10, 0x0d}, 4, offsetof(Shared, least_ground)},
    {0x25fc11f, {0xc5, 0xfa, 0x10, 0x0d}, 4, offsetof(Shared, least_ground)},
};

// mov eax, 1.0f / 60: the length of a picture for the particles.
constexpr u64 kLoadPicture = 0x349ee9d;

bool KnownCode() {
    const auto holds = [](u64 at, const void* bytes, size_t size) {
        return ReadableRange(g_game + at, size) && std::memcmp(g_game + at, bytes, size) == 0;
    };
    for (const Redirect& redirect : kRedirects) {
        const u8* const call = g_game + redirect.call;
        if (!ReadableRange(call, 5) || call[0] != 0xe8 || call + 5 + Read<s32>(call + 1) != g_game + redirect.target) {
            return false;
        }
    }
    if (!holds(kLoadTicks, kLoadTicksCode, sizeof(kLoadTicksCode)) || !holds(kKeepLength, kKeepLengthCode, sizeof(kKeepLengthCode)) ||
        !holds(kPlay, kPlayCode, sizeof(kPlayCode)) || !holds(kLoadRecord, kLoadRecordCode, sizeof(kLoadRecordCode)) ||
        kLoadRecord + 7 + Read<s32>(g_game + kLoadRecord + 3) != kRecord) {
        return false;
    }
    for (const u64 at : kStoreClocks) {
        if (!holds(at, kStoreClocksCode, sizeof(kStoreClocksCode))) {
            return false;
        }
    }
    for (const ClockRead& read : kClockReads) {
        auto code = std::to_array(kReadClockCode);
        code[kReadClockField] += read.session ? 8 : 0;
        if (!holds(read.at, code.data(), code.size())) {
            return false;
        }
    }
    for (const LengthStore& store : kLengthStores) {
        if (!holds(store.at, store.code, store.code_size) || !holds(store.at + store.code_size, &kGameStep, sizeof(kGameStep))) {
            return false;
        }
    }
    for (const ConstantRead& read : kConstantReads) {
        // The constant has to be the one it is taken for.
        if (!holds(read.at, read.code, read.code_size)) {
            return false;
        }
        const u8* const next = g_game + read.at + read.code_size + 4;
        const u8* const constant = next + Read<s32>(next - 4);
        if (!ReadableRange(constant, read.size) ||
            std::memcmp(constant, reinterpret_cast<const u8*>(&kGame) + read.member, read.size) != 0) {
            return false;
        }
    }
    const u8 mov_eax = 0xb8;
    return holds(kLoadPicture, &mov_eax, 1) && holds(kLoadPicture + 1, &kGamePicture, 4) && ReadableRange(g_game + kStepScale, 8);
}

void Install(u8* base) {
    g_wanted = Gt7RaceRate::ParseRate(std::getenv("SHADGT_RACE_RATE"));
    // A headset has a race rate of its own, at the same places in the game's code (ryty_vr.cpp, HookRaceSteps).
    if (g_wanted.steps == NormalRate || !Common::IsGt7() || Vulkan::RytyVr::Requested()) {
        return;
    }
    if (!g_gt7_race_hook_installed.load(std::memory_order_relaxed) || !RaceStartSignalOn()) {
        std::fprintf(stderr, "[patch] FEAT-GT7-317: SHADGT_RACE_RATE not applied, it needs GT7's race "
                             "signal (GAME-002 and GAME-006)\n");
        return;
    }
    g_game = base + kTextRvaShift;
    if (!KnownCode()) {
        std::fprintf(stderr, "[patch] FEAT-GT7-317: this is not GT7 1.71's code, SHADGT_RACE_RATE not "
                             "applied\n");
        return;
    }
    // Two pages: writing next to code that runs is slow.
    u8* const data = AllocNear(base);
    u8* const page = data ? AllocNear(base) : nullptr;
    if (!page) {
        std::fprintf(stderr, "[patch] FEAT-GT7-317: no memory near the game's code, SHADGT_RACE_RATE "
                             "not applied\n");
        return;
    }
    g_shared = new (data) Shared{};

    struct Change {
        u8* at;
        std::vector<u8> bytes;
    };
    std::vector<Change> changes;
    Xbyak::CodeGenerator code(0x1000, page);
    const auto shared = [&](size_t member) { return code.rip + static_cast<const void*>(data + member); };
    // The next stub stands in for `size` bytes of the game's code at `at`, by a call or a jump.
    const auto replace = [&](u64 at, size_t size, u8 opcode) {
        code.align(16);
        Change change{g_game + at, std::vector<u8>(size, 0x90)};
        const s32 distance = static_cast<s32>(code.getCurr() - (change.at + 5));
        change.bytes[0] = opcode;
        std::memcpy(&change.bytes[1], &distance, sizeof(distance));
        changes.push_back(std::move(change));
    };
    constexpr u8 Call = 0xe8, Jump = 0xe9;
    const auto go_on = [&] { code.jmp(changes.back().at + changes.back().bytes.size(), Xbyak::CodeGenerator::T_NEAR); };

    for (const Redirect& redirect : kRedirects) {
        replace(redirect.call, 5, Call);
        code.jmp(code.ptr[code.rip]);
        code.dq(reinterpret_cast<u64>(redirect.hook));
    }

    // r14 = StepTicks(rax), all else as it was. The game calls a function right after, so its vector
    // registers hold nothing it still needs.
    replace(kLoadTicks, sizeof(kLoadTicksCode), Jump);
    const Xbyak::Reg64 kept[] = {code.rax, code.rcx, code.rdx, code.rsi, code.rdi, code.r8, code.r9, code.r10, code.r11};
    for (const Xbyak::Reg64& reg : kept) {
        code.push(reg);
    }
    Xbyak::Label step_ticks;
    code.sub(code.rsp, 8);
    code.mov(code.rdi, code.rax);
    code.call(code.ptr[code.rip + step_ticks]);
    code.movsxd(code.r14, code.eax);
    code.add(code.rsp, 8);
    for (size_t i = std::size(kept); i-- > 0;) {
        code.pop(kept[i]);
    }
    go_on();
    code.L(step_ticks);
    code.dq(reinterpret_cast<u64>(&StepTicks));

    // The clocks to the 1/3000 s are written before the game's own, in one piece each. A thread that
    // reads them (below) in between finds the old ticks and the new time, never a time that goes back.
    // rax is free here.
    for (const u64 at : kStoreClocks) {
        replace(at, sizeof(kStoreClocksCode), Jump);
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
        go_on();
    }

    // Reading a clock: the time to the 1/3000 s if it belongs to these ticks (up to two ticks past
    // them, see above), else the ticks alone, as the game does. They don't belong together after a new
    // start, for example, until the next step.
    for (const ClockRead& read : kClockReads) {
        replace(read.at, sizeof(kReadClockCode), Jump);
        const Xbyak::Reg64 time = read.rdx_in_use ? code.rcx : code.rdx;
        Xbyak::Label done;
        code.imul(code.rax, code.qword[code.rax + kClocks + (read.session ? 8 : 0)], 50);
        code.mov(time, code.qword[shared(read.session ? offsetof(Shared, session_time) : offsetof(Shared, race_time))]);
        code.sub(time, code.rax);
        code.cmp(time, 100);
        code.ja(done);
        code.add(code.rax, time);
        code.L(done);
        go_on();
    }

    // The recorder's job gets the hook's address instead of the function's.
    code.align(16);
    {
        Change change{g_game + kLoadRecord + sizeof(kLoadRecordCode), std::vector<u8>(4)};
        const s32 distance = static_cast<s32>(code.getCurr() - (change.at + 4));
        std::memcpy(change.bytes.data(), &distance, sizeof(distance));
        changes.push_back(std::move(change));
    }
    code.jmp(code.ptr[code.rip]);
    code.dq(reinterpret_cast<u64>(&RecordHook));

    replace(kKeepLength, sizeof(kKeepLengthCode), Jump);
    code.vminss(code.xmm0, code.xmm0, code.dword[shared(offsetof(Shared, frame_most))]);
    code.vmaxss(code.xmm0, code.xmm0, code.dword[shared(offsetof(Shared, frame_least))]);
    code.db(kKeepLengthCode, sizeof(kKeepLengthCode));
    go_on();

    replace(kPlay, sizeof(kPlayCode), Jump);
    code.vmulss(code.xmm4, code.xmm4, code.dword[shared(offsetof(Shared, play))]);
    code.db(kPlayCode, sizeof(kPlayCode));
    go_on();

    for (const LengthStore& store : kLengthStores) {
        replace(store.at, store.code_size + 4, Jump);
        code.push(code.rax);
        code.mov(code.eax, code.dword[shared(store.member)]);
        code.mov(code.dword[Xbyak::Reg64(store.reg) + store.field], code.eax);
        code.pop(code.rax);
        go_on();
    }

    replace(kLoadPicture, 5, Jump);
    code.mov(code.eax, code.dword[shared(offsetof(Shared, picture))]);
    go_on();

    for (const ConstantRead& read : kConstantReads) {
        Change change{g_game + read.at + read.code_size, std::vector<u8>(4)};
        const s32 distance = static_cast<s32>(data + read.member - (change.at + 4));
        std::memcpy(change.bytes.data(), &distance, sizeof(distance));
        changes.push_back(std::move(change));
    }
    code.ready();
    FlushInstructionCache(GetCurrentProcess(), page, code.getSize());

    // All of the code is made writable before any of it changes: the hooks go in together or not at
    // all.
    std::vector<DWORD> protections;
    for (const Change& change : changes) {
        DWORD protection = 0;
        if (!VirtualProtect(change.at, change.bytes.size(), PAGE_EXECUTE_READWRITE, &protection)) {
            break;
        }
        protections.push_back(protection);
    }
    const bool writable = protections.size() == changes.size();
    const DWORD error = writable ? 0 : GetLastError();
    for (const Change& change : changes) {
        if (writable) {
            std::memcpy(change.at, change.bytes.data(), change.bytes.size());
        }
    }
    // Last to first: places on one page each saved what the one before had made of it.
    for (size_t i = protections.size(); i-- > 0;) {
        DWORD ignored = 0;
        VirtualProtect(changes[i].at, changes[i].bytes.size(), protections[i], &ignored);
        FlushInstructionCache(GetCurrentProcess(), changes[i].at, changes[i].bytes.size());
    }
    if (!writable) {
        std::fprintf(stderr,
                     "[patch] FEAT-GT7-317: the game's code cannot be changed (error %lu), "
                     "SHADGT_RACE_RATE not applied\n",
                     error);
        return;
    }
    g_installed = true;
    std::fprintf(stderr, "[patch] FEAT-GT7-317 applied: GT7's races take %u steps and show at most %u pictures a second\n",
                 g_wanted.steps, g_wanted.pictures ? g_wanted.pictures : g_wanted.steps);
}

} // namespace Gt7RaceRateHooks
