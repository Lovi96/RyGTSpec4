// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "ryty_gpu/ryty_dlss_timing.h"
#include "common/diagnostics.h"
#include "common/debug.h"
#include "common/frame_queue_trace.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/perf_monitor.h"
#include "common/singleton.h"
#include "core/debug_state.h"
#include "core/devtools/layer.h"
#include "core/emulator_settings.h"
#include "core/libraries/system/systemservice.h"
#include "imgui/friends_layer.h"
#include "imgui/invitation_prompt_layer.h"
#include "imgui/notifications_layer.h"
#include "imgui/renderer/imgui_core.h"
#include "imgui/renderer/imgui_impl_vulkan.h"
#include "imgui/compile_notice_layer.h" // FIX-GT7-100
#include "imgui/trophy_toast_layer.h"
#include "imgui/shadnet_notifications_layer.h"
#include "sdl_window.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderdoc.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/readback_pixels.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_ui_hires.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#ifdef RYTY_GPU
#include "ryty_gpu/gt7_menu_layout.h"
#include "video_core/renderer_vulkan/vk_rasterizer_native.h"
#endif
#include "video_core/texture_cache/image.h"

#include <algorithm>
#include <deque>
#include <thread>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <span>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>
#include <sstream>
#include <system_error>
#include <vector>
#include <imgui.h>
#include <stb_image_write.h>
#include <vk_mem_alloc.h>
#include "ryty_gpu/ryty_upscale.h"
#include "ryty_gpu/ryty_diag.h"
#include "ryty_gpu/ryty_fsr3.h"
#include "ryty_gpu/ryty_vr.h"
#include "ryty_gpu/ryty_upscaler_status.h"

