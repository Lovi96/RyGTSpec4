// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ryty_gpu/gt4_music/music_files.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Gt4Music {

namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

int Rank(const fs::path& path) {
    std::wstring type = path.extension().wstring();
    for (wchar_t& c : type) c = static_cast<wchar_t>(std::towlower(c));
    return type == L".flac" ? 4 : type == L".wav" ? 3 : type == L".m4a" ? 2 : type == L".mp3" ? 1 : 0;
}

// Letters and digits only, in small letters; "&" is "and".
std::string Plain(std::wstring_view text) {
    std::string plain;
    for (const wchar_t c : text) {
        if (c < 0x80 && std::iswalnum(c)) plain += static_cast<char>(std::towlower(c));
        if (c == L'&') plain += "and";
    }
    return plain;
}

// The track a name gives by number: "10 Title", "1-10 Title", "110 Title", "Artist - 10 - Title"; 0: none.
// The first number that can be one, but for the 4 of the game's name.
int NumberIn(const std::wstring& name) {
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (!std::iswdigit(name[i])) continue;
        std::size_t end = i;
        int value = 0;
        while (end < name.size() && std::iswdigit(name[end]) && end - i < 6) value = value * 10 + (name[end++] - L'0');
        const std::size_t digits = end - i;
        // Disc and track: 1-10, 1.10, 110.
        const bool disc = digits == 1 && value == 1 && end + 2 < name.size() && std::wcschr(L"-._", name[end]) && std::iswdigit(name[end + 1]) && std::iswdigit(name[end + 2]);
        if (digits == 2 && value >= 1) return value;
        if (digits == 3 && value / 100 == 1 && value % 100) return value % 100;
        if (digits == 1 && !disc && value >= 1 && i == 0) return value;
        i = end - 1;
    }
    return 0;
}

std::uint32_t Big(const Bytes& data, std::size_t at) {
    return at + 4 <= data.size() ? std::uint32_t{data[at]} << 24 | std::uint32_t{data[at + 1]} << 16 | std::uint32_t{data[at + 2]} << 8 | data[at + 3] : 0;
}

std::uint32_t Little(const Bytes& data, std::size_t at) {
    return at + 4 <= data.size() ? std::uint32_t{data[at + 3]} << 24 | std::uint32_t{data[at + 2]} << 16 | std::uint32_t{data[at + 1]} << 8 | data[at] : 0;
}

struct File {
    std::ifstream in;
    std::uint64_t size;

    Bytes Read(std::uint64_t at, std::size_t count) {
        if (at >= size) return {};
        Bytes data(static_cast<std::size_t>(std::min<std::uint64_t>(count, size - at)));
        in.clear();
        in.seekg(static_cast<std::streamoff>(at));
        in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
        data.resize(static_cast<std::size_t>(in.gcount()));
        return data;
    }
};

// Tags at the front of a FLAC or MP3 file.
std::uint64_t BehindTag(File& file) {
    const Bytes head = file.Read(0, 10);
    if (head.size() < 10 || std::memcmp(head.data(), "ID3", 3)) return 0;
    return 10 + (std::uint64_t{head[6] & 0x7fu} << 21 | std::uint64_t{head[7] & 0x7fu} << 14 | std::uint64_t{head[8] & 0x7fu} << 7 | (head[9] & 0x7fu));
}

double FlacSeconds(File& file) {
    const Bytes head = file.Read(BehindTag(file), 26);
    if (head.size() < 26 || std::memcmp(head.data(), "fLaC", 4) || (head[4] & 0x7f)) return 0;
    const std::uint32_t rate = Big(head, 18) >> 12;
    const double samples = static_cast<double>(std::uint64_t{head[21] & 15u} << 32 | Big(head, 22));
    return rate ? samples / rate : 0;
}

double WavSeconds(File& file) {
    std::uint32_t rate = 0;
    for (std::uint64_t at = 12; at + 8 <= file.size;) {
        const Bytes chunk = file.Read(at, 20);
        const std::uint32_t size = Little(chunk, 4);
        if (chunk.size() < 8) return 0;
        if (!std::memcmp(chunk.data(), "fmt ", 4)) rate = Little(chunk, 16);
        if (!std::memcmp(chunk.data(), "data", 4)) return rate ? static_cast<double>(size) / rate : 0;
        at += 8 + std::uint64_t{size} + (size & 1);
    }
    return 0;
}

