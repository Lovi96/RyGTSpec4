// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// SHADGT_RACE_RATE: what the races of GT7 (FEAT-GT7-317) and GT Sport (FEAT-GTS-536) share, to show pictures of
// their own length instead of 60 a second, each with a race step of its own. Where the games have it, and all that
// is their own, is in gt7_race_rate.inl and gts_race_rate.inl.
//
// The clock of both is the vblank event. An update thread works once per vblank: every module has its update, the
// race its step, and the result is a packet for the render thread, which takes the newest one. So 60 Hz was the most
// they could show, and a faster vblank only sped the race up.
//
// On a screen, unlike in a headset, the renderer is often slower than the rate that is asked for, and with steps of a
// fixed length some pictures then showed the race three of them further on and others one. So the games get the
// vblank of a screen with a variable refresh rate: it comes when the renderer can begin the next picture, and no
// sooner than the wanted rate allows (Refresh). Every update then has its picture and every picture its update, which
// is what the games' threads are made for, and the race's step is as long as the pictures are (RacePace). A PC whose
// updates are too slow for that goes on with the game's own 60 (KeepsUp).
namespace RaceRateFrames {

using Clock = std::chrono::steady_clock;
using Gt7RaceRate::NormalRate;
using Gt7RaceRate::Tick;

constexpr float kGameStep = std::bit_cast<float>(0x3c88ab7cu); // 1.001/60, the step of both games
constexpr u32 kGamePicture = 0x3c888889;                       // 1/60, as their code has it

using WaitFn = u64(PS4_SYSV_ABI*)(s32, u64);
using PutFn = void(PS4_SYSV_ABI*)(u8*, u8**);
using TakeFn = bool(PS4_SYSV_ABI*)(u8*, u8**);
using RecordFn = s32(PS4_SYSV_ABI*)(void*);

/// The game that runs.
struct Game {
    const char* feature;                   ///< for the log
    WaitFn wait;                           ///< (n, since): until the vblank count is n past since; the count
    PutFn put;                             ///< (mailbox, packet): the update's result, for the renderer
    TakeFn take;                           ///< (mailbox, packet): the render thread's next; false at the end
    RecordFn record;                       ///< the replay's recorder writes a frame
    u32 packet_number;                     ///< in a packet, u64
    u32 packet_divisor;                    ///< s32: the renderer leaves out what comes less than this after the last
    const std::atomic<u64>* module_frames; ///< of the race's module
    const std::atomic<bool>* on_the_track; ///< an offline race is, its pause menu included
    void (*rate_changes)(bool own);        ///< a race begins with its own rate, or the game has its own 60 again
    void (*step_ends)(bool tick);          ///< in such a race: whether its clock ticks with it
    void (*picture)(float length, u32 updates); ///< how long the render thread's next one is, in the game's own
};
Game g_frames{};

bool g_installed = false;
u32 g_wanted = NormalRate;
/// The refreshes a second VideoOut has to give at most; 0: the settings'.
std::atomic<u32> g_refresh_rate{0};
std::atomic<u32> g_rate{NormalRate}; ///< pictures a second at most
Gt7RaceRate::PictureShares g_pictures;
Gt7RaceRate::ReplayFrames g_replay;

// The refresh, the update and the renderer take turns with every picture.
constexpr std::chrono::milliseconds kLongestTurn{100}; // the game goes on where nothing is drawn
std::mutex g_turns;
std::condition_variable g_refresh_turn, g_update_turn, g_renderer_turn;
bool g_in_turn = false;        ///< the race has pictures of its own length
bool g_renderer_ready = false; ///< it waits for the next one
bool g_picture_ready = false;  ///< all of its updates are done, and the renderer has yet to take it
std::atomic<Clock::time_point> g_refresh{}; ///< when the last one came

// The update's own. The race's steps may run on another thread, but within the update.
Gt7RaceRate::RacePace g_pace;
Gt7RaceRate::KeepsUp g_keeps_up;
bool g_given_up = false;       ///< this race takes the game's own 60
bool g_half_rate = false;      ///< the last packet's camera has a picture only every second refresh or less
Clock::time_point g_begun{};   ///< the last picture
Clock::time_point g_update{};  ///< the update
double g_length = Tick;        ///< of its step, s
bool g_whole = true;           ///< it is the picture's last one
double g_work = 0;             ///< what the last ones have taken the PC, s
double g_raced = 0;            ///< by the race, in all, s

double Between(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double>(to - from).count();
}

template <typename T> T Read(const u8* from) {
    T value;
    std::memcpy(&value, from, sizeof(value));
    return value;
}

/// The game's threads read these while an update or a picture sets them: each is whole at any time.
template <typename T> void Set(T& shared, T value) {
    std::atomic_ref<T>{shared}.store(value, std::memory_order_relaxed);
}

/// The race runs with a rate of its own.
bool OwnRate() {
    return g_rate.load(std::memory_order_relaxed) != NormalRate;
}

/// The race module says whether a race is on the track in each of its frames, and has none any more
/// once the race is left.
bool OnTrack() {
    static u64 seen = 0;
    static u32 quiet = 0;
    const u64 frames = g_frames.module_frames->load(std::memory_order_relaxed);
    quiet = frames != seen ? 0 : quiet + 1;
    seen = frames;
    return quiet < 30 && g_frames.on_the_track->load(std::memory_order_relaxed);
}

/// The race's pictures and refreshes: at most `rate` a second, or the game's own 60.
void SetRate(u32 rate) {
    const bool own = rate == NormalRate;
    g_pace.Start(rate);
    g_length = Tick;
    g_frames.rate_changes(own);
    g_rate.store(rate, std::memory_order_release);
    g_refresh_rate.store(own ? 0 : rate, std::memory_order_release);
    {
        std::scoped_lock lock{g_turns};
        g_in_turn = !own;
        g_renderer_ready = true; // as a rule it waits in the game's own take now
    }
    g_refresh_turn.notify_one();
    g_renderer_turn.notify_one();
}

#ifdef SHADGT_DIAGNOSTICS
/// SHADGT_DIAG_RACE_RATE=<seconds>: on the track, the wanted rate and the game's own 60 take turns,
/// that long each, and a line for every turn goes to stderr. 0: no turns, a line every ten seconds.
/// The race's clock has to read 1.000 s a second in both.
struct Turns {
    Clock::duration length{};
    bool alternate{}, own{};
    Clock::time_point began{};
    u64 updates{}, steps{};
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
                         "[patch] DIAG %s %s: %.1f s, race clock %.3f s/s, %.1f pictures/s, %.1f steps/s, "
                         "%.1f updates/s of %.2f ms (longest %.2f)\n",
                         g_frames.feature, own ? "the game's own 60" : "the wanted rate", seconds,
                         static_cast<double>(static_cast<s64>(clock - clock_began)) / NormalRate / seconds,
                         per_second(pictures.load(std::memory_order_relaxed)), per_second(steps), per_second(updates),
                         updates ? busy / static_cast<double>(updates) : 0.0, longest);
            Begin(now);
            own = alternate && !own;
        }
        return own ? NormalRate : rate;
    }
    void Begin(Clock::time_point now) {
        began = now;
        clock_began = clock;
        updates = steps = 0;
        busy = longest = 0;
        pictures.store(0, std::memory_order_relaxed);
    }
    /// The work of an update is done.
    void Worked(Clock::duration work) {
        const double ms = std::chrono::duration<double, std::milli>(work).count();
        ++updates;
        busy += ms;
        longest = std::max(longest, ms);
    }
    /// A step is done. `ticks`: the race's clock, before it moves on.
    void Stepped(u64 ticks) {
        ++steps;
        clock = ticks;
    }
} g_turns_log;
#endif

