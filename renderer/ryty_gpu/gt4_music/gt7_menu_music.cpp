// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-340: Gran Turismo 4's menu music in GT7's menus, and (FEAT-GT7-342) its race music in GT7's
// races, from the player's own copy of GT4; RyGT holds none of it.
//
// GT7 streams each song from a file, /sound_gt/track/<name>.szd2, through one function that opens,
// reads and closes. What it reads of a song of its menus or races is replaced here by a tune of GT4 in the same
// format: ATRAC9 has superframes of a fixed size, so a place in the file is a place in the music. The
// game decodes, mixes and fades it as its own.
//
// GT4's tunes go round, and a song of GT7 can too: its description in memory has a place for a loop. It
// gets GT4's marks when the game is about to play the song. Race songs do not go round, in neither game:
// there the description gets the length of GT4's song. The song's name and artist, for the label the
// game shows, are changed as the game reads its list of music.
//
// The tunes are made once, by two threads in the background, and kept in user\gt4_music (some 500 MB).
// Until a tune is there, GT7's own songs play in its place, and the renderer tells how far it is.

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <windows.h>

#include "common/path_util.h"
#include "common/types.h"
#include "ryty_gpu/gt4_music/at9_stream.h"
#include "ryty_gpu/gt4_music/cd_tracks.h"
#include "ryty_gpu/gt4_music/gt4_loop.h"
#include "ryty_gpu/gt4_music/gt4_race_songs.h"
#include "ryty_gpu/gt4_music/gt4_song.h"
#include "ryty_gpu/gt4_music/gt7_loudness.h"
#include "ryty_gpu/gt4_music/gt7_menu_music.h"
#include "ryty_gpu/gt4_music/sound_file.h"
#include "ryty_gpu/native/entry_hook.h"

namespace Gt4Music {

namespace {

namespace fs = std::filesystem;

// ---- What plays where. Change it here. ----

/// GT4's menu tunes: the file in its music\us folder, which of the file's tunes, the track of the first
/// official soundtrack CD with the same music (0: none), and its name: the CD's, or GT4's menu.
struct Tune {
    const char* file;
    unsigned index;
    int cd;
    const char* title;
};
enum TuneId : u8 { Map1, Map2, Map3, Map4, Map5, HomeTune, GtAutoTune, LicenseTune, MissionTune, HallTune, PowerSpeed, ReplayTheater, ArcadeTune, Race1, Race2, Race3, Race4, Race5, TuneCount, kMostTunes = 200 }; // from TuneCount on: g_race
constexpr Tune kTunes[TuneCount] = {
    {"map", 0, 10, "Hypnosis"},
    {"map", 1, 9, "The Motorious Zone"},
    {"map", 2, 0, "World Map 3"},
    {"map", 3, 11, "An Old Bassman"},
    {"map", 4, 0, "World Map 5"},
    {"home", 0, 14, "Be At Home"},
    {"gtauto", 0, 13, "Don't Kick Yourself"},
    {"license", 0, 0, "License Center"},
    {"mission", 0, 12, "Mission Impossible"},
    {"hall", 0, 0, "Hall"},
    {"powerspeed", 0, 0, "Power & Speed"},
    {"replaytheater", 0, 0, "Replay Theater"},
    {"arcade", 0, 17, "Light Velocity Ver.II"},
    {"race", 0, 15, "From The East To The West"},
    {"race", 1, 0, "Race Events 2"},
    {"race", 2, 16, "Endless Journey Ver.I"},
    {"race", 3, 0, "Race Events 4"},
    {"race", 4, 0, "Race Events 5"},
};
constexpr const char* kArtist = "Gran Turismo 4";
constexpr const char* kGenre = "Lounge"; // one that GT7 has a name for; see GenreOf

/// GT7's menus and the tunes they play. The songs of a menu take turns with its tunes.
enum Menu : u8 { Home, GtAuto, License, Mission, Cafe, Circuits, Scapes, Online, Map, Dealers, Courses, Races, MenuCount };
const std::vector<TuneId> kMenuTunes[MenuCount] = {
    /* Home     */ {HomeTune},
    /* GtAuto   */ {GtAutoTune},
    /* License  */ {LicenseTune},
    /* Mission  */ {MissionTune},
    /* Cafe     */ {HallTune},
    /* Circuits */ {PowerSpeed},
    /* Scapes   */ {ReplayTheater},
    /* Online   */ {ArcadeTune},
    /* Map      */ {Map1, Map2, Map3, Map4, Map5},
    /* Dealers  */ {Map1, Map2, Map3, Map4, Map5},
    /* Courses  */ {Race1, Race2, Race3, Race4, Race5},
    /* Races    */ {}, // see ShareRaceSongs
};

// -------------------------------------------

struct Song {
    Menu menu;
    const char* name;
    u64 bytes;
    double seconds;
};
constexpr Song kSongs[] = {
#define SONG(menu, name, bytes, seconds) {menu, name, bytes, seconds},
#include "ryty_gpu/gt4_music/gt7_menu_songs.inc"
#include "ryty_gpu/gt4_music/gt7_race_songs.inc"
#undef SONG
};

std::size_t FormatOf(const Song& song) {
    const double size = static_cast<double>(song.bytes) / (song.seconds * 48000 / kSuperframeSamples);
    return size < 480 ? 0 : size < 640 ? 1 : 2;
}

constexpr std::size_t kFadeSuperframes = 234; // 5 seconds
constexpr int kMade = 3;                      // counts up when the tunes are made differently

fs::path g_notes;                    // GT4's music folder
std::map<int, fs::path> g_cd;        // the CD's tracks
fs::path g_store;                    // where the made tunes are kept
std::vector<RaceSong> g_race;        // GT4's race songs: the tunes from TuneCount on
std::map<const Song*, TuneId> g_race_tunes; // which of them GT7's race songs become
std::atomic<bool> g_ready[kMostTunes][kFormats.size()];
std::string g_file[kMostTunes][kFormats.size()]; // names in g_store; empty: not needed
double g_loop_end[TuneCount];                    // in seconds; 0: the tune has no loop
bool g_from_cd[TuneCount];
u32 g_tunes = 0;            // how many of GT4's tunes the player has
std::atomic<u32> g_done{0}; // and how many of them are made

/// Behind the audio of a made tune: where it goes round (samples; both 0: it does not).
struct Loop {
    char mark[4]{'L', 'O', 'O', 'P'};
    u32 start = 0, end = 0;
};

struct Playing {
    std::ifstream file;
    Framing framing;
    u64 tune_superframes = 0, end = 0; // end: superframes until the song is over
    std::vector<u8> faded; // empty: the song goes round
    std::mutex mutex;

