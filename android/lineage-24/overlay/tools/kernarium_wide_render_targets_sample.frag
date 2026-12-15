// SPDX-License-Identifier: Apache-2.0
#version 450
// Writes the centre texel of the bound image unchanged.
layout(set = 0, binding = 0) uniform sampler2D source;
layout(location = 0) out vec4 result;
void main() { result = texture(source, vec2(0.5, 0.5)); }
