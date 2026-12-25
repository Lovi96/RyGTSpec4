// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

#include <windows.h>
#include <wingdi.h>

#include "common/types.h"

#pragma comment(lib, "gdi32")
#pragma comment(lib, "user32")

/// FEAT-GT7-881: the small cards over the picture in the headset: the game's pictures a second (FEAT-GT7-392) and, in test builds, what
/// this start is about. Painted into plain memory with Windows' own smooth letters, about 40 pixels to a degree: the headset draws such
/// layers into a view of few pixels, so a finer picture would only shimmer.
namespace Vulkan::RytyVr::Cards {

struct Colour {
    u8 r, g, b;
};
inline constexpr Colour kBack{14, 17, 22}, kText{244, 246, 248}, kSoft{168, 176, 186}, kGood{88, 214, 120}, kFair{247, 190, 72}, kPoor{255, 98, 92};
inline constexpr float kBackAlpha = 0.74f;
/// What the number is worth at the headset's 90 Hz.
inline constexpr Colour Worth(u32 pictures) {
    return pictures >= 88 ? kGood : pictures >= 80 ? kFair : kPoor;
}

/// Pixels as VK_FORMAT_R8G8B8A8 has them, alpha not multiplied in.
class Card {
public:
    Card(u32 width, u32 height) : wide{width}, high{height}, pixels(size_t(width) * height) {}
    const std::vector<u32>& Pixels() const {
        return pixels;
    }
    u32 Width() const {
        return wide;
    }
    u32 Height() const {
        return high;
    }

    /// A dark ground with round corners; what lay there is gone.
    void Ground(u32 left, u32 top, u32 width, u32 height, float radius) {
        for (u32 y = top; y < std::min(high, top + height); ++y) {
            for (u32 x = left; x < std::min(wide, left + width); ++x) {
                pixels[size_t(y) * wide + x] = Packed(kBack, kBackAlpha * Inside(x, y, float(left), float(top), float(width), float(height), radius));
            }
        }
    }
    /// A bar with round ends, over what is there.
    void Bar(float left, float top, float width, float height, Colour colour, float strength = 1.0f) {
        if (width <= 0 || height <= 0) return;
        const float radius = std::min(width, height) * 0.5f;
        for (u32 y = u32(std::max(top, 0.0f)); y < std::min(high, u32(top + height + 1)); ++y) {
            for (u32 x = u32(std::max(left, 0.0f)); x < std::min(wide, u32(left + width + 1)); ++x) {
                Over(x, y, colour, strength * Inside(x, y, left, top, width, height, radius));
            }
        }
    }
    /// Text in a box, cut with "..." where it does not fit; its width in pixels, and its height at `used`.
    u32 Text(const std::wstring& text, RECT box, int size, int weight, Colour colour, UINT how, u32* used = nullptr) {
        const int width = box.right - box.left, height = box.bottom - box.top;
        if (used) *used = 0;
        if (text.empty() || width <= 0 || height <= 0) return 0;
        const HDC dc = CreateCompatibleDC(nullptr);
        if (!dc) return 0;
        BITMAPINFO info{};
        BITMAPINFOHEADER& head = info.bmiHeader;
        head.biSize = sizeof(head), head.biWidth = width, head.biHeight = -height, head.biPlanes = 1, head.biBitCount = 32, head.biCompression = BI_RGB;
        void* bits = nullptr;
        const HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        const HFONT font = CreateFontW(-size, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                       DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        u32 across = 0;
        if (bitmap && font && bits) {
            const HGDIOBJ old_bitmap = SelectObject(dc, bitmap), old_font = SelectObject(dc, font);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            RECT all{0, 0, width, height}, fits = all;
            DrawTextW(dc, text.c_str(), int(text.size()), &fits, how | DT_CALCRECT | DT_NOPREFIX);
            DrawTextW(dc, text.c_str(), int(text.size()), &all, how | DT_NOPREFIX | DT_END_ELLIPSIS);
            GdiFlush();
            across = u32(std::clamp<int>(fits.right - fits.left, 0, width));
            if (used) *used = u32(std::clamp<int>(fits.bottom - fits.top, 0, height));
            const u32* const from = static_cast<const u32*>(bits);
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    const u32 cover = from[size_t(y) * width + x] & 0xff;
                    const int to_x = box.left + x, to_y = box.top + y;
                    if (cover != 0 && to_x >= 0 && to_y >= 0 && u32(to_x) < wide && u32(to_y) < high) Over(u32(to_x), u32(to_y), colour, float(cover) / 255.0f);
                }
            }
            SelectObject(dc, old_font), SelectObject(dc, old_bitmap);
        }
        if (font) DeleteObject(font);
        if (bitmap) DeleteObject(bitmap);
        DeleteDC(dc);
        return across;
    }

private:
    static u32 Packed(Colour c, float alpha) {
        return u32(std::lround(std::clamp(alpha, 0.0f, 1.0f) * 255.0f)) << 24 | u32(c.b) << 16 | u32(c.g) << 8 | c.r;
    }
    /// How much of the pixel lies in the box with round corners.
    static float Inside(u32 x, u32 y, float left, float top, float width, float height, float radius) {
        const float half_x = width * 0.5f, half_y = height * 0.5f;
        const float across = std::abs(float(x) + 0.5f - left - half_x) - half_x + radius, down = std::abs(float(y) + 0.5f - top - half_y) - half_y + radius;
        const float away = std::hypot(std::max(across, 0.0f), std::max(down, 0.0f)) + std::min(std::max(across, down), 0.0f) - radius;
        return std::clamp(0.5f - away, 0.0f, 1.0f);
    }
    void Over(u32 x, u32 y, Colour colour, float cover) {
        if (cover <= 0.0f) return;
        u32& at = pixels[size_t(y) * wide + x];
        const float under = float(at >> 24) / 255.0f, alpha = cover + under * (1.0f - cover);
        const auto mix = [&](u8 above, u32 below) { return u8(std::lround((above * cover + float(below & 0xff) * under * (1.0f - cover)) / alpha)); };
        at = Packed({mix(colour.r, at), mix(colour.g, at >> 8), mix(colour.b, at >> 16)}, alpha);
    }
    u32 wide, high;
    std::vector<u32> pixels;
};

