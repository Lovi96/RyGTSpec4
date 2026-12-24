// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// GFX-GT7-787 (ryty_gpu/ryty_vr_focus.cpp, SprayPatch): the step of GT7 (ps df9189f9) that lays spray, smoke and dust over
// the picture, written anew for the headset with the same bindings. The game draws them an eighth as wide and a sixth as
// high as the picture (160 x 213 an eye). It then takes four texels at random places up to four texels away, by a tile of
// noise, weighs them by how near their depth is, and leaves the evening out to its smoothing over time. In the sharp view a
// texel is some 25 pixels wide and a number of the noise three: squares behind every wheel. Here nine texels around the
// pixel go together smoothly (a quadratic B-spline), and the depth counts in proportion to the distance, so that a road that
// runs away does not pick single rows. The pixel's depth is the one of the view that is drawn, by its own place.

#version 450
#extension GL_EXT_fragment_shader_barycentric : require
#extension GL_EXT_samplerless_texture_functions : require

layout(push_constant) uniform Push {
    layout(offset = 16) uvec4 offsets;
};
layout(set = 0, binding = 0, std430) readonly buffer Constants { uint words[]; };
layout(set = 0, binding = 3) uniform texture2D light;  // and how much it covers
layout(set = 0, binding = 4) uniform texture2D depths; // the picture's
layout(set = 0, binding = 5) uniform texture2D places; // how far away the small picture's texels are, below 0

layout(location = 0) pervertexEXT in vec4 corners[3];
layout(location = 0) out vec4 shown;

float C(uint index) {
    return uintBitsToFloat(words[index + (bitfieldExtract(offsets.x, 0, 8) >> 2)]);
}

void main() {
    const vec2 place = corners[0].xy + (corners[1].xy - corners[0].xy) * gl_BaryCoordEXT.y +
                       (corners[2].xy - corners[0].xy) * gl_BaryCoordEXT.z;
    const vec2 size = vec2(C(76), C(77));
    const ivec2 last = ivec2(size) - 1;
    const vec2 at = place * size;
    const ivec2 middle = ivec2(floor(at));
    const vec2 off = at - (vec2(middle) + 0.5);
    const vec2 share[3] = vec2[](0.5 * (0.5 - off) * (0.5 - off), 0.75 - off * off, 0.5 * (0.5 + off) * (0.5 + off));

    vec4 texel[9];
    float covered = 0.0;
    for (int i = 0; i < 9; ++i) {
        texel[i] = texelFetch(light, clamp(middle + ivec2(i % 3, i / 3) - 1, ivec2(0), last), 0);
        covered += texel[i].a;
    }
    if (covered <= 0.0) discard;

    const float z = texelFetch(depths, ivec2(gl_FragCoord.xy), 0).x;
    const float away = 1.0 / max(C(68) * C(71) * (C(70) + z) + C(69), 1e-6); // the sky's may be 0
    vec4 sum = vec4(0.0);
    float all = 0.0;
    for (int i = 0; i < 9; ++i) {
        const float there = min(-texelFetch(places, clamp(middle + ivec2(i % 3, i / 3) - 1, ivec2(0), last), 0).x, 1e6);
        const float apart = (away - there) / (0.1 * away);
        const float weight = share[i % 3].x * share[i / 3].y / (1.0 + apart * apart) + 1e-7;
        sum += texel[i] * weight;
        all += weight;
    }
    shown = sum / all;
}
