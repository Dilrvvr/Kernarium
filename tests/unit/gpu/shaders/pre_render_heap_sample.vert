// SPDX-License-Identifier: GPL-2.0-or-later
#version 450

// The whole target: four vertices as a fan, or six as a list.
void main()
{
    const vec2 corners[6] = vec2[6](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0),
        vec2(-1.0, 1.0), vec2(-1.0, -1.0), vec2(1.0, 1.0));
    gl_Position = vec4(corners[gl_VertexIndex], 0.0, 1.0);
}