/// VideoOut's: the refresh that is due. In a race with pictures of their own length it waits until the
/// renderer can begin the next one. When it comes.
Clock::time_point Refresh(Clock::time_point due) {
    std::unique_lock lock{g_turns};
    if (g_in_turn) {
        if (!g_renderer_ready) {
            g_refresh_turn.wait_for(lock, kLongestTurn, [] { return g_renderer_ready || !g_in_turn; });
            due = std::max(due, Clock::now());
        }
        g_renderer_ready = false;
        lock.unlock();
        // PERF-SGT-501: not too close behind the last one, or two pictures travel as a pair (GT7).
        if (const auto even = Vulkan::Gt7LateFrames::EvenRefresh(due); even > due) {
            if (const auto now = Clock::now(); now < even) {
                Common::AccurateSleep(even - now, nullptr, false);
            }
            due = even;
        }
    }
    g_refresh.store(due, std::memory_order_release);
    return due;
}

// The update loop, in the order of its pass.

/// An update begins. How many of its steps 1/60 s has; 0: it is one of the game's own 60.
float BeginUpdate() {
    g_update = Clock::now();
    const bool on_track = OnTrack();
    if (!on_track) {
        g_given_up = false; // the next race may try again
        g_keeps_up.Start();
    }
    // FIX-GT7-331: the track cameras of the countdown, a pit stop and after the finish have 30 pictures a second,
    // and the game's threads then wait for more refreshes with each. A refresh that waits for the renderer in turn
    // would come only once kLongestTurn is over (9 pictures a second), so those cameras get the game's own 60.
    u32 rate = on_track && !g_given_up && !g_half_rate ? g_wanted : NormalRate;
#ifdef SHADGT_DIAGNOSTICS
    if (Turns::On()) {
        rate = g_turns_log.Rate(rate);
    }
#endif
    if (rate != g_rate.load(std::memory_order_relaxed)) {
        SetRate(rate);
    }
    if (rate == NormalRate) {
        return 0;
    }
    g_length = g_pace.Update();
    return Gt7RaceRate::StepsATick(g_length);
}

