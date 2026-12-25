// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

// FEAT-SGT-511: a level of the wet road's mirror from the one above it, each texel from the 4x4 around it with the
// weights 1 3 3 1 (four filtered reads between two texels each). The average of 2x2 moves a small light from texel to
// texel in jumps, which the road shows enlarged.
layout(binding = 0) uniform sampler2D above;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

void main() {
    const vec2 at = 0.75 / vec2(textureSize(above, 0));
    color = 0.25 * (textureLod(above, uv - at, 0.0) + textureLod(above, uv + vec2(at.x, -at.y), 0.0) +
                    textureLod(above, uv + vec2(-at.x, at.y), 0.0) + textureLod(above, uv + at, 0.0));
}