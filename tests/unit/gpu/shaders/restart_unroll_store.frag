// SPDX-License-Identifier: GPL-2.0-or-later
#version 450

/* Each fragment of a 256 pixel wide pass stores the word of its position, late
 * enough that a read no barrier orders behind it finds the old word. */
layout(set = 0, binding = 0, std430) readonly buffer Source { uint source_words[]; };
layout(set = 0, binding = 1, std430) writeonly buffer Target { uint target_words[]; };
layout(location = 0) out vec4 color;

void main()
{
    uint at = uint(gl_FragCoord.y) * 256u + uint(gl_FragCoord.x);
    uint word = source_words[at];
    uint spin = word;
    for (int i = 0; i < 256; ++i)
        spin = (spin * 1664525u + 1013904223u) ^ (spin >> 13);
    /* The loop's result must reach the store, or it is compiled away. */
    target_words[at] = spin == 0u ? 0u : word;
    color = vec4(0.0);
}
