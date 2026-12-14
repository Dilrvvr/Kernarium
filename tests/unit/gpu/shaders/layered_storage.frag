// SPDX-License-Identifier: GPL-2.0-or-later
#version 450

layout(location = 0) flat in uint cell;
layout(location = 0) out vec4 color;

void main()
{
    color = vec4(float(cell & 255u), float(cell >> 8u), 128.0, 255.0) / 255.0;
}
