// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// GFX-GT7-362 (ryty_gpu/ryty_vr.cpp): edge smoothing for the eyes. GT7 runs no anti-aliasing of its own
// in VR (its temporal pass, pixel shader 0xcfa125dd, draws only the flat picture), so every edge
// reaches the headset with one sample. This is FXAA's way, on whole pixels: an edge is found from the
// lightness of the 3x3 around, followed along both ways to its ends, and the pixel is blended with
// its neighbour across the edge by how near it lies to the edge's middle (plus a part for lone dots).
// The includer defines Fetch(ivec2) for its picture (sRGB-encoded values, as lightness wants them).

float Lightness(vec3 c) {
    return dot(c, vec3(0.299, 0.587, 0.114));
}

vec3 Smoothed(ivec2 at, ivec2 size) {
    const ivec2 last = size - 1;
#define AT(dx, dy) Fetch(clamp(at + ivec2(dx, dy), ivec2(0), last))
    const vec3 middle = AT(0, 0);
    const float m = Lightness(middle);
    const float n = Lightness(AT(0, -1)), s = Lightness(AT(0, 1));
    const float w = Lightness(AT(-1, 0)), e = Lightness(AT(1, 0));
    const float high = max(m, max(max(n, s), max(w, e)));
    const float low = min(m, min(min(n, s), min(w, e)));
    const float range = high - low;
    if (range < max(0.0312, high * 0.125)) {
        return middle;
    }
    const float nw = Lightness(AT(-1, -1)), ne = Lightness(AT(1, -1));
    const float sw = Lightness(AT(-1, 1)), se = Lightness(AT(1, 1));
    // A part for lone dots and thin lines, whatever the edge.
    const float around = (2.0 * (n + s + w + e) + nw + ne + sw + se) / 12.0;
    const float lone = smoothstep(0.0, 1.0, clamp(abs(around - m) / range, 0.0, 1.0));
    const float lone_part = lone * lone * 0.75;
    // Along rows (the change is up/down) or along columns.
    const float rows = abs(nw + sw - 2.0 * w) + 2.0 * abs(n + s - 2.0 * m) + abs(ne + se - 2.0 * e);
    const float columns = abs(nw + ne - 2.0 * n) + 2.0 * abs(w + e - 2.0 * m) + abs(sw + se - 2.0 * s);
    const bool along_rows = rows >= columns;
    float before = along_rows ? n : w, after = along_rows ? s : e;
    const float g_before = abs(before - m), g_after = abs(after - m);
    const bool to_before = g_before >= g_after;
    const ivec2 across = (along_rows ? ivec2(0, 1) : ivec2(1, 0)) * (to_before ? -1 : 1);
    const ivec2 along = along_rows ? ivec2(1, 0) : ivec2(0, 1);
    const float other = to_before ? before : after;
    const float edge = 0.5 * (m + other);
    const float enough = 0.25 * max(g_before, g_after);
    // Follow the edge both ways: the mean of the two pixel lines beside it, until it changes.
    float end_1 = 0.0, end_2 = 0.0;
    int d1 = 1, d2 = 1;
    bool done_1 = false, done_2 = false;
    for (int i = 1; i <= 12 && !(done_1 && done_2); ++i) {
        if (!done_1) {
            const ivec2 p = at - along * i;
            end_1 = 0.5 * (Lightness(AT(p.x - at.x, p.y - at.y)) +
                           Lightness(AT(p.x - at.x + across.x, p.y - at.y + across.y))) - edge;
            d1 = i;
            done_1 = abs(end_1) >= enough;
        }
        if (!done_2) {
            const ivec2 p = at + along * i;
            end_2 = 0.5 * (Lightness(AT(p.x - at.x, p.y - at.y)) +
                           Lightness(AT(p.x - at.x + across.x, p.y - at.y + across.y))) - edge;
            d2 = i;
            done_2 = abs(end_2) >= enough;
        }
    }
    const bool nearer_1 = d1 < d2;
    const float end = nearer_1 ? end_1 : end_2;
    // Blended only on the side where the edge's end goes the other way than this pixel.
    const bool right_side = (m - edge < 0.0) != (end < 0.0);
    const float edge_part = right_side ? 0.5 - float(min(d1, d2)) / float(d1 + d2) : 0.0;
    const float part = max(edge_part, lone_part);
    return mix(middle, AT(across.x, across.y), part);
#undef AT
}

// GFX-GT7-365: contrast-adaptive sharpening (AMD CAS's way): each pixel is pushed away from its four
// neighbours, less where the 3x3 is already near black or white, so edges gain without halos.
// amount 0..1 (0: as -1/8 of the neighbours, 1: as -1/5).
// GFX-GT7-708: reach 1 to 2: the neighbours this many pixels away, where the picture has more pixels than the headset
// shows; between two pixels, their mix.
vec3 Beside(ivec2 at, ivec2 last, ivec2 way, float reach) {
    const vec3 one = Fetch(clamp(at + way, ivec2(0), last));
    return reach > 1.0 ? mix(one, Fetch(clamp(at + 2 * way, ivec2(0), last)), reach - 1.0) : one;
}
vec3 Sharpened(ivec2 at, ivec2 size, float amount, float reach) {
    const ivec2 last = size - 1;
#define AT(dx, dy) Beside(at, last, ivec2(dx, dy), reach)
    const vec3 m = Fetch(at), n = AT(0, -1), s = AT(0, 1), w = AT(-1, 0), e = AT(1, 0);
    const vec3 low = min(m, min(min(n, s), min(w, e))) + min(min(AT(-1, -1), AT(1, -1)), min(AT(-1, 1), AT(1, 1)));
    const vec3 high = max(m, max(max(n, s), max(w, e))) + max(max(AT(-1, -1), AT(1, -1)), max(AT(-1, 1), AT(1, 1)));
    const vec3 room = clamp(min(low, 2.0 - high) / max(high, 1e-4), 0.0, 1.0);
    const vec3 weight = sqrt(room) * -mix(0.125, 0.2, amount);
    return clamp((m + weight * (n + s + w + e)) / (1.0 + 4.0 * weight), 0.0, 1.0);
#undef AT
}

// GFX-GT7-707: noise of one step of the 8 bits the headset gets, another in every picture; none on pure black.
vec3 Dithered(vec3 colour, uvec3 at, uint frame, float amount) {
    uvec3 v = uvec3(at.xy, at.z * 4096u + (frame & 1023u)) * 1664525u + 1013904223u; // pcg3d
    v.x += v.y * v.z, v.y += v.z * v.x, v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z, v.y += v.z * v.x, v.z += v.x * v.y;
    const vec3 noise = vec3(v & 0xffffu) / 65535.0 + vec3(v >> 16u) / 65535.0 - 1.0;
    return clamp(colour + noise * min(vec3(amount), colour * 0.5), 0.0, 1.0);
}