double M4aSeconds(File& file) {
    std::uint64_t end = file.size;
    for (std::uint64_t at = 0; at + 8 <= end;) {
        const Bytes box = file.Read(at, 40);
        std::uint64_t size = Big(box, 0);
        if (size == 1) size = std::uint64_t{Big(box, 8)} << 32 | Big(box, 12);
        if (size == 0) size = end - at;
        if (box.size() < 8 || size < 8) return 0;
        if (!std::memcmp(&box[4], "mvhd", 4)) {
            const bool wide = box.size() > 8 && box[8] == 1;
            const std::uint32_t scale = Big(box, wide ? 28 : 20);
            const double length = wide ? Big(box, 32) * 4294967296.0 + Big(box, 36) : Big(box, 24);
            return scale ? length / scale : 0;
        }
        if (!std::memcmp(&box[4], "moov", 4)) end = at + size, at += 8;
        else at += size;
    }
    return 0;
}

double Mp3Seconds(File& file) {
    static constexpr int kRates[3] = {44100, 48000, 32000};
    static constexpr int kKilobits[2][15] = {{0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320}, {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}};
    const std::uint64_t start = BehindTag(file);
    const Bytes data = file.Read(start, 8192);
    for (std::size_t at = 0; at + 200 < data.size(); ++at) {
        const std::uint32_t head = Big(data, at);
        const unsigned version = head >> 19 & 3, layer = head >> 17 & 3, bits = head >> 12 & 15, rate = head >> 10 & 3;
        if (head >> 21 != 0x7ff || version == 1 || layer != 1 || bits == 0 || bits == 15 || rate == 3) continue;
        const bool first = version == 3;
        const double hertz = first ? kRates[rate] : version == 2 ? kRates[rate] / 2.0 : kRates[rate] / 4.0;
        // The first frame may tell how many there are.
        const std::size_t info = at + 4 + (first ? (head >> 6 & 3) == 3 ? 17 : 32 : (head >> 6 & 3) == 3 ? 9 : 17);
        if ((!std::memcmp(&data[info], "Xing", 4) || !std::memcmp(&data[info], "Info", 4)) && (data[info + 7] & 1)) return Big(data, info + 8) * (first ? 1152.0 : 576.0) / hertz;
        return static_cast<double>(file.size - start - at) * 8 / (kKilobits[!first][bits] * 1000.0);
    }
    return 0;
}

double SecondsOf(const fs::path& path) {
    std::error_code error;
    File file{std::ifstream{path, std::ios::binary}, fs::file_size(path, error)};
    if (error || !file.in) return 0;
    switch (Rank(path)) {
    case 4: return FlacSeconds(file);
    case 3: return WavSeconds(file);
    case 2: return M4aSeconds(file);
    case 1: return Mp3Seconds(file);
    default: return 0;
    }
}

// ---- Tags ----

struct Tags {
    std::wstring title, artist;
};

std::wstring FromUtf8(std::string_view text) {
    std::wstring wide;
    // What is not plain only has to be there: see Plain.
    for (const char c : text) wide += static_cast<unsigned char>(c) < 0x80 ? static_cast<wchar_t>(c) : L'\x2026';
    return wide;
}

std::wstring FromUtf16(const Bytes& data, std::size_t at, std::size_t end, bool big) {
    std::wstring wide;
    for (; at + 2 <= end; at += 2) wide += static_cast<wchar_t>(big ? data[at] << 8 | data[at + 1] : data[at + 1] << 8 | data[at]);
    return wide;
}

std::wstring Id3Text(const Bytes& frame) {
    if (frame.empty()) return {};
    std::wstring text;
    if (frame[0] == 1 && frame.size() >= 3) text = FromUtf16(frame, 3, frame.size(), frame[1] == 0xfe);
    else if (frame[0] == 2) text = FromUtf16(frame, 1, frame.size(), true);
    else text = FromUtf8({reinterpret_cast<const char*>(frame.data()) + 1, frame.size() - 1});
    return text.substr(0, text.find(L'\0'));
}