/// A step of the race ends, `clock` being where the race's clock stands before it. Whether a tick comes with it.
bool EndStep([[maybe_unused]] u64 clock) {
    bool tick = true;
    if (OwnRate()) {
        tick = g_pace.Step();
        g_frames.step_ends(tick);
    }
    g_raced += g_length;
    g_replay.Step(tick);
#ifdef SHADGT_DIAGNOSTICS
    if (Turns::On()) {
        g_turns_log.Stepped(clock);
    }
#endif
    return tick;
}

// The update has worked and waits for the refresh.
u64 PS4_SYSV_ABI WaitHook(s32 refreshes, u64 since) {
    static Clock::time_point before = g_update;
    const auto done = Clock::now();
#ifdef SHADGT_DIAGNOSTICS
    if (Turns::On()) {
        g_turns_log.Worked(done - g_update);
    }
#endif
    const u32 wanted = g_rate.load(std::memory_order_relaxed);
    const bool own = wanted == NormalRate;
    const double work = Between(g_update, done);
    g_work += (work - g_work) / 16;
    g_whole = own || g_pace.Whole();
    // With fewer pictures there are hardly more updates than the game's own 60.
    if (wanted > NormalRate && !g_keeps_up.Update(Between(before, done), work, g_whole)) {
        g_given_up = true; // from the next update on
        std::fprintf(stderr, "[patch] %s: the race's updates are too slow on this PC for many more than 60 "
                             "pictures a second; this race goes on with the game's own 60\n", g_frames.feature);
    }
    before = done;
    if (!g_whole) {
        // On with the picture's next update: the refresh is for all of them. The game puts this one's packet in
        // the place of one that is still there, so the renderer has to have the picture before first.
        std::unique_lock lock{g_turns};
        g_update_turn.wait_for(lock, kLongestTurn, [] { return !g_picture_ready; });
        return since;
    }
    const u64 now = g_frames.wait(refreshes, since);
    // The picture begins: with the refresh, if its update was in time.
    const auto refresh = g_refresh.load(std::memory_order_acquire);
    const auto begun = std::max(refresh, done);
    if (!own) {
        g_pace.Picture(Between(g_begun, begun), g_work, done <= refresh);
        // In the pause menu the game has its own 60 updates: what is held there goes on with each.
        const u32 rate = g_pace.StandsStill() ? NormalRate : wanted;
        if (rate != g_refresh_rate.load(std::memory_order_relaxed)) {
            g_refresh_rate.store(rate, std::memory_order_release);
        }
    }
    g_begun = begun;
    return now;
}

void PS4_SYSV_ABI PutHook(u8* mailbox, u8** packet) {
    g_pictures.Packet(Read<u64>(*packet + g_frames.packet_number), g_raced);
    g_half_rate = Read<s32>(*packet + g_frames.packet_divisor) > 1; // read by the next update, on this same thread
    if (g_whole) {
        std::scoped_lock lock{g_turns};
        g_picture_ready = true; // before the renderer can have taken it
    }
    g_frames.put(mailbox, packet);
    if (g_whole) {
        g_renderer_turn.notify_one();
    }
}

// The render thread. It alone sets the effects' times.
bool PS4_SYSV_ABI TakeHook(u8* mailbox, u8** packet) {
    {
        // Unless a picture waits for it, the refresh for the next one can come, and it begins once all of the
        // picture's updates are done. The game's own wait for a packet follows: that one also ends with the game.
        std::unique_lock lock{g_turns};
        if (g_in_turn && !g_picture_ready) {
            g_renderer_ready = true;
            g_refresh_turn.notify_one();
            g_renderer_turn.wait_for(lock, kLongestTurn, [] { return g_picture_ready || !g_in_turn; });
        }
    }
    if (!g_frames.take(mailbox, packet)) {
        return false;
    }
    {
        std::scoped_lock lock{g_turns};
        g_picture_ready = false;
    }
    g_update_turn.notify_one();
    const auto share = g_pictures.Picture(Read<u64>(*packet + g_frames.packet_number),
                                          static_cast<u64>(std::max(Read<s32>(*packet + g_frames.packet_divisor), 0)));
    if (!share) {
        return true;
    }
#ifdef SHADGT_DIAGNOSTICS
    g_turns_log.pictures.fetch_add(1, std::memory_order_relaxed);
#endif
    static u32 set_for = NormalRate;
    const u32 rate = g_rate.load(std::memory_order_acquire);
    if (rate == NormalRate && set_for == NormalRate) {
        return true;
    }
    set_for = rate;
    if (rate == NormalRate) {
        g_frames.picture(1, 1);
    } else {
        // Where the race stands still, as long as the game's own.
        g_frames.picture(static_cast<float>((share->length > 0 ? share->length : Tick) / Tick), share->packets);
    }
    return true;
}

