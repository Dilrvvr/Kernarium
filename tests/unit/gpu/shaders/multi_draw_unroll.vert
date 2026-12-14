// SPDX-License-Identifier: GPL-2.0-or-later
#version 460

// Records the vertex each invocation was given, and its draw.
layout(location = 0, xfb_buffer = 0, xfb_offset = 0, xfb_stride = 16) out uvec4 record;

void main()
{
    record = uvec4(uint(gl_VertexIndex), uint(gl_InstanceIndex),
        0x5a5a0000u | uint(gl_DrawID), 1u);
    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
    gl_PointSize = 1.0;
}
