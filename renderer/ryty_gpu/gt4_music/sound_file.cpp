// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <windows.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include "ryty_gpu/gt4_music/sound_file.h"

namespace Gt4Music {

namespace {

using Microsoft::WRL::ComPtr;

std::vector<float> Read(const std::filesystem::path& path, unsigned& rate) {
    constexpr DWORD kStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    ComPtr<IMFSourceReader> reader;
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader))) return {};
    ComPtr<IMFMediaType> wanted, given;
    if (FAILED(MFCreateMediaType(&wanted))) return {};
    wanted->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    wanted->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    if (FAILED(reader->SetCurrentMediaType(kStream, nullptr, wanted.Get())) || FAILED(reader->GetCurrentMediaType(kStream, &given))) return {};
    UINT32 channels = 0;
    UINT32 samples = 0;
    given->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
    given->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &samples);
    if (channels < 1 || channels > 2 || samples < 8000 || samples > 192000) return {};
    rate = samples;
    std::vector<float> out;
    while (out.size() < std::size_t{samples} * 2 * 1200) { // 20 minutes
        DWORD flags = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(kStream, 0, nullptr, &flags, nullptr, &sample)) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED))) return {};
        if (sample) {
            ComPtr<IMFMediaBuffer> buffer;
            BYTE* data = nullptr;
            DWORD size = 0;
            if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || FAILED(buffer->Lock(&data, nullptr, &size))) return {};
            const std::size_t count = size / sizeof(float);
            for (std::size_t i = 0; i < count; ++i) {
                float value;
                std::memcpy(&value, data + i * sizeof(float), sizeof(float));
                out.push_back(value);
                if (channels == 1) out.push_back(value);
            }
            buffer->Unlock();
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    return out;
}

} // namespace

std::vector<float> ReadSoundFile(const std::filesystem::path& path) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<float> stereo;
    unsigned rate = 0;
    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        stereo = Read(path, rate);
        MFShutdown();
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return stereo.empty() ? stereo : To48k(stereo, rate);
}

} // namespace Gt4Music