namespace Vulkan {

#ifdef RYTY_GPU
bool RytyGtsInRace();
#endif

bool CanBlitToSwapchain(const vk::PhysicalDevice physical_device, vk::Format format) {
    const vk::FormatProperties props{physical_device.getFormatProperties(format)};
    return static_cast<bool>(props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitDst);
}

[[nodiscard]] vk::ImageSubresourceLayers MakeImageSubresourceLayers() {
    return vk::ImageSubresourceLayers{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlit(s32 frame_width, s32 frame_height, s32 dst_width,
                                          s32 dst_height, s32 offset_x, s32 offset_y) {
    return vk::ImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            std::array{
                vk::Offset3D{
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = frame_width,
                    .y = frame_height,
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            std::array{
                vk::Offset3D{
                    .x = offset_x,
                    .y = offset_y,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = offset_x + dst_width,
                    .y = offset_y + dst_height,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlitStretch(s32 frame_width, s32 frame_height,
                                                 s32 swapchain_width, s32 swapchain_height) {
    return MakeImageBlit(frame_width, frame_height, swapchain_width, swapchain_height, 0, 0);
}

#ifdef RYTY_GPU
float RytyDisplayAspect(); // ryty_game_patch.cpp (GTS-009)
bool RytyGt7RacePaused();
bool RytyRaceRunning();     // GAME-006: from the race's countdown to its finish, not while paused
bool RytyRaceStartSignal(); // GAME-006: a hook reads that state
#endif

// GTS-009: with a widened camera (GPU.aspect_ratio) the game's 16:9 picture is stretched over the
// whole window instead of being shown between black bars.
static bool StretchToWindow() {
#ifdef RYTY_GPU
    static const bool stretch = RytyDisplayAspect() > 0.0f;
    return stretch;
#else
    return false;
#endif
}

// GT7-UW: the HUD's pieces, which the F7 editor moves and resizes over the stretched picture.
// src: where the piece is in the 16:9 HUD (0..1); dst: where it goes on the output (0..1), once
// placed (until then it stays where the centred HUD has it). Kept in
// user\custom_configs\hud_layout.ini beside the game.
namespace {
struct HudPiece {
    std::string name;
    float src[4];
    bool placed = false;
    float dst[4]{};
};

struct HudLayoutState {
    std::mutex mutex;
    std::vector<HudPiece> pieces;
    bool loaded = false;
    bool editing = false;
    bool capture_areas = false; ///< the editor moves the pieces' areas in the HUD instead
};

HudLayoutState& HudLayout() {
    static HudLayoutState state;
    return state;
}

// The pieces of GT7's race HUD (in pixels of its 1920x1080 picture).
std::vector<HudPiece> DefaultHudPieces() {
    const auto piece = [](const char* name, float x, float y, float w, float h) {
        return HudPiece{name, {x / 1920.0f, y / 1080.0f, w / 1920.0f, h / 1080.0f}};
    };
    auto lap = piece("Lap", 10, 20, 410, 115);
    auto lap_time = piece("Lap time", 600, 170, 720, 135);
    auto course_map = piece("Course map", 1560, 790, 360, 290);
#ifdef RYTY_GPU
    // FIX-GT7-281: A-9 keeps the trophies and best time visible after its title fades.
    // Keep the complete row and title together, ending before the track map and countdown.
    const bool gt7_tall = Common::IsGt7() && Gt7MenuLayout::Is16By10(RytyDisplayAspect());
    if (gt7_tall) {
        // FIX-GT7-866: Drift Points grows down to row 408. Keep it above the
        // countdown at 420 and move SCORE with the course map below it.
        lap = piece("Lap", 10, 0, 410, 150);
        lap_time = piece("Lap time", 370, 150, 1050, 264);
        course_map = piece("Course map", 1560, 730, 360, 350);
    }
#endif
    std::vector<HudPiece> pieces{
        // FEAT-SGT-201: Lap takes in the whole POSITION / LAP block and Track map the whole map
        // (1440..1880 wide), so a piece moved on a taller screen isn't split.
        lap,
        // FIX-SGT-236: with the row above the lap time (the trophies of the event's targets and
        // BEST RECORD, 610..1300 at 180..212) and the BEST and gap flags on both sides of it. Moved
        // to the top edge without that row, the lap time landed on it at 16:10 (the band's 60
        // lines are the distance between the two) and hid "5th", "8th" and half of BEST RECORD.
        lap_time,
        piece("Track map", 1420, 5, 500, 300),
        piece("Position", 1670, 310, 250, 200),
        piece("Race time", 5, 990, 250, 90),
        // FEAT-SGT-201: "AUTO DRIVE" above it too. FIX-SGT-236: and the large gauges of the
        // bumper view, which start at 710 and reach 1395; a piece from 880 cut them in two.
        piece("Dashboard", 235, 700, 1185, 380),
        course_map,
    };
#ifdef RYTY_GPU
    // FIX-GT7-288: the challenge title lifts the player row with the upper strip.
    // Anchor the complete standings column when the title disappears or GT7 pauses.
    // FIX-GT7-290: a numeric gap extends to x=361, past the placeholder at x=340.
    if (gt7_tall) {
        // FIX-GT7-308: the separator below third place reaches the left screen edge.
        pieces.push_back(piece("Standings", 0, 150, 370, 540));
        // FIX-GT7-866: the flags slide above the timer and across the lap
        // counter. Join the three areas without overlapping their F7 handles.
        pieces.push_back(piece("Drift flags", 420, 0, 1000, 150));
    }
#endif
    return pieces;
}

std::filesystem::path HudLayoutPath() {
    return std::filesystem::path{Common::FS::GetUserPath(Common::FS::PathType::UserDir)} /
           "custom_configs" / "hud_layout.ini";
}

void LoadHudLayout(HudLayoutState& state) {
    state.loaded = true;
    state.pieces = DefaultHudPieces();
    std::ifstream file(HudLayoutPath());
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        // name|sx sy sw sh|placed dx dy dw dh
        const size_t bar1 = line.find('|');
        const size_t bar2 = bar1 == std::string::npos ? bar1 : line.find('|', bar1 + 1);
        if (bar2 == std::string::npos) {
            continue;
        }
        const std::string name = line.substr(0, bar1);
        for (auto& piece : state.pieces) {
            if (piece.name != name) {
                continue;
            }
            std::istringstream src(line.substr(bar1 + 1, bar2 - bar1 - 1));
            std::istringstream dst(line.substr(bar2 + 1));
            float s[4];
            int placed = 0;
            float d[4];
            if (dst >> placed >> d[0] >> d[1] >> d[2] >> d[3]) {
                piece.placed = placed != 0;
                std::copy(std::begin(d), std::end(d), piece.dst);
            }
            if (src >> s[0] >> s[1] >> s[2] >> s[3]) {
#ifdef RYTY_GPU
                // FIX-GT7-866: F7 also saves untouched areas. Keep the new bounds
                // for old defaults, preserving placed widgets and edited areas.
                const auto matches = [&](float x, float y, float w, float h) {
                    return std::abs(s[0] * 1920 - x) < 0.01f && std::abs(s[1] * 1080 - y) < 0.01f &&
                           std::abs(s[2] * 1920 - w) < 0.01f && std::abs(s[3] * 1080 - h) < 0.01f;
                };
                if (!piece.placed && Common::IsGt7() && Gt7MenuLayout::Is16By10(RytyDisplayAspect()) &&
                    ((name == "Lap" && matches(10, 20, 410, 115)) ||
                     (name == "Lap time" &&
                      (matches(440, 160, 980, 210) || matches(600, 170, 720, 135))) ||
                     (name == "Course map" && matches(1560, 790, 360, 290)))) {
                    continue;
                }
#endif
                std::copy(std::begin(s), std::end(s), piece.src);
            }
        }
    }
}

void SaveHudLayout(const HudLayoutState& state) {
    std::error_code error;
    std::filesystem::create_directories(HudLayoutPath().parent_path(), error);
    std::ofstream file(HudLayoutPath());
    file << "# The HUD layout of the F7 editor: name|area in the 16:9 HUD|placed, place on the "
            "screen (0..1)\n";
    for (const auto& piece : state.pieces) {
        file << piece.name << '|' << piece.src[0] << ' ' << piece.src[1] << ' ' << piece.src[2]
             << ' ' << piece.src[3] << '|' << (piece.placed ? 1 : 0) << ' ' << piece.dst[0] << ' '
             << piece.dst[1] << ' ' << piece.dst[2] << ' ' << piece.dst[3] << '\n';
    }
}

// Where a piece shows on the output: its place, or where the centred HUD has it.
// Where the centred 16:9 HUD is on an output of this shape (0..1 of it): x0, x1, y0, y1. On a
// wider screen it spans the height; on a taller one (FIX-SGT-200: 16:10, 4:3) the width.
std::array<float, 4> HudSpan(float width, float height) {
    const float across = width > 0.0f ? std::min(1.0f, height * 16.0f / 9.0f / width) : 1.0f;
    const float down = height > 0.0f ? std::min(1.0f, width * 9.0f / 16.0f / height) : 1.0f;
    return {0.5f - across / 2.0f, 0.5f + across / 2.0f, 0.5f - down / 2.0f, 0.5f + down / 2.0f};
}

// Where a part of the 16:9 HUD (src, 0..1 of it) shows inside the centred HUD's span.
std::array<float, 4> HudAreaRect(const float src[4], const std::array<float, 4>& span) {
    const float width = span[1] - span[0];
    const float height = span[3] - span[2];
    return {span[0] + src[0] * width, span[2] + src[1] * height, src[2] * width,
            src[3] * height};
}

std::array<float, 4> HudPieceRect(const HudPiece& piece, const std::array<float, 4>& span) {
    if (piece.placed) {
        return {piece.dst[0], piece.dst[1], piece.dst[2], piece.dst[3]};
    }
    auto rect = HudAreaRect(piece.src, span);
    // FEAT-SGT-201: on a screen taller than 16:9 the race view is taller too (FEAT-GT7-202), so
    // the pieces go out to the edges: those in the HUD's top half to the top, the rest to the
    // bottom, at their 16:9 size. What isn't a piece stays in the centred 16:9 band.
    if (span[2] > 0.0f) {
        const float centre = piece.src[1] + piece.src[3] / 2.0f;
        rect[1] += centre < 0.5f ? -span[2] : 1.0f - span[3];
    }
    return rect;
}
// FIX-SGT-236: whether the HUD's pieces are shown apart now (placed with F7, or at the edges of
// a taller screen). The pause menu draws a whole-screen interface into the same HUD layer, and
// pieces shown apart took their share of it along; the shader guessed that state from two points
// of the HUD's picture (FEAT-SGT-201), which the rear-view mirror, a competitor's label or the
// large gauges can cover too. GT7's race state says it directly: the race runs from its
// countdown to its finish, and not while paused (GAME-006). Outside it no piece is shown apart
// and the shader's two spots decide whether the HUD is an overlay (FEAT-SGT-201: the pause
// menu's dimming reaches the edges, the pre-race page's bar goes to the top). Without that hook
// (SHADGT_RACE_START_SIGNAL=0) the shader's probe decides alone, as before.
bool HudPiecesApart() {
#ifdef RYTY_GPU
    return !RytyRaceStartSignal() || RytyRaceRunning();
#else
    return true;
#endif
}

bool HudOverlayProbe() {
#ifdef RYTY_GPU
    return !RytyRaceStartSignal();
#else
    return true;
#endif
}
} // namespace

// GT7-UW: F7 shows the HUD pieces as boxes over the picture: drag one to move it, drag its
// corner to resize it (keeping its shape). "Edit areas" moves the boxes' areas in the HUD
// instead (when a piece is cut off or takes in too much).
static void DrawHudEditor(ImVec2 origin, ImVec2 size) {
    auto& layout = HudLayout();
    std::scoped_lock lock{layout.mutex};
    if (!layout.loaded) {
        LoadHudLayout(layout);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F7, false)) {
        layout.editing = !layout.editing;
    }
    if (!layout.editing || size.x <= 0.0f || size.y <= 0.0f) {
        return;
    }
    const auto span = HudSpan(size.x, size.y);
    auto* draw = ImGui::GetWindowDrawList();
    const ImGuiIO& io = ImGui::GetIO();
    // The centred HUD's outline.
    draw->AddRect(ImVec2{origin.x + span[0] * size.x, origin.y + span[2] * size.y},
                  ImVec2{origin.x + span[1] * size.x, origin.y + span[3] * size.y},
                  IM_COL32(255, 255, 255, 60));
    constexpr float handle = 16.0f;
    for (size_t i = 0; i < layout.pieces.size(); ++i) {
        auto& piece = layout.pieces[i];
        // The box: the piece on screen, or (editing areas) its area in the centred HUD.
        std::array<float, 4> rect;
        if (layout.capture_areas) {
            rect = HudAreaRect(piece.src, span);
        } else {
            rect = HudPieceRect(piece, span);
        }
        const ImVec2 p0{origin.x + rect[0] * size.x, origin.y + rect[1] * size.y};
        const ImVec2 p1{p0.x + rect[2] * size.x, p0.y + rect[3] * size.y};
        const ImU32 colour = layout.capture_areas ? IM_COL32(255, 200, 40, 230)
                                                  : IM_COL32(60, 200, 255, 230);
        draw->AddRectFilled(p0, p1, layout.capture_areas ? IM_COL32(255, 200, 40, 30)
                                                         : IM_COL32(60, 200, 255, 30));
        draw->AddRect(p0, p1, colour, 0.0f, 0, 2.0f);
        draw->AddText(ImVec2{p0.x + 4, p0.y + 2}, colour, piece.name.c_str());
        draw->AddTriangleFilled(ImVec2{p1.x, p1.y - handle}, p1, ImVec2{p1.x - handle, p1.y},
                                colour);
        ImGui::PushID(static_cast<int>(i));
        // FIX-GT7-285: the corner must get the click before the overlapping move hitbox.
        ImGui::SetCursorScreenPos(ImVec2{p1.x - handle, p1.y - handle});
        ImGui::InvisibleButton("size", ImVec2{handle, handle});
        const bool sizing = ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left);
        // Moving.
        ImGui::SetCursorScreenPos(p0);
        ImGui::InvisibleButton("move", ImVec2{std::max(p1.x - p0.x, 4.0f),
                                              std::max(p1.y - p0.y, 4.0f)});
        const bool moving = ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left);
        if (moving || sizing) {
            const float dx = io.MouseDelta.x / size.x;
            const float dy = io.MouseDelta.y / size.y;
            if (layout.capture_areas) {
                const float width = span[1] - span[0];
                const float height = span[3] - span[2]; // FIX-SGT-200
                if (moving) {
                    piece.src[0] = std::clamp(piece.src[0] + dx / width, 0.0f, 1.0f - piece.src[2]);
                    piece.src[1] = std::clamp(piece.src[1] + dy / height, 0.0f, 1.0f - piece.src[3]);
                } else {
                    // A placed piece keeps its scale: its box on the screen grows with its area.
                    const float scale_x = piece.dst[2] / std::max(piece.src[2], 0.001f);
                    const float scale_y = piece.dst[3] / std::max(piece.src[3], 0.001f);
                    piece.src[2] = std::clamp(piece.src[2] + dx / width, 0.01f, 1.0f - piece.src[0]);
                    piece.src[3] = std::clamp(piece.src[3] + dy / height, 0.01f, 1.0f - piece.src[1]);
                    if (piece.placed) {
                        piece.dst[2] = std::min(piece.src[2] * scale_x, 1.0f - piece.dst[0]);
                        piece.dst[3] = std::min(piece.src[3] * scale_y, 1.0f - piece.dst[1]);
                    }
                }
            } else {
                if (!piece.placed) {
                    piece.placed = true;
                    std::copy(rect.begin(), rect.end(), piece.dst);
                }
                if (moving) {
                    piece.dst[0] = std::clamp(piece.dst[0] + dx, 0.0f, 1.0f - piece.dst[2]);
                    piece.dst[1] = std::clamp(piece.dst[1] + dy, 0.0f, 1.0f - piece.dst[3]);
                } else {
                    const float shape = piece.dst[3] / std::max(piece.dst[2], 0.001f);
                    piece.dst[2] = std::clamp(piece.dst[2] + dx, 0.02f, 1.0f - piece.dst[0]);
                    piece.dst[3] = std::min(piece.dst[2] * shape, 1.0f - piece.dst[1]);
                }
            }
        }
        ImGui::PopID();
    }
    // The controls.
    ImGui::SetNextWindowPos(ImVec2{origin.x + size.x * 0.5f, origin.y + size.y * 0.42f},
                            ImGuiCond_Appearing, ImVec2{0.5f, 0.5f});
    ImGui::SetNextWindowBgAlpha(0.85f);
    if (ImGui::Begin("HUD layout (F7)", nullptr,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse |
                         ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::TextUnformatted("Drag a box to move it, its corner to resize it.");
        ImGui::Checkbox("Edit areas (what each box takes from the HUD)", &layout.capture_areas);
        if (ImGui::Button("Save")) {
            SaveHudLayout(layout);
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset all")) {
            layout.pieces = DefaultHudPieces();
        }
        ImGui::SameLine();
        if (ImGui::Button("Close")) {
            SaveHudLayout(layout);
            layout.editing = false;
        }
    }
    ImGui::End();
    // FIX-GT7-283: the game can hide the system cursor while the HUD editor needs it.
    // The camera and controller overlays have already set their own cursor request this frame.
    if (Common::IsGt7() && layout.editing) {
        ImGui::GetIO().MouseDrawCursor = true;
    }
}

static vk::Rect2D FitImage(s32 frame_width, s32 frame_height, s32 swapchain_width,
                           s32 swapchain_height) {
    float frame_aspect = static_cast<float>(frame_width) / frame_height;
    float swapchain_aspect = static_cast<float>(swapchain_width) / swapchain_height;

    u32 dst_width = swapchain_width;
    u32 dst_height = swapchain_height;

    if (frame_aspect > swapchain_aspect) {
        dst_height = static_cast<s32>(swapchain_width / frame_aspect);
    } else {
        dst_width = static_cast<s32>(swapchain_height * frame_aspect);
    }

    const s32 offset_x = (swapchain_width - dst_width) / 2;
    const s32 offset_y = (swapchain_height - dst_height) / 2;

    return vk::Rect2D{{offset_x, offset_y}, {dst_width, dst_height}};
}

[[nodiscard]] vk::ImageBlit MakeImageBlitFit(s32 frame_width, s32 frame_height, s32 swapchain_width,
                                             s32 swapchain_height) {
    const auto& dst_rect = FitImage(frame_width, frame_height, swapchain_width, swapchain_height);

    return MakeImageBlit(frame_width, frame_height, dst_rect.extent.width, dst_rect.extent.height,
                         dst_rect.offset.x, dst_rect.offset.y);
}

enum class ScreenshotKind : u8 {
    GameOnly,
    WithOverlays,
};

struct ScreenshotReadback {
    ScreenshotKind kind{};
    std::vector<std::filesystem::path> paths{};
    VideoCore::Buffer buffer;
    u32 width{};
    u32 height{};
    vk::Format format{};
    bool hdr_encoded{};
    bool recorder{}; // DIAG-127: a frame for the flight recorder only (counted while in flight)

    ScreenshotReadback(const Instance& instance, ScreenshotKind kind_,
                       std::vector<std::filesystem::path> paths_, const u32 width_,
                       const u32 height_, const vk::Format format_, const bool hdr_encoded_)
        : kind{kind_}, paths{std::move(paths_)},
          buffer{instance, 0, static_cast<u64>(width_) * static_cast<u64>(height_) * 4,
                 VideoCore::MemoryType::HostCached},
          width{width_}, height{height_}, format{format_}, hdr_encoded{hdr_encoded_} {}
};

static std::string SanitizeFilenameComponent(std::string value) {
    for (char& c : value) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isalnum(uc) && c != '_' && c != '-') {
            c = '_';
        }
    }
    if (value.empty()) {
        return "UNKNOWN";
    }
    return value;
}

static std::vector<std::filesystem::path> BuildScreenshotPaths(const ScreenshotKind kind,
                                                               const u32 count) {
    static std::atomic<u64> screenshot_sequence{0};
    std::vector<std::filesystem::path> paths{};
    if (count == 0) {
        return paths;
    }

    // Paths requested over IPC come first; the rest get generated names.
    {
        paths = VideoCore::TakeRequestedScreenshotPaths(count, kind == ScreenshotKind::GameOnly
            ? VideoCore::ScreenshotRequest::GameOnly : VideoCore::ScreenshotRequest::WithOverlays);
        for (const auto& path : paths) {
            std::error_code ec{};
            std::filesystem::create_directories(path.parent_path(), ec);
        }
        if (paths.size() == count) {
            return paths;
        }
    }

    const auto& screenshots_dir = Common::FS::GetUserPath(Common::FS::PathType::ScreenshotsDir);
    std::filesystem::create_directories(screenshots_dir);

    const auto game_id =
        SanitizeFilenameComponent(std::string(Common::ElfInfo::Instance().GameSerial()));
    const auto now = std::chrono::system_clock::now();
    const auto now_time = std::chrono::system_clock::to_time_t(now);
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() %
        1000;

    std::tm local_tm{};
#ifdef _WIN32
    localtime_s(&local_tm, &now_time);
#else
    localtime_r(&now_time, &local_tm);
#endif

    std::ostringstream stamp;
    stamp << std::put_time(&local_tm, "%Y%m%d_%H%M%S") << '_' << std::setw(3) << std::setfill('0')
          << ms;

    const char* suffix = kind == ScreenshotKind::GameOnly ? "game" : "hud";
    const auto generated = count - static_cast<u32>(paths.size());
    const auto first_sequence = screenshot_sequence.fetch_add(generated, std::memory_order_relaxed);

    paths.reserve(count);
    const auto stamp_str = stamp.str();
    for (u32 i = 0; i < generated; ++i) {
        paths.emplace_back(screenshots_dir / fmt::format("{}_{}_{}_{:06}.png", game_id, stamp_str,
                                                         suffix, first_sequence + i));
    }

    return paths;
}

#ifdef RYTY_GPU
// GTS-015, ryty_gpu/gts_replay_video.cpp
extern "C" bool RytyReplayVideoWanted();
extern "C" int RytyVideoExportState(int* seconds); // GTS-019
extern "C" void RytyReplayVideoFrame(const u8* pixels, u32 width, u32 height, vk::Format format,
                                     bool hdr_encoded);
#endif

static void CopyImageToReadback(const vk::CommandBuffer& cmdbuf, const vk::Image image,
                                const vk::ImageLayout layout, ScreenshotReadback& readback) {
    const vk::BufferImageCopy copy_region = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource =
            {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {readback.width, readback.height, 1},
    };
    cmdbuf.copyImageToBuffer(image, layout, readback.buffer.Handle(), copy_region);
}

static bool ConvertReadbackToRgba8(const ScreenshotReadback& readback, std::vector<u8>& out_rgba) {
    const u64 pixel_count = static_cast<u64>(readback.width) * static_cast<u64>(readback.height);
    const u64 byte_size = pixel_count * 4;
    if (readback.buffer.mapped_data.size() < byte_size) {
        LOG_ERROR(Render_Vulkan, "Screenshot readback buffer size mismatch (have {}, need {})",
                  readback.buffer.mapped_data.size(), byte_size);
        return false;
    }

    const auto src =
        std::span<const u8>{readback.buffer.mapped_data.data(), static_cast<size_t>(byte_size)};
    out_rgba.resize(static_cast<size_t>(byte_size));

    if (!ConvertReadbackPixels(src, out_rgba, readback.format, readback.hdr_encoded,
                               ReadbackOrder::Rgba)) {
        LOG_WARNING(Render_Vulkan, "Unsupported screenshot format: {}", vk::to_string(readback.format));
        return false;
    }
    return true;
}

static bool WritePng(const std::filesystem::path& path, const std::span<const u8> rgba,
                     const u32 width, const u32 height) {
    Common::FS::IOFile file(path, Common::FS::FileAccessMode::Create);
    if (!file.IsOpen()) {
        return false;
    }

    auto callback = [](void* context, void* data, int size) {
        const auto* f = static_cast<Common::FS::IOFile*>(context);
        f->WriteRaw<u8>(data, size);
    };
    return stbi_write_png_to_func(callback, &file, width, height, 4, rgba.data(), 0);
}

#if defined(_WIN32) && !defined(NDEBUG)
extern "C" __declspec(dllimport) short __stdcall GetAsyncKeyState(int key);
#endif

// DIAG-125 (SHADGT_FLASH_WATCH=1): every game frame is read back; a frame much brighter than the
// one before it (GT Sport's one white frame after a car is picked) is saved with its neighbour.
// SHADGT_FLASH_WATCH=2 watches only what reaches the screen (no read-back of the game's frames,
// which changes the timing on the draw queue).
// DIAG-137: game frames prepared for the screen, in recording order (frame boundaries for the
// per-frame draw sets, SHADGT_LOG_DRAW_SET=2).
std::atomic<u64> g_prepared_frames{0};

#ifndef NDEBUG
static int FlashWatchMode() {
    static const int mode = [] {
        const char* env = Common::DiagEnv("SHADGT_FLASH_WATCH");
        return env ? std::atoi(env) : 0;
    }();
    return mode;
}
static bool FlashWatchEnabled() {
    return FlashWatchMode() == 1;
}
static bool FlashWatchScreen() {
    return FlashWatchMode() != 0;
}

static void CheckFlashFrame(const ScreenshotReadback& readback) {
    // Separate history for the game's frames and for what reaches the screen.
    const size_t k = readback.kind == ScreenshotKind::WithOverlays ? 1 : 0;
    static std::vector<u8> previous_frames[2];
    static double previous_means[2] = {-1.0, -1.0};
    static u32 saved = 0;
    auto& previous = previous_frames[k];
    auto& previous_mean = previous_means[k];
    std::vector<u8> rgba;
    if (!ConvertReadbackToRgba8(readback, rgba)) {
        return;
    }
#ifdef _WIN32
    // DIAG-127 flight recorder (SHADGT_FLASH_WATCH=3): the last 240 frames that reached the
    // screen, at a quarter of their size, are kept; F10 saves them all to
    // user\screenshots\recorder_<time>\ (numbered, oldest first).
    if (k == 1 && (FlashWatchMode() == 3 || FlashWatchMode() == 4)) {
        struct Small {
            u32 w, h;
            std::vector<u8> px;
        };
        static std::deque<Small> ring;
        Small small{readback.width / 4, readback.height / 4, {}};
        small.px.resize(size_t(small.w) * small.h * 4);
        for (u32 y = 0; y < small.h; ++y) {
            const u8* src = rgba.data() + (size_t(y) * 4 * readback.width) * 4;
            u8* dst = small.px.data() + size_t(y) * small.w * 4;
            for (u32 x = 0; x < small.w; ++x) {
                std::memcpy(dst + x * 4, src + size_t(x) * 4 * 4, 4);
                dst[x * 4 + 3] = 255;
            }
        }
        // SHADGT_FLASH_WATCH=4: every frame is written as it comes, to recorder_all_<time>\, for
        // scripted runs.
        static const bool write_all = [] {
            const char* env = Common::DiagEnv("SHADGT_FLASH_WATCH");
            return env && std::atoi(env) == 4;
        }();
        if (write_all) {
            static const auto all_dir = [] {
                const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count();
                auto dir = Common::FS::GetUserPath(Common::FS::PathType::ScreenshotsDir) /
                           fmt::format("recorder_all_{}", stamp);
                std::filesystem::create_directories(dir);
                return dir;
            }();
            static u32 frame = 0;
            WritePng(all_dir / fmt::format("{:05}.png", frame++), small.px, small.w, small.h);
            return;
        }
        ring.push_back(std::move(small));
        if (ring.size() > 240) {
            ring.pop_front();
        }
        if (GetAsyncKeyState(0x79 /* F10 */) & 1) {
            const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();
            const auto dir = Common::FS::GetUserPath(Common::FS::PathType::ScreenshotsDir) /
                             fmt::format("recorder_{}", stamp);
            std::filesystem::create_directories(dir);
            // DIAG-127: written as uncompressed BMPs on a thread of their own (240 PNGs took 25 s
            // on the present thread, which stalled the game while frames piled up).
            std::thread([frames = std::deque<Small>(ring), dir] {
                u32 n = 0;
                for (const auto& f : frames) {
                    const auto path = dir / fmt::format("{:03}.bmp", n++);
                    Common::FS::IOFile file(path, Common::FS::FileAccessMode::Create);
                    if (!file.IsOpen()) continue;
                    auto callback = [](void* context, void* data, int size) {
                        static_cast<Common::FS::IOFile*>(context)->WriteRaw<u8>(data, size);
                    };
                    stbi_write_bmp_to_func(callback, &file, int(f.w), int(f.h), 4, f.px.data());
                }
                LOG_WARNING(Render_Vulkan, "DIAG-127: saved the last {} frames to {}", n,
                            dir.string());
            }).detach();
        }
        return;
    }
#endif
    u64 sum = 0, count = 0;
    for (size_t i = 0; i + 3 < rgba.size(); i += 4 * 37) {
        sum += rgba[i] + rgba[i + 1] + rgba[i + 2];
        count += 3;
    }
    const double mean = count ? double(sum) / double(count) : 0.0;
    if (previous_mean >= 0.0 && mean > previous_mean + 50.0 && mean > 150.0 && saved < 20) {
        ++saved;
        const auto dir = Common::FS::GetUserPath(Common::FS::PathType::ScreenshotsDir);
        std::filesystem::create_directories(dir);
        const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
        const char* where = k ? "screen" : "game";
        WritePng(dir / fmt::format("flash_{}_{}_{}_before.png", saved, where, stamp), previous,
                 readback.width, readback.height);
        WritePng(dir / fmt::format("flash_{}_{}_{}_white.png", saved, where, stamp), rgba,
                 readback.width, readback.height);
        LOG_WARNING(Render_Vulkan, "DIAG-125: flash {} on the {}: brightness {:.0f} after {:.0f}",
                    saved, where, mean, previous_mean);
    }
    previous_mean = mean;
    previous = std::move(rgba);
}
#else
static constexpr int FlashWatchMode() { return 0; }
static constexpr bool FlashWatchEnabled() { return false; }
static constexpr bool FlashWatchScreen() { return false; }
#endif

// DIAG-127: the flight recorder's frames read back and not yet handled. Each is a buffer the
// size of the screen (29 MB at 5120x1440); taking one every frame while the previous ones were
// still waiting ran the GPU out of memory (ErrorOutOfDeviceMemory on the present thread), so a
// frame is skipped while 3 are in flight.
static std::atomic<int> g_recorder_in_flight{0};

static void SavePendingScreenshot(const ScreenshotReadback& readback) {
    if (readback.paths.empty()) {
#ifndef NDEBUG
        CheckFlashFrame(readback); // DIAG-125
#endif
        if (readback.recorder) {
            g_recorder_in_flight.fetch_sub(1, std::memory_order_relaxed);
        }
        return;
    }

    std::vector<u8> rgba;
    if (!ConvertReadbackToRgba8(readback, rgba)) {
        return;
    }

    const auto& primary_path = readback.paths.front();
    if (!WritePng(primary_path, rgba, readback.width, readback.height)) {
        LOG_ERROR(Render_Vulkan, "Failed saving screenshot to {}", primary_path.string());
        return;
    }

    LOG_INFO(Render_Vulkan, "Saved screenshot: {}", primary_path.string());

    std::ifstream file(primary_path, std::ios::binary);
    std::vector<u8> imgdata;
    if (file) {
        imgdata =
            std::vector<u8>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    shadNotifications::QueueNotification("Saved screenshot:\n" + primary_path.string(), 3.0f,
                                         shadNotifications::position::BottomRight, imgdata);

    for (size_t i = 1; i < readback.paths.size(); ++i) {
        const auto& path = readback.paths[i];
        std::error_code ec{};
        std::filesystem::copy_file(primary_path, path, std::filesystem::copy_options::none, ec);
        if (ec) {
            // Fallback for platforms/filesystems where copy_file can fail for transient
            // reasons.
            if (!WritePng(path, rgba, readback.width, readback.height)) {
                LOG_ERROR(Render_Vulkan, "Failed saving screenshot to {}", path.string());
                continue;
            }
        }

        LOG_INFO(Render_Vulkan, "Saved screenshot: {}", path.string());
        std::ifstream file(path, std::ios::binary);
        std::vector<u8> imgdata;
        if (file) {
            imgdata = std::vector<u8>(std::istreambuf_iterator<char>(file),
                                      std::istreambuf_iterator<char>());
        }
        shadNotifications::QueueNotification("Saved screenshot:\n" + path.string(), 3.0f,
                                             shadNotifications::position::BottomRight, imgdata);
    }
}

Presenter::Presenter(Frontend::WindowSDL& window_, AmdGpu::Liverpool* liverpool_)
    : window{window_}, liverpool{liverpool_},
      instance{window, EmulatorSettings.GetGpuId(), EmulatorSettings.IsVkValidationEnabled(),
               EmulatorSettings.IsVkCrashDiagnosticEnabled(), EmulatorSettings.GetDeviceUuid()},
      draw_scheduler{instance}, present_scheduler{instance}, flip_scheduler{instance},
      swapchain{instance, window}, runtime{instance, draw_scheduler},
      rasterizer{std::make_unique<Rasterizer>(instance, draw_scheduler, runtime, liverpool)},
      texture_cache{rasterizer->GetTextureCache()} {
    const u32 num_images = swapchain.GetImageCount();
    const vk::Device device = instance.GetDevice();

    // Create presentation frames.
    present_frames.resize(num_images);
    for (u32 i = 0; i < num_images; i++) {
        Frame& frame = present_frames[i];
        frame.id = i;
        auto fence = Check<"create present done fence">(
            device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled}));
        frame.present_done = fence;
        free_queue.push(&frame);
    }
    {
        // FIX-SGT-292: what the present watchdog asks about the device.
        std::vector<vk::Fence> fences;
        for (const Frame& frame : present_frames) {
            fences.push_back(frame.present_done);
        }
        Swapchain::WatchDevice({draw_scheduler.GetWorkSemaphore()->Handle(),
                                flip_scheduler.GetWorkSemaphore()->Handle()},
                               std::move(fences));
    }

    fsr_settings.enable = EmulatorSettings.IsFsrEnabled();
    fsr_settings.use_rcas = EmulatorSettings.IsRcasEnabled();
    fsr_settings.rcas_attenuation =
        static_cast<float>(EmulatorSettings.GetRcasAttenuation() / 1000.f);

    fsr_pass.Create(device, instance.GetAllocator(), num_images);
#ifdef RYTY_GPU
    if (RytyDlss::Init(instance.GetInstance(), instance.GetPhysicalDevice(), device)) {
        dlss_pass.Create(device, instance.GetAllocator(), num_images);
    }
    fsr3_pass.Create(instance.GetInstance(), instance.GetPhysicalDevice(), device,
                     instance.GetAllocator(), num_images);
#endif
    pp_pass.Create(device, instance.GetPhysicalDevice());
    pp_pass.CreateHudBuffer(instance.GetAllocator()); // GT7-UW

    ImGui::Layer::AddLayer(Common::Singleton<Core::Devtools::Layer>::Instance());
    ImGui::Friends::Register();
    ImGui::ShadNetNotify::Register();
    ImGui::InvitationPrompt::Register();
    ImGui::CompileNotice::Register(); // FIX-GT7-100
    ImGui::TrophyToast::Register();
}

Presenter::~Presenter() {
    ImGui::TrophyToast::Unregister();
    ImGui::CompileNotice::Unregister(); // FIX-GT7-100
    ImGui::InvitationPrompt::Unregister();
    ImGui::ShadNetNotify::Unregister();
    ImGui::Friends::Unregister();
    ImGui::Layer::RemoveLayer(Common::Singleton<Core::Devtools::Layer>::Instance());

    draw_scheduler.Finish();
    present_scheduler.Finish();
    flip_scheduler.Finish();
    Check(draw_scheduler.DirectCommandBuffer().reset());
    Check(present_scheduler.DirectCommandBuffer().reset());
    Check(flip_scheduler.DirectCommandBuffer().reset());
#ifdef RYTY_GPU
    RytyDlss::Shutdown();
#endif

    const vk::Device device = instance.GetDevice();
    for (auto& frame : present_frames) {
        vmaDestroyImage(instance.GetAllocator(), frame.image, frame.allocation);
        device.destroyImageView(frame.image_view);
        device.destroyFence(frame.present_done);
    }
}

bool Presenter::IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const {
    return std::ranges::find(vo_buffers_addr, color_buffer.Address()) != vo_buffers_addr.cend();
}

namespace {
bool UseHdrFrame8Bit() {
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_HDR_FRAME_8BIT");
        return env && env[0] == '1';
    }();
    return enabled;
}
} // namespace

bool SwapchainOffersHdr10(); // vk_swapchain.cpp

bool Presenter::CanComposeGt7Maps() const {
    return game_hdr.load(std::memory_order_acquire) && SwapchainOffersHdr10() &&
           !UseHdrFrame8Bit() && pp_pass.HasGt7MapPipeline();
}

void Presenter::RecreateFrame(Frame* frame, u32 width, u32 height) {
    const vk::Device device = instance.GetDevice();
    if (frame->imgui_texture) {
        ImGui::Vulkan::RemoveTexture(frame->imgui_texture);
    }
    if (frame->image_view) {
        device.destroyImageView(frame->image_view);
    }
    if (frame->image) {
        vmaDestroyImage(instance.GetAllocator(), frame->image, frame->allocation);
    }

    // FIX-GT7-145: 10 bits for a frame shown on an HDR10 output. SHADGT_HDR_FRAME_8BIT=1: the
    // surface's format as before.
    const bool hdr_frame = swapchain.GetHDR() && !UseHdrFrame8Bit();
    const vk::Format format = hdr_frame ? HostPasses::PostProcessingPass::HdrFrameFormat
                                        : swapchain.GetSurfaceFormat().format;
    const vk::ImageCreateInfo image_info = {
        .flags = vk::ImageCreateFlagBits::eMutableFormat,
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled,
    };

    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    VkImage unsafe_image{};
    VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);

    VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &alloc_info,
                                     &unsafe_image, &frame->allocation, nullptr);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed allocating texture with error {}",
                     vk::to_string(vk::Result{result}));
        UNREACHABLE();
    }
    frame->image = vk::Image{unsafe_image};
    SetObjectName(device, frame->image, "Frame image #{}", frame->id);

    const vk::ImageViewCreateInfo view_info = {
        .image = frame->image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    auto view = Check<"create frame image view">(device.createImageView(view_info));
    frame->image_view = view;
    frame->image_view_format = view_info.format;
    frame->width = width;
    frame->height = height;

    frame->imgui_texture = ImGui::Vulkan::AddTexture(view, vk::ImageLayout::eShaderReadOnlyOptimal);
    frame->imgui_texture->display_encoded = true; // FIX-GT7-142
    frame->is_hdr = swapchain.GetHDR();
}

Frame* Presenter::PrepareLastFrame() {
    if (last_submit_frame == nullptr) {
        return nullptr;
    }

    Frame* frame = last_submit_frame;
    {
        // PERF-100: shown again while the game runs on (a compile pause): only while it is
        // still free, and out of the free queue until Present returns it.
        std::scoped_lock fl{free_mutex};
        std::queue<Frame*> rest;
        bool found = false;
        while (!free_queue.empty()) {
            Frame* f = free_queue.front();
            free_queue.pop();
            if (f == frame && !found) {
                found = true;
            } else {
                rest.push(f);
            }
        }
        free_queue = std::move(rest);
        if (!found) {
            return nullptr; // the GPU thread is already drawing a new frame into it
        }
        reusing_frame = frame;
    }

    while (true) {
        vk::Result result;
        {
            const DeviceWaitWatch watched{"wait for the last frame",
                                          WatchedWork::Submitted}; // FIX-SGT-292
            result = instance.GetDevice().waitForFences(frame->present_done, false,
                                                        std::numeric_limits<u64>::max());
        }
        if (result == vk::Result::eSuccess) {
            break;
        }
        if (result == vk::Result::eTimeout) {
            continue;
        }
        if (result == vk::Result::eErrorDeviceLost) {
            instance.LogDeviceFault();
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
    }

    auto& scheduler = flip_scheduler;
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier =
        vk::ImageMemoryBarrier2{.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
                                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                                .newLayout = vk::ImageLayout::eGeneral,
                                .image = frame->image,
                                .subresourceRange{frame_subresources}};

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    frame->ready_scheduler = &scheduler;
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

static vk::Format GetFrameViewFormat(const Libraries::VideoOut::PixelFormat format) {
    switch (format) {
    case Libraries::VideoOut::PixelFormat::A8B8G8R8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A8R8G8B8Srgb:
        return vk::Format::eB8G8R8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A2R10G10B10:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq:
        return vk::Format::eA2R10G10B10UnormPack32;
    default:
        break;
    }
    UNREACHABLE_MSG("Unknown format={}", static_cast<u32>(format));
    return {};
}

Frame* Presenter::PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                               VAddr cpu_address) {
    const u64 guestFrame = g_prepared_frames.fetch_add(1, std::memory_order_relaxed);
#if !defined(NDEBUG) || defined(SHADGT_DIAGNOSTICS)
    rasterizer->FrameDumpFlip(); // NAT-116
#endif
#ifdef RYTY_GPU
    if (auto* native = rasterizer->Native()) {
        return PrepareNativeFrame(*native, attribute, cpu_address);
    }
#endif
    auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
    const auto image_id = texture_cache.FindImage(desc);
    texture_cache.UpdateImage(image_id);

    Frame* frame = GetRenderFrame();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange{frame_subresources},
    };

    draw_scheduler.EndRendering();
    const auto cmdbuf = draw_scheduler.CommandBuffer();
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    VideoCore::ImageViewInfo view_info{};
    view_info.format = GetFrameViewFormat(attribute.attrib.pixel_format);
    // Exclude alpha from output frame to avoid blending with UI.
    view_info.mapping.a = AmdGpu::CompSwizzle::One;

    auto& image = texture_cache.GetImage(image_id);
    auto image_view = *image.FindView(view_info).image_view;
    vk::Extent2D image_size = {image.info.size.width, image.info.size.height};
    expected_ratio = static_cast<float>(image_size.width) / static_cast<float>(image_size.height);

#ifdef RYTY_GPU
    auto& temporalDlss = rasterizer->GetTemporalDlss();
    temporalDlss.SetOutputSize({frame->width, frame->height}, attribute.attrib.pixel_format ==
        Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq);
    const auto temporalView = temporalDlss.PreparePresent(guestFrame, image, view_info.format);
    if (temporalView) temporalDlss.CopyFrameGenerationInputs(guestFrame, frame->framegen_scene);
#endif

    const u32 capture_game_only_count = VideoCore::ConsumeGameOnlyScreenshotRequests();
    std::optional<ScreenshotReadback> pending_screenshot;

    // Capture the guest output before any host-side scaling (FSR/PP) is applied. (Not of an
    // empty picture: a 0-byte readback buffer stopped the game with "Failed allocating buffer".)
    if ((capture_game_only_count > 0 || FlashWatchEnabled()) && image_size.width != 0 &&
        image_size.height != 0) {
        const bool hdr_encoded =
            attribute.attrib.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq;
        auto& readback = pending_screenshot.emplace(
            instance, ScreenshotKind::GameOnly,
            BuildScreenshotPaths(ScreenshotKind::GameOnly, capture_game_only_count),
            image_size.width, image_size.height, view_info.format, hdr_encoded);
        const vk::BufferImageCopy copy_region = {
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {readback.width, readback.height, 1},
        };
        runtime.DownloadImage(&image, &readback.buffer, std::span{&copy_region, 1});
    }

    // Continue with host-side passes that draw the displayed (scaled) frame.

    // FIX-121: the flip picture always goes through a layout change before it is read, so the
    // barrier waits for every write to it. When its tracked state already said "read by
    // shaders" no barrier was made, and a picture still being written was shown: one white
    // frame after a car was picked for a race. (Reading every frame back, which made such a
    // barrier, hid it.) -DisablePerf 143 trusts the tracked state.
    static const bool flip_barrier = Common::PerfFeatureEnabled(143);
    if (flip_barrier && capture_game_only_count == 0 && !FlashWatchEnabled()) {
        draw_scheduler.EndRendering();
        runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferRead);
    }
    runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();

    // PERF-084: the host passes record into the command buffer directly.
    const vk::CommandBuffer pass_cmdbuf = draw_scheduler.DirectCommandBuffer();
    bool scaled = false;
    bool dlss_scaled = false;
    vk::ImageView ui_layer_view{}; // HDR-UI
    std::string upscaler; // FSR-204: for the window title
    const vk::Extent2D game_size = image_size;
