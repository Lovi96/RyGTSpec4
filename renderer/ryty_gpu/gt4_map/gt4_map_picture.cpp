// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-346: reads the map of Gran Turismo 4's GT Mode, 16 pictures side by side in one file.
//
// The file ("gpb2") begins with a list of names and places. A picture ("Tex1") has a list of what the
// PS2 copies to its video memory: here the pixels, a byte each, and their 256 colours.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

#include "ryty_gpu/gt4_map/gt4_map_picture.h"

namespace Gt4Map {

namespace {

constexpr u32 kTileWidth = 360, kTileHeight = 270, kColumns = 4, kRows = 4;

std::span<const u8> Part(std::span<const u8> data, u64 at, u64 size) {
    if (at > data.size() || size > data.size() - at) throw std::runtime_error{"the file ends too early"};
    return data.subspan(at, size);
}

template <typename T>
T Read(std::span<const u8> data, u64 at) {
    T value;
    std::memcpy(&value, Part(data, at, sizeof(T)).data(), sizeof(T));
    return value;
}

std::span<const u8> Find(std::span<const u8> file, std::string_view name) {
    const u32 count = Read<u32>(file, 12);
    for (u32 i = 0; i < count; ++i) {
        const u64 entry = 16 + u64{i} * 16;
        const u32 name_at = Read<u32>(file, entry);
        if (name_at > file.size() || file.size() - name_at <= name.size()) continue;
        if (!std::memcmp(file.data() + name_at, name.data(), name.size()) && file[name_at + name.size()] == 0) {
            return Part(file, Read<u32>(file, entry + 4), Read<u32>(file, entry + 8));
        }
    }
    throw std::runtime_error{"it has no " + std::string{name}};
}

struct Upload {
    u32 at;
    u16 place;
    u8 row, format;
    u16 width, height;
};
static_assert(sizeof(Upload) == 12);

void DrawTile(std::span<const u8> tile, Picture& picture, u32 left, u32 top) {
    if (std::memcmp(Part(tile, 0, 4).data(), "Tex1", 4)) throw std::runtime_error{"a part of the map is no picture"};
    constexpr u8 kBytes = 0x13, kColours = 0;
    std::span<const u8> pixels, colours;
    for (u32 i = 0; i < Read<u16>(tile, 0x16); ++i) {
        const auto upload = Read<Upload>(tile, 0x58 + u64{i} * sizeof(Upload));
        if (upload.format == kBytes && upload.width == kTileWidth && upload.height == kTileHeight) {
            pixels = Part(tile, upload.at, kTileWidth * kTileHeight);
        } else if (upload.format == kColours && upload.width == 16 && upload.height == 16) {
            colours = Part(tile, upload.at, 256 * 4);
        }
    }
    if (pixels.empty() || colours.empty()) throw std::runtime_error{"a part of the map has another format"};
    for (u32 y = 0; y < kTileHeight; ++y) {
        u8* out = &picture.pixels[((top + y) * picture.width + left) * 3];
        for (u32 x = 0; x < kTileWidth; ++x, out += 3) {
            const u32 index = pixels[y * kTileWidth + x];
            // The PS2 keeps the second and third eight of every 32 colours the other way round.
            const u32 colour = (index & 0xe7) | (index & 8) << 1 | (index & 16) >> 1;
            std::copy_n(&colours[colour * 4], 3, out);
        }
    }
}

// A line of `out_count` pixels made of the whole line of `in_count`, both `step` apart, with Catmull-Rom's curve.
// The part of it that is wanted begins at `first`.
void Enlarge(const float* in, u32 in_count, float* out, u32 out_count, u32 first, u32 wanted, std::size_t step) {
    for (u32 i = 0; i < wanted; ++i) {
        const float place = (static_cast<float>(first + i) + 0.5f) * static_cast<float>(in_count) / static_cast<float>(out_count) - 0.5f;
        const float whole = std::floor(place), t = place - whole;
        const float weights[4] = {((-0.5f * t + 1) * t - 0.5f) * t, (1.5f * t - 2.5f) * t * t + 1, ((-1.5f * t + 2) * t + 0.5f) * t, (0.5f * t - 0.5f) * t * t};
        float sum = 0;
        for (int k = 0; k < 4; ++k) {
            sum += weights[k] * in[static_cast<std::size_t>(std::clamp(static_cast<int>(whole) - 1 + k, 0, static_cast<int>(in_count) - 1)) * step];
        }
        out[i * step] = sum;
    }
}

} // namespace

Picture ReadMap(std::span<const u8> file) {
    if (std::memcmp(Part(file, 0, 4).data(), "gpb2", 4)) throw std::runtime_error{"it is no file of GT4's menus"};
    Picture map{kColumns * kTileWidth, kRows * kTileHeight, {}};
    map.pixels.resize(std::size_t{map.width} * map.height * 3);
    for (u32 i = 0; i < kColumns * kRows; ++i) {
        const auto tile = Find(file, "image/gtmode/map/2005map" + std::to_string(i + 1) + ".png");
        DrawTile(tile, map, i % kColumns * kTileWidth, i / kColumns * kTileHeight);
    }

    const std::vector<float> small(map.pixels.begin(), map.pixels.end());
    std::vector<float> wide(std::size_t{kWidth} * map.height * 3), tall(std::size_t{kWidth} * kHeight * 3);
    for (u32 y = 0; y < map.height; ++y) {
        for (u32 c = 0; c < 3; ++c) Enlarge(&small[std::size_t{y} * map.width * 3 + c], map.width, &wide[std::size_t{y} * kWidth * 3 + c], kWidth, 0, kWidth, 3);
    }
    const u32 height = map.height * kWidth / map.width;
    for (u32 x = 0; x < kWidth * 3; ++x) Enlarge(&wide[x], map.height, &tall[x], height, (height - kHeight) / 2, kHeight, kWidth * 3);
    Picture picture{kWidth, kHeight, std::vector<u8>(tall.size())};
    std::transform(tall.begin(), tall.end(), picture.pixels.begin(), [](float value) { return static_cast<u8>(std::clamp(value + 0.5f, 0.0f, 255.0f)); });
    return picture;
}

} // namespace Gt4Map
