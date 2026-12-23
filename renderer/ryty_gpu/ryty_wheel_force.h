// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-450: turns the game's force into a smooth one for a direct drive wheel. No Windows in here: tools/wheel/wheel_replay.cpp
// runs a recording (RYGT_WHEEL_TRACE) through the same code.
//
// The game has one new force per race step (60 or 90 a second), sent on by a thread that wakes every 8 ms, so values arrive
// 8, 16 or 24 ms apart. Played as they come they are a staircase. Here the output runs to each new value in a straight line
// over about one step, and what RyGT adds itself (damping, road detail) is worked out from filtered values.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>

namespace RytyWheel {

struct ForceSettings {
    float gain = 1.0f;       ///< FfbGain / 100
    float damping = 0.1f;    ///< FfbDamping / 100: at 1, a wheel turning at 90 degrees a second meets a third of full force
    float detail = 0.0f;     ///< FfbDetail / 100: how much of the quick changes is added again
    float smoothing = 0.5f;  ///< FfbSmoothing / 100: 0.5 is a line over one step of the game, 0 plays the values as they come
    float corner = 0.008f;   ///< seconds at full smoothing: takes the corners off the line
    float kerb = 0.3f;       ///< share of changes quicker than 12 ms given back, which the line takes away
};

class ForceShaper { // times in seconds, forces -1..1, steering in degrees
public:
    explicit ForceShaper(const ForceSettings& s) : settings{s} {}

    /// A force from the game. `playing`: false once the game has stopped it.
    void Force(double time, float value, bool playing) {
        if (value != target || playing != active) {
            const double gap = time - changed;
            // Steps in which the force stayed the same send nothing: a long gap says nothing about the step's length.
            if (gap > 0.004 && gap < 0.026) step += (float(gap) - step) * 0.05f;
            changed = time;
        }
        target = playing ? value : 0.0f;
        active = playing;
        from = line;
        begun = time;
        length = std::clamp(step, 0.008f, 0.020f) * 2.0f * settings.smoothing;
    }

    /// The wheel as the game reads it.
    void Steering(double time, float degrees) {
        read = time;
        // The reading behind it is renewed only every 4 ms or so: a new value is as old as this call, a repeated one is not news.
        if (degrees == places[newest] && time - times[newest] < 0.007) return;
        newest = (newest + 1) % times.size();
        times[newest] = time;
        places[newest] = degrees;
    }

    /// The force to play now; call it at a steady pace.
    float Output(double time) {
        const float dt = float(std::clamp(time - last, 0.0, 0.02));
        last = time;
        line = length > 0.0005f ? from + (target - from) * float(std::clamp((time - begun) / length, 0.0, 1.0)) : target;
        // Takes the corners off the line.
        smooth += (line - smooth) * Share(dt, settings.corner * settings.smoothing);
        quick += (smooth - quick) * Share(dt, 0.012f);

        slow += (smooth - slow) * Share(dt, 0.12f);
        const float detail = (smooth - slow) * settings.detail + (smooth - quick) * settings.kerb * std::min(settings.smoothing * 2.0f, 1.0f);

        raw += (Speed(time) - raw) * Share(dt, 0.008f);
        speed += (raw - speed) * Share(dt, 0.008f);
        // The game's force has the sign of the steering it works against, so damping has the sign of the speed.
        const float damping = std::clamp(speed / 90.0f * 0.33f * settings.damping, -0.5f, 0.5f);

        // Fades out when the game no longer drives the wheel or no longer reads it (paused, stuck, closing).
        const float want = active && time - read < 0.25 ? 1.0f : 0.0f;
        alive += std::clamp(want - alive, -dt / 0.15f, dt / 0.3f);
        // A force the game has ended runs out along its line; only the damping needs the fade then.
        const float there = time - read < 0.25 ? 1.0f : 0.0f;
        reading += std::clamp(there - reading, -dt / 0.15f, dt / 0.3f);
        return std::clamp(((smooth + detail) * reading + damping * alive) * settings.gain, -1.0f, 1.0f);
    }

    /// From nothing up to the full force in 0.3 s (FIX-GT7-790: after the wheel was gone).
    void FadeIn() { alive = reading = 0.0f; }

    ForceSettings settings;

private:
    static float Share(float dt, float time) { return time > 0.0f ? 1.0f - std::exp(-dt / time) : 1.0f; }

    /// Degrees a second: the slope of the line that fits the readings of the last 25 ms best.
    float Speed(double time) const {
        const size_t n = times.size();
        if (time - times[newest] > 0.05) return 0.0f;
        double count = 0, st = 0, sp = 0, stt = 0, stp = 0;
        for (size_t i = 0; i < n; ++i) {
            const double t = times[(newest + n - i) % n] - times[newest], p = places[(newest + n - i) % n] - places[newest];
            if (t < -0.025) break;
            count += 1, st += t, sp += p, stt += t * t, stp += t * p;
        }
        const double spread = count * stt - st * st;
        return count >= 3 && spread > 1e-9 ? float((count * stp - st * sp) / spread) : 0.0f;
    }

    float target{}, from{}, line{}, smooth{}, quick{}, slow{}, raw{}, speed{}, alive{}, reading{};
    float step = 0.0125f, length{};
    double changed{}, begun{}, last{}, read{-1.0};
    bool active{};
    std::array<double, 32> times{};
    std::array<float, 32> places{};
    size_t newest{};
};

} // namespace RytyWheel
