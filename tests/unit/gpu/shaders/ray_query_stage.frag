// SPDX-License-Identifier: GPL-2.0-or-later
#version 460
#extension GL_EXT_ray_query : require

// A fragment shader that traces a ray from the centre of its pixel's cell, as
// the vertex shader does, and keeps the answer for its pixel, except in the
// odd columns, where it discards after it traced. It takes a derivative, which
// makes the invocations that fill the quad of a one pixel point run as well:
// the ray those trace is not written.
layout(set = 0, binding = 0) uniform accelerationStructureEXT scene;

layout(std430, set = 0, binding = 2) buffer Fragments { uvec4 fragments[]; };

layout(location = 0) flat in uint vertex_type;

void main()
{
    const uvec2 pixel = uvec2(gl_FragCoord.xy);
    const vec3 origin = vec3((float(pixel.x) + 0.5) * 0.25 - 0.2, (float(pixel.y) + 0.5) * 0.25 - 0.23, -1.0);

    rayQueryEXT query;
    rayQueryInitializeEXT(query, scene, gl_RayFlagsNoneEXT, 0xFFu, origin, 0.0, vec3(0.0, 0.0, 1.0), 100.0);
    while (rayQueryProceedEXT(query)) {
    }
    const uint type = rayQueryGetIntersectionTypeEXT(query, true);
    const float t = type != 0u ? rayQueryGetIntersectionTEXT(query, true) : -1.0;
    const float derivative = dFdx(gl_FragCoord.x) + dFdy(gl_FragCoord.y);
    if ((pixel.x & 1u) == 1u)
        discard;
    fragments[pixel.y * 8u + pixel.x] = uvec4(type, floatBitsToUint(t), vertex_type, floatBitsToUint(derivative));
}
