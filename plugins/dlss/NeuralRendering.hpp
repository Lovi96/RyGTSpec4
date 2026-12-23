// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: MIT
//
// FEAT-SGT-493: NVIDIA DLSS 5 neural rendering (NGX feature 18, "DLSSNR"). NVIDIA's public SDK has no
// interface for it: the parameter names, the driver floor and the way to start the model are the ones
// VODKA 0.9.1 uses (git.vodka.build/skuza/vodka, after openNR). VODKA is D3D12; this goes through the
// model's Vulkan entry points. Written for this plugin, none of VODKA's (GPL) code is in it.
//
// Two ways to the model:
//   dlss\nvngx_dlssnr.dll            NVIDIA's signed file, through NGX, where NGX offers it (RTX 50)
//   dlss\nr-compat\nvngx_dlssnr.dll  the unofficial openNR build for RTX 20/30/40, called directly.
//                                    Only the one build pinned below is loaded, and never through NGX.

#pragma once

#include <windows.h>
#include <bcrypt.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "TemporalHistory.hpp"
#include "rygt_dlss_api.h"

#include "nvsdk_ngx_helpers_vk.h"
#include "nvsdk_ngx_vk.h"

namespace RygtDlss {

// The model asks for the file name of the module that calls it and only works for NVIDIA's NGX core.
// During our direct calls, on the calling thread, its question about this plugin is answered
// "nvngx.dll". Only the model's own import table is changed.
class CallerName {
public:
    static bool Install(HMODULE model) {
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&CallerName::Install), &self);
        const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        const bool wide = Replace(model, reinterpret_cast<void*>(GetProcAddress(kernel, "GetModuleFileNameW")),
                                  reinterpret_cast<void*>(&Wide));
        const bool narrow = Replace(model, reinterpret_cast<void*>(GetProcAddress(kernel, "GetModuleFileNameA")),
                                    reinterpret_cast<void*>(&Narrow));
        return wide || narrow;
    }

    struct Scope {
        Scope() { active = true; }
        ~Scope() { active = false; }
    };

private:
    static bool Replace(HMODULE model, void* from, void* to) {
        auto* base = reinterpret_cast<uint8_t*>(model);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const auto& table = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT];
        if (!from || !table.VirtualAddress) return false;
        auto** slot = reinterpret_cast<void**>(base + table.VirtualAddress);
        bool replaced = false;
        for (size_t i = 0; i < table.Size / sizeof(void*); ++i) {
            if (slot[i] != from) continue;
            DWORD old = 0;
            if (!VirtualProtect(&slot[i], sizeof(void*), PAGE_READWRITE, &old)) return false;
            slot[i] = to;
            VirtualProtect(&slot[i], sizeof(void*), old, &old);
            replaced = true;
        }
        return replaced;
    }

    template <typename Char>
    static DWORD Answer(Char* out, DWORD size) {
        static constexpr char name[] = "nvngx.dll";
        constexpr DWORD length = sizeof(name) - 1;
        const DWORD copied = !size ? 0 : length < size ? length : size - 1;
        for (DWORD i = 0; i < copied; ++i) out[i] = static_cast<Char>(name[i]);
        if (size) out[copied] = 0;
        if (copied == length) return length;
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return size;
    }
    static DWORD WINAPI Wide(HMODULE module, LPWSTR out, DWORD size) {
        return active && module == self ? Answer(out, size) : GetModuleFileNameW(module, out, size);
    }
    static DWORD WINAPI Narrow(HMODULE module, LPSTR out, DWORD size) {
        return active && module == self ? Answer(out, size) : GetModuleFileNameA(module, out, size);
    }

    static inline HMODULE self = nullptr;
    static inline thread_local bool active = false;
};

class NeuralRendering {
public:
    struct Device {
        VkInstance instance;
        VkPhysicalDevice physical_device;
        VkDevice device;
        PFN_vkGetInstanceProcAddr gipa;
        PFN_vkGetDeviceProcAddr gdpa;
        PFN_vkDeviceWaitIdle wait_idle;
        std::wstring plugin_dir;
    };

