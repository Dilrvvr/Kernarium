// SPDX-License-Identifier: GPL-2.0-or-later
#version 460
#extension GL_EXT_ray_query : require

// A vertex shader that traces a ray: one point for each cell of a grid of
// eight by eight, drawn at the pixel of its cell, whose ray is shot along +z
// from the cell's centre. What its query ends with is written for the host,
// and passed on to the fragment shader.
layout(set = 0, binding = 0) uniform accelerationStructureEXT scene;

layout(std430, set = 0, binding = 1) buffer Vertices { uvec4 vertices[]; };

layout(location = 0) flat out uint vertex_type;

void main()
{
    const uint column = uint(gl_VertexIndex) % 8u;
    const uint row = uint(gl_VertexIndex) / 8u;
    const vec3 origin = vec3((float(column) + 0.5) * 0.25 - 0.2, (float(row) + 0.5) * 0.25 - 0.23, -1.0);

    rayQueryEXT query;
    rayQueryInitializeEXT(query, scene, gl_RayFlagsNoneEXT, 0xFFu, origin, 0.0, vec3(0.0, 0.0, 1.0), 100.0);
    while (rayQueryProceedEXT(query)) {
    }
    const uint type = rayQueryGetIntersectionTypeEXT(query, true);
    const float t = type != 0u ? rayQueryGetIntersectionTEXT(query, true) : -1.0;
    vertices[gl_VertexIndex] = uvec4(type, floatBitsToUint(t), uint(gl_VertexIndex), 1u);
    vertex_type = type;
    gl_Position = vec4((float(column) + 0.5) * 0.25 - 1.0, (float(row) + 0.5) * 0.25 - 1.0, 0.0, 1.0);
    gl_PointSize = 1.0;
}