Tags Id3Tags(File& file) {
    Tags tags;
    const std::uint64_t end = BehindTag(file);
    const Bytes head = file.Read(0, 10);
    if (!end) return tags;
    const int version = head[3];
    const std::size_t name = version == 2 ? 3 : 4, header = version == 2 ? 6 : 10;
    for (std::uint64_t at = 10; at + header < end;) {
        const Bytes frame = file.Read(at, header);
        if (frame.size() < header || !frame[0]) break;
        const std::string_view id{reinterpret_cast<const char*>(frame.data()), name};
        const std::uint32_t size = version == 2 ? Big(frame, 2) & 0xffffff
                                   : version == 4 ? (frame[4] & 0x7fu) << 21 | (frame[5] & 0x7fu) << 14 | (frame[6] & 0x7fu) << 7 | (frame[7] & 0x7fu) : Big(frame, 4);
        if (id == "TIT2" || id == "TT2") tags.title = Id3Text(file.Read(at + header, std::min(size, 2000u)));
        if (id == "TPE1" || id == "TP1") tags.artist = Id3Text(file.Read(at + header, std::min(size, 2000u)));
        at += header + std::uint64_t{size};
    }
    return tags;
}

Tags FlacTags(File& file) {
    Tags tags;
    std::uint64_t at = BehindTag(file) + 4;
    for (bool last = false; !last;) {
        const Bytes head = file.Read(at, 4);
        if (head.size() < 4) break;
        last = head[0] & 0x80;
        const std::uint32_t size = Big(head, 0) & 0xffffff;
        if ((head[0] & 0x7f) == 4) {
            const Bytes block = file.Read(at + 4, size);
            std::size_t next = 4 + std::size_t{Little(block, 0)};
            const std::uint32_t count = Little(block, next);
            next += 4;
            for (std::uint32_t i = 0; i < count && next + 4 <= block.size(); ++i) {
                const std::size_t length = Little(block, next);
                next += 4;
                if (length > block.size() - next) break;
                const std::string_view entry{reinterpret_cast<const char*>(block.data()) + next, length};
                const std::size_t equals = std::min(entry.find('='), entry.size());
                const std::string key = Plain(FromUtf8(entry.substr(0, equals)));
                if (key == "title") tags.title = FromUtf8(entry.substr(std::min(equals + 1, entry.size())));
                if (key == "artist") tags.artist = FromUtf8(entry.substr(std::min(equals + 1, entry.size())));
                next += length;
            }
            break;
        }
        at += 4 + std::uint64_t{size};
    }
    return tags;
}

Tags M4aTags(File& file) {
    Tags tags;
    // moov, udta, meta (4 bytes more), ilst, and in it a box for each tag, with the text in its box "data".
    std::uint64_t end = file.size;
    for (std::uint64_t at = 0; at + 8 <= end;) {
        const Bytes box = file.Read(at, 16);
        if (box.size() < 8) break;
        std::uint64_t size = Big(box, 0);
        if (size == 1) size = std::uint64_t{Big(box, 8)} << 32 | Big(box, 12);
        if (size == 0) size = end - at;
        if (size < 8) break;
        const std::string_view type{reinterpret_cast<const char*>(&box[4]), 4};
        const bool title = type == "\xa9" "nam", artist = type == "\xa9" "ART";
        if (type == "moov" || type == "udta" || type == "ilst" || type == "meta") {
            end = std::min(end, at + size), at += type == "meta" ? 12 : 8;
            continue;
        }
        if ((title || artist) && size > 24) {
            const Bytes text = file.Read(at + 24, std::min<std::uint64_t>(size - 24, 2000));
            (title ? tags.title : tags.artist) = FromUtf8({reinterpret_cast<const char*>(text.data()), text.size()});
        }
        at += size;
    }
    return tags;
}

Tags TagsOf(const fs::path& path) {
    std::error_code error;
    File file{std::ifstream{path, std::ios::binary}, fs::file_size(path, error)};
    if (error || !file.in) return {};
    switch (Rank(path)) {
    case 4: return FlacTags(file);
    case 2: return M4aTags(file);
    case 1: return Id3Tags(file);
    default: return {};
    }
}