// All of it is one picture, one layer for the headset: with two of them Varjo's compositor fell back to half its refreshes now and then
// (SUGO 74 instead of 84 pictures/s; each alone cost nothing).
inline constexpr u32 kRateWidth = 264, kSophyWidth = 176, kRateHeight = 120;
/// The grounds and what does not change with the number.
inline void Base(Card& card, bool rate, bool sophy) {
    if (rate) {
        card.Ground(0, 0, kRateWidth, kRateHeight, 20);
        card.Bar(24, 96, 216, 8, kSoft, 0.28f);
    }
    if (sophy) { // FEAT-GT7-468
        const LONG left = rate ? kRateWidth + 10 : 0;
        card.Ground(u32(left), 0, kSophyWidth, 64, 20);
        card.Text(L"SOPHY", {left, 0, left + LONG(kSophyWidth), 62}, 34, FW_SEMIBOLD, kText, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    }
}
/// The number, "fps", and below them how much of the headset's 90 it is.
inline void Rate(Card& card, u32 pictures) {
    const Colour colour = Worth(pictures);
    const u32 across = card.Text(std::to_wstring(std::min(pictures, 999u)), {24, 0, 200, 98}, 74, FW_SEMIBOLD, kText, DT_SINGLELINE | DT_VCENTER);
    card.Text(L"fps", {LONG(24 + across + 10), 42, 264, 84}, 30, FW_SEMIBOLD, colour, DT_SINGLELINE | DT_VCENTER);
    card.Bar(24, 96, 216.0f * float(std::min(pictures, 90u)) / 90.0f, 8, colour);
}

#ifdef RYGT_VR_DEV
/// What this start is about: RYGT_TEST_TITLE and RYGT_TEST_ABOUT, kept as UTF-8 (the narrow getenv would give the ANSI code page), set by the test scripts. Not in the builds for playing.
struct TestRun {
    std::string title, about;
};
inline const TestRun& Test() {
    static const TestRun run = [] {
        const auto read = [](const wchar_t* name) {
            const wchar_t* const text = _wgetenv(name);
            const std::wstring wide = std::wstring{text ? text : L""}.substr(0, 400);
            std::string narrow(size_t(std::max(WideCharToMultiByte(CP_UTF8, 0, wide.data(), int(wide.size()), nullptr, 0, nullptr, nullptr), 0)), '\0');
            if (!narrow.empty()) WideCharToMultiByte(CP_UTF8, 0, wide.data(), int(wide.size()), narrow.data(), int(narrow.size()), nullptr, nullptr);
            return narrow;
        };
        return TestRun{read(L"RYGT_TEST_TITLE"), read(L"RYGT_TEST_ABOUT")};
    }();
    return run;
}
inline std::wstring Wide(const std::string& text) {
    std::wstring wide(size_t(std::max(MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0), 0)), L'\0');
    if (!wide.empty()) MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), wide.data(), int(wide.size()));
    return wide;
}
inline constexpr u32 kTitleWidth = 760, kTitleHeight = 200, kTitleTop = kRateHeight + 10;
inline void Title(Card& card, const TestRun& run) {
    const LONG top = LONG(kTitleTop);
    card.Ground(0, kTitleTop, kTitleWidth, kTitleHeight, 20);
    card.Bar(20, float(top + 24), 7, float(kTitleHeight - 48), {92, 168, 255});
    card.Text(Wide(run.title), {44, top + 14, LONG(kTitleWidth - 20), top + 66}, 38, FW_SEMIBOLD, kText, DT_SINGLELINE | DT_VCENTER);
    card.Text(Wide(run.about), {44, top + 68, LONG(kTitleWidth - 20), top + LONG(kTitleHeight - 12)}, 28, FW_NORMAL, {206, 212, 220}, DT_WORDBREAK | DT_EDITCONTROL);
}
#endif

} // namespace Vulkan::RytyVr::Cards
