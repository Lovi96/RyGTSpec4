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

constexpr u32 kWidth = 2560, kHeight = 1440;

/// The whole map of GT4's GT Mode, from the bytes of its projects\gtmode\<region>\TopRoot.gpb. The map has 4:3
/// and the picture 16:9, like the screen: it is wider than it should be, which showing a part of it undoes.
/// Throws std::runtime_error for any other file.
Picture ReadMap(std::span<const u8> file);

} // namespace Gt4Map
