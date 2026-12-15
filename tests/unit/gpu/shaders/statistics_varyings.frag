// SPDX-License-Identifier: GPL-2.0-or-later
#version 450
// Reads all 123 user components of statistics_varyings.vert, and with VIEWPORT
// also gl_ViewportIndex, a built-in input that is no component of that budget.
layout(location = 0) flat in vec4 v0;
layout(location = 1) flat in vec4 v1;
layout(location = 2) flat in vec4 v2;
layout(location = 3) flat in vec4 v3;
layout(location = 4) flat in vec4 v4;
layout(location = 5) flat in vec4 v5;
layout(location = 6) flat in vec4 v6;
layout(location = 7) flat in vec4 v7;
layout(location = 8) flat in vec4 v8;
layout(location = 9) flat in vec4 v9;
layout(location = 10) flat in vec4 v10;
layout(location = 11) flat in vec4 v11;
layout(location = 12) flat in vec4 v12;
layout(location = 13) flat in vec4 v13;
layout(location = 14) flat in vec4 v14;
layout(location = 15) flat in vec4 v15;
layout(location = 16) flat in vec4 v16;
layout(location = 17) flat in vec4 v17;
layout(location = 18) flat in vec4 v18;
layout(location = 19) flat in vec4 v19;
layout(location = 20) flat in vec4 v20;
layout(location = 21) flat in vec4 v21;
layout(location = 22) flat in vec4 v22;
layout(location = 23) flat in vec4 v23;
layout(location = 24) flat in vec4 v24;
layout(location = 25) flat in vec4 v25;
layout(location = 26) flat in vec4 v26;
layout(location = 27) flat in vec4 v27;
layout(location = 28) flat in vec4 v28;
layout(location = 29) flat in vec4 v29;
layout(location = 30) flat in vec3 v30;
layout(location = 0) out vec4 color;

void main()
{
    float sum = 0.0;
    sum += dot(v0, vec4(1.0));
    sum += dot(v1, vec4(1.0));
    sum += dot(v2, vec4(1.0));
    sum += dot(v3, vec4(1.0));
    sum += dot(v4, vec4(1.0));
    sum += dot(v5, vec4(1.0));
    sum += dot(v6, vec4(1.0));
    sum += dot(v7, vec4(1.0));
    sum += dot(v8, vec4(1.0));
    sum += dot(v9, vec4(1.0));
    sum += dot(v10, vec4(1.0));
    sum += dot(v11, vec4(1.0));
    sum += dot(v12, vec4(1.0));
    sum += dot(v13, vec4(1.0));
    sum += dot(v14, vec4(1.0));
    sum += dot(v15, vec4(1.0));
    sum += dot(v16, vec4(1.0));
    sum += dot(v17, vec4(1.0));
    sum += dot(v18, vec4(1.0));
    sum += dot(v19, vec4(1.0));
    sum += dot(v20, vec4(1.0));
    sum += dot(v21, vec4(1.0));
    sum += dot(v22, vec4(1.0));
    sum += dot(v23, vec4(1.0));
    sum += dot(v24, vec4(1.0));
    sum += dot(v25, vec4(1.0));
    sum += dot(v26, vec4(1.0));
    sum += dot(v27, vec4(1.0));
    sum += dot(v28, vec4(1.0));
    sum += dot(v29, vec4(1.0));
    sum += dot(v30, vec3(1.0));
#if VIEWPORT
    float builtin = float(gl_ViewportIndex) / 255.0;
#else
    float builtin = 1.0;
#endif
    color = vec4(fract(sum * 0.001), builtin, 0.0, 1.0);
}