    // As RygtDlss_EvaluateNeural: 0 done, 2 not this frame, 1 failed (Error()).
    int Evaluate(const Device& device, VkCommandBuffer cmd, const RygtDlssNeuralFrame& frame) {
        if (!error_.empty()) return 1;
        if (!started_ && !Start(device)) return 1;
        const Key key{frame.color.width, frame.color.height, frame.preset, frame.detail};
        if (!handle_ || !(key == key_)) {
            ReleaseFeature(device);
            SetCreation(frame);
            NVSDK_NGX_Result result;
            {
                CallerName::Scope scope;
                result = create_(device.device, cmd, Feature, params_, &handle_);
            }
            if (NVSDK_NGX_FAILED(result) || !handle_) return Fail("the model could not be made", result);
            key_ = key;
            history_.Invalidate();
            warmup_ = 4;
            return 2;
        }
        // The commands that make the feature run on the GPU before its first use.
        if (warmup_ && --warmup_) return 2;

        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const auto wrap = [&](const RygtDlssImage& image, bool writable) {
            return NVSDK_NGX_Create_ImageView_Resource_VK(image.view, image.image, range, image.format,
                                                          image.width, image.height, writable);
        };
        auto color = wrap(frame.color, false), depth = wrap(frame.depth, false);
        auto motion = wrap(frame.motion, false), output = wrap(frame.output, true);
        SetImage("DLSSNR.Color", "DLSSNR.ColorSubrect", color, frame.color);
        SetImage("DLSSNR.Depth", "DLSSNR.DepthSubrect", depth, frame.depth);
        SetImage("DLSSNR.MVec", "DLSSNR.MVecSubrect", motion, frame.motion);
        SetImage("DLSSNR.Output", "DLSSNR.OutputSubrect", output, frame.output);
        SetUI("DLSSNR.Enabled", 1);
        SetUI("DLSSNR.Width", frame.color.width);
        SetUI("DLSSNR.Height", frame.color.height);
        SetUI("DLSSNR.DepthInverted", (frame.flags & RYGT_DLSS_NEURAL_DEPTH_INVERTED) ? 1 : 0);
        SetUI("DLSSNR.Reset",
              history_.NeedsReset(frame.frame_id, (frame.flags & RYGT_DLSS_NEURAL_RESET) != 0) ? 1 : 0);
        NVSDK_NGX_Parameter_SetF(params_, "DLSSNR.MVecScaleX", frame.motion_scale_x);
        NVSDK_NGX_Parameter_SetF(params_, "DLSSNR.MVecScaleY", frame.motion_scale_y);
        SetTuning(frame);
        NVSDK_NGX_Result result;
        {
            CallerName::Scope scope;
            result = evaluate_(cmd, handle_, params_, nullptr);
        }
        if (NVSDK_NGX_FAILED(result)) return Fail("the model refused a frame", result);
        history_.Commit(frame.frame_id);
        return 0;
    }

    const std::string& Error() const { return error_; }
    const char* Route() const { return shutdown_ ? "openNR build, direct" : "NVIDIA's signed model"; }

    // The device must be idle, and NGX still running.
    void Shutdown(const Device& device) {
        ReleaseFeature(device);
        if (shutdown_ && started_) {
            CallerName::Scope scope;
            shutdown_(device.device);
        }
        if (params_) NVSDK_NGX_VULKAN_DestroyParameters(params_);
        params_ = nullptr;
        started_ = false;
        error_ = "DLSS 5 was shut down";
    }

private:
    static constexpr auto Feature = static_cast<NVSDK_NGX_Feature>(18); // NVSDK_NGX_Feature_Reserved18
    // Below this driver the model can hang the GPU instead of refusing (VODKA, OptiScaler).
    static constexpr uint32_t MinDriverMajor = 610, MinDriverMinor = 88;

