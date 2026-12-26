// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>

#include <libatrac9.h>

#include "ryty_gpu/gt4_music/at9_encoder.h"
#include "ryty_gpu/gt4_music/at9_stream.h"

namespace Gt4Music {

namespace {

class Decoder {
public:
    explicit Decoder(std::size_t format) : m_bytes{kSuperframeBytes[format]}, m_handle{Atrac9GetHandle()} {
        auto config = kFormats[format];
        m_good = m_handle && Atrac9InitDecoder(m_handle, config.data()) == 0;
    }
    ~Decoder() {
        if (m_handle) Atrac9ReleaseHandle(m_handle);
    }
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    /// One superframe that At9Encoder made.
    bool Decode(const std::uint8_t* in, std::int16_t* out) {
        // The decoder may look a few bytes past a frame.
        std::array<std::uint8_t, 768 + 64> padded{};
        std::memcpy(padded.data(), in, m_bytes);
        std::size_t at = 0;
        for (int frame = 0; frame < 4; ++frame) {
            int used = 0;
            if (!m_good || Atrac9Decode(m_handle, padded.data() + at, static_cast<int>(m_bytes - at), out + frame * 512, &used, 0) != 0 || used <= 0) return false;
            at += static_cast<std::size_t>(used);
            if (at > m_bytes) return false;
        }
        return true;
    }

private:
    std::size_t m_bytes;
    void* m_handle;
    bool m_good = false;
};

bool StartsSuperframe(std::uint8_t byte) {
    return (byte & 0xe0) == 0x20;
}

} // namespace

std::optional<Framing> FindFraming(std::span<const std::uint8_t> data, std::uint64_t offset) {
    // A header in front of the audio (GT7 has it in memory too) gives its own length.
    std::uint64_t header = 0;
    if (offset == 0 && data.size() > 8 && std::memcmp(data.data(), "SNDZ", 4) == 0) std::memcpy(&header, data.data() + 4, 4);
    if (header >= data.size()) return std::nullopt;
    const auto audio = data.subspan(header);
    // Only the start of a superframe can be told (its frames differ in size): two 0 bits, then the number
    // of bands, of which music at these rates has many. (Trying to decode at each place is no way:
    // LibAtrac9 does not check enough of what it reads.)
    constexpr std::size_t kProof = 14, kMost = 64;
    for (std::size_t format = 0; format < kFormats.size(); ++format) {
        const std::size_t size = kSuperframeBytes[format];
        if (audio.size() < size * (kProof + 1)) continue;
        for (std::size_t shift = 0; shift < size; ++shift) {
            const std::size_t count = std::min(kMost, (audio.size() - shift) / size);
            std::size_t good = 0;
            while (good < count && StartsSuperframe(audio[shift + good * size])) ++good;
            if (good < count) continue;
            const std::uint64_t at = offset + header + shift;
            return Framing{format, offset == 0 ? at : at % size};
        }
    }
    return std::nullopt;
}

bool Fits(const Framing& framing, std::span<const std::uint8_t> data, std::uint64_t offset) {
    const std::size_t size = kSuperframeBytes[framing.format];
    std::uint64_t at = framing.start;
    if (at < offset) at += (offset - at + size - 1) / size * size;
    // Quiet music has few bands or none, so only the two 0 bits are sure.
    std::size_t good = 0, all = 0;
    for (; at < offset + data.size(); at += size, ++all) good += (data[at - offset] & 0xc0) == 0;
    return good * 4 >= all * 3;
}

std::vector<std::uint8_t> EncodeSong(std::span<const std::int16_t> pcm, std::size_t format) {
    At9Encoder encoder{kFormats[format]};
    const std::size_t count = (pcm.size() / 2 + kSuperframeSamples - 1) / kSuperframeSamples;
    std::vector<std::uint8_t> out(count * kSuperframeBytes[format]);
    std::vector<std::int16_t> piece((kSuperframeSamples + At9Encoder::kFrame) * 2);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t from = i * kSuperframeSamples * 2, n = std::min(piece.size(), pcm.size() - from);
        std::fill(piece.begin(), piece.end(), std::int16_t{0});
        std::copy_n(pcm.begin() + static_cast<std::ptrdiff_t>(from), n, piece.begin());
        encoder.Encode(piece, std::span{out}.subspan(i * kSuperframeBytes[format], kSuperframeBytes[format]));
    }
    return out;
}

std::vector<std::uint8_t> FadedEnd(std::size_t format, std::uint64_t end, std::size_t count, const ReadSuperframes& read) {
    if (end < count + 1) return {};
    const std::size_t size = kSuperframeBytes[format];
    // One more in front, which the first one overlaps.
    std::vector<std::uint8_t> frames((count + 1) * size);
    if (!read(end - count - 1, frames)) return {};
    Decoder decoder{format};
    std::vector<std::int16_t> pcm((count + 1) * kSuperframeSamples * 2);
    for (std::size_t i = 0; i <= count; ++i) {
        if (!decoder.Decode(frames.data() + i * size, pcm.data() + i * kSuperframeSamples * 2)) return {};
    }
    pcm.erase(pcm.begin(), pcm.begin() + kSuperframeSamples * 2);
    for (std::size_t i = 0; i < pcm.size(); ++i) {
        const float left = 1.0f - static_cast<float>(i) / static_cast<float>(pcm.size());
        pcm[i] = static_cast<std::int16_t>(static_cast<float>(pcm[i]) * left * left);
    }
    return EncodeSong(pcm, format);
}

} // namespace Gt4Music
