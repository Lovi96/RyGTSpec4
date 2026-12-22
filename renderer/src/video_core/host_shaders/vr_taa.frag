// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// GFX-GT7-430 (ryty_gpu/ryty_vr_focus.cpp, TaaPatch): GT7's temporal anti-aliasing (ps cfa125dd) written anew, with
// the same bindings, for the headset. The game's looks the picture before up with plain filtering, limits it to four
// neighbours, and takes next to nothing of the new picture near those limits but up to 0.4 in between. A line one pixel
// thin loses half its light that way and falls into dots where it passes between two rows of pixels, and grainy shadows
// get new grain each picture. Here the look-up is sharper (Catmull-Rom), the limits come from eight neighbours and the
// share is the same everywhere. c[5] > 1 says so; else everything is as the game does it.
// GFX-GT7-445: but beside the sun it is the game's way again. Mixing nine pressed samples there leaves a pixel its light
// only while all nine are sun, and the whole glow hangs on those few: it went on and off for single pictures. c[23] = 0: not so.

#version 450
#extension GL_EXT_fragment_shader_barycentric : require
#extension GL_EXT_samplerless_texture_functions : require

layout(push_constant) uniform Push {
    layout(offset = 16) uvec4 offsets;
};
layout(set = 0, binding = 0, std430) readonly buffer Constants { uint words[]; };
layout(set = 0, binding = 2) uniform texture2D depths;
layout(set = 0, binding = 3) uniform texture2D motions;
layout(set = 0, binding = 4) uniform texture2D now;
layout(set = 0, binding = 5) uniform texture2D before;
layout(set = 0, binding = 6) uniform sampler depth_sampler;
layout(set = 0, binding = 7) uniform sampler motion_sampler;
layout(set = 0, binding = 8) uniform sampler smooth_sampler;

layout(location = 0) pervertexEXT in vec4 places[3];
layout(location = 0) out vec4 kept;  // speed, blue, green, red: the next picture's "before"
layout(location = 1) out vec4 shown;

float C(uint index) {
    return uintBitsToFloat(words[index + (bitfieldExtract(offsets.x, 0, 8) >> 2)]);
}

vec3 Light(vec3 c) { // Pressed's other way
    c.x = min(c.x, 0.99998);
    c *= 0.25 / (1.0 - c.x);
    return min(vec3(c.x - c.z + c.y, c.x + c.z, c.x - c.z - c.y), vec3(65000.0));
}

// The game's share of the new picture, by how near the old one is to the limits.
float GameShare(float old, float low, float high, float most) {
    const float range = high - low, off = min(abs(low - old), abs(high - old));
    const float share = range + off > 0.0 ? clamp(C(9) * off / (range + off) * mix(most, 1.0, clamp(range * C(11), 0.0, 1.0)), 0.0, 1.0) : 0.0;
    return clamp(0.01 + share, 0.0, 1.0);
}

// Brightness, orange to blue, green to purple; bright values pressed below 1.
vec3 Pressed(vec3 c) {
    const float y = c.r + 2.0 * c.g + c.b;
    return vec3(y, 2.0 * c.r - 2.0 * c.b, 2.0 * c.g - c.r - c.b) / (1.0 + y);
}

vec3 Sharp(vec2 at, vec2 size) { // Catmull-Rom by nine filtered looks
    const vec2 middle = floor(at - 0.5) + 0.5, f = at - middle;
    const vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    const vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f), w12 = w1 + w2;
    const vec2 p0 = (middle - 1.0) / size, p12 = (middle + w2 / w12) / size, p3 = (middle + 2.0) / size;
#define LOOK(x, y) textureLod(sampler2D(before, smooth_sampler), vec2(x, y), 0.0).rgb
    return max((LOOK(p0.x, p0.y) * w0.x + LOOK(p12.x, p0.y) * w12.x + LOOK(p3.x, p0.y) * w3.x) * w0.y +
               (LOOK(p0.x, p12.y) * w0.x + LOOK(p12.x, p12.y) * w12.x + LOOK(p3.x, p12.y) * w3.x) * w12.y +
               (LOOK(p0.x, p3.y) * w0.x + LOOK(p12.x, p3.y) * w12.x + LOOK(p3.x, p3.y) * w3.x) * w3.y, vec3(0.0));
}

