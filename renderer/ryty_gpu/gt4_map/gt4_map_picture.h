// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <vector>

#include "common/types.h"

namespace Gt4Map {

/// Three bytes (red, green, blue) a pixel, row by row.
struct Picture {
    u32 width = 0, height = 0;
    std::vector<u8> pixels;
};

/// GT4's map has 4:3 and GT7's menus 16:9: the map is in the middle of the picture, from kLeft on.
constexpr u32 kMapWidth = 1440, kMapHeight = 1080, kWidth = 1920, kLeft = (kWidth - kMapWidth) / 2;

/// The map of GT4's GT Mode, from the bytes of its projects\gtmode\<region>\TopRoot.gpb, with its sides
/// continued to 16:9. Throws std::runtime_error for any other file.
Picture ReadMap(std::span<const u8> file);

} // namespace Gt4Map
