// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>

namespace Common {

/// FEAT-SGT-082 (SHADGT_BINDLESS=1; off by default): the native renderer's bindless mode. Shaders
/// read every buffer through a per-stage table of device addresses and every picture and sampler
/// through one persistent descriptor heap; draws pass one table address per stage instead of
/// descriptor sets. Read once.
inline bool BindlessOn() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_BINDLESS");
        return v && v[0] == '1';
    }();
    return on;
}

/// FEAT-SGT-082 diagnosis (SHADGT_BINDLESS_DUMP=1; off by default): every bindless module is
/// written once to shadgt-bindless-dump\ next to the game, for spirv-val.
inline bool BindlessDumpOn() {
    static const bool on = [] {
        const char* v = std::getenv("SHADGT_BINDLESS_DUMP");
        return v && v[0] == '1';
    }();
    return on;
}
} // namespace Common