// The replay's recorder, one of the jobs of an update.
s32 PS4_SYSV_ABI RecordHook(void* job) {
    return g_replay.Due() ? g_frames.record(job) : 0;
}

/// Numbers in a car's block, first and last float of each run.
struct Run {
    u16 first, last;
};

/// What the replay's recorder writes of the cars: a block for each in the race's frame, which begins with pointers to
/// its own parts. The game fills it anew with every step, at the same place all through a race. A frame shows the
/// race at a tick, so where one passes within a step the recorder gets the blocks as they were then.
///
/// `Layout` says what a block has: its Size, the bytes at its start that point to its parts (Pointers), where the
/// body's place is (Place), and Turn, which turns the numbers back that move evenly.
template <typename Layout> class RecordedCars {
public:
    using Block = std::array<u8, Layout::Size>;

    /// Before the game's threads use it.
    void Prepare() {
        before.resize(kCars);
        due.resize(kCars);
    }
    /// Another race may have them elsewhere.
    void Forget() {
        past_tick.store(0, std::memory_order_relaxed);
        for (auto& car : known) {
            car.store(nullptr, std::memory_order_relaxed);
        }
        for (auto& has : has_before) {
            has.store(false, std::memory_order_relaxed);
        }
    }
    /// The race is about to take a step that goes on past a tick.
    void KeepBefore() {
        for (size_t n = 0; n < kCars; ++n) {
            const u8* const car = known[n].load(std::memory_order_acquire);
            has_before[n].store(car && Core::RytyMemory::GuardedCopy(before[n].data(), car, Layout::Size),
                                std::memory_order_release);
        }
    }
    /// How much of its step came after the last tick.
    void PastTick(float share) {
        past_tick.store(share, std::memory_order_release);
    }
    /// The recorder writes a car, on any of the game's threads: from its block, or from that as it was at the tick.
    u8* AtTick(u8* car) {
        size_t n = 0;
        for (; n < kCars; ++n) {
            u8* there = nullptr;
            if (known[n].compare_exchange_strong(there, car, std::memory_order_acq_rel) || there == car) {
                break;
            }
        }
        const float back = past_tick.load(std::memory_order_acquire);
        if (back == 0 || n == kCars || !has_before[n].load(std::memory_order_acquire) || !Layout::Known(car)) {
            return car;
        }
        const Block& old = before[n];
        Block& frame = due[n];
        std::memcpy(frame.data(), car, Layout::Size);
        for (u32 way = 0; way < 3; ++way) {
            const u32 at = Layout::Place + way * sizeof(float);
            if (!(std::abs(Read<float>(old.data() + at) - Read<float>(car + at)) < 5)) {
                return car; // it was put somewhere else
            }
        }
        Layout::Turn(frame.data(), old.data(), back);
        // The pointers to its parts lead into the copy.
        for (u32 at = 0; at < Layout::Pointers; at += sizeof(u8*)) {
            const u8* part = Read<const u8*>(car + at);
            if (part >= car && part < car + Layout::Size) {
                part = frame.data() + (part - car);
                std::memcpy(frame.data() + at, &part, sizeof(part));
            }
        }
        return frame.data();
    }

private:
    static constexpr size_t kCars = 22;
    std::array<std::atomic<u8*>, kCars> known{}; ///< where the game keeps them, as the recorder has shown
    std::vector<Block> before;                   ///< as they were before the step that goes past a tick
    std::vector<Block> due;                      ///< as they were at the tick
    std::array<std::atomic<bool>, kCars> has_before{};
    std::atomic<float> past_tick{0};
};

/// `back` of the way from the numbers in `frame` to those in `before`.
void TurnBack(u8* frame, const u8* before, u32 at, std::span<const Run> runs, float back) {
    for (const Run& run : runs) {
        for (u32 number = at + run.first; number <= at + run.last; number += sizeof(float)) {
            const float value = Gt7RaceRate::Between(Read<float>(before + number), Read<float>(frame + number), back);
            std::memcpy(frame + number, &value, sizeof(value));
        }
    }
}

void TurnBackRotation(u8* frame, const u8* before, u32 at, float back) {
    using Rotation = std::array<float, 4>;
    const Rotation turned = Gt7RaceRate::Between(Read<Rotation>(before + at), Read<Rotation>(frame + at), back);
    std::memcpy(frame + at, turned.data(), sizeof(turned));
}

// A ghost's player is up to a tick ahead of the race with the frame it has read last, and between two ticks that was
// shown once more: the ghost stood still and skipped. The player knows how far it is from the frame before to that one,
// and what the game shows a car of a frame with can take a share of each of two. It only has one, so it gets the one
// before here.

using ShownFn = u8*(PS4_SYSV_ABI*)(u8*, s32);

