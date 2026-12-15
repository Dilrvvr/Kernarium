// SPDX-License-Identifier: GPL-2.0-or-later
#version 450
#extension GL_ARB_shader_viewport_layer_array : enable

// The whole target in each instance's layer, as a list. The loop that writes
// memory makes the driver run the stage as compute.
layout(set = 0, binding = 0) buffer Sums
{
    uint sums[];
};
layout(location = 0) flat out uint layer;

void main()
{
    const vec2 corners[6] = vec2[6](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(-1.0, 1.0),
        vec2(1.0, 1.0), vec2(-1.0, 1.0), vec2(1.0, -1.0));
    uint sum = 0u;
    for (uint i = 0u; i < 4u; ++i) {
        sum += i + uint(gl_VertexIndex);
        sums[(gl_InstanceIndex * 6 + gl_VertexIndex) & 63] = sum;
    }
    gl_Position = vec4(corners[gl_VertexIndex], 0.0, 1.0);
    gl_Layer = gl_InstanceIndex;
    layer = uint(gl_InstanceIndex);
}