    bool Read(u64 first, std::span<u8> out) {
        const std::size_t size = kSuperframeBytes[framing.format];
        while (!out.empty()) {
            const u64 place = first % tune_superframes;
            const std::size_t count = std::min<u64>(out.size() / size, tune_superframes - place);
            file.clear();
            file.seekg(static_cast<std::streamoff>(place * size));
            if (!file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(count * size))) return false;
            out = out.subspan(count * size);
            first += count;
        }
        return true;
    }
};

std::mutex g_mutex;
std::map<std::string, std::shared_ptr<Playing>, std::less<>> g_playing; // null: GT7's own is heard
std::set<const Song*> g_looped;                                         // the songs that have GT4's marks

fs::path Folder(const wchar_t* name) {
    const wchar_t* value = _wgetenv(name);
    if (!value || !*value) return {};
    std::error_code error;
    fs::path path{value};
    return fs::is_directory(path, error) ? path : fs::path{};
}

// GT4's music folder: the given one, or one at most four levels below it.
fs::path FindNotes(const fs::path& root) {
    std::error_code error;
    if (root.empty() || fs::exists(root / "map.sqt", error)) return root;
    for (const char* below : {"us", "music/us", "extracted/music/us"}) {
        if (fs::exists(root / below / "map.sqt", error)) return root / below;
    }
    for (fs::recursive_directory_iterator it{root, fs::directory_options::skip_permission_denied, error}, end; !error && it != end; it.increment(error)) {
        if (it.depth() >= 4) it.disable_recursion_pending();
        if (it->path().filename() == "map.sqt") return it->path().parent_path();
    }
    return {};
}

// GT4's folder with the race songs, which is beside its music folder: extracted\bgm\us.
fs::path FindRaceFolder(const fs::path& root) {
    std::error_code error;
    const auto has_songs = [&](const fs::path& folder) {
        for (fs::directory_iterator it{folder, error}, end; !error && it != end; it.increment(error)) {
            if (IsRaceSong(it->path())) return true;
        }
        return false;
    };
    if (!g_notes.empty()) {
        const fs::path beside = fs::weakly_canonical(g_notes, error);
        if (const fs::path folder = beside.parent_path().parent_path() / "bgm" / beside.filename(); has_songs(folder)) return folder;
    }
    if (root.empty()) return {};
    if (has_songs(root)) return root;
    for (fs::recursive_directory_iterator it{root, fs::directory_options::skip_permission_denied, error}, end; !error && it != end; it.increment(error)) {
        if (it.depth() >= 4) it.disable_recursion_pending();
        std::error_code ignored;
        if (it->is_directory(ignored) && has_songs(it->path())) return it->path();
    }
    return {};
}

std::vector<CdTrack> CdTracks() {
    std::vector<CdTrack> tracks;
    for (const Tune& tune : kTunes) {
        if (tune.cd) tracks.push_back({tune.cd, tune.title, CdSeconds(tune.cd)});
    }
    return tracks;
}

std::vector<u8> ReadFile(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, {}};
}

// What a tune is made from: the file on the CD, the notes and their sounds, or, where the CD's track is over
// too early, all three; empty when the player has neither.
struct Sources {
    fs::path cd, notes, sounds;

    std::vector<fs::path> Files() const {
        std::vector<fs::path> files;
        for (const fs::path* path : {&cd, &notes, &sounds}) {
            if (!path->empty()) files.push_back(*path);
        }
        return files;
    }
};

std::string NameOf(int id) {
    return id < TuneCount ? std::string{kTunes[id].file} + std::to_string(kTunes[id].index + 1) : g_race[id - TuneCount].file.stem().string();
}

Sources SourcesOf(TuneId id) {
    const Tune& tune = kTunes[id];
    Sources sources;
    if (tune.cd) {
        if (const auto it = g_cd.find(tune.cd); it != g_cd.end()) sources.cd = it->second;
    }
    if (!sources.cd.empty() && !NeedsNotes(tune.cd)) return sources;
    std::error_code error;
    const fs::path notes = g_notes / (std::string{tune.file} + ".sqt"), sounds = g_notes / (std::string{tune.file} + ".ins");
    if (!g_notes.empty() && fs::exists(notes, error) && fs::exists(sounds, error)) sources.notes = notes, sources.sounds = sounds;
    return sources;
}