/// Where a game's player has what a ghost is shown with.
struct Player {
    u32 frame;  ///< a pointer
    u32 kind;   ///< u8: 2 is a ghost...
    u32 free;   ///< u8: ...unless it has a time of its own
    u32 number; ///< s32: of the frame
    u32 rest;   ///< float: how many frames it has yet to go on by, 0 at most
    u32 car;    ///< s32: the one of the frame's cars it shows
    ShownFn shown_car, shown_entry; ///< (frame, car): what shows that car, and what shows its race; null without one
};

/// `Layout` as with RecordedCars, and the part of a car's block that its body is shown from (Body), the size of the
/// block of a car's race (EntrySize) and where in that its way round the course is (EntryWay).
template <typename Layout> class Ghosts {
public:
    /// Before the game's threads use it: a race has up to three.
    void Prepare() {
        ghosts.resize(4);
    }
    /// A player has its part of an update, in which `play` reads its frames on, each over the one before.
    template <typename Play> void Update(const Player& at, u8* player, const Play& play) {
        Update(at, player, play, [](const u8*, const u8*, float) {});
    }
    /// `tell` hears what is shown: the car's block, the one of the frame before (or null) and the share of the first.
    template <typename Play, typename Tell> void Update(const Player& at, u8* player, const Play& play, const Tell& tell) {
        const auto shown = [&](ShownFn function) {
            u8* const frame = Read<u8*>(player + at.frame);
            const s32 car = Read<s32>(player + at.car);
            return frame && car >= 0 ? function(frame, car) : nullptr;
        };
        const auto car_block = [](const u8* car) { return Read<const u8*>(car + kCarShares[0] + 8) - Layout::Body; };
        const auto entry_block = [](const u8* entry) { return Read<const u8*>(entry + kEntryShares + 8); };
        const bool is_ghost = player[at.kind] == 2 && player[at.free] == 0;
        const bool own = !OwnRate();
        const s32 last = Read<s32>(player + at.number);
        const u8* kept = nullptr; // the car whose last frame is kept
        if (is_ghost && !own) {
            const u8* const car = shown(at.shown_car);
            const u8* const entry = shown(at.shown_entry);
            if (car && entry) {
                kept = car_block(car);
                Ghost& known = Of(kept);
                Frame& spare = known.frames[known.before ^ 1];
                std::memcpy(spare.car.data(), kept, Layout::Size);
                std::memcpy(spare.entry.data(), entry_block(entry), Layout::EntrySize);
            }
        }
        play();
        u8* const car = is_ghost ? shown(at.shown_car) : nullptr;
        u8* const entry = is_ghost ? shown(at.shown_entry) : nullptr;
        if (!car || !entry || (own && Read<u8*>(car + kCarShares[0]) == Read<u8*>(car + kCarShares[0] + 8))) {
            return;
        }
        const u8* const block = car_block(car);
        const u8* const race = entry_block(entry);
        const Frame* before = nullptr;
        if (!own) {
            Ghost& known = Of(block);
            const s32 number = Read<s32>(player + at.number);
            if (number != last || known.number != last) {
                // The next one, or it has gone somewhere else: to the start of a lap, for one.
                const u8* const spare = known.frames[known.before ^ 1].car.data();
                known.two = kept == block && known.number == last && number == last + 1 &&
                            Near(spare, block, Layout::Place) && Near(spare, block, Layout::Place + 4) &&
                            Near(spare, block, Layout::Place + 8);
                known.before ^= known.two ? 1 : 0;
                known.number = number;
            }
            before = known.two ? &known.frames[known.before] : nullptr;
        }
        const float share = std::clamp(1 + Read<float>(player + at.rest), 0.0f, 1.0f);
        tell(block, before ? before->car.data() : nullptr, share);
        for (const u32 shares : kCarShares) {
            Share(car + shares, block, before ? before->car.data() : nullptr, share);
        }
        const bool same_lap = before && Near(before->entry.data(), race, Layout::EntryWay);
        Share(entry + kEntryShares, race, same_lap ? before->entry.data() : nullptr, share);
    }

private:
    // In what shows a car, and in what shows its race: a pointer into the block of the frame before and one into that of
    // the last, and how much of each is taken (two floats).
    static constexpr u32 kCarShares[] = {0x20, 0x40, 0x70, 0xa0, 0xd0, 0x100, 0x128, 0x150, 0x178}; // body, wheels,
    static constexpr u32 kEntryShares = 8;                                                          // suspensions

    struct Frame {
        alignas(32) std::array<u8, Layout::Size> car;
        std::array<u8, Layout::EntrySize> entry;
    };
    struct Ghost {
        const u8* car = nullptr; ///< its block in the player
        s32 number = 0;          ///< of its last frame
        u64 used = 0;
        bool two = false;  ///< `frames[before]` is the one before that
        size_t before = 0; ///< the other one is spare
        std::array<Frame, 2> frames;
    };

    /// Players have their part of an update on any of the game's threads, each on one.
    Ghost& Of(const u8* car) {
        static std::mutex lock;
        static u64 turn = 0;
        std::scoped_lock held{lock};
        auto ghost = std::ranges::find(ghosts, car, &Ghost::car);
        if (ghost == ghosts.end()) {
            ghost = std::ranges::min_element(ghosts, {}, &Ghost::used);
            ghost->car = car;
            ghost->number = std::numeric_limits<s32>::min();
            ghost->two = false;
        }
        ghost->used = ++turn;
        return *ghost;
    }
    static bool Near(const u8* before, const u8* after, u32 at) {
        return std::abs(Read<float>(before + at) - Read<float>(after + at)) < 5;
    }
    /// `shown` takes `share` of the last frame, whose block it is in begins at `last`, and the rest of the one before.
    /// Null: all of the last.
    static void Share(u8* shown, const u8* last, const u8* before, float share) {
        const u8* const part = Read<const u8*>(shown + 8);
        const u8* const other = before ? before + (part - last) : part;
        const float shares[2] = {before ? 1 - share : 1, before ? share : 0};
        std::memcpy(shown, &other, sizeof(other));
        std::memcpy(shown + 16, shares, sizeof(shares));
    }

    std::vector<Ghost> ghosts;
};