#ifdef RYTY_GPU
    float side_x0 = 0.0f, side_x1 = 1.0f; // WIDE-042
    const auto shown = UiHires::TakeFrame(instance, pass_cmdbuf, cpu_address, image_size,
                                          {frame->width, frame->height}, view_info.format,
                                          image.GetImage(),
                                          vk::ImageLayout::eShaderReadOnlyOptimal);
    if (temporalView) {
        image_view = temporalView;
        image_size = temporalDlss.OutputSize();
        dlss_scaled = true;
        scaled = true;
        upscaler = fmt::format("{} temporal", temporalDlss.BackendName());
    } else if (shown) {
        image_view = shown->view;
        image_size = shown->size;
        ui_layer_view = shown->ui;
        dlss_scaled = shown->dlss;
        scaled = true;
        upscaler = shown->dlss ? "DLSS" : "high-resolution UI";
        side_x0 = shown->side_x0;
        side_x1 = shown->side_x1;
    }
    // ryGT: DLSS (when it is on and can scale to the target size) replaces FSR. The target is the
    // window, or the picture times the launcher's Upscaling quality (ryty_upscale.h).
    const vk::Extent2D upscale_target =
        RytyUpscale::Target(image_size, {frame->width, frame->height});
    if (const auto dlss_view = scaled ? image_view :
            dlss_pass.Render(pass_cmdbuf, image.GetImage(), image_view, view_info.format,
                             image_size, upscale_target);
        dlss_view != image_view) {
        image_view = dlss_view;
        scaled = true;
        dlss_scaled = true;
        upscaler = "DLSS";
    }
    // ryGT: FSR 3.1 replaces FSR 1 when it is on; the RCAS settings carry over (FSR 3.1 turns
    // RCAS attenuation 0..2 into sharpness 1..0).
    if (!scaled && fsr_settings.enable) {
        const float sharpness =
            fsr_settings.use_rcas ? 1.0f - fsr_settings.rcas_attenuation / 2.0f : -1.0f;
        if (const auto fsr3_view =
                fsr3_pass.Render(pass_cmdbuf, image.GetImage(), image_view, view_info.format,
                                 image_size, upscale_target, sharpness,
                                 attribute.attrib.pixel_format ==
                                     Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq);
            fsr3_view != image_view) {
            image_view = fsr3_view;
            scaled = true;
            upscaler = RytyFsr3::ActiveVersionName();
        }
    }
#endif
    if (!scaled) {
        const auto before = image_view;
        image_view = fsr_pass.Render(pass_cmdbuf, image_view, image_size,
                                     {frame->width, frame->height}, fsr_settings, frame->is_hdr);
        upscaler = image_view != before ? "FSR 1" : "no upscaling";
    }
#ifdef RYTY_GPU
    RytyUpscalerStatus::ReportResolution(frame->width, frame->height,
                                          game_size.width, game_size.height, upscaler,
                                          RytyFrameGen::Working());
#endif

    // Vulkan has no sRGB variant of the 10-bit format, so an A2R10G10B10Srgb buffer reaches
    // the post process pass still sRGB encoded and has to be decoded there instead.
    pp_settings.srgb_input =
        attribute.attrib.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb;
#ifdef RYTY_GPU
    pp_settings.hdr = game_hdr.load(std::memory_order_acquire);
    pp_pass.Render(pass_cmdbuf, image_view, image_size, *frame, pp_settings, ui_layer_view,
                   dlss_scaled, side_x0, side_x1);
#else
    pp_pass.Render(pass_cmdbuf, image_view, image_size, *frame, pp_settings, ui_layer_view,
                   dlss_scaled);
#endif

    DebugState.game_resolution = {image_size.width, image_size.height};
    DebugState.output_resolution = {frame->width, frame->height};

    if (pending_screenshot) {
        draw_scheduler.DeferPriorityOperation(
            [deferred_screenshot = std::move(pending_screenshot)]() {
                SavePendingScreenshot(deferred_screenshot.value());
            });
    }

    // Flush frame creation commands.
    frame->ready_semaphore = draw_scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = draw_scheduler.CurrentTick();
    frame->ready_scheduler = &draw_scheduler;
    SubmitInfo info{};
    draw_scheduler.Flush(info);
    return frame;
}

#ifdef RYTY_GPU
void Presenter::PrepareHudlessReference(Frame& frame, vk::CommandBuffer cmd, vk::Format input_format,
                                       vk::ImageView scene_view, vk::Extent2D scene_size) {
    auto& snapshot = frame.framegen_scene;
    if (!snapshot.inputs.valid || (!snapshot.hudless_scene_valid && !scene_view)) return;
    const int timing = RytyFrameGen::BeginGpuTiming(cmd, snapshot.inputs.sequence, 1);
    const auto output_format = swapchain.IsHybridHDR()
        ? vk::Format::eA2B10G10R10UnormPack32
        : swapchain.GetSurfaceFormat().format;
    const vk::Extent2D output_size{frame.width, frame.height};
    if (!scene_view && !snapshot.hudless_scene_view) {
        snapshot.hudless_scene_view = Check<"create FG HUD-less input view">(
            instance.GetDevice().createImageViewUnique({.image = snapshot.hudless_scene,
                .viewType = vk::ImageViewType::e2D, .format = input_format,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}));
    }
    if (snapshot.hudless_output_size != output_size || snapshot.hudless_output_format != output_format) {
        snapshot.hudless_output_view.reset();
        snapshot.hudless_output = VideoCore::UniqueImage{instance.GetDevice(), instance.GetAllocator()};
        snapshot.hudless_output.Create({.imageType = vk::ImageType::e2D, .format = output_format,
            .extent = {frame.width, frame.height, 1}, .mipLevels = 1, .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eColorAttachment |
                     vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferSrc});
        snapshot.hudless_output_view = Check<"create FG HUD-less output view">(
            instance.GetDevice().createImageViewUnique({.image = snapshot.hudless_output,
                .viewType = vk::ImageViewType::e2D, .format = output_format,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}));
        snapshot.hudless_output_size = output_size;
        snapshot.hudless_output_format = output_format;
        snapshot.hudless_output_initialized = false;
    }
    const vk::ImageMemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = snapshot.hudless_output_initialized ? vk::AccessFlagBits2::eShaderRead
                                                            : vk::AccessFlags2{},
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = snapshot.hudless_output_initialized ? vk::ImageLayout::eShaderReadOnlyOptimal
                                                        : vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = snapshot.hudless_output,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &before});
    Frame hudless;
    hudless.width = frame.width; hudless.height = frame.height;
    hudless.image = snapshot.hudless_output; hudless.image_view = *snapshot.hudless_output_view;
    hudless.image_view_format = snapshot.hudless_output_format;
    hudless.is_hdr = frame.is_hdr;
    if (!scene_view) {
        scene_view = *snapshot.hudless_scene_view;
        scene_size = snapshot.hudless_scene_size;
    }
    pp_pass.Render(cmd, scene_view, scene_size,
                   hudless, pp_settings, {}, false);
    auto after = before;
    after.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
    after.srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite;
    after.dstStageMask = vk::PipelineStageFlagBits2::eComputeShader;
    after.dstAccessMask = vk::AccessFlagBits2::eShaderRead;
    after.oldLayout = vk::ImageLayout::eGeneral;
    after.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
    cmd.pipelineBarrier2(vk::DependencyInfo{.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &after});
    snapshot.hudless_output_initialized = true;
    snapshot.inputs.hudless = snapshot.hudless_output;
    snapshot.inputs.hudless_view = snapshot.hudless_output_view.get();
    snapshot.inputs.hudless_format = output_format;
    snapshot.inputs.hudless_size = output_size;
    RytyFrameGen::EndGpuTiming(cmd, timing);
}
namespace {
// DLSS-GT7-001 (diagnosis, with RYGT_DLSS_TEMPORAL=1): timestamps around the presenter's DLSS
// pass and the composition of the picture (HUD pictures laid over it), read four frames later,
// summed for temporal and classic frames apart and logged every 2 s. The main menu ran at 45
// frames a second with temporal DLSS and 60 without, with the engine's own lists taking the same
// ~13 ms of GPU a frame: the rest is here or in the HUD lists.
struct PresenterTimes {
    static constexpr u32 Slots = 8;
    vk::Device device{};
    vk::QueryPool pool{};
    double period_ns = 1.0;
    u64 frame = 0;
    std::array<bool, Slots> temporal{};
    std::array<bool, Slots> written{};
    double sum[2][2]{}; // [temporal][dlss, compose] in ms
    u64 count[2]{};
    std::chrono::steady_clock::time_point report = std::chrono::steady_clock::now();

