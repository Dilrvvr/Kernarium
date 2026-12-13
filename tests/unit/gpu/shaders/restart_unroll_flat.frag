// SPDX-License-Identifier: GPL-2.0-or-later
#version 450

/* One vertex's color fills each triangle: which one shows the provoking
 * vertex. */
layout(location = 0) flat in vec4 vertex_color;
layout(location = 0) out vec4 color;

void main()
{
    color = vertex_color;
}