// Places in the games' code that are changed, each whole instructions. `at` is the eboot's address, 0 where the version
// that runs has no such place, and `member` is in what the code gets from us instead of its own (Shared).

/// Code that has to be there.
struct Code {
    u64 at;
    u8 code[21];
    u32 size;
    u8 then[3] = {}; ///< where what follows is left out: what comes before going on without it
    u32 then_size = 0;
};

/// Numbers that only suit the game's own step, scaled by how long the step is: the first `before` bytes work the number
/// out that is corrected, and the others use it.
struct ScaledPlace {
    u64 at;
    u8 code[16];
    u32 size, before;
    int vector; ///< as x64 numbers them
    size_t member;
};

/// Counters that take a step for 1/60 s: the `count` bytes from `first` on count, or keep what was counted, and that only
/// with a tick. They come before the others, which don't need them to or say when it is enough. What follows goes by the
/// flags of these or needs none; without any they say "not zero" and "greater".
struct TickPlace {
    u64 at;
    u8 code[16];
    u32 size, first, count;
};

/// mov dword ptr [register + field], 1.001f / 60.
struct LengthStore {
    u64 at;
    u8 code[5];
    u32 code_size; ///< without the number
    int reg;       ///< as x64 numbers them
    s32 field;
    size_t member;
};

/// Instructions that read a constant, up to its rel32, and what they get instead.
struct ConstantRead {
    u64 at;
    u8 code[4];
    u32 code_size;
    size_t member;
    u32 size = 4;
};

/// imul rax, qword ptr [rax + clock], 50, then a division by 3: a clock of ticks in milliseconds, the race's or the one
/// after it, the session's. What follows overwrites rdx, except in one place that has the divisor there and overwrites
/// rcx.
struct ClockRead {
    u64 at;
    bool session = false;
    bool rdx_in_use = false;
};

/// The game's code as it is, before anything of it changes.
struct GameCode {
    const u8* game; ///< where the eboot's address 0 is

    bool Has(u64 at, const void* bytes, size_t size) const {
        return ReadableRange(game + at, size) && std::memcmp(game + at, bytes, size) == 0;
    }
    /// All of a Code, ScaledPlace or TickPlace.
    template <typename Place> bool Has(const Place& place) const {
        return place.at == 0 || Has(place.at, place.code, place.size);
    }
    bool Has(const LengthStore& store) const {
        return Has(store.at, store.code, store.code_size) &&
               Has(store.at + store.code_size, &kGameStep, sizeof(kGameStep));
    }
    /// The constant has to be the one it is taken for: `own` has the game's.
    template <typename Shared> bool Has(const ConstantRead& read, const Shared& own) const {
        if (read.at == 0) {
            return true;
        }
        if (!Has(read.at, read.code, read.code_size)) {
            return false;
        }
        const u8* const next = game + read.at + read.code_size + 4;
        const u8* const constant = next + Read<s32>(next - 4);
        return ReadableRange(constant, read.size) &&
               std::memcmp(constant, reinterpret_cast<const u8*>(&own) + read.member, read.size) == 0;
    }
    /// `clock` is where the race's clock is.
    bool Has(const ClockRead& read, u32 clock) const {
        std::array<u8, 8> code{0x48, 0x6b, 0x80, 0, 0, 0, 0, 0x32};
        const u32 field = clock + (read.session ? 8 : 0);
        std::memcpy(&code[3], &field, sizeof(field));
        return Has(read.at, code.data(), code.size());
    }
    bool Calls(u64 at, u64 target) const {
        const u8 opcode = 0xe8;
        return Has(at, &opcode, 1) && ReadableRange(game + at, 5) && at + 5 + Read<s32>(game + at + 1) == target;
    }
    /// lea rcx, [target]
    bool Loads(u64 at, u64 target) const {
        const u8 code[] = {0x48, 0x8d, 0x0d};
        return Has(at, code, sizeof(code)) && ReadableRange(game + at, 7) && at + 7 + Read<s32>(game + at + 3) == target;
    }
    /// Where the instruction at `at` is now. FIX-074 comes first and moves some that read or write memory: a jump leads
    /// to lea rsp, [rsp - 128], the instruction with its rel32 made right for there, and the way back.
    u64 Moved(u64 at) const {
        const u8 jump = 0xe9, below_red_zone[] = {0x48, 0x8d, 0x64, 0x24, 0x80};
        if (!Has(at, &jump, 1) || !ReadableRange(game + at, 5)) {
            return at;
        }
        const u64 there = at + 5 + static_cast<s64>(Read<s32>(game + at + 1));
        return Has(there, below_red_zone, sizeof(below_red_zone)) ? there + sizeof(below_red_zone) : at;
    }
};

