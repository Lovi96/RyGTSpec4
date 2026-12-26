// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace ImGui::CompileNotice {

/// A small "Compiling shaders" notice with a spinner while shaders new to this session are
/// translated or their pipelines built (FIX-SGT-411, Vulkan::g_new_shader_work), whether the game
/// waits for them or runs on (FIX-SGT-480). Work served from the caches shows nothing.
/// FIX-GT7-100: when the game shows no new frame for half a second meanwhile (a load, a draw
/// waiting for its pipeline), the last frame is shown again under the notice, so a long first load
/// doesn't look like a crash. SHADGT_COMPILE_NOTICE=0 turns the notice off.
/// FEAT-GT7-340: it also tells how far the conversion of GT4's menu music is (RygtMusicNotice).
void Register();
void Unregister();

} // namespace ImGui::CompileNotice