    using Init2 = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, VkInstance,
                                                VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr,
                                                PFN_vkGetDeviceProcAddr, NVSDK_NGX_Version,
                                                const NVSDK_NGX_Parameter*);
    using Create = NVSDK_NGX_Result(NVSDK_CONV*)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature,
                                                 NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
    using Evaluate_ = NVSDK_NGX_Result(NVSDK_CONV*)(VkCommandBuffer, const NVSDK_NGX_Handle*,
                                                    const NVSDK_NGX_Parameter*,
                                                    PFN_NVSDK_NGX_ProgressCallback);
    using Release = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
    using Stop = NVSDK_NGX_Result(NVSDK_CONV*)(VkDevice);

    struct Key {
        uint32_t width = 0, height = 0, preset = 0;
        float detail = 0;
        bool operator==(const Key& o) const {
            return width == o.width && height == o.height && preset == o.preset && detail == o.detail;
        }
    };

    int Fail(const std::string& what) {
        error_ = "DLSS 5: " + what;
        return 1;
    }
    int Fail(const std::string& what, NVSDK_NGX_Result result) {
        char code[16];
        std::snprintf(code, sizeof(code), "0x%08x", static_cast<unsigned>(result));
        return Fail(what + " (" + code + ")");
    }

    void SetUI(const char* name, uint32_t value) { NVSDK_NGX_Parameter_SetUI(params_, name, value); }
    void SetImage(const char* name, const std::string& rect, NVSDK_NGX_Resource_VK& resource,
                  const RygtDlssImage& image) {
        NVSDK_NGX_Parameter_SetVoidPointer(params_, name, &resource);
        SetUI((rect + "BaseX").c_str(), 0);
        SetUI((rect + "BaseY").c_str(), 0);
        SetUI((rect + "Width").c_str(), image.width);
        SetUI((rect + "Height").c_str(), image.height);
    }
    void SetTuning(const RygtDlssNeuralFrame& frame) {
        NVSDK_NGX_Parameter_SetF(params_, "DLSSNR.Intensity", 1.0f); // blended by the renderer
        SetUI("DLSSNR.Style", frame.style);
        NVSDK_NGX_Parameter_SetF(params_, "DLSSNR.LocalStructureStrength", frame.detail);
        NVSDK_NGX_Parameter_SetF(params_, "DLSSNR.LocalToneStrength", frame.local_tone);
        NVSDK_NGX_Parameter_SetF(params_, "DLSSNR.SkinStructureStrength", -1.0f); // follows the detail
        SetUI("DLSSNR.UseAutoMask", 1);
    }
    void SetCreation(const RygtDlssNeuralFrame& frame) {
        SetUI("DLSSNR.Enabled", 1);
        SetUI("DLSSNR.Width", frame.color.width);
        SetUI("DLSSNR.Height", frame.color.height);
        SetUI("CreationNodeMask", 1);
        SetUI("VisibilityNodeMask", 1);
        SetUI("DLSSNR.Hint.Render.Preset", frame.preset);
        SetUI("DLSSNR.UICorrection", 1);
        // No interface or mask pictures: the HUD is drawn after this.
        for (const char* name : {"DLSSNR.ControlMask", "DLSSNR.UI", "DLSSNR.UIAlpha", "DLSSNR.Backbuffer"})
            NVSDK_NGX_Parameter_SetVoidPointer(params_, name, nullptr);
        SetTuning(frame);
    }

    static bool HashMatches(const std::wstring& path, const std::array<uint8_t, 32>& expected) {
        std::ifstream file(path.c_str(), std::ios::binary);
        BCRYPT_ALG_HANDLE algorithm{};
        BCRYPT_HASH_HANDLE hash{};
        if (!file || BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
            return false;
        std::array<uint8_t, 32> actual{};
        bool ok = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
        std::vector<char> block(1 << 20);
        while (ok && file) {
            file.read(block.data(), static_cast<std::streamsize>(block.size()));
            const auto count = file.gcount();
            if (count > 0)
                ok = BCryptHashData(hash, reinterpret_cast<PUCHAR>(block.data()),
                                    static_cast<ULONG>(count), 0) >= 0;
        }
        ok = ok && BCryptFinishHash(hash, actual.data(), static_cast<ULONG>(actual.size()), 0) >= 0;
        if (hash) BCryptDestroyHash(hash);
        BCryptCloseAlgorithmProvider(algorithm, 0);
        return ok && actual == expected;
    }

    bool Start(const Device& d) {
        const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            d.gipa(d.instance, "vkGetPhysicalDeviceProperties"));
        VkPhysicalDeviceProperties gpu{};
        if (properties) properties(d.physical_device, &gpu);
        const uint32_t major = gpu.driverVersion >> 22, minor = (gpu.driverVersion >> 14) & 0xff;
        if (gpu.vendorID != 0x10de) return Fail("needs an NVIDIA RTX card"), false;
        if (major < MinDriverMajor || (major == MinDriverMajor && minor < MinDriverMinor))
            return Fail("needs NVIDIA driver 610.88 or newer"), false;
        auto result = NVSDK_NGX_VULKAN_GetCapabilityParameters(&params_);
        if (NVSDK_NGX_FAILED(result) || !params_) return Fail("NGX gave no parameters", result), false;

        int available = 0;
        NVSDK_NGX_Parameter_GetI(params_, "DLSSNR.Available", &available);
        if (available == 1 &&
            GetFileAttributesW((d.plugin_dir + L"\\nvngx_dlssnr.dll").c_str()) != INVALID_FILE_ATTRIBUTES) {
            create_ = &NVSDK_NGX_VULKAN_CreateFeature1;
            evaluate_ = &NVSDK_NGX_VULKAN_EvaluateFeature;
            release_ = &NVSDK_NGX_VULKAN_ReleaseFeature;
            return started_ = true;
        }
        return StartDirect(d);
    }

    bool StartDirect(const Device& d) {
        const std::wstring path = d.plugin_dir + L"\\nr-compat\\nvngx_dlssnr.dll";
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
            return Fail("its model is not installed (the launcher's Download DLSS 5 button)"), false;
        if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version"))
            return Fail("the openNR build runs on Windows only"), false;
        // The two together are known to hang the GPU (VODKA #2435, #3756). SHADGT_DLSS_NEURAL_WITH_FG=1,
        // a choice in the launcher, runs them anyway.
        char allowed[4]{};
        GetEnvironmentVariableA("SHADGT_DLSS_NEURAL_WITH_FG", allowed, sizeof(allowed));
        if (GetModuleHandleW(L"MFGUnlocker.dll") && std::strcmp(allowed, "1") != 0)
            return Fail("does not run beside MFG-Unlocker unless the launcher allows it"), false;
        // openNR 310.9.16.0 (cdfa6c1e...), the build VODKA 0.9.1 pins.
        static constexpr std::array<uint8_t, 32> pinned{
            0xcd, 0xfa, 0x6c, 0x1e, 0xc7, 0x84, 0x86, 0x71, 0x82, 0x16, 0x4c, 0x78, 0x36, 0xf3, 0x24, 0xf0,
            0x87, 0xb5, 0xc9, 0xf3, 0x74, 0xd0, 0xc9, 0xfe, 0x46, 0xf5, 0x49, 0x99, 0xfe, 0xab, 0xf3, 0xed};
        // Held open without write sharing, so the file that is loaded is the one that was checked.
        const HANDLE held = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                        OPEN_EXISTING, 0, nullptr);
        if (held == INVALID_HANDLE_VALUE) return Fail("its model could not be read"), false;
        const bool matches = HashMatches(path, pinned);
        const HMODULE model =
            matches ? LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) : nullptr;
        const DWORD load_error = GetLastError();
        CloseHandle(held);
        if (!matches) return Fail("nr-compat\\nvngx_dlssnr.dll is not the pinned openNR 310.9.16 build"), false;
        if (!model) return Fail("its model did not load (error " + std::to_string(load_error) + ")"), false;
        const auto get = [&](const char* name) { return reinterpret_cast<void*>(GetProcAddress(model, name)); };
        const auto init = reinterpret_cast<Init2>(get("NVSDK_NGX_VULKAN_Init_Ext2"));
        create_ = reinterpret_cast<Create>(get("NVSDK_NGX_VULKAN_CreateFeature1"));
        evaluate_ = reinterpret_cast<Evaluate_>(get("NVSDK_NGX_VULKAN_EvaluateFeature"));
        release_ = reinterpret_cast<Release>(get("NVSDK_NGX_VULKAN_ReleaseFeature"));
        shutdown_ = reinterpret_cast<Stop>(get("NVSDK_NGX_VULKAN_Shutdown1"));
        if (!init || !create_ || !evaluate_ || !release_ || !shutdown_)
            return Fail("this model has no Vulkan interface"), false;
        if (!CallerName::Install(model)) return Fail("the model's imports are not the expected ones"), false;
        NVSDK_NGX_Result result;
        {
            CallerName::Scope scope;
            result = init(0x24480451ull, d.plugin_dir.c_str(), d.instance, d.physical_device, d.device,
                          d.gipa, d.gdpa, NVSDK_NGX_Version_API, params_);
        }
        if (NVSDK_NGX_FAILED(result)) return Fail("the model did not start", result), false;
        return started_ = true;
    }

    void ReleaseFeature(const Device& d) {
        if (!handle_) return;
        if (d.wait_idle) d.wait_idle(d.device);
        CallerName::Scope scope;
        release_(handle_);
        handle_ = nullptr;
    }

    std::string error_;
    bool started_ = false;
    NVSDK_NGX_Parameter* params_ = nullptr;
    NVSDK_NGX_Handle* handle_ = nullptr;
    Key key_{};
    int warmup_ = 0;
    TemporalHistory history_;
    Create create_ = nullptr;
    Evaluate_ evaluate_ = nullptr;
    Release release_ = nullptr;
    Stop shutdown_ = nullptr;
};

} // namespace RygtDlss