/// Code of our own near the game's, and the changes to that which lead there: all of them go in together or not at all.
class CodeChanges {
public:
    /// `page` has kRoom bytes near the game's code, which begins at `game_`, and `data` has what both read. In that, at
    /// `ticking_`: 1 where a tick comes with the race's step, else 2 (compared with 1, "greater").
    CodeChanges(u8* game_, u8* page, u8* data_, size_t ticking_)
        : code(kRoom, page), game{game_}, data{data_}, room{page}, ticking{ticking_} {}

    static constexpr size_t kRoom = 0x2000;
    Xbyak::CodeGenerator code;

    auto Shared(size_t member) {
        return code.rip + static_cast<const void*>(data + member);
    }
    /// The code that comes next stands in for `size` bytes of the game's at `at`, by a call or a jump.
    void Replace(u64 at, size_t size, u8 opcode) {
        code.align(16);
        Change change{game + at, std::vector<u8>(size, 0x90)};
        const s32 distance = static_cast<s32>(code.getCurr() - (change.at + 5));
        change.bytes[0] = opcode;
        std::memcpy(&change.bytes[1], &distance, sizeof(distance));
        changes.push_back(std::move(change));
    }
    /// Back to the game's code after what was replaced last.
    void GoOn() {
        code.jmp(changes.back().at + changes.back().bytes.size(), Xbyak::CodeGenerator::T_NEAR);
    }
    /// The four bytes at `at`, the last of an instruction, lead to `target` from now on.
    void Lead(u64 at, const u8* target) {
        Change change{game + at, std::vector<u8>(4)};
        const s32 distance = static_cast<s32>(target - (change.at + 4));
        std::memcpy(change.bytes.data(), &distance, sizeof(distance));
        changes.push_back(std::move(change));
    }
    /// The call at `at` leads to a function of ours, wherever that is.
    void Call(u64 at, const void* function) {
        Replace(at, 5, kCall);
        JumpTo(function);
    }
    /// lea rcx, [a function of the game], at `at`, loads the address of ours.
    void Load(u64 at, const void* function) {
        code.align(16);
        Lead(at + 3, code.getCurr());
        JumpTo(function);
    }
    /// A function of ours that code here calls.
    void Address(Xbyak::Label& label, const void* function) {
        code.L(label);
        code.dq(reinterpret_cast<u64>(function));
    }
    void HasTick() {
        code.cmp(code.dword[Shared(ticking)], 1);
    }
    /// `result` = function(`argument`), all other registers but the vectors as they were.
    void CallWith(const Xbyak::Label& function, const Xbyak::Reg64& argument, const Xbyak::Reg64& result) {
        const Xbyak::Reg64 kept[] = {code.rax, code.rcx, code.rdx, code.rsi, code.rdi, code.r8, code.r9, code.r10, code.r11};
        size_t pushed = 0;
        for (const Xbyak::Reg64& reg : kept) {
            if (reg != result) {
                code.push(reg);
                ++pushed;
            }
        }
        if (pushed % 2 != 0) {
            code.sub(code.rsp, 8);
        }
        if (argument != code.rdi) {
            code.mov(code.rdi, argument);
        }
        code.call(code.ptr[code.rip + function]);
        if (result != code.rax) {
            code.mov(result, code.rax);
        }
        if (pushed % 2 != 0) {
            code.add(code.rsp, 8);
        }
        for (size_t i = std::size(kept); i-- > 0;) {
            if (kept[i] != result) {
                code.pop(kept[i]);
            }
        }
    }

