// SPDX-License-Identifier: GPL-2.0-or-later
#version 450

/* Passes each triangle on, so that a draw runs the driver's geometry stage. */
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) in vec4 vertex_color[];
layout(location = 0) out vec4 color_out;

void main()
{
    for (int i = 0; i < 3; ++i) {
        gl_Position = gl_in[i].gl_Position;
        color_out = vertex_color[i];
        EmitVertex();
    }
}