    bool Ready(const Instance& instance) {
        if (pool) {
            return true;
        }
        device = instance.GetDevice();
        period_ns = instance.GetPhysicalDevice().getProperties().limits.timestampPeriod;
        auto [result, made] = device.createQueryPool(vk::QueryPoolCreateInfo{
            .queryType = vk::QueryType::eTimestamp,
            .queryCount = Slots * 3,
        });
        if (result != vk::Result::eSuccess) {
            return false;
        }
        pool = made;
        return true;
    }
    void Begin(vk::CommandBuffer cmd, bool is_temporal) {
        const u32 slot = static_cast<u32>(frame % Slots);
        Collect(static_cast<u32>((frame + Slots - 4) % Slots));
        cmd.resetQueryPool(pool, slot * 3, 3);
        cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, slot * 3);
        temporal[slot] = is_temporal;
        written[slot] = true;
    }
    void Mark(vk::CommandBuffer cmd, u32 which) {
        const u32 slot = static_cast<u32>(frame % Slots);
        cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, pool, slot * 3 + which);
    }
    void End() {
        ++frame;
        const auto now = std::chrono::steady_clock::now();
        if (now - report < std::chrono::seconds{2}) {
            return;
        }
        report = now;
        for (int t = 1; t >= 0; --t) {
            if (count[t] == 0) {
                continue;
            }
            LOG_WARNING(Render_Vulkan,
                        "DLSS-GT7-001: presenter GPU time (2 s), {} frames: {} frames, DLSS {:.2f} "
                        "ms, composition {:.2f} ms a frame",
                        t ? "temporal" : "classic", count[t], sum[t][0] / double(count[t]),
                        sum[t][1] / double(count[t]));
        }
        sum[0][0] = sum[0][1] = sum[1][0] = sum[1][1] = 0.0;
        count[0] = count[1] = 0;
    }
    void Collect(u32 slot) {
        if (!written[slot]) {
            return;
        }
        std::array<u64, 6> values{}; // value, availability, three times
        const vk::Result result = device.getQueryPoolResults(
            pool, slot * 3, 3, sizeof(values), values.data(), 2 * sizeof(u64),
            vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
        written[slot] = false;
        if (result != vk::Result::eSuccess || !values[1] || !values[3] || !values[5]) {
            return;
        }
        const int t = temporal[slot] ? 1 : 0;
        sum[t][0] += double(values[2] - values[0]) * period_ns / 1e6;
        sum[t][1] += double(values[4] - values[2]) * period_ns / 1e6;
        ++count[t];
    }
};
PresenterTimes g_presenter_times;
} // namespace

vk::CommandBuffer Presenter::BeginMonitorList() {
    const vk::Device device = instance.GetDevice();
    if (!monitor_pool) {
        monitor_pool = Check<"monitor list pool">(device.createCommandPoolUnique({
            .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
            .queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex(),
        }));
    }
    MonitorList* list = nullptr;
    for (auto& one : monitor_lists) {
        if (draw_scheduler.IsFree(one.tick)) {
            list = &one;
            break;
        }
    }
    if (!list) {
        const auto made = Check<"monitor list">(device.allocateCommandBuffers({
            .commandPool = *monitor_pool,
            .level = vk::CommandBufferLevel::eSecondary,
            .commandBufferCount = 1,
        }));
        list = &monitor_lists.emplace_back(MonitorList{made[0], 0});
    }
    list->tick = draw_scheduler.CurrentTick();
    const vk::CommandBufferInheritanceInfo inheritance{};
    Check(list->commands.begin({
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
        .pInheritanceInfo = &inheritance,
    }));
    return list->commands;
}

Frame* Presenter::PrepareNativeFrame(NativeRenderer& native,
                                     const Libraries::VideoOut::BufferAttributeGroup& attribute,
                                     VAddr cpu_address) {
    // NAT-100: the picture native mode drew at the display buffer, through the same host passes.
    const VideoCore::TextureCache::ImageDesc desc{attribute, cpu_address};
    const vk::Format view_format = GetFrameViewFormat(attribute.attrib.pixel_format);
    Frame* frame = GetRenderFrame();
    rasterizer->GetTemporalDlss().SetOutputSize({frame->width, frame->height},
        attribute.attrib.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq);
    const auto display = native.FindDisplay(desc.info, view_format, {frame->width, frame->height});
    const auto scene_sequence = g_prepared_frames.load(std::memory_order_relaxed);
    if (display && !display->upscaler.empty() && scene_sequence) {
        rasterizer->GetTemporalDlss().CopyFrameGenerationInputs(scene_sequence - 1,
                                                               frame->framegen_scene, true);
    } else if (swapchain.IsHybridHDR() && RytyGtsInRace() &&
               display && scene_sequence && (RytyFrameGen::Requested() || IsHybridDlssGActive()) &&
               !rasterizer->GetTemporalDlss().Enabled()) {
        rasterizer->GetTemporalDlss().CopyFrameGenerationInputs(
            scene_sequence - 1, frame->framegen_scene, false);
    }
    if (!display) {
        return PrepareBlankFrame(false, frame);
    }
    RytyVr::RecordFrame(native, draw_scheduler, display->image, display->width, display->height,
                        display->picture_format, view_format); // FEAT-GT7-300
    const vk::ImageSubresourceRange single{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
#ifndef NDEBUG
    std::optional<ScreenshotReadback> pending_screenshot;
    const u32 screenshot_count = VideoCore::ConsumeGameOnlyScreenshotRequests();
    if (screenshot_count) {
        const auto paths = BuildScreenshotPaths(ScreenshotKind::GameOnly, screenshot_count);
        const auto format = display->capture_format;
        const bool supported = format == vk::Format::eR8G8B8A8Unorm ||
                               format == vk::Format::eR8G8B8A8Srgb ||
                               format == vk::Format::eB8G8R8A8Unorm ||
                               format == vk::Format::eB8G8R8A8Srgb ||
                               format == vk::Format::eA2R10G10B10UnormPack32 ||
                               format == vk::Format::eA2B10G10R10UnormPack32;
        if (!display->capture_transfer_src || !supported || !display->width || !display->height) {
            LOG_ERROR(Render_Vulkan, "Native screenshot unavailable: format {}, transfer source {}, size {}x{}",
                      vk::to_string(format), display->capture_transfer_src, display->width,
                      display->height);
        } else {
            const bool hdr_encoded = attribute.attrib.pixel_format ==
                                     Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq;
            auto& readback = pending_screenshot.emplace(instance, ScreenshotKind::GameOnly, paths,
                                                        display->width, display->height, format,
                                                        hdr_encoded);
            draw_scheduler.EndRendering();
            const auto cmdbuf = draw_scheduler.DirectCommandBuffer();
            const vk::ImageMemoryBarrier2 to_copy{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .image = display->image,
                .subresourceRange = single,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_copy});
            CopyImageToReadback(cmdbuf, display->image, vk::ImageLayout::eTransferSrcOptimal,
                                readback);
            const vk::BufferMemoryBarrier2 to_host{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = readback.buffer.Handle(),
                .offset = 0,
                .size = static_cast<u64>(readback.width) * readback.height * 4,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &to_host});
        }
    }
#endif
    // The display picture is read in the shader-read layout, then goes back to the general
    // layout native mode keeps its images in.
    const std::array<vk::ImageMemoryBarrier2, 2> barriers{{
        {
            .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
            .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
            .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .image = frame->image,
            .subresourceRange{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
        {
#ifndef NDEBUG
            .srcStageMask = pending_screenshot ? vk::PipelineStageFlagBits2::eCopy
                                               : vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = pending_screenshot ? vk::AccessFlagBits2::eTransferRead
                                                : vk::AccessFlagBits2::eMemoryWrite,
#else
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
#endif
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
#ifndef NDEBUG
            .oldLayout = pending_screenshot ? vk::ImageLayout::eTransferSrcOptimal
                                            : vk::ImageLayout::eGeneral,
#else
            .oldLayout = vk::ImageLayout::eGeneral,
#endif
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = display->image,
            .subresourceRange = single,
        },
    }};
    draw_scheduler.EndRendering();
    // DIAG-164: game-only screenshots of native frames, one per frame, so a test script's
    // "burstN" captures N consecutive frames (one-frame glitches); before, native frames had
    // none. The display picture is still in the general layout here.
    // (Release builds; debug builds take FIX-228's capture above.)
#ifdef NDEBUG
    std::optional<ScreenshotReadback> pending_screenshot;
    if (VideoCore::ConsumeGameOnlyScreenshotRequests() > 0 && display->width != 0 &&
        display->height != 0) {
        auto& readback = pending_screenshot.emplace(
            instance, ScreenshotKind::GameOnly, BuildScreenshotPaths(ScreenshotKind::GameOnly, 1),
            display->width, display->height, view_format,
            attribute.attrib.pixel_format ==
                Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq);
        LOG_INFO(Render_Vulkan, "DIAG-164: screenshot of {:#x} (frame {})", cpu_address,
                 DebugState.GetFrameNum());
        const auto cmdbuf = draw_scheduler.CommandBuffer();
        const vk::MemoryBarrier2 written{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                   .pMemoryBarriers = &written});
        const vk::BufferImageCopy region{
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageExtent = {display->width, display->height, 1},
        };
        cmdbuf.copyImageToBuffer(display->image, vk::ImageLayout::eGeneral,
                                 readback.buffer.Handle(), region);
        const vk::MemoryBarrier2 to_host{
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                   .pMemoryBarriers = &to_host});
    }
#endif
    draw_scheduler.CommandBuffer().pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = static_cast<u32>(barriers.size()),
        .pImageMemoryBarriers = barriers.data(),
    });
    vk::Extent2D image_size{display->width, display->height};
    expected_ratio = static_cast<float>(image_size.width) / static_cast<float>(image_size.height);
    vk::ImageView image_view = display->view;
    // PERF-GT7-388: in VR these passes only make the monitor's picture. They go into a list of their own, which
    // the command thread runs in its place: waiting for that thread here took 4 % of the recorder's time. The
    // monitor's picture is not scaled up by DLSS or FSR 3 then.
    // PERF-GT7-321: without a headset too, where the passes below neither scale the picture up with DLSS or FSR 3 nor make
    // frames: those want the frame's own list.
    const bool larger = frame->width > image_size.width || frame->height > image_size.height || RytyUpscale::NativeAA();
    const bool plain = Common::IsGt7() && !RytyVr::Requested() && !EmulatorSettings.IsDlssEnabled() &&
                       !(EmulatorSettings.IsFsr3Enabled() && larger) && !RytyFrameGen::Requested() && !IsHybridDlssGActive();
    const bool own_list = (RytyVr::InStereo() || plain) && !UiHires::Enabled();
    const vk::CommandBuffer pass_cmdbuf = own_list ? BeginMonitorList() : draw_scheduler.DirectCommandBuffer();
    bool scaled = false;
    bool dlss_scaled = false;
    vk::ImageView ui_layer_view{};
    std::string upscaler = display->upscaler; // actual Native scene reconstruction
    // FEAT-SGT-198: or FSR 3.1 (XeSS), which rebuilt the scene in the frame the same way.
    const std::string guest_backend = rasterizer->GetTemporalDlss().BackendName();
    const bool guest_dlss = RytyUpscale::GuestOutputDlss() && !upscaler.empty() &&
                            upscaler == guest_backend;
    if (guest_dlss && logged_dlss_display_size != image_size) {
        LOG_INFO(Render_Vulkan, "DLSS guest display after HUD: {}x{}",
                 image_size.width, image_size.height);
        logged_dlss_display_size = image_size;
    }
    const vk::Extent2D game_size = guest_dlss
                                      ? rasterizer->GetTemporalDlss().RenderSize() : image_size;
    if (display->output_view) {
        image_view = display->output_view;
        image_size = display->output_size;
        ui_layer_view = display->ui_layer;
        dlss_scaled = display->dlss_scaled;
        scaled = true;
        if (display->dlss_scaled) upscaler = "DLSS";
        else if (upscaler.empty()) upscaler = "high-resolution UI";
    }
    const vk::Extent2D upscale_target =
        RytyUpscale::Target(image_size, {frame->width, frame->height});
    // DLSS-GT7-001: the test keys, with SHADGT_DLSS_TEMPORAL_KEY=1 only (DLSS-GT7-004). Page Up
    // switches temporal DLSS off and on while playing.
    if (RytyUpscale::TemporalRequested() && RytyUpscale::TemporalKeys()) {
#ifdef _WIN32
        // The key's state now, and a press when it goes down (the "pressed since the last
        // call" bit is shared with every other program that asks). Only while the game's window
        // is in front: a key pressed in another program changes nothing here.
        DWORD foreground_pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &foreground_pid);
        const bool keys = foreground_pid == GetCurrentProcessId();
        static bool was_down = false;
        const bool down = keys && (GetAsyncKeyState(0x21 /* Page Up */) & 0x8000) != 0;
        if (down && !was_down) {
            const bool on = !RytyUpscale::TemporalSwitch().load(std::memory_order_relaxed);
            RytyUpscale::TemporalSwitch().store(on, std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "DLSS-GT7-001: Page Up, temporal DLSS {}", on ? "on" : "off");
        }
        was_down = down;
        // Page Down: the next way of drawing the HUD; Home: the menus' interface shifted by the
        // jitter or not; End: its motion mask (ryty_upscale.h).
        static bool next_was_down = false;
        const bool next_down = keys && (GetAsyncKeyState(0x22 /* Page Down */) & 0x8000) != 0;
        if (next_down && !next_was_down) {
            const u32 mode = (RytyUpscale::TemporalHudMode().load(std::memory_order_relaxed) + 1) %
                             static_cast<u32>(std::size(RytyUpscale::TemporalHudModes));
            RytyUpscale::TemporalHudMode().store(mode, std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "DLSS-GT7-001: Page Down, HUD mode {} (frame {})",
                        RytyUpscale::TemporalHudModes[mode], DebugState.GetFrameNum());
        }
        next_was_down = next_down;
        static bool home_was_down = false;
        const bool home_down = keys && (GetAsyncKeyState(0x24 /* Home */) & 0x8000) != 0;
        if (home_down && !home_was_down) {
            const bool on = !RytyUpscale::TemporalUiJitter().load(std::memory_order_relaxed);
            RytyUpscale::TemporalUiJitter().store(on, std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "DLSS-GT7-001: Home, menu interface {} (frame {})",
                        on ? "shifted by the jitter" : "where the game draws it",
                        DebugState.GetFrameNum());
        }
        home_was_down = home_down;
        static bool end_was_down = false;
        const bool end_down = keys && (GetAsyncKeyState(0x23 /* End */) & 0x8000) != 0;
        if (end_down && !end_was_down) {
            const bool on = !RytyUpscale::TemporalUiMask().load(std::memory_order_relaxed);
            RytyUpscale::TemporalUiMask().store(on, std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "DLSS-GT7-001: End, menu interface {} (frame {})",
                        on ? "without motion for DLSS" : "with the scene's motion",
                        DebugState.GetFrameNum());
        }
        end_was_down = end_down;
