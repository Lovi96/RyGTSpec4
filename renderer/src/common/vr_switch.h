// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdlib>

#include "common/read_once.h"

namespace Common {

/// FEAT-GT7-300: SHADGT_VR=1 was asked for. The renderer's paths for draws that come again (bindless and
/// recognised draws, PERF-GT7-318; state versions, kept passes, buffer plans, lean tracking, the command
/// thread's lead) are off by default then: a race in a headset has its own ways for the same work (an eye's
/// repeated and joined draws, remembered choices, pictures changed under a draw as it is bound), which were
/// written for and measured with descriptor sets. Each switch given by hand still counts.
inline bool VrAsked() {
    static constinit ReadOnce<bool> asked_once;
    return asked_once([] {
        const char* const env = std::getenv("SHADGT_VR");
        return env && env[0] == '1';
    });
}

} // namespace Common