// ---- What a file is ----

std::vector<std::string_view> Split(std::string_view text) {
    std::vector<std::string_view> parts;
    while (!text.empty()) {
        const std::size_t end = std::min(text.find('|'), text.size());
        parts.push_back(text.substr(0, end));
        text.remove_prefix(std::min(end + 1, text.size()));
    }
    return parts;
}

bool HasOneOf(std::string_view text, std::string_view parts) {
    const auto all = Split(parts);
    return std::any_of(all.begin(), all.end(), [&](std::string_view part) { return text.find(part) != text.npos; });
}

// The ways a title is written: all of it, and without what is behind a bracket or "feat.".
void AddTitles(std::vector<std::string>& titles, std::wstring_view text) {
    const auto add = [&](std::wstring_view title) {
        if (std::string plain = Plain(title); !plain.empty()) titles.push_back(std::move(plain));
    };
    add(text);
    std::wstring small;
    for (const wchar_t c : text) small += static_cast<wchar_t>(std::towlower(c));
    std::size_t end = small.size();
    for (const wchar_t* mark : {L"(", L"[", L"<", L" feat", L" ft.", L" ft ", L" - "}) {
        if (const std::size_t at = small.find(mark, 1); at != small.npos) end = std::min(end, at);
    }
    if (end < text.size()) add(text.substr(0, end));
    // "(Call Me) Super Bad"
    if (const std::size_t close = small.find(L')'); small.starts_with(L'(') && close != small.npos) AddTitles(titles, text.substr(close + 1));
}

struct MusicFile {
    fs::path path;
    std::vector<std::string> titles;  // what it is most likely called
    std::vector<std::string> perhaps; // other parts of its name
    std::string all;                  // everything it says
    std::string artist;               // of the tags
    bool other_parts = false;         // its name has more than a title and says nothing of Gran Turismo
    bool poor = false;                // a live version, karaoke and such
    int number = 0;
    double seconds = 0;
};

constexpr std::string_view kNoArtist = "granturismo|gt4|various|unknown|soundtrack|ohira|polyphony|disc|track";

MusicFile Describe(const fs::path& path) {
    MusicFile file;
    file.path = path;
    const Tags tags = TagsOf(path);
    std::wstring name = path.stem().wstring();
    std::replace(name.begin(), name.end(), L'_', L' ');
    std::replace(name.begin(), name.end(), L'\x2013', L'-');
    file.number = NumberIn(name);
    file.seconds = SecondsOf(path);
    file.artist = Plain(tags.artist);
    file.all = Plain(name) + ' ' + Plain(tags.title) + ' ' + file.artist + ' ' + Plain(path.parent_path().filename().wstring());

    // The parts between " - ", without the numbers.
    std::vector<std::wstring> parts;
    for (std::size_t at = 0; at <= name.size();) {
        const std::size_t end = std::min(name.find(L" - ", at), name.size());
        std::wstring part = name.substr(at, end - at);
        std::size_t digits = 0;
        while (digits < part.size() && (std::iswdigit(part[digits]) || std::wcschr(L"-. ", part[digits]))) ++digits;
        // A title can begin with digits of its own: then the space behind a number is missing.
        if (digits && (digits == part.size() || part.find_first_of(L" .", 0) < digits)) part.erase(0, digits);
        if (!Plain(part).empty()) parts.push_back(std::move(part));
        at = end + 3;
    }
    AddTitles(file.titles, tags.title);
    if (!parts.empty()) AddTitles(file.titles, parts.back());
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        AddTitles(file.perhaps, parts[i]);
        if (!HasOneOf(Plain(parts[i]), kNoArtist)) file.other_parts = true;
    }

    std::wstring word;
    for (const wchar_t c : name + L' ' + tags.title + L' ') {
        if (c < 0x80 && std::iswalnum(c)) {
            word += static_cast<wchar_t>(std::towlower(c));
            continue;
        }
        for (const wchar_t* poor : {L"live", L"karaoke", L"instrumental", L"cover", L"tribute", L"nightcore", L"acoustic", L"demo"}) file.poor = file.poor || word == poor;
        word.clear();
    }
    return file;
}

