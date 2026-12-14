// SPDX-License-Identifier: GPL-2.0-or-later
#version 450
#extension GL_ARB_shader_viewport_layer_array : enable

// The whole target in each instance's layer: four vertices as a strip, or six
// as a list.
layout(location = 0) flat out uint layer;

void main()
{
    const vec2 corners[6] = vec2[6](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(-1.0, 1.0),
        vec2(1.0, 1.0), vec2(-1.0, 1.0), vec2(1.0, -1.0));
    gl_Position = vec4(corners[gl_VertexIndex], 0.0, 1.0);
    gl_Layer = gl_InstanceIndex;
    layer = uint(gl_InstanceIndex);
}
