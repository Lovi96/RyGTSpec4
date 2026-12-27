// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-346: reads the map of Gran Turismo 4's GT Mode, 16 pictures side by side in one file.
//
// The file ("gpb2") begins with a list of names and places. A picture ("Tex1") has a list of what the
// PS2 copies to its video memory: here the pixels, a byte each, and their 256 colours.

#include <algorithm>
#include <array>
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

// The mean of `radius` pixels to both sides, along a line of `count` pixels that are `step` bytes apart.
void Blur(u8* line, std::size_t count, std::size_t step, int radius, std::vector<u8>& copy) {
    copy.resize(count);
    for (std::size_t i = 0; i < count; ++i) copy[i] = line[i * step];
    const int last = static_cast<int>(count) - 1;
    const auto at = [&](int i) { return static_cast<int>(copy[std::clamp(i, 0, last)]); };
    int sum = 0;
    for (int i = -radius; i <= radius; ++i) sum += at(i);
    for (int i = 0; i <= last; ++i) {
        line[i * step] = static_cast<u8>((sum + radius) / (2 * radius + 1));
        sum += at(i + radius + 1) - at(i - radius);
    }
}

// Beside the map: the map mirrored at its edges and blurred. The map's outermost pixels fade into it.
void DrawSides(Picture& picture) {
    const auto pixel = [](Picture& p, u32 x, u32 y) { return &p.pixels[(y * p.width + x) * 3]; };
    Picture sides = picture;
    for (u32 y = 0; y < kMapHeight; ++y) {
        for (u32 x = 0; x < kLeft; ++x) {
            std::copy_n(pixel(picture, 2 * kLeft - 1 - x, y), 3, pixel(sides, x, y));
            std::copy_n(pixel(picture, kLeft + kMapWidth - 1 - x, y), 3, pixel(sides, kLeft + kMapWidth + x, y));
        }
    }
    constexpr int kRadius = 24;
    std::vector<u8> copy;
    for (int pass = 0; pass < 3; ++pass) {
        for (u32 c = 0; c < 3; ++c) {
            for (u32 y = 0; y < kMapHeight; ++y) Blur(pixel(sides, 0, y) + c, kWidth, 3, kRadius, copy);
            for (u32 x = 0; x < kWidth; ++x) Blur(pixel(sides, x, 0) + c, kMapHeight, kWidth * 3, kRadius, copy);
        }
    }
    constexpr u32 kFade = 48;
    for (u32 y = 0; y < kMapHeight; ++y) {
        for (u32 x = 0; x < kLeft + kFade; ++x) {
            const u32 map = x < kLeft ? 0 : x - kLeft + 1; // how much of the map, of kFade
            for (const u32 at : {x, kWidth - 1 - x}) {
                u8* const out = pixel(picture, at, y);
                const u8* const side = pixel(sides, at, y);
                for (u32 c = 0; c < 3; ++c) out[c] = static_cast<u8>((out[c] * map + side[c] * (kFade - map) + kFade / 2) / kFade);
            }
        }
    }
}

} // namespace

Picture ReadMap(std::span<const u8> file) {
    if (std::memcmp(Part(file, 0, 4).data(), "gpb2", 4)) throw std::runtime_error{"it is no file of GT4's menus"};
    Picture picture{kWidth, kMapHeight, std::vector<u8>(std::size_t{kWidth} * kMapHeight * 3)};
    for (u32 i = 0; i < kColumns * kRows; ++i) {
        const auto tile = Find(file, "image/gtmode/map/2005map" + std::to_string(i + 1) + ".png");
        DrawTile(tile, picture, kLeft + i % kColumns * kTileWidth, i / kColumns * kTileHeight);
    }
    DrawSides(picture);
    return picture;
}

} // namespace Gt4Map
