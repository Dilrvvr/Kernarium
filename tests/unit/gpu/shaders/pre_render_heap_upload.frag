// SPDX-License-Identifier: GPL-2.0-or-later
#version 450

layout(location = 0) flat in uint layer;
layout(location = 0) out uint value;

void main()
{
    const uvec2 pixel = uvec2(gl_FragCoord.xy);
    value = 0x1000u + (layer << 8) + ((pixel.y & 15u) << 4) + (pixel.x & 15u);
}
