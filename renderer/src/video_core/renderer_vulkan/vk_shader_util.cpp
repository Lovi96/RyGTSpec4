// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <xxhash.h>

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/ryty_config.h"
#include "core/emulator_settings.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#ifdef RYTY_GPU
#include "ryty_gpu/ryty_vr_focus.h"
#include "ryty_gpu/ryty_vr_probe.h"
#endif

namespace Vulkan {

namespace {
std::mutex code_mutex;
std::unordered_map<VkDevice, std::unordered_map<VkShaderModule, std::vector<u32>>> module_code;
// FIX-SGT-192: each module's SPIR-V hash, for keys that stay the same from one run to the next.
std::mutex hash_mutex;
std::unordered_map<VkShaderModule, u64> module_hashes;

// FIX-GT7-143: the brightness of GT7's own interface on an HDR output ("paper white").
//
// GT7's interface and HUD pixel shaders have an HDR variant each (menu_shaders.bin, techniques
// named ...HD1...). It decodes sRGB, goes to BT.2020, multiplies by the literal 0.025 and encodes
// PQ: white comes out at 0.025 x 10,000 = 250 nits, whatever display the game was told of. No
// variable of the game feeds that number (its HDR settings were changed while it ran, and its
// memory searched: the interface never moved), so the literal is replaced here, in the translated
// shader, as its module is made: the shader store keeps the game's own code.
//
// The shaders that read an interface picture back (blurred or faded panels, pictures drawn in two
// steps) decode PQ and return to BT.709 through a matrix with the inverse built in, 40 times the
// standard one. Its nine constants are rescaled the other way in the same shader, so what is
// decoded and encoded again keeps its luminance and only what is drawn from sRGB takes the new
// white (with the literal alone, the title screen's picture was scaled twice: measured 0.36 of
// its luminance for 150 nits asked, 0.6 expected).
//
// GPU.hdr_paper_white_nits in the launcher's settings (50 to 1000, with HDR output allowed;
// SHADGT_HDR_PAPER_WHITE_NITS overrides it) gives the nits of the interface's white. Unset, or 250,
// nothing is touched.
//
// A shader is taken for one of those when its float constants hold the literal together with the
// sRGB threshold and the five PQ constants: 27 shaders of a 15,722-shader store, all of them the
// interface's, each with that literal once; no shader has the literal with part of the rest.
//
// Seven other shaders hold the x40 matrix with an sRGB encode and no literal: the SDR mode's
// readers of a PQ picture (stored before any HDR session). They are left alone, as SDR needs.
// Not proven: that none of them runs in HDR mode on a picture holding interface, where it would
// be off by the new white over 250.
//
// A new white is new code for these shaders: the driver's cache, the shader-object binaries and
// the compile pack know them by their code, so they are compiled again at their first use.
constexpr u32 InterfaceWhite = 0x3ccccccc; // 0.025 as the game holds it, one step under the float
constexpr u32 SrgbThreshold = 0x3d25aed5;  // 0.0404499, 12.92 x 0.0031308
constexpr u32 PqM1 = 0x3e232000;           // 0.1593017578125
constexpr u32 PqM2 = 0x429db000;           // 78.84375
constexpr u32 PqC1 = 0x3f560000;           // 0.8359375
constexpr u32 PqC2 = 0x4196d000;           // 18.8515625
constexpr u32 PqC3 = 0x41958000;           // 18.6875
// BT.2020 to BT.709 times 40 (1 / 0.025), as the shaders hold it.
constexpr std::array<float, 9> DecodeMatrix{
    66.41986846923828125f,     -23.50626373291015625f, -2.913595676422119140625f,
    -4.981883525848388671875f, 45.31580352783203125f,  -0.3339198529720306396484375f,
    -0.72614729404449462890625f, -4.023891448974609375f, 44.75003814697265625f,
};

/// The constant to put in place of 0.025 (nits / 10000 as a float's bits), or 0 for no change.
u32 InterfaceWhiteWanted() {
    static const u32 wanted = [] {
        double nits = 0.0;
        const char* env = std::getenv("SHADGT_HDR_PAPER_WHITE_NITS");
        if (env != nullptr && env[0] != 0) {
            nits = std::atof(env);
        } else {
            // HDR output allowed as the swapchain reads it (the game's settings, else the
            // global ones).
            const auto set = Common::RytyGameConfigValue("hdr_paper_white_nits");
            if (!EmulatorSettings.IsHdrAllowed() || !set) {
                return 0u;
            }
            nits = std::atof(set->c_str());
        }
        if (!(nits >= 50.0 && nits <= 1000.0) || nits == 250.0) {
            return 0u;
        }
        const float scale = static_cast<float>(nits / 10000.0);
        u32 bits;
        std::memcpy(&bits, &scale, sizeof(bits));
        LOG_INFO(Render_Vulkan, "FIX-GT7-143: the game's interface white at {} nits on an HDR output",
                 nits);
        return bits;
    }();
    return wanted;
}

struct InterfaceConstants {
    std::vector<size_t> white;                     // words holding 0.025
    std::vector<std::pair<size_t, float>> decode;  // words holding a decode matrix constant
};

/// The words to change in an HDR interface shader's constants; none for any other shader.
InterfaceConstants FindInterfaceWhite(std::span<const u32> code) {
    constexpr u32 OpConstant = 43;
    constexpr u32 OpFunction = 54;
    InterfaceConstants places;
    if (code.size() < 5 || code[0] != 0x07230203) {
        return places;
    }
    u32 seen = 0;
    for (size_t at = 5; at < code.size();) {
        const u32 count = code[at] >> 16;
        const u32 op = code[at] & 0xffff;
        if (count == 0 || at + count > code.size() || op == OpFunction) {
            break; // constants come before the first function
        }
        if (op == OpConstant && count == 4) {
            switch (code[at + 3]) {
            case InterfaceWhite:
                places.white.push_back(at + 3);
                break;
            case SrgbThreshold:
                seen |= 1;
                break;
            case PqM1:
                seen |= 2;
                break;
            case PqM2:
                seen |= 4;
                break;
            case PqC1:
                seen |= 8;
                break;
            case PqC2:
                seen |= 16;
                break;
            case PqC3:
                seen |= 32;
                break;
            default:
                for (const float value : DecodeMatrix) {
                    if (code[at + 3] == std::bit_cast<u32>(value)) {
                        places.decode.emplace_back(at + 3, value);
                    }
                }
                break;
            }
        }
        at += count;
    }
    if (seen != 63) {
        places.white.clear();
        places.decode.clear();
    }
    return places;
}
} // namespace

float InterfaceWhiteNits() {
    const u32 white = InterfaceWhiteWanted();
    return white ? std::bit_cast<float>(white) * 10000.0f : 250.0f;
}

std::vector<u32> ModuleCode(vk::Device device, vk::ShaderModule module) {
    std::scoped_lock lock{code_mutex};
    const auto by_device = module_code.find(static_cast<VkDevice>(device));
    if (by_device == module_code.end()) return {};
    const auto it = by_device->second.find(static_cast<VkShaderModule>(module));
    return it != by_device->second.end() ? it->second : std::vector<u32>{};
}

std::vector<u32> ModuleCode(vk::ShaderModule module) {
    std::scoped_lock lock{code_mutex};
    for (const auto& [device, modules] : module_code) {
        if (const auto it = modules.find(static_cast<VkShaderModule>(module)); it != modules.end())
            return it->second;
    }
    return {};
}

void RememberModuleHash(vk::ShaderModule module, std::span<const u32> code) {
    const u64 hash = XXH3_64bits(code.data(), code.size_bytes()) | 1; // never 0
    std::scoped_lock lock{hash_mutex};
    module_hashes.insert_or_assign(static_cast<VkShaderModule>(module), hash);
}

u64 ModuleHash(vk::ShaderModule module) {
    std::scoped_lock lock{hash_mutex};
    const auto it = module_hashes.find(static_cast<VkShaderModule>(module));
    return it != module_hashes.end() ? it->second : 0;
}

void ForgetModuleCode(vk::Device device, vk::ShaderModule module) {
    {
        std::scoped_lock lock{hash_mutex};
        module_hashes.erase(static_cast<VkShaderModule>(module));
    }
    std::scoped_lock lock{code_mutex};
    if (const auto it = module_code.find(static_cast<VkDevice>(device)); it != module_code.end())
        it->second.erase(static_cast<VkShaderModule>(module));
}

void ClearModuleCode(vk::Device device) {
    std::scoped_lock lock{code_mutex};
    module_code.erase(static_cast<VkDevice>(device));
}

namespace {
// FIX-GT7-774: loops of GT7's that a count of 0 in memory sends round 2^32 times, which loses the device: the card is at
// one wave when it is given up, without a wrong address (six times from 12-20 to 12-22).
// - compute, `i < count - 1`: the detail levels in the culling (cs 5972569e), the particles' curves (328363fd, a9b05c52,
//   6acda3e7, 323618e9). Ends after 2^20 turns now; the counts are 4 at most in the one, 16 bits in the others.
// - hull shaders, `do ... while (count-- != 1)` over a patch's control points, some 1,500 programs: `> 1` now, the same for
//   every count but 0.
// That one of them was it is not proven. SHADGT_LOOP_LIMITS=0: as the game has them.
bool LoopLimits(std::span<const u32> code, std::vector<u32>& out) {
    static const bool on = [] {
        const char* env = std::getenv("SHADGT_LOOP_LIMITS");
        return !(env && env[0] == '0');
    }();
    if (!on || !Common::IsGt7() || code.size() < 5) return false;
    enum : u32 { ExtInstImport = 11, ExtInst = 12, EntryPoint = 15, Constant = 43, IAdd = 128, INotEqual = 171, UGreaterThan = 172, ULessThan = 176, Phi = 245, UMin = 38 };
    constexpr u32 MostTurns = 1u << 20;
    u32 model = ~0u, glsl = 0;
    std::vector<u32> ones, minus_ones; // the constants with these bits, one for each type
    const auto among = [](const std::vector<u32>& list, u32 id) { return std::ranges::find(list, id) != list.end(); };
    std::unordered_map<u32, u32> less_one; // the result of x + 0xffffffff -> x
    std::unordered_map<u32, u32> types;    // and its type
    std::unordered_map<u32, size_t> after; // where a constant of a type can go
    std::unordered_map<u32, size_t> phis;
    std::vector<size_t> compares;
    for (size_t at = 5; at < code.size();) {
        const u32 words = code[at] >> 16, op = code[at] & 0xffff;
        if (words == 0 || at + words > code.size()) return false;
        if (op == EntryPoint) {
            model = code[at + 1];
            if (model != 5 && model != 1) return false; // compute, tessellation control
        } else if (op == ExtInstImport && words >= 5 && std::strcmp(reinterpret_cast<const char*>(&code[at + 2]), "GLSL.std.450") == 0) {
            glsl = code[at + 1];
        } else if (op == Constant && words == 4 && code[at + 3] == 0xffffffffu) {
            minus_ones.push_back(code[at + 2]);
            after[code[at + 1]] = at + words;
        } else if (op == Constant && words == 4 && code[at + 3] == 1u) {
            ones.push_back(code[at + 2]);
        } else if (op == IAdd && (among(minus_ones, code[at + 3]) || among(minus_ones, code[at + 4]))) {
            less_one.emplace(code[at + 2], among(minus_ones, code[at + 3]) ? code[at + 4] : code[at + 3]);
            types.emplace(code[at + 2], code[at + 1]);
        } else if (op == Phi) {
            phis.emplace(code[at + 2], at);
        } else if (op == (model == 5 ? ULessThan : INotEqual)) {
            compares.push_back(at);
        }
        at += words;
    }
    if (minus_ones.empty() || compares.empty()) return false;
    if (model == 1) {
        for (const size_t at : compares) {
            const bool first = among(ones, code[at + 3]);
            const u32 value = first ? code[at + 4] : code[at + 3];
            const auto phi = phis.find(value);
            if ((!first && !among(ones, code[at + 4])) || phi == phis.end()) continue;
            const u32 words = code[phi->second] >> 16;
            bool counts_down = false;
            for (u32 i = 3; i + 1 < words; i += 2) {
                const auto step = less_one.find(code[phi->second + i]);
                counts_down |= step != less_one.end() && step->second == value;
            }
            if (!counts_down) continue;
            if (out.empty()) out.assign(code.begin(), code.end());
            const u32 one = first ? code[at + 3] : code[at + 4];
            out[at] = (5u << 16) | UGreaterThan;
            out[at + 3] = value, out[at + 4] = one;
        }
        return !out.empty();
    }
    std::erase_if(compares, [&](size_t at) { return !phis.contains(code[at + 3]) || !less_one.contains(code[at + 4]); });
    if (compares.empty() || glsl == 0) return false;
    const u32 uint_type = types[code[compares.front() + 4]];
    std::erase_if(compares, [&](size_t at) { return types[code[at + 4]] != uint_type; });
    if (!after.contains(uint_type)) return false;
    const size_t after_minus_one = after[uint_type];
    u32 bound = code[3];
    const u32 most = bound++;
    out.reserve(code.size() + 4 + compares.size() * 7);
    out.assign(code.begin(), code.begin() + after_minus_one);
    out.insert(out.end(), {(4u << 16) | Constant, uint_type, most, MostTurns});
    size_t from = after_minus_one;
    for (const size_t at : compares) {
        out.insert(out.end(), code.begin() + from, code.begin() + at);
        const u32 limited = bound++;
        out.insert(out.end(), {(7u << 16) | ExtInst, uint_type, limited, glsl, UMin, code[at + 4], most});
        out.insert(out.end(), {code[at], code[at + 1], code[at + 2], code[at + 3], limited});
        from = at + 5;
    }
    out.insert(out.end(), code.begin() + from, code.end());
    out[3] = bound;
    return true;
}
} // namespace

vk::ShaderModule CompileSPV(std::span<const u32> code, vk::Device device, bool keep_code) {
    // FIX-GT7-143: GT7's HDR interface shaders with the wanted white.
    std::vector<u32> patched;
    if (const u32 wanted = InterfaceWhiteWanted(); wanted != 0) {
        if (const auto places = FindInterfaceWhite(code); !places.white.empty()) {
            patched.assign(code.begin(), code.end());
            for (const size_t place : places.white) {
                patched[place] = wanted;
            }
            const float back = 0.025f / std::bit_cast<float>(wanted);
            for (const auto& [place, value] : places.decode) {
                patched[place] = std::bit_cast<u32>(value * back);
            }
            code = patched;
        }
    }
    std::vector<u32> limited; // FIX-GT7-774
    if (LoopLimits(code, limited)) {
        code = limited;
        static std::atomic<u32> told{};
        if (const u32 n = ++told; n <= 8 || n % 500 == 0) LOG_WARNING(Render_Vulkan, "FIX-GT7-774: {} shaders with a limit for a loop", n);
    }
#ifdef RYTY_GPU
    std::vector<u32> placed; // GFX-GT7-371
    if (RytyVr::TaaPatch(code, placed) || RytyVr::SprayPatch(code, placed) || RytyVr::RainPatch(code, placed) || RytyVr::FocusPatch(code, placed)) code = placed;
    std::vector<u32> letters; // FEAT-GT7-730
    if (RytyVr::InterfacePatch(code, letters)) {
        code = letters;
        static std::atomic<u32> told{};
        if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_INFO(Render_Vulkan, "FEAT-GT7-730: an interface shader takes 16 looks a pixel ({} words)", code.size());
        }
    }
    std::vector<u32> glass; // GFX-GT7-452
    const u32 glass_binding = RytyVr::GlassPatch(code, glass);
    if (glass_binding != ~0u) code = glass;
    std::vector<u32> eyes; // PERF-GT7-714
    const u32 eye_words = RytyVr::EyesPatch(code, eyes);
    if (eye_words != 0) code = eyes;
#ifdef RYGT_VR_DEV
    std::vector<u32> probed; // DIAG-GT7-782
    if (RytyVr::Probe::Patch(code, probed)) code = probed;
#endif
#endif
    const vk::ShaderModuleCreateInfo shader_info = {
        .codeSize = code.size() * sizeof(u32),
        .pCode = code.data(),
    };

    auto [module_result, module] = device.createShaderModule(shader_info);
    ASSERT_MSG(module_result == vk::Result::eSuccess, "Failed to compile SPIR-V shader: {}",
               vk::to_string(module_result));
    RememberModuleHash(module, code); // FIX-SGT-192
#ifdef RYTY_GPU
    RytyVr::GlassNoteModule(module, glass_binding);
    RytyVr::EyesNoteModule(module, eye_words);
#endif
    if (keep_code) {
        try {
            std::scoped_lock lock{code_mutex};
            module_code[static_cast<VkDevice>(device)][static_cast<VkShaderModule>(module)].assign(code.begin(), code.end());
        } catch (...) {
            device.destroyShaderModule(module);
            throw;
        }
    }
    return module;
}

} // namespace Vulkan