    void Apply(const ScaledPlace& place) {
        Replace(place.at, place.size, kJump);
        const Xbyak::Xmm number(place.vector);
        code.db(place.code, place.before);
        code.vmulss(number, number, code.dword[Shared(place.member)]);
        code.db(place.code + place.before, place.size - place.before);
        GoOn();
    }
    void Apply(const TickPlace& place) {
        if (place.at == 0) {
            return;
        }
        Replace(place.at, place.size, kJump);
        Xbyak::Label held;
        HasTick();
        code.jne(held);
        code.db(place.code + place.first, place.count);
        code.L(held);
        code.db(place.code, place.first);
        code.db(place.code + place.first + place.count, place.size - place.first - place.count);
        GoOn();
    }
    void Apply(const LengthStore& store) {
        Replace(store.at, store.code_size + 4, kJump);
        const Xbyak::Reg64 object(store.reg);
        const Xbyak::Reg64 length(store.reg == code.rax.getIdx() ? code.rcx : code.rax);
        code.push(length);
        code.mov(length.cvt32(), code.dword[Shared(store.member)]);
        code.mov(code.dword[object + store.field], length.cvt32());
        code.pop(length);
        GoOn();
    }
    void Apply(const ConstantRead& read) {
        if (read.at != 0) {
            Lead(read.at + read.code_size, data + read.member);
        }
    }
    /// The clock to the 1/3000 s (`time`) if it belongs to these ticks (up to two ticks past them), else the ticks
    /// alone, as the game does. They don't belong together after a new start, for example, until the next step.
    void Apply(const ClockRead& read, u32 clock, size_t race_time, size_t session_time) {
        Replace(read.at, 8, kJump);
        const Xbyak::Reg64 time = read.rdx_in_use ? code.rcx : code.rdx;
        Xbyak::Label done;
        code.imul(code.rax, code.qword[code.rax + clock + (read.session ? 8 : 0)], 50);
        code.mov(time, code.qword[Shared(read.session ? session_time : race_time)]);
        code.sub(time, code.rax);
        code.cmp(time, 100);
        code.ja(done);
        code.add(code.rax, time);
        code.L(done);
        GoOn();
    }
    /// A length in xmm0, which the code at `at` stores, is held between two others.
    void Hold(u64 at, const u8* store, size_t size, size_t least, size_t most) {
        Replace(at, size, kJump);
        code.vminss(code.xmm0, code.xmm0, code.dword[Shared(most)]);
        code.vmaxss(code.xmm0, code.xmm0, code.dword[Shared(least)]);
        code.db(store, size);
        GoOn();
    }
    /// A rate that is worked out from one step to the next (`before` as above) is spread over a tick. What comes all at
    /// once would be a great one with a short step. `kept` has that of the step before, and `member` the step's ticks.
    void Spread(const ScaledPlace& place, const Xbyak::Address& kept) {
        Replace(place.at, place.size, kJump);
        const Xbyak::Xmm rate(place.vector);
        Xbyak::Label own;
        code.db(place.code, place.before);
        code.cmp(code.dword[Shared(place.member)], std::bit_cast<u32>(1.0f));
        code.je(own);
        code.vsubss(rate, rate, kept);
        code.vmulss(rate, rate, code.dword[Shared(place.member)]);
        code.vaddss(rate, rate, kept);
        code.L(own);
        code.db(place.code + place.before, place.size - place.before);
        GoOn();
    }
    /// The code at `place` runs, and what comes after it only with a tick: without one `before` does, and it goes on at
    /// `to`.
    template <typename Before> void OnlyWithTick(const Code& place, u64 to, const Before& before) {
        Replace(place.at, place.size, kJump);
        Xbyak::Label tick;
        code.db(place.code, place.size);
        HasTick();
        code.je(tick);
        before();
        code.jmp(game + to, Xbyak::CodeGenerator::T_NEAR);
        code.L(tick);
        GoOn();
    }
    /// The code at `place` runs only with a tick.
    void LeaveOutWithoutTick(const Code& place) {
        Replace(place.at, place.size, kJump);
        Xbyak::Label held;
        HasTick();
        code.jne(held);
        code.db(place.code, place.size);
        code.L(held);
        GoOn();
    }

    size_t Count() const {
        return changes.size();
    }
    /// 0, or the error that kept all of it out.
    DWORD GoIn() {
        code.ready();
        FlushInstructionCache(GetCurrentProcess(), room, code.getSize());
        // All of the code is made writable before any of it changes.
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
        return writable ? 0 : error ? error : ERROR_ACCESS_DENIED;
    }

    static constexpr u8 kCall = 0xe8, kJump = 0xe9;

private:
    void JumpTo(const void* function) {
        code.jmp(code.ptr[code.rip]);
        code.dq(reinterpret_cast<u64>(function));
    }

    struct Change {
        u8* at;
        std::vector<u8> bytes;
    };
    std::vector<Change> changes;
    u8* game;
    u8* data;
    u8* room;
    size_t ticking;
};

} // namespace RaceRateFrames