void main() {
    const vec2 pixel = places[0].xy + (places[1].xy - places[0].xy) * gl_BaryCoordEXT.y +
                       (places[2].xy - places[0].xy) * gl_BaryCoordEXT.z;
    const vec2 scale = vec2(C(14), C(15)), jitter = -scale * vec2(C(20), C(21));
    const vec2 place = pixel + jitter;

    // The motion of the nearest of five places.
    const vec2 depth_size = vec2(textureSize(depths, 0));
    const vec2 around[5] = vec2[](vec2(0, 0), vec2(1, 1), vec2(-1, 1), vec2(1, -1), vec2(-1, -1));
    float nearest = -1.0;
    vec2 from = place;
    for (int i = 0; i < 5; ++i) {
        const float depth = textureLod(sampler2D(depths, depth_sampler), (place + around[i]) / depth_size, 0.0).r;
        if (i == 0 || depth > nearest) {
            nearest = depth;
            from = place + around[i];
        }
    }
    const vec2 motion = textureLod(sampler2D(motions, motion_sampler), from / vec2(textureSize(motions, 0)), 0.0).rg;
    const ivec2 size = textureSize(now, 0);
    if (motion.x < -1000.0) { // left out of the smoothing
        const vec4 c = textureLod(sampler2D(now, smooth_sampler), place / vec2(size), 0.0);
        kept = c.abgr;
        shown = vec4(c.rgb, 1.0);
        return;
    }

    const bool own = C(5) > 1.0;
    const ivec2 texel = ivec2(place);
    const float falloff = own ? C(10) : 0.0;
    vec3 sum = vec3(0.0), middle = vec3(0.0), low = vec3(1e9), high = vec3(-1e9), low4 = low, high4 = high;
    float weights = 0.0, beside = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            const bool corner = x != 0 && y != 0;
            if (corner && !own) continue;
            const vec3 c = Pressed(texelFetch(now, clamp(texel + ivec2(x, y), ivec2(0), size - 1), 0).rgb);
            low = min(low, c);
            high = max(high, c);
            if (!corner) {
                low4 = min(low4, c);
                high4 = max(high4, c);
            }
            if (x == 0 && y == 0) middle = c;
            else if (!corner) beside += 0.25 * c.x;
            if (falloff > 0.0) { // by the distance of what it shows to this pixel's middle
                const vec2 off = vec2(texel + ivec2(x, y)) + 0.5 - jitter - pixel;
                const float weight = exp(-falloff * dot(off, off));
                sum += weight * c;
                weights += weight;
            }
        }
    }

    const vec2 moved = motion * scale;
    const vec2 back = (place - moved) * vec2(C(18), C(19));
    const bool outside = any(greaterThanEqual(back, vec2(C(16), C(17)))) || min(back.x, back.y) < 0.0;
    const float speed = C(12) * length(moved);
    const vec2 before_size = vec2(textureSize(before, 0)), look = back + vec2(C(24), C(25));
    const vec4 plain = textureLod(sampler2D(before, smooth_sampler), look / before_size, 0.0);
    const vec3 old = Pressed(own ? Sharp(look, before_size) : plain.rgb);
    const vec3 held = clamp(old, low, high);

    vec3 fresh = falloff > 0.0 ? sum / weights : middle;
    if (C(3) > 0.0 && 1.0 + 1.0 / (1.0 - beside) < 1.0 / (1.0 - middle.x)) { // a spark
        fresh.x = mix(fresh.x, beside, clamp(0.05 * plain.a * speed, 0.0, 1.0));
    }
    float share;
    if (own) {
        share = C(22);
    } else {
        share = GameShare(old.x, low.x, high.x, C(10));
        const vec2 still = vec2(C(20), C(21)) + motion;
        if (dot(still, still) <= C(5)) share *= 1.0 + (C(22) - 1.0) * (1.0 - C(7) * dot(still, still));
    }
    const float faster = clamp(0.01 * C(4) * abs(speed - plain.a), 0.0, 1.0);
    vec3 colour = Light(outside ? fresh : mix(mix(held, fresh, faster), fresh, share));
    const float sun = own ? C(23) * clamp((high.x - 0.998) * 2000.0, 0.0, 1.0) : 0.0;
    if (sun > 0.0) {
        const vec3 last = Pressed(plain.rgb), kept4 = mix(clamp(last, low4, high4), middle, faster);
        colour = mix(colour, Light(outside ? middle : mix(kept4, middle, GameShare(last.x, low4.x, high4.x, 4.0))), sun);
    }
    kept = vec4(speed, colour.bgr);
    shown = vec4(colour, 1.0);
}
