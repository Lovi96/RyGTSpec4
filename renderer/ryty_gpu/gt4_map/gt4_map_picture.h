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

constexpr u32 kWidth = 1920, kHeight = 1080;

/// The map of GT4's GT Mode, from the bytes of its projects\gtmode\<region>\TopRoot.gpb. The map has 4:3
/// and GT7's menus 16:9: it is enlarged to their width, and loses as much at the top as at the bottom.
/// Throws std::runtime_error for any other file.
Picture ReadMap(std::span<const u8> file);

} // namespace Gt4Map
