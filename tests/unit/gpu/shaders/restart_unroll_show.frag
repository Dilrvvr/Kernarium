// SPDX-License-Identifier: GPL-2.0-or-later
#version 450

/* Each fragment of a 256 pixel wide pass shows the word of its position, which
 * the draw before it in the pass stored. It stores the word once more, behind
 * the others: without a write of its own Metal shades it after every draw of
 * the tile, barrier or not. */
layout(set = 0, binding = 1, std430) buffer Target { uint target_words[]; };
layout(location = 0) out vec4 color;

void main()
{
    uint at = uint(gl_FragCoord.y) * 256u + uint(gl_FragCoord.x);
    uint word = target_words[at];
    target_words[65536u + at] = word;
    color = unpackUnorm4x8(word);
}
