// SPDX-License-Identifier: GPL-2.0-or-later
#version 450
#extension GL_EXT_buffer_reference : require

/* Writes storage in a loop, which makes the driver run the vertex stage as
 * compute. */
layout(buffer_reference, std430) buffer Counter
{
    uint word;
};
layout(push_constant) uniform Push
{
    Counter counter;
};
layout(location = 0) in vec2 position;
layout(location = 1) in vec4 color;
layout(location = 0) out vec4 vertex_color;

void main()
{
    for (int i = 0; i <= gl_InstanceIndex; ++i)
        atomicAdd(counter.word, 1u);
    gl_Position = vec4(position, 0.0, 1.0);
    vertex_color = color;
}