double LoopEndOf(TuneId id, const Sources& sources) {
    if (!sources.cd.empty()) return NeedsNotes(kTunes[id].cd) && sources.notes.empty() ? 0 : CdLoopEnd(kTunes[id].cd);
    return SongLoopEnd(ReadFile(sources.notes), kTunes[id].index);
}

std::string StoreName(TuneId id, std::size_t format, const std::vector<fs::path>& sources) {
    u64 hash = 1469598103934665603ull;
    const auto add = [&](u64 value) { hash = (hash ^ value) * 1099511628211ull; };
    add(kMade);
    for (const fs::path& path : sources) {
        std::error_code error;
        add(fs::file_size(path, error));
        add(static_cast<u64>(fs::last_write_time(path, error).time_since_epoch().count()));
        for (const wchar_t c : path.filename().wstring()) add(c);
    }
    char name[64];
    std::snprintf(name, sizeof(name), "%.24s-%zu-%016llx.at9", NameOf(id).c_str(), format, static_cast<unsigned long long>(hash));
    return name;
}

// Has the renderer show how many tunes are made, in the corner where it tells of the shaders it compiles.
void ShowProgress() {
    using Notice = void (*)(u32, u32);
    const HMODULE renderer = GetModuleHandleA("libSceVideoOut.prx");
    if (const auto notice = renderer ? reinterpret_cast<Notice>(GetProcAddress(renderer, "RygtMusicNotice")) : nullptr) {
        notice(g_done, g_tunes);
    }
}

FinishedTune MakeTune(TuneId id) {
    Music notes, music;
    if (id >= TuneCount) {
        music.stereo = ReadAds(g_race[id - TuneCount].file);
    } else {
        const Sources sources = SourcesOf(id);
        const Tune& tune = kTunes[id];
        if (!sources.notes.empty()) notes = RenderSong(ReadFile(sources.notes), ReadFile(sources.sounds), tune.index);
        if (!sources.cd.empty()) music = LoopCdTrack(tune.cd, ReadSoundFile(sources.cd), notes.stereo.empty() ? nullptr : &notes);
        else music = std::move(notes);
    }
    return music.stereo.empty() ? FinishedTune{} : FinishTune(std::move(music));
}

void Make(TuneId id) {
    std::error_code error;
    FinishedTune made;
    for (std::size_t format = 0; format < kFormats.size(); ++format) {
        if (g_file[id][format].empty() || g_ready[id][format]) continue;
        const fs::path path = g_store / g_file[id][format];
        ShowProgress(); // each time: the renderer is loaded after this library
        if (made.pcm.empty()) {
            made = MakeTune(id);
            if (made.pcm.empty()) {
                std::fprintf(stderr, "[gt4 music] %s: cannot be read\n", NameOf(id).c_str());
                return;
            }
        }
        const std::vector<u8> audio = EncodeSong(made.pcm, format);
        Loop loop;
        loop.start = static_cast<u32>(made.loop_start), loop.end = static_cast<u32>(made.loop_end);
        fs::path unfinished = path;
        unfinished += ".part";
        std::ofstream file{unfinished, std::ios::binary | std::ios::trunc};
        file.write(reinterpret_cast<const char*>(audio.data()), static_cast<std::streamsize>(audio.size()));
        file.write(reinterpret_cast<const char*>(&loop), sizeof(loop));
        file.close();
        if (file) fs::rename(unfinished, path, error);
        if (!file || error) {
            fs::remove(unfinished, error);
            std::fprintf(stderr, "[gt4 music] cannot write to user\\gt4_music\n");
            return;
        }
        g_ready[id][format] = true;
    }
}

bool Wanted(int id) {
    return std::any_of(std::begin(g_file[id]), std::end(g_file[id]), [](const std::string& file) { return !file.empty(); });
}

void MakeAll() {
    static std::atomic<int> next{0};
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    for (int id; (id = next++) < TuneCount + static_cast<int>(g_race.size());) {
        if (!Wanted(id)) continue;
        try {
            Make(static_cast<TuneId>(id));
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[gt4 music] %s: %s\n", NameOf(id).c_str(), e.what());
        }
        ++g_done;
        ShowProgress();
    }
}

const Song* FindSong(std::string_view path) {
    static const std::map<std::string_view, const Song*> songs = [] {
        std::map<std::string_view, const Song*> all;
        for (const Song& song : kSongs) all.emplace(song.name, &song);
        return all;
    }();
    constexpr std::string_view kEnd = ".szd2";
    if (!path.ends_with(kEnd)) return nullptr;
    path.remove_suffix(kEnd.size());
    if (const auto slash = path.rfind('/'); slash != path.npos) path.remove_prefix(slash + 1);
    const auto it = songs.find(path);
    return it == songs.end() ? nullptr : it->second;
}

// Which of its menu's tunes a song becomes: those the player has, in turns.
std::optional<TuneId> TuneOf(const Song& song) {
    if (song.menu == Races) {
        const auto it = g_race_tunes.find(&song);
        return it == g_race_tunes.end() ? std::nullopt : std::optional{it->second};
    }
    std::vector<TuneId> there;
    for (const TuneId id : kMenuTunes[song.menu]) {
        if (!g_file[id][0].empty()) there.push_back(id);
    }
    if (there.empty()) return std::nullopt;
    std::size_t place = 0;
    for (const Song* s = &song; s != kSongs && s[-1].menu == song.menu; --s) ++place;
    // One that is too short for its tune's loop takes the next tune.
    for (std::size_t i = 0; i < there.size(); ++i) {
        const TuneId id = there[(place + i) % there.size()];
        if (g_loop_end[id] + 1 < song.seconds) return id;
    }
    return there[place % there.size()];
}

