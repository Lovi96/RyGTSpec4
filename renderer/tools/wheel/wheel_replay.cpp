// wheel_replay <recording> <out.f32> [smoothing damping detail]: a RYGT_WHEEL_TRACE recording through ForceShaper, every 2 ms: time, game, today's handling, new
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "ryty_gpu/ryty_wheel_force.h"
struct Record { long long time; unsigned kind, thread; unsigned char b[16]; };
int main(int argc, char** argv) {
    std::FILE* f = std::fopen(argv[1], "rb"); std::vector<Record> r; Record x;
    while (std::fread(&x, sizeof x, 1, f) == 1) r.push_back(x);
    std::fclose(f);
    long long hz; std::memcpy(&hz, r[0].b, 8);
    RytyWheel::ForceSettings s; s.detail = 0.1f;
    if (argc > 3) s.smoothing = float(atof(argv[3])); if (argc > 4) s.damping = float(atof(argv[4])); if (argc > 5) s.detail = float(atof(argv[5]));
    if (argc > 6) s.corner = float(atof(argv[6])); if (argc > 7) s.kerb = float(atof(argv[7])); if (argc > 8) s.calm = float(atof(argv[8])); if (argc > 9) s.texture = float(atof(argv[9])); if (argc > 10) s.news = float(atof(argv[10])); if (argc > 11) s.whole = float(atof(argv[11]));
    RytyWheel::ForceShaper shaper{s};
    std::FILE* o = std::fopen(argv[2], "wb");
    float game = 0, steer = 0; double next = 0, nextOld = 0; const double start = r[1].time / double(hz);
    // today's: WheelInput::playForces every 4.5 ms
    float slow = 0, spd = 0, lastS = 0, cen = 0, played = 1e9f, shown = 0; double oldAt = 0;
    for (size_t i = 1; i < r.size(); ++i) {
        const double t = r[i].time / double(hz) - start;
        while (next < t) {
            if (nextOld <= next) {
                static const char* syn = getenv("SYN"); static float A = 0, P = 1; if (syn && !A) sscanf(syn, "%f %f", &A, &P); const float seen = syn ? A * float(std::sin(6.283185307 * std::floor(next * 1000) / 1000 / P)) : steer; const float c = game * 32767, st = seen / 450 * 32767; slow += (c - slow) * .033f;
                const int det = int((c - slow) * s.detail); if (oldAt > 0) spd += ((st - lastS) / float(next - oldAt) - spd) * .5f; lastS = st; oldAt = next;
                cen += (c / 32767 * st / 32767 - cen) * .002f;
                const int d = s.damping > 0 && std::fabs(cen) > .0005f ? int(std::clamp((cen < 0 ? -1 : 1) * spd * .33f * 32767 / 6553.6f * s.damping, -16384.f, 16384.f)) : 0;
                const int v = int(c) + det + d; if (std::fabs(v - played) > 96 || ((v == 0) != (played == 0))) played = float(v), shown = float(v) / 32767;
                nextOld = next + .0045 + .0003 * (double((i * 7919) % 5) - 2.0);
            }
            const float out[5]{float(next), game, shown, shaper.Output(next + 1), steer}; std::fwrite(out, 4, 5, o); next += .002;
        }
        const unsigned char* b = r[i].b;
        if (r[i].kind == 1 && b[2] == 8 && b[7] == 1 && b[1] < 16 && ((b[1] & 15) == 1 || (b[1] & 15) == 3)) { game = (b[1] & 2) ? 0 : ((b[3] | b[4] << 8) - 32768) / 32767.f; shaper.Force(t + 1, game, !(b[1] & 2)); }
        static double held = -1; static bool hold = getenv("HOLD"); if (r[i].kind == 3 && hold && t - held < .0036 + .0004 * double(i % 4)) { shaper.Steering(t + 1, steer); continue; } if (r[i].kind == 3) { held = t; steer = ((b[0] | b[1] << 8) - 32768) / 32768.f * 450; shaper.Steering(t + 1, steer); }
    }
    std::fclose(o);
}
