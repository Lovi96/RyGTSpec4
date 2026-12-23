// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-GT7-450: turns the game's force into a smooth one for a direct drive wheel. No Windows in here: tools/wheel/wheel_replay.cpp
// runs a recording (RYGT_WHEEL_TRACE) through the same code.
//
// The game has one new force per race step (60 or 90 a second), sent on by a thread that wakes every 8 ms, so values arrive
// 8, 16 or 24 ms apart. Played as they come they are a staircase. Here the output runs to each new value in a straight line
// over about one step, and what RyGT adds itself (damping, road detail) is worked out from filtered values.
//
// FEAT-GT7-792: a race car's force also has a small, nearly random change in every step (the road's texture, 5 to 10 times a small car's):
// grain in the hands. Calm() takes most of it away, but only while it is of the usual size: a kerb, a bump or a slide passes whole.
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
    float calm = 0.024f;     ///< seconds at full smoothing: quicker changes than about this count as texture (0: leaves it in)
    float texture = 0.2f;    ///< share of the usual texture that stays
    float news = 3.5f;       ///< a change this many times the usual size begins to pass
    float whole = 6.0f;      ///< and from this many times it passes whole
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
        const float road = Calm(smooth + detail, dt);

        speed += (Speed(time) - speed) * Share(dt, 0.004f);
        // The game's force has the sign of the steering it works against, so damping has the sign of the speed. It comes some 15 ms after
        // the movement: against a quick shake it would push at the wrong time and feed it. So a slow wheel gets less than its share.
        const float pace = std::fabs(speed);
        const float damping = std::clamp(speed * (pace / (pace + 15.0f)) / 90.0f * 0.33f * settings.damping, -0.5f, 0.5f);

        // Fades out when the game no longer drives the wheel or no longer reads it (paused, stuck, closing).
        const float want = active && time - read < 0.25 ? 1.0f : 0.0f;
        alive += std::clamp(want - alive, -dt / 0.15f, dt / 0.3f);
        // A force the game has ended runs out along its line; only the damping needs the fade then.
        const float there = time - read < 0.25 ? 1.0f : 0.0f;
        reading += std::clamp(there - reading, -dt / 0.15f, dt / 0.3f);
        return std::clamp((road * reading + damping * alive) * settings.gain, -1.0f, 1.0f);
    }

    /// From nothing up to the full force in 0.3 s (FIX-GT7-790: after the wheel was gone).
    void FadeIn() { alive = reading = 0.0f; }

    ForceSettings settings;

private:
    static float Share(float dt, float time) { return time > 0.0f ? 1.0f - std::exp(-dt / time) : 1.0f; }

    /// FEAT-GT7-792: takes the steady texture out of the force. What is quicker than about `calm` is measured against its own usual
    /// size of the last seconds; up to `news` times that only the share `texture` stays, from `whole` times on all of it.
    float Calm(float value, float dt) {
        const float time = settings.calm * settings.smoothing;
        if (time < 0.0005f) return value;
        base1 += (value - base1) * Share(dt, time);
        base2 += (base1 - base2) * Share(dt, time);
        const float rest = value - base2;
        // A force that rises steadily leaves a steady rest: that is no texture, it doesn't count as usual.
        level += (rest - level) * Share(dt, 0.012f);
        const float shake = (rest - level) * (rest - level);
        size1 += (rest * rest - size1) * Share(dt, 0.006f);
        size2 += (size1 - size2) * Share(dt, 0.006f);
        shake1 += (std::min(shake, UsualMost * UsualMost) - shake1) * Share(dt, 0.02f);
        usual += (shake1 - usual) * Share(dt, shake1 > usual ? 3.0f : 0.4f);
        const float times_usual = std::sqrt(size2 / std::max(usual, UsualLeast * UsualLeast));
        const float want = settings.texture + (1.0f - settings.texture) * std::clamp((times_usual - settings.news) / (settings.whole - settings.news), 0.0f, 1.0f);
        share += (want - share) * Share(dt, want > share ? 0.004f : 0.05f);
        return base2 + rest * share;
    }

    static constexpr float UsualLeast = 0.002f; ///< of full force: changes this small are never news
    static constexpr float UsualMost = 0.012f; ///< and nothing above this ever becomes usual, or a long kerb would fade

    /// Degrees a second: the slope of the line that fits the readings of the last 14 ms best.
    float Speed(double time) const {
        const size_t n = times.size();
        if (time - times[newest] > 0.05) return 0.0f;
        double count = 0, st = 0, sp = 0, stt = 0, stp = 0;
        for (size_t i = 0; i < n; ++i) {
            const double t = times[(newest + n - i) % n] - times[newest], p = places[(newest + n - i) % n] - places[newest];
            if (t < -0.014) break;
            count += 1, st += t, sp += p, stt += t * t, stp += t * p;
        }
        const double spread = count * stt - st * st;
        return count >= 3 && spread > 1e-9 ? float((count * stp - st * sp) / spread) : 0.0f;
    }

    float target{}, from{}, line{}, smooth{}, quick{}, slow{}, speed{}, alive{}, reading{};
    float base1{}, base2{}, level{}, size1{}, size2{}, shake1{}, usual{}, share{1.0f};
    float step = 0.0125f, length{};
    double changed{}, begun{}, last{}, read{-1.0};
    bool active{};
    std::array<double, 32> times{};
    std::array<float, 32> places{};
    size_t newest{};
};

} // namespace RytyWheel
