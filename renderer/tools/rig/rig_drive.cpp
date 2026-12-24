// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-793: ryty_rig.cpp without the game: a made-up drive (10 s: driving, braking with a locked wheel, a
// pause, a hang, driving, the end) for rig_listen.py. It refuses the real programs' port and name.
//   clang++ -std=c++20 -DNOMINMAX -I. -Isrc -Iryty_gpu tools/rig/rig_drive.cpp ryty_gpu/ryty_rig.cpp -lws2_32 -o rig_drive.exe
#include "ryty_rig.h"
#include "ryty_rig_core.h"
#include "ryty_vr_places.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

Vulkan::RytyVr::Places::Update Vulkan::RytyVr::Places::Running() { return Update::None; } // no game here

int main() {
    const char* simhub = std::getenv("RYGT_RIG_SIMHUB");
    const char* pedal = std::getenv("RYGT_RIG_PEDAL");
    if (!simhub || std::atoi(simhub) < 40000 || !pedal || !std::strstr(pedal, "test")) {
        std::puts("RYGT_RIG_SIMHUB=43760 RYGT_RIG_PEDAL=$rygt-test-core$ first");
        return 1;
    }
    std::vector<std::uint8_t> none(0x6000000); // no game's code in it: nothing is patched
    RytyRig::Install(none.data());
    RytyRig::Packet p{};
    const auto put = [&](std::size_t at, auto value) { std::memcpy(p.data() + at, &value, sizeof(value)); };
    put(0, std::uint32_t{0x47375330});
    put(0x28, 1.0f);
    put(0x3c, 6000.0f);
    put(0x8a, std::uint16_t{7600});
    p[0x90] = 3;
    for (int i = 0; i < 4; ++i) put(0xb4 + 4 * i, 0.3f);
    auto next = std::chrono::steady_clock::now();
    for (int frame = 0; frame < 900; ++frame) {
        const float t = frame / 90.0f;
        const bool brake = t > 3 && t < 5, paused = t > 5 && t < 6.5f;
        if (t > 7 && t < 8) { // hangs
            std::this_thread::sleep_until(next += std::chrono::microseconds(11111));
            continue;
        }
        put(0x70, frame);
        put(0x4c, 30.0f);
        put(0x10, std::array<float, 3>{0, 0, -30});
        put(0x0c, -30 * t);
        put(0x8e, static_cast<std::uint16_t>(paused ? 3 : 1));
        p[0x91] = brake ? 0 : 200;
        p[0x92] = brake ? 230 : 0;
        for (int i = 0; i < 4; ++i) put(0xa4 + 4 * i, brake && i == 0 ? -40.0f : -100.0f);
        RytyRig::BeforeUpdate();
        RytyRig::Publish(p.data());
        std::this_thread::sleep_until(next += std::chrono::microseconds(11111));
    }
    RytyRig::Stop();
}