// Gives each of GT7's race songs one of GT4's. The few that both games have stay themselves. For the others
// the longest of the one goes with the longest of the other, so that nearly all fit; one that does not is
// faded out. GT7 has more songs, so some of GT4's get two.
void ShareRaceSongs() {
    const auto plain = [](std::string_view text) {
        std::string letters;
        for (const char c : text) {
            if (std::isalnum(static_cast<unsigned char>(c))) letters += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return letters;
    };
    std::vector<const Song*> songs;
    std::vector<int> tunes;
    for (int i = 0; i < static_cast<int>(g_race.size()); ++i) tunes.push_back(i);
    for (const Song& song : kSongs) {
        if (song.menu != Races) continue;
        std::string_view name = song.name;
        for (const std::string_view start : {"GT4_Race_", "Ando_"}) {
            if (name.starts_with(start)) name.remove_prefix(start.size());
        }
        const auto same = name.size() == std::strlen(song.name) ? tunes.end() : std::find_if(tunes.begin(), tunes.end(), [&](int i) { return plain(g_race[i].title) == plain(name); });
        if (same == tunes.end()) {
            songs.push_back(&song);
        } else {
            g_race_tunes[&song] = static_cast<TuneId>(TuneCount + *same);
            tunes.erase(same);
        }
    }
    if (tunes.empty()) return;
    if (tunes.size() > songs.size()) tunes.resize(songs.size());
    std::stable_sort(songs.begin(), songs.end(), [](const Song* a, const Song* b) { return a->seconds > b->seconds; });
    std::stable_sort(tunes.begin(), tunes.end(), [](int a, int b) { return g_race[a].seconds > g_race[b].seconds; });
    std::vector<int> times(g_race.size());
    for (std::size_t i = 0; i < songs.size(); ++i) {
        int tune = i < tunes.size() ? tunes[i] : -1;
        if (tune < 0) {
            // The shorter ones that are left get the longest that fits and was not given twice yet.
            for (const int t : tunes) {
                if (g_race[t].seconds <= songs[i]->seconds + 1 && (tune < 0 || times[t] < times[tune])) tune = t;
            }
            if (tune < 0) tune = tunes.back();
        }
        ++times[tune];
        g_race_tunes[songs[i]] = static_cast<TuneId>(TuneCount + tune);
    }
}

std::shared_ptr<Playing> Start(const Song& song, const Framing& framing) {
    const auto id = TuneOf(song);
    if (!id || !g_ready[*id][framing.format]) return nullptr;
    auto playing = std::make_shared<Playing>();
    const fs::path path = g_store / g_file[*id][framing.format];
    const std::size_t size = kSuperframeBytes[framing.format];
    std::error_code error;
    playing->framing = framing;
    playing->tune_superframes = fs::file_size(path, error) / size;
    playing->file.open(path, std::ios::binary);
    if (error || !playing->tune_superframes || !playing->file) return nullptr;
    playing->end = song.bytes / size;
    const bool looped = g_looped.contains(&song);
    if (!looped) playing->faded = FadedEnd(framing.format, playing->end, kFadeSuperframes, [&](u64 first, std::span<u8> out) { return playing->Read(first, out); });
    std::fprintf(stderr, "[gt4 music] %s: %s (format %zu, audio at %#llx%s)\n", song.name, NameOf(*id).c_str(), framing.format,
                 static_cast<unsigned long long>(framing.start), looped ? ", goes round" : "");
    return playing;
}

// Puts the tune over what was read.
void Replace(Playing& playing, std::span<u8> data, u64 offset) {
    const std::lock_guard lock{playing.mutex};
    const u64 size = kSuperframeBytes[playing.framing.format];
    if (offset < playing.framing.start) {
        const u64 before = playing.framing.start - offset;
        if (before >= data.size()) return;
        data = data.subspan(before);
        offset += before;
    }
    const u64 from = offset - playing.framing.start, first = from / size;
    const u64 count = (from + data.size() + size - 1) / size - first;
    std::vector<u8> frames(count * size);
    if (!playing.Read(first, frames)) return;
    if (!playing.faded.empty()) {
        const u64 fade = playing.end - kFadeSuperframes;
        for (u64 i = std::max(first, fade); i < std::min(first + count, playing.end); ++i) {
            std::memcpy(&frames[(i - first) * size], &playing.faded[(i - fade) * size], size);
        }
    }
    std::memcpy(data.data(), &frames[from % size], data.size());
}

void AfterRead(std::string_view path, std::span<u8> data, u64 offset) {
    const Song* song = FindSong(path);
    if (!song || data.empty()) return;
    std::shared_ptr<Playing> playing;
    {
        const std::lock_guard lock{g_mutex};
        const auto it = g_playing.find(song->name);
        // A song is GT7's or GT4's from its beginning on.
        if (offset != 0 && it != g_playing.end()) {
            playing = it->second;
        } else {
            auto framing = FindFraming(data, offset);
            // One that begins quietly does not show it. All of GT7's files are audio from the first byte on.
            if (const Framing usual{FormatOf(*song), 0}; !framing && data.size() >= 0x4000 && std::memcmp(data.data(), "SNDZ", 4) && Fits(usual, data, offset)) framing = usual;
            if (!framing) {
                // The header alone, or no song after all.
                static std::atomic<int> told{0};
                if (data.size() >= 0x4000 && told++ < 10) std::fprintf(stderr, "[gt4 music] %s: %zu bytes at %#llx not understood\n", song->name, data.size(), static_cast<unsigned long long>(offset));
                if (it != g_playing.end() && data.size() >= 0x4000) g_playing.erase(it);
                return;
            }
            playing = Start(*song, *framing);
            g_playing.insert_or_assign(song->name, playing);
        }
    }
    if (!playing) return;
    if (!Fits(playing->framing, data, offset)) {
        std::fprintf(stderr, "[gt4 music] %s: the audio at %#llx is not where it should be\n", song->name, static_cast<unsigned long long>(offset));
        const std::lock_guard lock{g_mutex};
        g_playing.insert_or_assign(song->name, nullptr);
        return;
    }
    Replace(*playing, data, offset);
}

// The game's reader of sound files: what it is to do, and with which file.
struct FileEvent {
    u32 unused;
    u32 type;
    struct {
        const char* name;
        u64 unused[2];
        void* stream;
    }* file;
    u64 offset;
    u32 size;
    u8* buffer;
};
static_assert(offsetof(FileEvent, offset) == 0x10 && offsetof(FileEvent, buffer) == 0x20);
constexpr u32 kRead = 0x29000200;

using Handler = s64(PS4_SYSV_ABI*)(void*, FileEvent*, void*, void*);
Handler g_original;

// ---- Test build: how loud GT7's own songs are ----

// While the game reads its music, this reads all of its songs too, on the game's own thread and a little
// at a time; other threads measure them. The result is user\gt4_music\gt7-loudness.txt.
struct Heard {
    const Song* song;
    std::vector<u8> bytes;
};
bool g_measure = false;
std::mutex g_measure_mutex, g_heard_mutex;
std::condition_variable g_heard_ready;
std::deque<Heard> g_heard;
u32 g_measured = 0;

void MeasureSongs() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    while (true) {
        Heard heard;
        {
            std::unique_lock lock{g_heard_mutex};
            g_heard_ready.wait(lock, [] { return !g_heard.empty(); });
            heard = std::move(g_heard.front());
            g_heard.pop_front();
        }
        char line[256];
        const auto start = std::span{heard.bytes}.first(std::min<std::size_t>(heard.bytes.size(), 0x40000));
        auto framing = start.empty() ? std::nullopt : FindFraming(start, 0);
        if (const Framing usual{FormatOf(*heard.song), 0}; !framing && !start.empty() && Fits(usual, start, 0)) framing = usual;
        if (framing) {
            const Loudness l = MeasureSong(std::span{heard.bytes}.subspan(framing->start), framing->format);
            std::snprintf(line, sizeof(line), "%d %s %zu %.2f %.2f %.2f %.1f %d", static_cast<int>(heard.song->menu), heard.song->name, framing->format, l.lufs, l.loud_half, l.peak, l.seconds, l.errors);
        } else {
            std::snprintf(line, sizeof(line), "%d %s not measured (%zu bytes)", static_cast<int>(heard.song->menu), heard.song->name, heard.bytes.size());
        }
        const std::lock_guard lock{g_heard_mutex};
        std::ofstream file{g_store / "gt7-loudness.txt", std::ios::app};
        file << line << '\n';
        if (++g_measured == std::size(kSongs)) file << "done\n";
        const HMODULE renderer = GetModuleHandleA("libSceVideoOut.prx");
        if (const auto notice = renderer ? reinterpret_cast<void (*)(u32, u32)>(GetProcAddress(renderer, "RygtMusicNotice")) : nullptr) notice(g_measured, static_cast<u32>(std::size(kSongs)));
    }
}

