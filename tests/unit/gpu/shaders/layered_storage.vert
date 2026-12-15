// SPDX-License-Identifier: GPL-2.0-or-later
#version 450
#ifdef SELECT_LAYER
#extension GL_ARB_shader_viewport_layer_array : require
#endif

layout(location = 0) flat out uint cell;

/* One triangle per instance, which covers the centre of its own pixel of a
 * 64 by 32 image and no other. */
void main()
{
    cell = uint(gl_InstanceIndex);
    vec2 corner = vec2(float(cell % 64u), float(cell / 64u)) + 0.1;
    if (gl_VertexIndex == 1)
        corner.x += 1.2;
    else if (gl_VertexIndex == 2)
        corner.y += 1.2;
    gl_Position = vec4(corner / vec2(32.0, 16.0) - 1.0, 0.0, 1.0);
#ifdef SELECT_LAYER
    gl_Layer = int(cell % 4u);
#endif
}
