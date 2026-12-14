// SPDX-License-Identifier: GPL-2.0-or-later
#version 450
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 0) uniform utexture2DArray layers;
layout(location = 0) out uint value;

void main()
{
    value = texelFetch(layers, ivec3(ivec2(gl_FragCoord.xy), 0), 0).r;
}
