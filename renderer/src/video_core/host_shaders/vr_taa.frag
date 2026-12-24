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
// GFX-GT7-453: and what flickers may leave the limits. The game's motion of a turning wheel is its car's, so blending gives the
// blur of a real one; but a rim is smooth and another colour each picture, the limits lie close around that and every picture
// showed the new one as it was. Where the old colour is above the limits, then below, then above, the limits widen, up to as
// far as it swings. A real change is on one side only: they narrow by half each picture then. How wide they are goes along in
// the speed's channel. c[23] < 0: not so.
// GFX-GT7-711: and how many pictures a pixel holds. What a glance or a passing car uncovers starts with one, and took 12 % of
// each next one like all others: 16 pictures of grain. The second now counts half, the third a third, until the share is reached.
// The count goes along in the same channel. c[5] > 2.5: not so (word "nocount").
// GFX-GT7-798: c[7], the knee: where one of the nine is brighter than 12, all are pressed around the knee instead of 1, so a small
// light on paint or chrome keeps a part of its weight. 1: as before.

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
layout(location = 0) out vec4 kept;  // speed and swing, blue, green, red: the next picture's "before"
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

// The speed in steps of 10 %, the swing (0 to 31, steps of 17 %), the pictures held (1 to 8), and as the sign the side the old
// colour was on last. The channel is a half float: the count lies in its exponent, the rest is 1 to 2047.
float Stepped(float speed) {
    return round(min(7.0 * log2(1.0 + speed), 62.0));
}
float Packed(float speed, float swing, float side, float count) {
    const uint rest = uint(swing * 64.0 + 1.0 + Stepped(speed)), high = (rest >> 10u) + 2u * (uint(count) - 1u);
    return side * uintBitsToFloat((high + 121u) << 23u | (rest & 1023u) << 13u);
}
uint Rest(float code) {
    const uint bits = floatBitsToUint(abs(code)), high = (bits >> 23u) - 121u;
    return high > 15u ? 0u : (high & 1u) << 10u | (bits >> 13u) & 1023u;
}
float CountIn(float code) {
    const uint high = (floatBitsToUint(abs(code)) >> 23u) - 121u;
    return high > 15u ? 1.0 : float((high >> 1u) + 1u);
}
float SwingIn(float code) {
    return float(Rest(code) >> 6u);
}
float SpeedOf(float code) {
    return exp2(max(float(Rest(code) & 63u) - 1.0, 0.0) / 7.0) - 1.0;
}
float SwingOf(float steps) {
    return steps > 0.0 ? 0.6 * exp2(0.23 * (steps - 31.0)) : 0.0;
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
        kept = vec4(Packed(0.0, 0.0, 1.0, 1.0), c.bgr);
        shown = vec4(c.rgb, 1.0);
        return;
    }

    const bool own = C(5) > 1.0;
    const ivec2 texel = ivec2(place);
    const float falloff = own ? C(10) : 0.0;
    vec3 raw[9];
    float brightest = 0.0;
    for (int i = 0; i < 9; ++i) {
        raw[i] = texelFetch(now, clamp(texel + ivec2(i % 3 - 1, i / 3 - 1), ivec2(0), size - 1), 0).rgb;
        brightest = max(brightest, raw[i].r + 2.0 * raw[i].g + raw[i].b);
    }
    const float sun = own ? C(23) * clamp((brightest / (1.0 + brightest) - 0.998) * 2000.0, 0.0, 1.0) : 0.0;
    const float knee = own ? mix(1.0, max(C(7), 1.0), smoothstep(12.0, 48.0, brightest) * (1.0 - clamp(sun, 0.0, 1.0))) : 1.0;
    vec3 sum = vec3(0.0), middle = vec3(0.0), low = vec3(1e9), high = vec3(-1e9), low4 = low, high4 = high;
    float weights = 0.0, beside = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            const bool corner = x != 0 && y != 0;
            if (corner && !own) continue;
            const vec3 c = Pressed(raw[(y + 1) * 3 + x + 1] / knee);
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
    const vec2 before_size = vec2(textureSize(before, 0)), look = back + vec2(C(24), C(25));
    // GFX-GT7-455: by where the old picture is read, the sharp view's own move included. Without it the part a glance uncovers
    // took the old picture's border, drawn out into streaks.
    const bool outside = any(greaterThanEqual(look, vec2(C(16), C(17)))) || min(look.x, look.y) < 0.0;
    const float speed = C(12) * length(moved);
    const vec4 plain = textureLod(sampler2D(before, smooth_sampler), look / before_size, 0.0);
    const vec3 old = Pressed((own ? Sharp(look, before_size) : plain.rgb) / knee);
    const float code = texelFetch(before, clamp(ivec2(look), ivec2(0), ivec2(before_size) - 1), 0).a, speed_before = SpeedOf(code);
    // Only from 1.5 to 130 metres away: what is seen through the glass of the own car's head-up display has the glass's motion.
    const bool steady = outside || !own || C(23) < 0.0 || nearest > 0.0026 || nearest < 0.00003;
    float swing = steady ? 0.0 : SwingIn(code), side = code < 0.0 ? -1.0 : 1.0;
    const float above = old.x - high.x, below = low.x - old.x, off = max(above, below);
    if (off < 0.002 + 0.02 * middle.x) {
        swing -= 1.0;
    } else if ((above > below) == (side > 0.0)) {
        swing -= 3.0;
    } else {
        side = -side;
        // An edge swings too, but by less than its own contrast.
        if (off > 0.3 * (high.x - low.x)) swing = max(swing, min(swing + 9.0, floor(31.0 + log2(off / 0.6) / 0.23)));
    }
    swing = steady ? 0.0 : clamp(swing, 0.0, 31.0);
    // What counts is the mean of the places around: a rim is a patch of flicker, an edge only a line.
    float mean = swing;
    if (!steady) {
        const ivec2 most = ivec2(before_size) - 1, at = ivec2(look);
        for (int i = 1; i < 5; ++i) mean += SwingIn(texelFetch(before, clamp(at + 2 * ivec2(around[i]), ivec2(0), most), 0).a);
        if (mean > 0.0) {
            for (int i = 1; i < 5; ++i) {
                const vec2 far = i < 3 ? vec2(around[i].x, 0.0) : vec2(0.0, i == 3 ? 1.0 : -1.0);
                mean += SwingIn(texelFetch(before, clamp(at + 5 * ivec2(far), ivec2(0), most), 0).a);
            }
        }
        mean /= 9.0;
    }
    const float widest = mean > 6.0 ? min(mean + 9.0, 31.0) : 0.0;
    const float room = SwingOf(widest), flicker = smoothstep(0.01, 0.05, room);
    const vec3 held = clamp(old, low - room, high + room);

    vec3 fresh = falloff > 0.0 ? sum / weights : middle;
    if (C(3) > 0.0 && 1.0 + 1.0 / (1.0 - beside) < 1.0 / (1.0 - middle.x)) { // a spark
        fresh.x = mix(fresh.x, beside, clamp(0.05 * speed_before * speed, 0.0, 1.0));
    }
    float share;
    if (own) {
        share = C(22) * (1.0 - 0.4 * flicker);
    } else {
        share = GameShare(old.x, low.x, high.x, C(10));
        const vec2 still = vec2(C(20), C(21)) + motion;
        if (dot(still, still) <= C(5)) share *= 1.0 + (C(22) - 1.0) * (1.0 - C(7) * dot(still, still));
    }
    const float faster = clamp(0.01 * C(4) * abs(exp2(Stepped(speed) / 7.0) - 1.0 - speed_before), 0.0, 1.0);
    float total = outside ? 1.0 : 1.0 - (1.0 - faster) * (1.0 - share);
    const float count = CountIn(code);
    if (own && C(5) < 2.5 && count < 8.0) total = max(total, 1.0 / (count * (1.0 - faster) + 1.0));
    vec3 colour = min(Light(mix(held, fresh, total)) * knee, vec3(65000.0));
    if (sun > 0.0) {
        const vec3 last = Pressed(plain.rgb / knee), kept4 = mix(clamp(last, low4, high4), middle, faster);
        colour = mix(colour, min(Light(outside ? middle : mix(kept4, middle, GameShare(last.x, low4.x, high4.x, 4.0))) * knee, vec3(65000.0)), sun);
    }
    kept = vec4(Packed(speed, swing, side, clamp(round(1.0 / total), 1.0, 8.0)), colour.bgr);
    shown = vec4(colour, 1.0);
    if (C(23) > 3.5) { // word "taaold": the old picture as it was read
        shown.rgb = min(Light(old) * knee, vec3(65000.0));
    } else if (C(23) > 2.5) { // word "taaparts": share of the new picture, motion, the old picture's distance to the limits
        shown.rgb = 0.5 * vec3(total, clamp(length(moved) / 32.0, 0.0, 1.0), clamp(4.0 * off, 0.0, 1.0));
    } else if (C(23) > 1.5) { // word "turnpaint"
        shown.rgb = shown.rgb * 0.3 + 0.03 * flicker * vec3(1.0, 0.0, 1.0);
    }
}
