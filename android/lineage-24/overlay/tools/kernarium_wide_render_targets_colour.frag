// SPDX-License-Identifier: Apache-2.0
#version 450
// Writes the push-constant colour unchanged.
layout(push_constant) uniform Constants { vec4 colour; } constants;
layout(location = 0) out vec4 result;
void main() { result = constants.colour; }
