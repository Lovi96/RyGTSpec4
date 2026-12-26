// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-340: Gran Turismo 4's menu music in GT7's menus, from the player's own copy of GT4; RyGT
// holds none of it.
//
// GT7 streams each song from a file, /sound_gt/track/<name>.szd2, through one function that opens,
// reads and closes. What it reads of a menu's song is replaced here by a tune of GT4 in the same
// format: ATRAC9 has superframes of a fixed size, so a place in the file is a place in the music. The
// game decodes, mixes and fades it as its own.
//
// The tunes are made once, by two threads in the background, and kept in user\gt4_music (some 200 MB).
// Until a tune is there, GT7's own songs play in its place.

#include <algorithm>
#include <atomic>
#include <cctype>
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
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <windows.h>

#include "common/path_util.h"
#include "common/types.h"
#include "ryty_gpu/gt4_music/at9_stream.h"
#include "ryty_gpu/gt4_music/gt4_song.h"
#include "ryty_gpu/gt4_music/gt7_menu_music.h"
#include "ryty_gpu/gt4_music/sound_file.h"
#include "ryty_gpu/native/entry_hook.h"

namespace Gt4Music {

namespace {

namespace fs = std::filesystem;

// ---- What plays where. Change it here. ----

/// GT4's menu tunes: the file in its music\us folder, which of the file's tunes, and the track of the
/// first official soundtrack CD with the same music (0: none).
struct Tune {
    const char* file;
    unsigned index;
    int cd;
};
enum TuneId : u8 { Map1, Map2, Map3, Map4, Map5, HomeTune, GtAutoTune, LicenseTune, MissionTune, HallTune, PowerSpeed, ReplayTheater, ArcadeTune, Race1, Race2, Race3, Race4, Race5, TuneCount };
constexpr Tune kTunes[TuneCount] = {
    {"map", 0, 10},     // Hypnosis
    {"map", 1, 9},      // The Motorious Zone
    {"map", 2, 0},
    {"map", 3, 11},     // An Old Bassman
    {"map", 4, 0},
    {"home", 0, 14},    // Be At Home
    {"gtauto", 0, 13},  // Don't Kick Yourself
    {"license", 0, 0},
    {"mission", 0, 12}, // Mission Impossible
    {"hall", 0, 0},
    {"powerspeed", 0, 0},
    {"replaytheater", 0, 0},
    {"arcade", 0, 17},  // Light Velocity Ver.II
    {"race", 0, 15},    // From The East To The West
    {"race", 1, 0},
    {"race", 2, 16},    // Endless Journey Ver.I
    {"race", 3, 0},
    {"race", 4, 0},
};

/// GT7's menus and the tunes they play. The songs of a menu take turns with its tunes.
enum Menu : u8 { Home, GtAuto, License, Mission, Cafe, Circuits, Scapes, Online, Map, Dealers, Courses, MenuCount };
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
};

// -------------------------------------------

struct Song {
    Menu menu;
    const char* name;
    u64 bytes;
};
constexpr Song kSongs[] = {
#define SONG(menu, name, bytes) {menu, name, bytes},
#include "ryty_gpu/gt4_music/gt7_menu_songs.inc"
#undef SONG
};

constexpr std::size_t kFadeSuperframes = 234; // 5 seconds
constexpr int kMade = 2;                      // counts up when the tunes are made differently

fs::path g_notes;                    // GT4's music folder
std::map<int, fs::path> g_cd;        // the CD's tracks
fs::path g_store;                    // where the made tunes are kept
std::atomic<bool> g_ready[TuneCount][kFormats.size()];
std::string g_file[TuneCount][kFormats.size()]; // names in g_store

struct Playing {
    std::ifstream file;
    Framing framing;
    u64 tune_superframes = 0, end = 0; // end: superframes until the song is over
    std::vector<u8> faded;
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

// The CD's tracks, by the number their names begin with.
void FindCd(const fs::path& root) {
    std::error_code error;
    if (root.empty()) return;
    const auto rank = [](const fs::path& path) {
        std::string type = path.extension().string();
        for (char& c : type) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return type == ".flac" ? 4 : type == ".wav" ? 3 : type == ".m4a" ? 2 : type == ".mp3" ? 1 : 0;
    };
    for (fs::recursive_directory_iterator it{root, fs::directory_options::skip_permission_denied, error}, end; !error && it != end; it.increment(error)) {
        if (it.depth() >= 2) it.disable_recursion_pending();
        const std::wstring name = it->path().filename().wstring();
        if (!rank(it->path()) || name.empty() || name[0] < L'0' || name[0] > L'9') continue;
        fs::path& known = g_cd[_wtoi(name.c_str())];
        if (known.empty() || rank(it->path()) > rank(known)) known = it->path();
    }
}

std::vector<u8> ReadFile(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, {}};
}

// The file on the CD, or the notes; empty when the player has neither.
std::vector<fs::path> Sources(TuneId id) {
    const Tune& tune = kTunes[id];
    if (tune.cd) {
        if (const auto it = g_cd.find(tune.cd); it != g_cd.end()) return {it->second};
    }
    std::error_code error;
    const fs::path notes = g_notes / (std::string{tune.file} + ".sqt"), sounds = g_notes / (std::string{tune.file} + ".ins");
    if (g_notes.empty() || !fs::exists(notes, error) || !fs::exists(sounds, error)) return {};
    return {notes, sounds};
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
    std::snprintf(name, sizeof(name), "%s%u-%zu-%016llx.at9", kTunes[id].file, kTunes[id].index + 1, format, static_cast<unsigned long long>(hash));
    return name;
}

void Make(TuneId id) {
    const std::vector<fs::path> sources = Sources(id);
    std::error_code error;
    Pcm pcm;
    for (std::size_t format = 0; format < kFormats.size(); ++format) {
        const fs::path path = g_store / g_file[id][format];
        if (g_ready[id][format]) continue;
        if (pcm.empty()) {
            pcm = sources.size() == 1 ? ReadSoundFile(sources[0]) : RenderSong(ReadFile(sources[0]), ReadFile(sources[1]), kTunes[id].index);
            if (pcm.empty()) {
                std::fprintf(stderr, "[gt4 music] %s: cannot be read\n", sources[0].filename().string().c_str());
                return;
            }
        }
        const std::vector<u8> made = EncodeSong(pcm, format);
        fs::path unfinished = path;
        unfinished += ".part";
        std::ofstream file{unfinished, std::ios::binary | std::ios::trunc};
        file.write(reinterpret_cast<const char*>(made.data()), static_cast<std::streamsize>(made.size()));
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

void MakeAll() {
    static std::atomic<int> next{0};
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    for (int id; (id = next++) < TuneCount;) {
        try {
            if (!Sources(static_cast<TuneId>(id)).empty()) Make(static_cast<TuneId>(id));
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[gt4 music] %s: %s\n", kTunes[id].file, e.what());
        }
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
    std::vector<TuneId> there;
    for (const TuneId id : kMenuTunes[song.menu]) {
        if (!g_file[id][0].empty()) there.push_back(id);
    }
    if (there.empty()) return std::nullopt;
    std::size_t place = 0;
    for (const Song* s = &song; s != kSongs && s[-1].menu == song.menu; --s) ++place;
    return there[place % there.size()];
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
    playing->faded = FadedEnd(framing.format, playing->end, kFadeSuperframes, [&](u64 first, std::span<u8> out) { return playing->Read(first, out); });
    std::fprintf(stderr, "[gt4 music] %s: %s %u (format %zu, audio at %#llx)\n", song.name, kTunes[*id].file, kTunes[*id].index + 1, framing.format,
                 static_cast<unsigned long long>(framing.start));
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
            const auto framing = FindFraming(data, offset);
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

s64 PS4_SYSV_ABI Handle(void* context, FileEvent* event, void* c, void* d) {
    const s64 result = g_original(context, event, c, d);
    if (static_cast<s32>(result) == 0 && event->type == kRead && event->file && event->file->name) {
        try {
            AfterRead(event->file->name, {event->buffer, event->size}, event->offset);
        } catch (const std::exception&) {
        }
    }
    return result;
}

} // namespace

void Install() {
    const fs::path gt4 = Folder(L"SHADGT_GT7_GT4_MUSIC_DIR"), cd = Folder(L"SHADGT_GT7_GT4_CD_DIR");
    if (gt4.empty() && cd.empty()) return;

    // push rbp; mov rbp, rsp; push r15; push r14; ...: 1.73, 1.71
    static constexpr u8 kCode[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28};
    u8* const base = reinterpret_cast<u8*>(GetModuleHandleW(nullptr));
    u64 place = 0;
    for (const u64 rva : {0x256da10, 0x280fbd0}) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(base + rva, &info, sizeof(info)) && info.State == MEM_COMMIT && !std::memcmp(base + rva, kCode, sizeof(kCode))) {
            place = rva;
            break;
        }
    }
    if (!place) return; // another game

    try {
        std::error_code error;
        g_notes = FindNotes(gt4);
        FindCd(cd);
        g_store = Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "gt4_music";
        fs::create_directories(g_store, error);
        std::vector<std::string> wanted;
        int tunes = 0, ready = 0;
        for (int id = 0; id < TuneCount; ++id) {
            const auto sources = Sources(static_cast<TuneId>(id));
            if (sources.empty()) continue;
            ++tunes;
            bool all = true;
            for (std::size_t format = 0; format < kFormats.size(); ++format) {
                g_file[id][format] = StoreName(static_cast<TuneId>(id), format, sources);
                wanted.push_back(g_file[id][format]);
                const bool there = fs::exists(g_store / g_file[id][format], error);
                g_ready[id][format] = there;
                all = all && there;
            }
            ready += all;
        }
        std::fprintf(stderr, "[gt4 music] %d of GT4's %d menu tunes found, %d made already; %zu CD tracks\n", tunes, static_cast<int>(TuneCount), ready, g_cd.size());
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
        g_original = reinterpret_cast<Handler>(Native::HookEntry(code, base, place - Native::kEbootToExe, std::span{kCode}.first(6), reinterpret_cast<void*>(&Handle), "GT4 menu music"));
        if (!g_original || ready == tunes) return;
        for (int i = 0; i < 2; ++i) std::thread{MakeAll}.detach();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gt4 music] off: %s\n", e.what());
    }
}

} // namespace Gt4Music