// Whether the file names an artist, and none of these.
bool ByAnother(const MusicFile& file, std::string_view artists) {
    if (HasOneOf(file.all, artists)) return false;
    return (!file.artist.empty() && !HasOneOf(file.artist, kNoArtist)) || (file.artist.empty() && file.other_parts);
}

// How sure it is that the file is the song: 3 by its title, 2 by a part of its name, 0 not.
int Match(const MusicFile& file, const WantedSong& song) {
    const bool artist = HasOneOf(file.all, song.artists);
    if (ByAnother(file, song.artists) && !(song.seconds > 0 && std::abs(file.seconds - song.seconds) < 4)) return 0;
    if (song.only_version && !HasOneOf(file.all, song.versions)) return 0;
    const auto titles = Split(song.titles);
    const auto is_title = [&](const std::string& text) {
        return std::any_of(titles.begin(), titles.end(), [&](std::string_view title) { return text == title; });
    };
    if (std::any_of(file.titles.begin(), file.titles.end(), is_title)) return 3;
    if (std::any_of(file.perhaps.begin(), file.perhaps.end(), is_title)) return 2;
    for (const std::string_view title : titles) {
        // With the artist, or long enough to be no chance. "Ver.I" is not in "Ver.II".
        if (title.size() < (artist ? 5u : 10u)) continue;
        const std::size_t at = file.all.find(title);
        if (at != file.all.npos && !(title.ends_with('i') && at + title.size() < file.all.size() && file.all[at + title.size()] == 'i')) return 2;
    }
    return 0;
}

} // namespace

std::vector<std::optional<FoundSong>> FindSongs(const fs::path& folder, std::span<const WantedSong> wanted) {
    std::vector<std::optional<FoundSong>> found(wanted.size());
    std::vector<std::array<int, 4>> best(wanted.size());
    std::error_code error;
    if (folder.empty()) return found;
    std::vector<fs::path> paths;
    for (fs::recursive_directory_iterator it{folder, fs::directory_options::skip_permission_denied, error}, end; !error && it != end; it.increment(error)) {
        if (it.depth() >= 4) it.disable_recursion_pending();
        std::error_code ignored;
        if (Rank(it->path()) && it->is_regular_file(ignored)) paths.push_back(it->path());
        if (paths.size() >= 5000) break; // all of a player's music, not GT4's
    }
    std::sort(paths.begin(), paths.end());

    std::vector<MusicFile> rest;
    const auto take = [&](std::size_t song, const MusicFile& file, int sure) {
        const bool version = *wanted[song].versions && HasOneOf(file.all, wanted[song].versions);
        const std::array<int, 4> worth{sure, !file.poor, version, Rank(file.path)};
        if (worth <= best[song]) return;
        best[song] = worth;
        found[song] = FoundSong{file.path, file.seconds, version};
    };
    for (const fs::path& path : paths) {
        MusicFile file = Describe(path);
        if (file.seconds > 0 && file.seconds < 45) continue; // a sample of a song
        std::size_t song = 0;
        int sure = 0;
        for (std::size_t i = 0; i < wanted.size(); ++i) {
            if (const int match = Match(file, wanted[i]); match > sure) song = i, sure = match;
        }
        if (sure) take(song, file, sure);
        else rest.push_back(std::move(file));
    }
    // The CD's tracks under other names. The second disc has these numbers too, with songs that are longer.
    for (const MusicFile& file : rest) {
        const bool another = ByAnother(file, "");
        std::size_t song = wanted.size();
        double least = 4;
        int sure = 1;
        for (std::size_t i = 0; i < wanted.size(); ++i) {
            if (!wanted[i].number || file.seconds <= 0) continue;
            const double off = std::abs(file.seconds - wanted[i].seconds);
            const bool number = file.number == wanted[i].number;
            if (number ? off < (another ? 0.6 : 4) : !another && off < 0.6) {
                if (number || off < least) song = i, least = number ? 0 : off, sure = number && off < 0.6 ? 3 : 1;
            }
        }
        if (song < wanted.size()) take(song, file, sure);
    }
    return found;
}

} // namespace Gt4Music