#endif
    }
    // DLSS-GT7-001 (diagnosis): the passes' GPU time, with the test keys only. It costs three
    // timestamps and a line of log every two seconds, which a player has no use for.
    const bool time_passes = RytyUpscale::TemporalRequested() && RytyUpscale::TemporalKeys() &&
                             g_presenter_times.Ready(instance);
    if (time_passes) {
        g_presenter_times.Begin(pass_cmdbuf, display->temporal.has_value() &&
                                                 RytyUpscale::TemporalActive());
    }
    DlssTiming dlss_timing{instance, draw_scheduler};
    // GT Sport: `scaled` is its in-frame reconstruction (GtsDlssPass), already at the output size.
    if (const auto dlss_view =
            scaled || own_list ? image_view
                   : dlss_pass.Render(pass_cmdbuf, display->image, image_view, view_format,
                                      image_size, upscale_target,
                                      display->temporal ? &*display->temporal : nullptr, &dlss_timing);
        dlss_view != image_view) {
        image_view = dlss_view;
        scaled = true;
        dlss_scaled = true;
        upscaler = "DLSS";
    }
    // FEAT-SGT-198: a frame FSR rebuilt in the frame is not upscaled again here.
    if (!scaled && !own_list && fsr_settings.enable && !guest_dlss) {
        const float sharpness =
            fsr_settings.use_rcas ? 1.0f - fsr_settings.rcas_attenuation / 2.0f : -1.0f;
        if (const auto fsr3_view =
                fsr3_pass.Render(pass_cmdbuf, display->image, image_view, view_format, image_size,
                                 upscale_target, sharpness,
                                 attribute.attrib.pixel_format ==
                                     Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq);
            fsr3_view != image_view) {
            image_view = fsr3_view;
            scaled = true;
            upscaler = RytyFsr3::ActiveVersionName();
        }
    }
    if (!scaled && !(guest_dlss && fsr_settings.enable)) { // FEAT-SGT-198: not FSR 1 over FSR 3.1
        const auto before = image_view;
        image_view = fsr_pass.Render(pass_cmdbuf, image_view, image_size,
                                     {frame->width, frame->height}, fsr_settings, frame->is_hdr);
        if (image_view != before) upscaler = "FSR 1";
    }
    if (guest_dlss) {
        const auto output = rasterizer->GetTemporalDlss().OutputSize();
        const bool dlss = guest_backend == "DLSS";
        RytyUpscalerStatus::Report(game_size == output ? (dlss ? "DLAA" : guest_backend + " Native AA") :
            guest_backend + " " + RytyUpscalerStatus::QualityMode(output.width, output.height, game_size.width, game_size.height));
    } else {
        RytyUpscalerStatus::ReportResolution(frame->width, frame->height,
                                              game_size.width, game_size.height, upscaler,
                                              RytyFrameGen::Working());
    }
    if (time_passes) {
        g_presenter_times.Mark(pass_cmdbuf, 1);
    }
    pp_settings.srgb_input =
        attribute.attrib.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb;

    // FIX-GT7-303: only a registered PQ target can supply separate map planes.
    // A queued Flip can change the published mode after these draws. Keep the
    // recorded input for both passes so sdr_input cannot suppress the maps.
    pp_settings.hdr = display->hud_map_coefficients[0] || game_hdr.load(std::memory_order_acquire);
    if (swapchain.IsHybridHDR() && (RytyFrameGen::Requested() || IsHybridDlssGActive()) &&
        frame->framegen_scene.inputs.valid &&
        !frame->framegen_scene.hudless_scene_valid &&
        display->hud_black && display->hud_white &&
        !display->output_view && !ui_layer_view) {
        PrepareHudlessReference(*frame, pass_cmdbuf, view_format,
                                 image_view, image_size);
    } else {
        PrepareHudlessReference(*frame, pass_cmdbuf, view_format);
    }
    // GT7-UW: the HUD at 16:9, centred over the stretched picture.
    auto hud_settings = pp_settings;
    if (display->hud_black && display->hud_white && frame->width > 0) {
        const auto span = HudSpan(float(frame->width), float(frame->height));
        hud_settings.hud_x0 = span[0];
        hud_settings.hud_x1 = span[1];
        hud_settings.hud_y0 = span[2]; // FIX-SGT-200
        hud_settings.hud_y1 = span[3];
        const vk::MemoryBarrier2 hud_written{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        };
        pass_cmdbuf.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1,
                                                        .pMemoryBarriers = &hud_written});
    }
    // GT7-UW: the HUD pieces, as placed with the F7 editor.
    std::vector<HostPasses::PostProcessingPass::HudWidget> hud_widgets;
    // FIX-GT7-281: an offline pause keeps the underlying race widgets at their anchors.
    const bool paused_hud = display->hud_race && Common::IsGt7() &&
                            Gt7MenuLayout::Is16By10(RytyDisplayAspect()) && RytyGt7RacePaused();
    if (display->hud_black && display->hud_white && display->hud_race &&
        !display->pause_backdrop && (display->pause_overlay || HudPiecesApart() || paused_hud)) {
        auto& layout = HudLayout();
        std::scoped_lock lock{layout.mutex};
        if (!layout.loaded) {
            LoadHudLayout(layout);
        }
        // FIX-GT7-866: reserve the full layout, including the drift flags.
        hud_widgets.reserve(layout.pieces.size());
        for (const auto& piece : layout.pieces) {
            const auto rect = HudPieceRect(piece, {hud_settings.hud_x0, hud_settings.hud_x1,
                                                   hud_settings.hud_y0, hud_settings.hud_y1});
            hud_widgets.push_back({{piece.src[0], piece.src[1], piece.src[2], piece.src[3]},
                                   {rect[0], rect[1], rect[2], rect[3]}});
        }
    }
    std::optional<vk::Rect2D> content_rect;
    if (display->center_menu && frame->width && frame->height) {
        content_rect = FitImage(16, 9, frame->width, frame->height);
    }
    pp_pass.Render(pass_cmdbuf, image_view, image_size, *frame, hud_settings, ui_layer_view,
                   dlss_scaled, display->output_view ? display->side_x0 : 0.0f,
                   display->output_view ? display->side_x1 : 1.0f, display->hud_black,
                   display->hud_white, hud_widgets, content_rect, HudOverlayProbe(),
                   display->hud_map_coefficients, display->hud_map_rects, paused_hud,
                   display->pause_backdrop, display->pause_overlay);
    if (time_passes) {
        g_presenter_times.Mark(pass_cmdbuf, 2);
        g_presenter_times.End();
    }
    const vk::ImageMemoryBarrier2 back{
        .srcStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                        vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = display->image,
        .subresourceRange = single,
    };
    pass_cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &back,
    });
    if (own_list) {
        Check(pass_cmdbuf.end());
        draw_scheduler.CommandBuffer().executeCommands(pass_cmdbuf);
    }
    DebugState.game_resolution = {image_size.width, image_size.height};
    DebugState.output_resolution = {frame->width, frame->height};
    if (pending_screenshot) { // DIAG-164 (release), FIX-228 (debug)
        draw_scheduler.DeferPriorityOperation(
            [deferred_screenshot = std::move(pending_screenshot)]() mutable {
                auto& readback = deferred_screenshot.value();
                readback.buffer.Invalidate(0, readback.buffer.mapped_data.size());
                SavePendingScreenshot(readback);
            });
    }
    frame->ready_semaphore = draw_scheduler.GetWorkSemaphore()->Handle();
    frame->ready_scheduler = &draw_scheduler;
    SubmitInfo info{};
    frame->ready_tick = draw_scheduler.Flush(info);
    RytyVr::FrameSubmitted(draw_scheduler, frame->ready_tick); // FEAT-GT7-300
    native.NoteTemporalRead(*display, frame->ready_tick);
    return frame;
}
#endif

void Presenter::WaitFrameDrawn(const Frame* frame) {
#ifdef RYTY_GPU
    // FIX-193: native mode reads guest memory in place when the GPU runs the work, not when it
    // is recorded. A flip reported (flip status, events, the previous buffer's label) before
    // the GPU drew that frame let GT7 refill the frame's UI vertex data while the GPU had yet
    // to read it: on the title screen, the background picture or its blurred copy drawn back
    // over it went missing on about one frame in four (the World Map scene behind it or black
    // showing). SHADGT_NATIVE_FLIP_WAIT=0 reports flips at once as before (diagnosis).
    static const bool enabled = [] {
        const char* env = std::getenv("SHADGT_NATIVE_FLIP_WAIT");
        return !(env && env[0] == '0');
    }();
    if (!enabled || !frame || !frame->ready_scheduler || !rasterizer->Native()) {
        return;
    }
    frame->ready_scheduler->GetWorkSemaphore()->Wait(frame->ready_tick);
#else
    (void)frame;
#endif
}

Frame* Presenter::PrepareBlankFrame(bool present_thread, Frame* frame) {
    // Request a free presentation frame.
    if (!frame) {
        frame = GetRenderFrame();
    }

    auto& scheduler = present_thread ? present_scheduler : draw_scheduler;
    scheduler.EndRendering();

    const auto cmdbuf = scheduler.CommandBuffer();

    constexpr vk::ImageSubresourceRange simple_subresource = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = 1,
        .layerCount = 1,
    };
    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const auto post_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const vk::RenderingAttachmentInfo attachment = {
        .imageView = frame->image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .extent = {frame->width, frame->height},
            },
        .layerCount = 1,
        .colorAttachmentCount = 1u,
        .pColorAttachments = &attachment,
    };

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    cmdbuf.beginRendering(rendering_info);
    cmdbuf.endRendering();

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &post_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    frame->ready_scheduler = &scheduler;
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

namespace {
// DIAG-GT7-009: the steps of a present (ms): swapchain checks and image acquisition, the imgui
// frame (SDL input), recording, the frame's work submitted, the flush, the submit lock, the queue
// present. A present over 50 ms is logged by step (a Bluetooth device's removal held presents
// for ~250 ms).
struct PresentSteps {
    static constexpr std::array<const char*, 7> Names{
        "acquire", "imgui frame", "record", "frame's submit", "flush", "submit lock", "present"};
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    std::array<double, 7> ms{};
    void Lap(size_t step) {
        const auto now = std::chrono::steady_clock::now();
        ms[step] += std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
    }
    void Report() const {
        double total = 0.0;
        for (const double step : ms) {
            total += step;
        }
        if (total < 50.0) {
            return;
        }
        std::string text;
        for (size_t i = 0; i < ms.size(); ++i) {
            text += fmt::format("{}{} {:.1f}", i == 0 ? "" : ", ", Names[i], ms[i]);
        }
        LOG_WARNING(Render_Vulkan, "DIAG-GT7-009: present took {:.1f} ms: {}", total, text);
    }
};
} // namespace

