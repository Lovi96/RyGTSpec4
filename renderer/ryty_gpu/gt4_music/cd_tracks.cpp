// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ryty_gpu/gt4_music/cd_tracks.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <string>
#include <string_view>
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

// Letters and digits only, in small letters.
std::string Plain(std::wstring_view text) {
    std::string plain;
    for (const wchar_t c : text) {
        if (c < 0x80 && std::iswalnum(c)) plain += static_cast<char>(std::towlower(c));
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

} // namespace

double SoundFileSeconds(const fs::path& path) {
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

std::map<int, fs::path> FindCdTracks(const fs::path& folder, std::span<const CdTrack> tracks) {
    std::map<int, fs::path> found;
    std::error_code error;
    if (folder.empty()) return found;
    for (fs::recursive_directory_iterator it{folder, fs::directory_options::skip_permission_denied, error}, end; !error && it != end; it.increment(error)) {
        if (it.depth() >= 4) it.disable_recursion_pending();
        const fs::path& path = it->path();
        const int rank = Rank(path);
        if (!rank) continue;
        const std::wstring name = path.stem().wstring();
        const std::string plain = Plain(name);
        auto track = std::find_if(tracks.begin(), tracks.end(), [&](const CdTrack& t) {
            const std::string_view title{t.title};
            return plain.find(Plain(std::wstring{title.begin(), title.end()})) != plain.npos;
        });
        if (track == tracks.end()) {
            // The second disc has these numbers too, with songs that are longer.
            const double seconds = SoundFileSeconds(path);
            const int number = NumberIn(name);
            track = std::find_if(tracks.begin(), tracks.end(), [&](const CdTrack& t) { return t.number == number && (seconds == 0 || std::abs(seconds - t.seconds) < 4); });
            if (track == tracks.end()) track = std::find_if(tracks.begin(), tracks.end(), [&](const CdTrack& t) { return std::abs(seconds - t.seconds) < 0.6; });
            if (track == tracks.end()) continue;
        }
        fs::path& known = found[track->number];
        if (known.empty() || rank > Rank(known) || (rank == Rank(known) && path < known)) known = path;
    }
    return found;
}

} // namespace Gt4Music