void ReadSongsToMeasure(void* context, const char* played, void* c, void* d) {
    static std::size_t next = 0;
    static Heard heard;
    static std::string name;
    static decltype(FileEvent::file) opened = nullptr;
    static std::remove_pointer_t<decltype(FileEvent::file)> file;
    constexpr u32 kOpen = 0x29000000, kClose = 0x29000100, kPiece = 0x40000;
    static u8* const buffer = static_cast<u8*>(VirtualAlloc(nullptr, kPiece, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    const std::unique_lock lock{g_measure_mutex, std::try_to_lock};
    if (!lock || !buffer) return;
    const std::string_view path{played};
    const auto send = [&](u32 type, u64 offset, u32 size) {
        FileEvent event{0, type, &file, offset, size, size ? buffer : nullptr};
        return static_cast<s32>(g_original(context, &event, c, d));
    };
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (next < std::size(kSongs) && std::chrono::steady_clock::now() < until) {
        const Song& song = kSongs[next];
        if (!opened) {
            {
                const std::lock_guard queue{g_heard_mutex};
                if (g_heard.size() >= 16) return;
            }
            heard = {&song, {}};
            name = std::string{path.substr(0, path.rfind('/') + 1)} + song.name + ".szd2";
            file = {name.c_str(), {}, nullptr};
            if (send(kOpen, 0, 0) == 0) opened = &file;
        }
        bool over = !opened;
        if (opened) {
            const u32 size = static_cast<u32>(std::min<u64>(kPiece, song.bytes - heard.bytes.size()));
            if (send(kRead, heard.bytes.size(), size) == 0) heard.bytes.insert(heard.bytes.end(), buffer, buffer + size);
            else over = true;
            over = over || heard.bytes.size() >= song.bytes;
        }
        if (!over) continue;
        if (opened) send(kClose, 0, 0);
        opened = nullptr;
        ++next;
        {
            const std::lock_guard queue{g_heard_mutex};
            g_heard.push_back(std::move(heard));
        }
        g_heard_ready.notify_one();
    }
}

s64 PS4_SYSV_ABI Handle(void* context, FileEvent* event, void* c, void* d) {
    const s64 result = g_original(context, event, c, d);
    if (g_measure && static_cast<s32>(result) == 0 && event->type == kRead && event->file && event->file->name && FindSong(event->file->name)) {
        try {
            ReadSongsToMeasure(context, event->file->name, c, d);
        } catch (const std::exception&) {
        }
    }
    if (static_cast<s32>(result) == 0 && event->type == kRead && event->file && event->file->name) {
        try {
            AfterRead(event->file->name, {event->buffer, event->size}, event->offset);
        } catch (const std::exception&) {
        }
    }
    return result;
}

// ---- The loop ----

// Writes the marks of the song's tune into its description, or takes them out while there is no tune. A
// race song gets the length of its tune, so that the next one follows when it is over.
void SetLoop(u8* description) {
    constexpr u32 kSndz = 0x5a444e53, kWave = 0x44564157, kRequest = 0x44514552, kGoesRound = 0x20000;
    const auto word = [&](std::size_t at) -> u32& { return *reinterpret_cast<u32*>(description + at); };
    if (word(0) != kSndz || word(4) < 0x100 || word(4) > 0x4000) return;
    const char* name = reinterpret_cast<const char*>(description + 0x20);
    const std::string_view text{name, strnlen(name, 0x50)};
    const auto song = std::find_if(std::begin(kSongs), std::end(kSongs), [&](const Song& s) { return text == s.name; });
    if (song == std::end(kSongs)) return;
    std::size_t wave = 0, request = 0;
    for (std::size_t at = 0x80; at + 0x40 <= word(4); at += 4) {
        if (word(at) == kWave && !wave) wave = at;
        if (word(at) == kRequest && !request) request = at;
    }
    // One wave of 48 kHz: rate, samples, format, loop from, loop to, bytes.
    if (!wave || !request || word(wave + 8) != 1 || word(request + 8) != 1 || word(wave + 0x20) != 48000) return;
    const u32 samples = word(wave + 0x24);
    std::size_t format = 0;
    while (format < kFormats.size() && word(wave + 0x28) != (u32{kFormats[format][0]} << 24 | kFormats[format][1] << 16 | kFormats[format][2] << 8 | kFormats[format][3])) ++format;
    if (format == kFormats.size()) return;

    const std::lock_guard lock{g_mutex};
    if (song->menu == Races) {
        // It is made shorter once; the marks of a loop stay as they are.
        const auto id = TuneOf(*song);
        if (!id || !g_ready[*id][format] || word(wave + 0x34) != song->bytes) return;
        std::error_code error;
        const u64 superframes = fs::file_size(g_store / g_file[*id][format], error) / kSuperframeBytes[format];
        if (error || !superframes || superframes * kSuperframeSamples >= samples) return;
        word(wave + 0x24) = static_cast<u32>(superframes * kSuperframeSamples);
        word(wave + 0x34) = static_cast<u32>(superframes * kSuperframeBytes[format]);
        return;
    }
    if (word(wave + 0x34) != song->bytes) return;
    Loop loop;
    if (const auto id = TuneOf(*song); id && g_ready[*id][format]) {
        std::ifstream file{g_store / g_file[*id][format], std::ios::binary};
        file.seekg(-static_cast<std::streamoff>(sizeof(loop)), std::ios::end);
        Loop read;
        if (file.read(reinterpret_cast<char*>(&read), sizeof(read)) && !std::memcmp(read.mark, loop.mark, sizeof(loop.mark)) && read.start < read.end && read.end + 4 * kSuperframeSamples < samples) loop = read;
    }
    if (loop.end) {
        word(wave + 0x2c) = loop.start, word(wave + 0x30) = loop.end - 1, word(request + 0xc) |= kGoesRound;
        g_looped.insert(&*song);
    } else if (g_looped.erase(&*song)) {
        word(wave + 0x2c) = word(wave + 0x30) = 0, word(request + 0xc) &= ~kGoesRound;
    }
}

struct SoundToLoad {
    u64 unused[2];
    u8* description;
};
using Load = s64(PS4_SYSV_ABI*)(SoundToLoad*, void*, void*, void*);
Load g_load;

s64 PS4_SYSV_ABI HandleLoad(SoundToLoad* sound, void* b, void* c, void* d) {
    if (sound && sound->description) {
        try {
            SetLoop(sound->description);
        } catch (const std::exception&) {
        }
    }
    return g_load(sound, b, c, d);
}

// ---- The label ----

// The game's strings are 40 bytes; it has a function to give one its text.
struct MusicEntry {
    u64 number;
    u64 id[5], title[5], artist[5];
};
static_assert(offsetof(MusicEntry, title) == 0x30 && offsetof(MusicEntry, artist) == 0x58);
using SetText = void*(PS4_SYSV_ABI*)(void* string, const char* text, u64 length);
using ReadEntry = s64(PS4_SYSV_ABI*)(MusicEntry*, const char** at, u32 version, void*);
SetText g_set_text;
ReadEntry g_read_entry;

s64 PS4_SYSV_ABI HandleReadEntry(MusicEntry* entry, const char** at, u32 version, void* d) {
    const char* id = *at + (version >= 6 ? 2 : 0);
    const s64 result = g_read_entry(entry, at, version, d);
    try {
        const auto song = std::find_if(std::begin(kSongs), std::end(kSongs), [&](const Song& s) { return !std::strcmp(id, s.name); });
        if (song == std::end(kSongs)) return result;
        if (const auto tune = TuneOf(*song)) {
            const RaceSong* race = *tune >= TuneCount ? &g_race[*tune - TuneCount] : nullptr;
            const std::string title = (race ? race->title : std::string{kTunes[*tune].title}) + (!race && g_from_cd[*tune] ? " (CD)" : " (PS2)");
            const std::string artist = race && !race->artist.empty() ? race->artist : kArtist;
            g_set_text(entry->title, title.c_str(), title.size());
            g_set_text(entry->artist, artist.c_str(), artist.size());
        }
    } catch (const std::exception&) {
    }
    return result;
}

// ---- The list of music in the Showcase ----

// GT7 has many more songs than GT4, so the same tune stands for several of them. The Showcase lists all
// of GT7's songs of the menus or of the races; there each tune is wanted once, with its own length.
struct ListedSong {
    u32 number;
    const char *id, *file, *title, *artist, *genre;
    u32 milliseconds;
    bool shareable, hidden;
};
static_assert(sizeof(ListedSong) == 0x38 && offsetof(ListedSong, genre) == 0x28 && offsetof(ListedSong, milliseconds) == 0x30);
struct SongList {
    u64 unused;
    ListedSong *begin, *end, *room;
};
using ListSongs = SongList*(PS4_SYSV_ABI*)(SongList*, void* library, u32 scene, void*);
ListSongs g_list_songs;

// The genre of a race song as GT7 calls it.
const char* GenreOf(std::string_view genre) {
    constexpr std::pair<std::string_view, const char*> kGenres[] = {
        {"Rock", "Rock"}, {"Fusion", "Rock"}, {"Techno", "Electronic"}, {"Breakbeat", "Electronic"}, {"Funk", "Funk"}, {"Hip Hop", "HipHop"}, {"Classical", "Classic"}};
    for (const auto& [start, name] : kGenres) {
        if (genre.starts_with(start)) return name;
    }
    return nullptr;
}

// How long a tune is heard until it is over, or comes round for the first time.
double SecondsOf(TuneId tune, const Song& song) {
    if (tune >= TuneCount) return std::min(g_race[tune - TuneCount].seconds, song.seconds);
    if (g_loop_end[tune] > 0) return g_loop_end[tune];
    return g_from_cd[tune] ? CdSeconds(kTunes[tune].cd) : song.seconds;
}

SongList* PS4_SYSV_ABI HandleListSongs(SongList* list, void* library, u32 scene, void* d) {
    SongList* const result = g_list_songs(list, library, scene, d);
    try {
        // Of the songs that are the same tune the longest stays, which has room for all of it.
        std::map<TuneId, std::pair<const Song*, ListedSong>> tunes;
        const auto tune_of = [](const ListedSong& listed) -> std::pair<const Song*, std::optional<TuneId>> {
            const auto song = std::find_if(std::begin(kSongs), std::end(kSongs), [&](const Song& s) { return !std::strcmp(listed.id, s.name); });
            if (song == std::end(kSongs)) return {};
            return {&*song, TuneOf(*song)};
        };
        for (const ListedSong* at = list->begin; at != list->end; ++at) {
            const auto [song, tune] = tune_of(*at);
            if (!tune) continue;
            const auto [it, first] = tunes.try_emplace(*tune, song, *at);
            if (!first && song->seconds > it->second.first->seconds) it->second = {song, *at};
        }
        list->end = std::remove_if(list->begin, list->end, [&](ListedSong& listed) {
            const auto [song, tune] = tune_of(listed);
            if (!tune) return false;
            if (song != tunes.at(*tune).first) return true;
            listed.milliseconds = static_cast<u32>(SecondsOf(*tune, *song) * 1000);
            const char* genre = *tune < TuneCount ? kGenre : GenreOf(g_race[*tune - TuneCount].genre);
            if (genre) listed.genre = genre;
            return false;
        });
    } catch (const std::exception&) {
    }
    return result;
}

} // namespace

void Install() {
    const fs::path gt4 = Folder(L"SHADGT_GT7_GT4_MUSIC_DIR"), cd = Folder(L"SHADGT_GT7_GT4_CD_DIR");
    if (gt4.empty() && cd.empty()) return;

    // The game's functions in 1.73 and 1.71; all begin with push rbp; mov rbp, rsp; push r15 (6 bytes).
    struct Place {
        std::array<u64, 2> rva;
        std::array<u8, 20> code;
    };
    static constexpr Place kReader{{0x256da10, 0x280fbd0}, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28, 0x4c, 0x8b, 0x2d}};
    static constexpr Place kLoad{{0x284ba80, 0x2af0870}, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x08, 0x01, 0x00, 0x00}};
    static constexpr Place kReadEntry{{0x2574e80, 0x28170d0}, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28, 0x4c, 0x8b, 0x2e}};
    static constexpr Place kListSongs{{0x2576e80, 0x28190b0}, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x78, 0x4c, 0x8b, 0x35}};
    u8* const base = reinterpret_cast<u8*>(GetModuleHandleW(nullptr));
    const auto find = [&](const Place& place) -> u64 {
        for (const u64 rva : place.rva) {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(base + rva, &info, sizeof(info)) && info.State == MEM_COMMIT && !std::memcmp(base + rva, place.code.data(), place.code.size())) return rva;
        }
        return 0;
    };
    const u64 reader = find(kReader), load = find(kLoad), read_entry = find(kReadEntry), list_songs = find(kListSongs);
    if (!reader) return; // another game

    try {
        std::error_code error;
        g_notes = FindNotes(gt4);
        g_cd = FindCdTracks(cd, CdTracks());
        g_store = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "gt4_music";
        fs::create_directories(g_store, error);
        const fs::path race_folder = FindRaceFolder(gt4);
        if (!race_folder.empty()) g_race = FindRaceSongs(race_folder);
        if (g_race.size() > kMostTunes - TuneCount) g_race.resize(kMostTunes - TuneCount);
        ShareRaceSongs();
        std::vector<std::string> wanted;
        int tunes = 0, ready = 0;
        for (int id = 0; id < TuneCount; ++id) {
            const Sources sources = SourcesOf(static_cast<TuneId>(id));
            const std::vector<fs::path> files = sources.Files();
            if (files.empty()) continue;
            ++tunes;
            g_from_cd[id] = !sources.cd.empty();
            g_loop_end[id] = LoopEndOf(static_cast<TuneId>(id), sources);
            bool all = true;
            for (std::size_t format = 0; format < kFormats.size(); ++format) {
                g_file[id][format] = StoreName(static_cast<TuneId>(id), format, files);
                wanted.push_back(g_file[id][format]);
                const bool there = fs::exists(g_store / g_file[id][format], error);
                g_ready[id][format] = there;
                all = all && there;
            }
            ready += all;
        }
        const int menu_tunes = tunes;
        // A race song is needed only in the formats of the songs it stands for.
        for (const auto& [song, id] : g_race_tunes) {
            const std::size_t format = FormatOf(*song);
            if (g_file[id][format].empty()) g_file[id][format] = StoreName(id, format, {g_race[id - TuneCount].file});
        }
        for (int id = TuneCount; id < TuneCount + static_cast<int>(g_race.size()); ++id) {
            if (!Wanted(id)) continue;
            ++tunes;
            bool all = true;
            for (std::size_t format = 0; format < kFormats.size(); ++format) {
                if (g_file[id][format].empty()) continue;
                wanted.push_back(g_file[id][format]);
                all = (g_ready[id][format] = fs::exists(g_store / g_file[id][format], error)) && all;
            }
            ready += all;
        }
        std::fprintf(stderr, "[gt4 music] %d of GT4's %d menu tunes and %d race songs found, %d made already; %zu CD tracks\n", menu_tunes, static_cast<int>(TuneCount), tunes - menu_tunes, ready, g_cd.size());
        if (!tunes) return;
        // Tunes made from other files.
        for (fs::directory_iterator it{g_store, error}, end; !error && it != end; it.increment(error)) {
            const auto type = it->path().extension();
            if ((type == ".at9" || type == ".part") && std::find(wanted.begin(), wanted.end(), it->path().filename().string()) == wanted.end()) {
                std::error_code ignored;
                fs::remove(it->path(), ignored);
            }
        }
        static Native::NearCode code{base};
        const auto hook = [&](const Place& place, u64 rva, void* function, const char* name) {
            return Native::HookEntry(code, base, rva - Native::kEbootToExe, std::span{place.code}.first(6), function, name);
        };
        g_original = reinterpret_cast<Handler>(hook(kReader, reader, reinterpret_cast<void*>(&Handle), "GT4 menu music"));
        if (g_original && load) g_load = reinterpret_cast<Load>(hook(kLoad, load, reinterpret_cast<void*>(&HandleLoad), "GT4 menu music's loops"));
        // The function that gives a string its text is called with the song's id first.
        if (constexpr u64 kCall = 0x69; g_original && read_entry && base[read_entry + kCall] == 0xe8) {
            s32 distance;
            std::memcpy(&distance, base + read_entry + kCall + 1, sizeof(distance));
            g_set_text = reinterpret_cast<SetText>(base + read_entry + kCall + 5 + distance);
            g_read_entry = reinterpret_cast<ReadEntry>(hook(kReadEntry, read_entry, reinterpret_cast<void*>(&HandleReadEntry), "GT4 menu music's names"));
            if (g_read_entry && list_songs) g_list_songs = reinterpret_cast<ListSongs>(hook(kListSongs, list_songs, reinterpret_cast<void*>(&HandleListSongs), "GT4 menu music's list"));
        }
        if (g_original && !fs::exists(g_store / "gt7-loudness.txt", error)) {
            g_measure = true;
            for (int i = 0; i < 6; ++i) std::thread{MeasureSongs}.detach();
        }
        if (!g_original || ready == tunes) return;
        g_tunes = static_cast<u32>(tunes);
        for (int i = 0; i < 2; ++i) std::thread{MakeAll}.detach();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gt4 music] off: %s\n", e.what());
    }
}

} // namespace Gt4Music