void Presenter::Present(Frame* frame, bool is_reusing_frame, bool is_game_frame,
                        u64 anti_lag_frame) {
    PresentSteps steps; // DIAG-GT7-009
#ifndef NDEBUG
    auto* trace = Common::FrameQueueTrace::current;
    struct TracePresentScope {
        Common::FrameQueueTrace::Row* row;
        explicit TracePresentScope(Common::FrameQueueTrace::Row* r) : row(r) {
            if (row)
                row->present_begin = Common::FrameQueueTrace::Now(row->ticket);
        }
        ~TracePresentScope() {
            if (row)
                row->present_end = Common::FrameQueueTrace::Now(row->ticket);
        }
    } trace_scope{trace};
#endif
    // Free the frame for reuse
    const auto free_frame = [&] {
        if (!is_reusing_frame) {
            last_submit_frame = frame;
            std::scoped_lock fl{free_mutex};
            free_queue.push(frame);
            free_cv.notify_one();
        } else if (frame == reusing_frame) {
            // PERF-100: back to the free queue once shown again.
            std::scoped_lock fl{free_mutex};
            reusing_frame = nullptr;
            free_queue.push(frame);
            free_cv.notify_one();
        }
    };

#ifdef RYTY_GPU
    if (!RytyVr::MonitorPictureDue()) {
        free_frame();
        return;
    }
    if (swapchain.FrameGenStartDue()) {
        // FIX-102: frame generation's swapchain takes over the graphics queue, so nothing may be
        // submitted to it or running on it while it is made.
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        (void)instance.GetGraphicsQueue().waitIdle();
        LOG_INFO(Render_Vulkan, "FIX-102: splash screen gone, starting frame generation");
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }
#endif
    // Recreate the swapchain if the window was resized.
    // FIX-218: Recreate waits for the device to go idle and destroys the old swapchain and its
    // semaphores, so it holds the submit lock, as Present's recreate does: Alt+Tab from a
    // borderless window on an RX 6600 XT made the acquire report out of date, and the recreate
    // ran while the command thread submitted ("Device lost during submit").
    if (window.GetWidth() != swapchain.GetWidth() || window.GetHeight() != swapchain.GetHeight()) {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }

    if (!swapchain.AcquireNextImage()) {
        {
            std::scoped_lock submit_lock{Scheduler::submit_mutex}; // FIX-218
            swapchain.Recreate(window.GetWidth(), window.GetHeight());
        }
        if (!swapchain.AcquireNextImage()) {
            // User resizes the window too fast and GPU can't keep up. Skip this frame.
            LOG_WARNING(Render_Vulkan, "Skipping frame!");
            free_frame();
            return;
        }
    }
    steps.Lap(0);

    // Reset fence for queue submission. Do it here instead of GetRenderFrame() because we may
    // skip frame because of slow swapchain recreation. If a frame skip occurs, we skip signal
    // the frame's present fence and future GetRenderFrame() call will hang waiting for this frame.
    const auto reset_result = instance.GetDevice().resetFences(frame->present_done);
    ASSERT_MSG(reset_result == vk::Result::eSuccess,
               "Unexpected error resetting present done fence: {}", vk::to_string(reset_result));

    ImGuiID dockId = ImGui::Core::NewFrame(is_reusing_frame);
#ifdef RYTY_GPU
    // GTS-019: while a replay is exported to video, the screen shows only that (drawn on the
    // swapchain, after the frame copy, so the recorded game frames stay clean).
    {
        int seconds = 0;
        const int state = RytyVideoExportState(&seconds);
        if (state != 0) {
            const ImGuiViewport* view = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(view->Pos);
            ImGui::SetNextWindowSize(view->Size);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::PushStyleColor(ImGuiCol_WindowBg,
                                  state == 1 ? IM_COL32(8, 10, 14, 255) : IM_COL32(8, 10, 14, 190));
            if (ImGui::Begin("##rygt_video_export", nullptr,
                             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
                                 ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings |
                                 ImGuiWindowFlags_NoFocusOnAppearing)) {
                static const char* dots[] = {"", ".", "..", "..."};
                char line[64];
                char sub[64];
                if (state == 1) {
                    std::snprintf(line, sizeof(line), "Exporting video%s", dots[seconds % 4]);
                    std::snprintf(sub, sizeof(sub), "%d:%02d", seconds / 60, seconds % 60);
                } else {
                    std::snprintf(line, sizeof(line), "Video exported");
                    std::snprintf(sub, sizeof(sub), "Saved to Videos\\Gran Turismo Sport");
                }
                ImGui::SetWindowFontScale(std::max(1.5f, view->Size.y / 360.0f));
                const ImVec2 big = ImGui::CalcTextSize("Exporting video...");
                ImGui::SetCursorPos(ImVec2((view->Size.x - big.x) * 0.5f, view->Size.y * 0.5f - big.y));
                ImGui::TextUnformatted(line);
                ImGui::SetWindowFontScale(std::max(1.0f, view->Size.y / 720.0f));
                const ImVec2 small_text = ImGui::CalcTextSize(sub);
                ImGui::SetCursorPos(
                    ImVec2((view->Size.x - small_text.x) * 0.5f, view->Size.y * 0.5f + big.y * 0.25f));
                ImGui::TextUnformatted(sub);
            }
            ImGui::End();
            ImGui::PopStyleColor();
            ImGui::PopStyleVar(2);
        }
    }
#endif
    steps.Lap(1);

    const vk::Image swapchain_image = swapchain.Image();
    const vk::ImageView swapchain_image_view = swapchain.ImageView();

    auto& scheduler = present_scheduler;
    const auto cmdbuf = scheduler.DirectCommandBuffer();
    const u32 capture_with_overlays_count = VideoCore::ConsumeWithOverlaysScreenshotRequests();
    std::optional<ScreenshotReadback> pending_screenshot;
    std::optional<ScreenshotReadback> video_readback; // GTS-015

    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
            .pLabelName = "Present",
        });
    }

    {
        auto* profiler_ctx = instance.GetProfilerContext();
        TracyVkNamedZoneC(profiler_ctx, renderer_gpu_zone, cmdbuf, "Host frame",
                          MarkersPalette::GpuMarkerColor, profiler_ctx != nullptr);

        const vk::Extent2D extent = swapchain.GetExtent();
        const std::array pre_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eShaderRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = frame->image,
                .subresourceRange{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
        };

#ifdef RYTY_GPU
        // GTS-015: while a replay plays, each new game frame is copied for the replay video.
        if (RytyReplayVideoWanted() && is_game_frame && !is_reusing_frame &&
            !Libraries::SystemService::IsSplashVisible() && frame->width != 0 && frame->height != 0) {
            // FIX-SGT-057: capture the packing and transfer of this frame, including across an HDR switch.
            auto& readback = video_readback.emplace(
                instance, ScreenshotKind::WithOverlays, std::vector<std::filesystem::path>{},
                frame->width, frame->height, frame->image_view_format, frame->is_hdr);
            const vk::ImageSubresourceRange whole{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            };
            const vk::ImageMemoryBarrier before_copy{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite |
                                 vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = frame->image,
                .subresourceRange = whole,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                                   vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, before_copy);
            CopyImageToReadback(cmdbuf, frame->image, vk::ImageLayout::eGeneral, readback);
            const vk::BufferMemoryBarrier to_host{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = vk::AccessFlagBits::eHostRead,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = readback.buffer.Handle(),
                .offset = 0,
                .size = VK_WHOLE_SIZE,
            };
            const vk::ImageMemoryBarrier after_copy{
                .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = frame->image,
                .subresourceRange = whole,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                                   vk::PipelineStageFlagBits::eAllCommands |
                                       vk::PipelineStageFlagBits::eHost,
                                   {}, {}, to_host, after_copy);
        }
#endif
        bool swapchain_copied_for_screenshot = false;

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                               vk::PipelineStageFlagBits::eColorAttachmentOutput |
                                   vk::PipelineStageFlagBits::eFragmentShader,
                               vk::DependencyFlagBits::eByRegion, {}, {}, pre_barriers);

        { // Draw the game
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{0.0f});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f)); // PERF-GT7-704: see NewFrame
            ImGui::SetNextWindowDockID(dockId, ImGuiCond_Once);
            if (ImGui::Begin("Display##game_display", nullptr, ImGuiWindowFlags_NoNav)) {
                auto game_texture = frame->imgui_texture;
                auto game_width = frame->width;
                auto game_height = frame->height;

                if (Libraries::SystemService::IsSplashVisible()) { // draw splash
                    if (!splash_img.has_value()) {
                        splash_img.emplace();
                        const auto& splash_data = Common::ElfInfo::Instance().GetSplashData();
                        if (!splash_data.empty()) {
                            splash_img = ImGui::RefCountedTexture::DecodePngTexture(splash_data);
                        }
                    }
                    if (auto& splash_image = this->splash_img.value()) {
                        auto [im_id, width, height] = splash_image.GetTexture();
                        game_texture = im_id;
                        game_width = width;
                        game_height = height;
                    }
                }

                ImVec2 contentArea = ImGui::GetContentRegionAvail();
                SetExpectedGameSize((s32)contentArea.x, (s32)contentArea.y);

#ifdef RYTY_GPU
                // GFX-GT7-433: both eyes side by side, which the game squeezes into its 16:9: in their own shape.
                if (const float shape = RytyVr::MonitorAspect();
                    shape > 0.0f && game_texture == frame->imgui_texture) {
                    game_width = static_cast<decltype(game_width)>(float(game_height) * shape + 0.5f);
                }
#endif
                const bool stretch =
                    StretchToWindow() && game_texture == frame->imgui_texture; // not the splash
                const auto imgRect =
                    stretch ? vk::Rect2D{{0, 0}, {static_cast<u32>(contentArea.x),
                                                  static_cast<u32>(contentArea.y)}}
                            : FitImage(game_width, game_height, (s32)contentArea.x,
                                       (s32)contentArea.y);
                ImVec2 offset{
                    static_cast<float>(imgRect.offset.x),
                    static_cast<float>(imgRect.offset.y),
                };
                ImVec2 size{
                    static_cast<float>(imgRect.extent.width),
                    static_cast<float>(imgRect.extent.height),
                };

                ImGui::SetCursorPos(ImGui::GetCursorStartPos() + offset);
                ImGui::Image(game_texture, size);
                {
                    // FIX-SGT-199: the picture's rectangle in the swapchain, for frame generation.
                    const ImVec2 min = ImGui::GetItemRectMin();
                    const ImVec2 item = ImGui::GetItemRectSize();
                    framegen_picture = vk::Rect2D{{s32(min.x + .5f), s32(min.y + .5f)},
                                                  {u32(item.x + .5f), u32(item.y + .5f)}};
                }
                if (stretch) {
                    DrawHudEditor(ImGui::GetItemRectMin(), ImGui::GetItemRectSize());
                }

                if (EmulatorSettings.IsNullGPU()) {
                    Core::Devtools::Layer::DrawNullGpuNotice();
                }
            }
            ImGui::End();
            ImGui::PopStyleVar(3);
            ImGui::PopStyleColor();
        }
        {
            const CmdBuf marked{cmdbuf};
            const CommandMark mark{marked, "window frame", std::source_location::current(), {}};
            ImGui::Core::Render(cmdbuf, swapchain_image_view, swapchain.GetExtent());
        }

        // Not of a minimized window (a 0x0 swapchain: a 0-byte readback buffer stopped the game).
        const bool recorder_frame =
            capture_with_overlays_count == 0 && FlashWatchScreen() &&
            (FlashWatchMode() < 3 || g_recorder_in_flight.load(std::memory_order_relaxed) < 3);
        if ((capture_with_overlays_count > 0 || recorder_frame) && extent.width != 0 &&
            extent.height != 0) {
            auto& readback = pending_screenshot.emplace(
                instance, ScreenshotKind::WithOverlays,
                BuildScreenshotPaths(ScreenshotKind::WithOverlays, capture_with_overlays_count),
                extent.width, extent.height,
                swapchain.GetHDR() ? vk::Format::eA2B10G10R10UnormPack32
                                   : swapchain.GetSurfaceFormat().format,
                swapchain.GetHDR());
            if (capture_with_overlays_count == 0) {
                readback.recorder = true;
                g_recorder_in_flight.fetch_add(1, std::memory_order_relaxed);
            }

            const vk::ImageMemoryBarrier to_transfer{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            };

            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                   vk::PipelineStageFlagBits::eTransfer,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, to_transfer);
            CopyImageToReadback(cmdbuf, swapchain_image, vk::ImageLayout::eTransferSrcOptimal,
                                readback);
            swapchain_copied_for_screenshot = true;
        }

        const vk::AccessFlags post_src_access_mask =
            swapchain_copied_for_screenshot ? vk::AccessFlagBits::eTransferRead
                                            : vk::AccessFlagBits::eColorAttachmentWrite;
        const vk::ImageLayout post_old_layout = swapchain_copied_for_screenshot
                                                    ? vk::ImageLayout::eTransferSrcOptimal
                                                    : vk::ImageLayout::eColorAttachmentOptimal;
        const vk::ImageMemoryBarrier post_barrier{
            .srcAccessMask = post_src_access_mask,
            .dstAccessMask = swapchain.IsHybridHDR()
                ? vk::AccessFlagBits::eTransferRead
                : vk::AccessFlagBits::eNone,
            .oldLayout = post_old_layout,
            .newLayout = swapchain.IsHybridHDR()
                ? vk::ImageLayout::eTransferSrcOptimal
                : vk::ImageLayout::ePresentSrcKHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = swapchain_image,
            .subresourceRange{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eAllCommands,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barrier);
#ifdef RYTY_GPU
        RytyDlssG::SetFreshFrame(is_game_frame && !is_reusing_frame &&
                                !Libraries::SystemService::IsSplashVisible());
#endif
#ifdef RYTY_GPU
        auto& snapshot = frame->framegen_scene;
        auto fg_inputs = snapshot.inputs;

        if (swapchain.IsHybridHDR() && (RytyFrameGen::Requested() || IsHybridDlssGActive()) &&
            fg_inputs.valid && fg_inputs.hudless) {

            const auto target = swapchain.GetExtent();
            const auto source = fg_inputs.hudless_size;
            const auto rect = framegen_picture;

            const bool valid_rect =
                source.width && source.height &&
                rect.offset.x >= 0 && rect.offset.y >= 0 &&
                rect.extent.width && rect.extent.height &&
                u64(rect.offset.x) + rect.extent.width <= target.width &&
                u64(rect.offset.y) + rect.extent.height <= target.height;

            if (!valid_rect) {
                fg_inputs.hudless = vk::Image{};
                fg_inputs.hudless_view = vk::ImageView{};
            } else if (source != target ||
                       rect.extent != target ||
                       rect.offset.x != 0 || rect.offset.y != 0) {

                if (snapshot.hybrid_hudless_size != target ||
                    snapshot.hybrid_hudless_format != fg_inputs.hudless_format) {

                    snapshot.hybrid_hudless_view.reset();
                    snapshot.hybrid_hudless = VideoCore::UniqueImage{
                        instance.GetDevice(), instance.GetAllocator()};

                    snapshot.hybrid_hudless.Create({
                        .imageType = vk::ImageType::e2D,
                        .format = fg_inputs.hudless_format,
                        .extent = {target.width, target.height, 1},
                        .mipLevels = 1,
                        .arrayLayers = 1,
                        .samples = vk::SampleCountFlagBits::e1,
                        .usage = vk::ImageUsageFlagBits::eTransferSrc |
                                 vk::ImageUsageFlagBits::eTransferDst |
                                 vk::ImageUsageFlagBits::eSampled});

                    snapshot.hybrid_hudless_view = Check<"create hybrid FG HUD-less view">(
                        instance.GetDevice().createImageViewUnique({
                            .image = snapshot.hybrid_hudless,
                            .viewType = vk::ImageViewType::e2D,
                            .format = fg_inputs.hudless_format,
                            .subresourceRange = {
                                vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}));

                    snapshot.hybrid_hudless_size = target;
                    snapshot.hybrid_hudless_format = fg_inputs.hudless_format;
                }

                const vk::ImageSubresourceRange range{
                    vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

                const vk::ImageSubresourceLayers layers{
                    vk::ImageAspectFlagBits::eColor, 0, 0, 1};

                const auto barrier = [&](vk::Image image,
                                         vk::ImageLayout old_layout,
                                         vk::ImageLayout new_layout,
                                         vk::AccessFlags src_access,
                                         vk::AccessFlags dst_access) {
                    const vk::ImageMemoryBarrier b{
                        .srcAccessMask = src_access,
                        .dstAccessMask = dst_access,
                        .oldLayout = old_layout,
                        .newLayout = new_layout,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = image,
                        .subresourceRange = range};

                    cmdbuf.pipelineBarrier(
                        vk::PipelineStageFlagBits::eAllCommands,
                        vk::PipelineStageFlagBits::eAllCommands,
                        {}, {}, {}, b);
                };

                const vk::Image dst = snapshot.hybrid_hudless;

                barrier(fg_inputs.hudless,
                    vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::ImageLayout::eTransferSrcOptimal,
                    vk::AccessFlagBits::eMemoryWrite |
                    vk::AccessFlagBits::eShaderRead,
                    vk::AccessFlagBits::eTransferRead);

                barrier(dst,
                    vk::ImageLayout::eUndefined,
                    vk::ImageLayout::eTransferDstOptimal,
                    {}, vk::AccessFlagBits::eTransferWrite);

                cmdbuf.clearColorImage(dst,
                    vk::ImageLayout::eTransferDstOptimal,
                    vk::ClearColorValue{std::array<float, 4>{0, 0, 0, 1}},
                    range);

                barrier(dst,
                    vk::ImageLayout::eTransferDstOptimal,
                    vk::ImageLayout::eTransferDstOptimal,
                    vk::AccessFlagBits::eTransferWrite,
                    vk::AccessFlagBits::eTransferWrite);

                if (source == rect.extent) {
                    const vk::ImageCopy copy{
                        .srcSubresource = layers,
                        .srcOffset = {0, 0, 0},
                        .dstSubresource = layers,
                        .dstOffset = {rect.offset.x, rect.offset.y, 0},
                        .extent = {source.width, source.height, 1}};

                    cmdbuf.copyImage(
                        fg_inputs.hudless, vk::ImageLayout::eTransferSrcOptimal,
                        dst, vk::ImageLayout::eTransferDstOptimal, copy);
                } else {
                    const vk::ImageBlit blit{
                        .srcSubresource = layers,
                        .srcOffsets = std::array<vk::Offset3D, 2>{
                            vk::Offset3D{0, 0, 0},
                            vk::Offset3D{s32(source.width), s32(source.height), 1}},
                        .dstSubresource = layers,
                        .dstOffsets = std::array<vk::Offset3D, 2>{
                            vk::Offset3D{rect.offset.x, rect.offset.y, 0},
                            vk::Offset3D{
                                rect.offset.x + s32(rect.extent.width),
                                rect.offset.y + s32(rect.extent.height), 1}}};

                    cmdbuf.blitImage(
                        fg_inputs.hudless, vk::ImageLayout::eTransferSrcOptimal,
                        dst, vk::ImageLayout::eTransferDstOptimal,
                        blit, vk::Filter::eNearest);
                }

                barrier(fg_inputs.hudless,
                    vk::ImageLayout::eTransferSrcOptimal,
                    vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::AccessFlagBits::eTransferRead,
                    vk::AccessFlagBits::eShaderRead);

                barrier(dst,
                    vk::ImageLayout::eTransferDstOptimal,
                    vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::AccessFlagBits::eTransferWrite,
                    vk::AccessFlagBits::eShaderRead);

                fg_inputs.hudless = dst;
                fg_inputs.hudless_view = snapshot.hybrid_hudless_view.get();
                fg_inputs.hudless_size = target;
            }
        }

        swapchain.PrepareFrameGeneration(cmdbuf,
            fg_inputs.valid ? &fg_inputs : nullptr,
            is_game_frame && !is_reusing_frame && !Libraries::SystemService::IsSplashVisible(),
            framegen_picture);
#else
        swapchain.PrepareFrameGeneration(cmdbuf);
#endif

        if (profiler_ctx) {
            TracyVkCollect(profiler_ctx, cmdbuf);
        }
    }
    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.endDebugUtilsLabelEXT();
    }
    steps.Lap(2);

#ifdef RYTY_GPU
    if (video_readback) {
        scheduler.DeferPriorityOperation([readback = std::move(video_readback)]() mutable {
            const auto& pixels = readback->buffer.mapped_data;
            const u64 byte_size = u64{readback->width} * readback->height * 4;
            if (pixels.size() < byte_size) {
                LOG_ERROR(Render_Vulkan, "Replay readback buffer too small (have {}, need {})",
                          pixels.size(), byte_size);
                return;
            }
            readback->buffer.Invalidate(0, byte_size);
            RytyReplayVideoFrame(pixels.data(), readback->width, readback->height,
                                 readback->format, readback->hdr_encoded);
        });
    }
#endif
    // Flush vulkan commands.
    if (pending_screenshot) {
        scheduler.DeferPriorityOperation([deferred_screenshot = std::move(pending_screenshot)]() {
            SavePendingScreenshot(deferred_screenshot.value());
        });
    }

    // PERF-084: the work the frame waits for is on the same queue, so it must be submitted
    // first (a command thread submits it after the flush that recorded it).
    if (frame->ready_scheduler) {
#ifndef NDEBUG
        if (trace)
            trace->wait_begin = Common::FrameQueueTrace::Now(trace->ticket);
#endif
        frame->ready_scheduler->WaitSubmitted(frame->ready_tick);
#ifndef NDEBUG
        if (trace)
            trace->wait_end = Common::FrameQueueTrace::Now(trace->ticket);
#endif
    }
    steps.Lap(3);
    SubmitInfo info{};
    if (!swapchain.IsHybridHDR()) {
        info.AddWait(swapchain.GetImageAcquiredSemaphore());
    }
    info.AddWait(frame->ready_semaphore, frame->ready_tick);
    if (!swapchain.IsHybridHDR()) {
        info.AddSignal(swapchain.GetPresentReadySemaphore());
    }
    const bool hybrid = swapchain.IsHybridHDR();

    if (!hybrid) {
        info.AddSignal(frame->present_done);
    }

    const u64 present_tick = scheduler.Flush(info);

    bool ready = true;
    if (hybrid) {
        scheduler.WaitSubmitted(present_tick);
        ready = swapchain.WaitForHybridPresent(); // FIX-SGT-472
    }
    steps.Lap(4);

    // Present to swapchain.
    {
        RYDIAG_SCOPE(Present);
#ifndef NDEBUG
        if (trace)
            trace->lock_attempt = Common::FrameQueueTrace::Now(trace->ticket);
#endif
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
#ifndef NDEBUG
        if (trace)
            trace->lock_acquired = Common::FrameQueueTrace::Now(trace->ticket);
#endif
        steps.Lap(5);
        const bool presented = ready && swapchain.Present(anti_lag_frame);

        if (hybrid) {
            const vk::SubmitInfo completion{};

            const auto result = instance.GetGraphicsQueue().submit(
                completion, frame->present_done);

            ASSERT_MSG(result == vk::Result::eSuccess,
                "Hybrid frame completion failed: {}",
                vk::to_string(result));
        }
#ifndef NDEBUG
        if (trace) {
            trace->swapchain_return = Common::FrameQueueTrace::Now(trace->ticket);
            trace->present_outcome = presented ? 1 : 2;
        }
#endif
        if (!presented) {
            swapchain.Recreate(window.GetWidth(), window.GetHeight());
        }
        steps.Lap(6);
    }
    steps.Report();

    free_frame();
    if (!is_reusing_frame && is_game_frame) {
        DebugState.IncFlipFrameNum();
        Common::NoteGameFrameCadence();
        Common::NoteGameFrame();
        RyDiag::FrameShown();
    }
}

