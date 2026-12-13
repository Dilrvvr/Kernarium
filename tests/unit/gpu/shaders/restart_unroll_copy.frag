// SPDX-License-Identifier: GPL-2.0-or-later
#version 450

/* Each fragment of a 256 pixel wide pass copies the word of its position. */
layout(set = 0, binding = 0, std430) readonly buffer Source { uint source_words[]; };
layout(set = 0, binding = 1, std430) writeonly buffer Target { uint target_words[]; };
layout(push_constant) uniform Push
{
    uint base;
    uint words;
};
layout(location = 0) out vec4 color;

void main()
{
    uint at = uint(gl_FragCoord.y) * 256u + uint(gl_FragCoord.x);
    if (at < words)
        target_words[at] = source_words[base + at];
    color = vec4(0.0);
}
