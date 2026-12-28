// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ryty_gpu/gt4_music/gt4_race_songs.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>

#include "ryty_gpu/gt4_music/sound_file.h"

namespace Gt4Music {

namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

// An .ads file begins with this; then the audio, blocks of the left and the right channel in turns.
struct Header {
    char mark[4]; // SShd
    std::uint32_t size, coding, rate, channels, block, loop_start, loop_end;
    char body[4]; // SSbd
    std::uint32_t bytes;
};
static_assert(sizeof(Header) == 40);
constexpr std::uint32_t kAdpcm = 0x10;
constexpr std::size_t kFrameBytes = 16, kFrameSamples = 28;

bool Understood(const Header& header) {
    return !std::memcmp(header.mark, "SShd", 4) && !std::memcmp(header.body, "SSbd", 4) && header.coding == kAdpcm && header.channels == 2 &&
           header.rate >= 8000 && header.rate <= 48000 && header.block >= kFrameBytes && header.block % kFrameBytes == 0 && header.block <= 0x100000;
}

struct Text {
    std::string title, artist, genre;
};

// The titles, artists and genres in ads.inf, by the songs' file names.
std::map<std::string, Text> ReadList(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    const Bytes data{std::istreambuf_iterator<char>{file}, {}};
    const auto word = [&](std::size_t at) {
        std::uint32_t value = 0;
        if (at + 4 <= data.size()) std::memcpy(&value, &data[at], 4);
        return value;
    };
    const auto text = [&](std::size_t at) {
        std::string value;
        while (at < data.size() && data[at]) value += static_cast<char>(data[at++]);
        // GT7 wants UTF-8, the PS2 had another code: what is not plain is left out.
        std::erase_if(value, [](char c) { return static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7e; });
        return value;
    };
    std::map<std::string, Text> list;
    // The first of its groups has them all: name, file, title, artist, genre and one more.
    const std::size_t count = word(16), first = word(20);
    for (std::size_t i = 0; i < std::min<std::size_t>(count, 1000); ++i) {
        const std::size_t at = first + i * 24;
        std::string name = text(word(at + 4));
        std::transform(name.begin(), name.end(), name.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
        if (name.ends_with(".ads")) list[name] = {text(word(at + 8)), text(word(at + 12)), text(word(at + 16))};
    }
    return list;
}

std::string PlainName(const fs::path& path) {
    const std::wstring wide = path.filename().wstring();
    std::string name;
    for (const wchar_t c : wide) name += c >= L'A' && c <= L'Z' ? static_cast<char>(c + 32) : c < 0x80 ? static_cast<char>(c) : '?';
    return name;
}

} // namespace

bool IsRaceSong(const fs::path& path) {
    const std::string name = PlainName(path);
    return name.starts_with("race_") && name.ends_with(".ads");
}

std::vector<RaceSong> FindRaceSongs(const fs::path& folder) {
    std::vector<RaceSong> songs;
    std::error_code error;
    const std::map<std::string, Text> list = ReadList(folder / "ads.inf");
    const bool listed = std::any_of(list.begin(), list.end(), [](const auto& entry) { return entry.first.starts_with("race_"); });
    for (fs::directory_iterator it{folder, error}, end; !error && it != end; it.increment(error)) {
        if (!IsRaceSong(it->path())) continue;
        const std::string name = PlainName(it->path());
        const auto known = list.find(name);
        if (listed && known == list.end()) continue; // on the disc, but GT4 does not play it
        Header header{};
        std::ifstream file{it->path(), std::ios::binary};
        if (!file.read(reinterpret_cast<char*>(&header), sizeof(header)) || !Understood(header)) continue;
        RaceSong song;
        song.file = it->path();
        song.title = known == list.end() || known->second.title.empty() ? name.substr(0, name.size() - 4) : known->second.title;
        if (known != list.end()) song.artist = known->second.artist, song.genre = known->second.genre;
        song.seconds = static_cast<double>(header.bytes) / 2 / kFrameBytes * kFrameSamples / header.rate;
        if (song.seconds > 30) songs.push_back(std::move(song));
    }
    std::sort(songs.begin(), songs.end(), [](const RaceSong& a, const RaceSong& b) { return a.file.filename() < b.file.filename(); });
    return songs;
}

std::vector<float> ReadAds(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    const Bytes data{std::istreambuf_iterator<char>{file}, {}};
    Header header{};
    if (data.size() < sizeof(header)) return {};
    std::memcpy(&header, data.data(), sizeof(header));
    if (!Understood(header)) return {};
    const std::size_t blocks = std::min<std::size_t>(header.bytes, data.size() - sizeof(header)) / header.block / 2;
    const std::size_t frames_in_block = header.block / kFrameBytes;
    std::vector<float> stereo(blocks * frames_in_block * kFrameSamples * 2);
    static constexpr int kFilter[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
    for (std::size_t ch = 0; ch < 2; ++ch) {
        int s1 = 0, s2 = 0;
        float* out = stereo.data() + ch;
        for (std::size_t block = 0; block < blocks; ++block) {
            const std::uint8_t* in = data.data() + sizeof(header) + (2 * block + ch) * header.block;
            for (std::size_t frame = 0; frame < frames_in_block; ++frame, in += kFrameBytes) {
                const int shift = in[0] & 15, filter = std::min(in[0] >> 4, 4);
                for (std::size_t i = 0; i < kFrameSamples; ++i, out += 2) {
                    const int nibble = in[2 + i / 2] >> (i & 1 ? 4 : 0) & 15;
                    int v = shift < 13 ? ((nibble ^ 8) - 8) * 4096 >> shift : 0;
                    v = std::clamp(v + ((s1 * kFilter[filter][0] + s2 * kFilter[filter][1]) >> 6), -32768, 32767);
                    s2 = s1, s1 = v;
                    *out = static_cast<float>(v) / 32768.0f;
                }
            }
        }
    }
    // Silence behind the song belongs to the file, not to the music.
    std::size_t used = stereo.size();
    while (used >= 2 && std::max(std::abs(stereo[used - 1]), std::abs(stereo[used - 2])) < 0.0005f) used -= 2;
    stereo.resize(used);
    return header.rate == 48000 ? stereo : To48k(stereo, header.rate);
}

} // namespace Gt4Music