Frame* Presenter::GetRenderFrame() {
#ifndef NDEBUG
    // PERF-DIAG-002: how long the GPU thread waits here for a free presentation frame.
    const auto wait_start = std::chrono::steady_clock::now();
    struct WaitStats {
        std::chrono::steady_clock::time_point window{};
        u32 count{};
        double total_ms{}, max_ms{};
    };
    static WaitStats stats;
    const auto record_wait = [&] {
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - wait_start).count();
        RyDiag::RecordElapsed(RyDiag::Zone::PresentWait, now - wait_start);
        if (stats.window == std::chrono::steady_clock::time_point{}) {
            stats.window = now;
        }
        ++stats.count;
        stats.total_ms += ms;
        stats.max_ms = std::max(stats.max_ms, ms);
        if (now - stats.window >= std::chrono::seconds{2}) {
            LOG_WARNING(Render_Vulkan,
                        "Render frame waits: {} in {:.1f} s, total {:.1f} ms, max {:.2f} ms",
                        stats.count, std::chrono::duration<double>(now - stats.window).count(),
                        stats.total_ms, stats.max_ms);
            stats = {};
            stats.window = now;
        }
    };
#endif
    // Wait for free presentation frames
    Frame* frame;
    {
        std::unique_lock lock{free_mutex};
        free_cv.wait(lock, [this] { return !free_queue.empty(); });
        LOG_DEBUG(Render_Vulkan, "Got render frame, remaining {}", free_queue.size() - 1);

        // Take the frame from the queue
        frame = free_queue.front();
        free_queue.pop();
    }

    const vk::Device device = instance.GetDevice();
    vk::Result result{};

    const auto wait = [&]() {
        const DeviceWaitWatch watched{"wait for a free frame",
                                      WatchedWork::Submitted}; // FIX-SGT-292
        result = device.waitForFences(frame->present_done, false, std::numeric_limits<u64>::max());
        return result;
    };

    // Wait for the presentation to be finished so all frame resources are free
    while (wait() != vk::Result::eSuccess) {
        if (result == vk::Result::eErrorDeviceLost) {
            instance.LogDeviceFault();
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost,
                   "Device lost during waiting for a frame");
        // Retry if the waiting times out
        if (result == vk::Result::eTimeout) {
            continue;
        }
    }
#ifndef NDEBUG
    record_wait();
#endif
#ifdef RYTY_GPU
    frame->framegen_scene.inputs = {}; // never reuse another scene's metadata on a blank frame
    frame->framegen_scene.hudless_scene_valid = false;
#endif

    if (frame->width != expected_frame_width || frame->height != expected_frame_height ||
        frame->is_hdr != swapchain.GetHDR()) {
        RecreateFrame(frame, expected_frame_width, expected_frame_height);
    }

    return frame;
}

void Presenter::SetExpectedGameSize(s32 width, s32 height) {
    const float ratio = (float)width / (float)height;

    expected_frame_height = height;
    expected_frame_width = width;
    if (StretchToWindow()) {
        return; // GTS-009: the frame takes the window's shape; the passes scale to it
    }
    if (ratio > expected_ratio) {
        expected_frame_width = static_cast<s32>(height * expected_ratio);
    } else {
        expected_frame_height = static_cast<s32>(width / expected_ratio);
    }
}

} // namespace Vulkan
