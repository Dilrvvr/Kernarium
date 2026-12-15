// SPDX-License-Identifier: GPL-2.0-or-later
#version 450
// One vertex shader for the fragment shaders of the inputs-at-the-limit row:
// 123 user components, one fewer than a fragment function can carry once the
// invocation counter takes the last.
layout(location = 0) flat out vec4 v0;
layout(location = 1) flat out vec4 v1;
layout(location = 2) flat out vec4 v2;
layout(location = 3) flat out vec4 v3;
layout(location = 4) flat out vec4 v4;
layout(location = 5) flat out vec4 v5;
layout(location = 6) flat out vec4 v6;
layout(location = 7) flat out vec4 v7;
layout(location = 8) flat out vec4 v8;
layout(location = 9) flat out vec4 v9;
layout(location = 10) flat out vec4 v10;
layout(location = 11) flat out vec4 v11;
layout(location = 12) flat out vec4 v12;
layout(location = 13) flat out vec4 v13;
layout(location = 14) flat out vec4 v14;
layout(location = 15) flat out vec4 v15;
layout(location = 16) flat out vec4 v16;
layout(location = 17) flat out vec4 v17;
layout(location = 18) flat out vec4 v18;
layout(location = 19) flat out vec4 v19;
layout(location = 20) flat out vec4 v20;
layout(location = 21) flat out vec4 v21;
layout(location = 22) flat out vec4 v22;
layout(location = 23) flat out vec4 v23;
layout(location = 24) flat out vec4 v24;
layout(location = 25) flat out vec4 v25;
layout(location = 26) flat out vec4 v26;
layout(location = 27) flat out vec4 v27;
layout(location = 28) flat out vec4 v28;
layout(location = 29) flat out vec4 v29;
layout(location = 30) flat out vec3 v30;

void main()
{
    const vec2 corners[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    gl_Position = vec4(corners[gl_VertexIndex], 0.5, 1.0);
    v0 = vec4(0.0, 0.0, 0.0, 0.0);
    v1 = vec4(1.0, 0.0, 0.0, 0.0);
    v2 = vec4(2.0, 0.0, 0.0, 0.0);
    v3 = vec4(3.0, 0.0, 0.0, 0.0);
    v4 = vec4(4.0, 0.0, 0.0, 0.0);
    v5 = vec4(5.0, 0.0, 0.0, 0.0);
    v6 = vec4(6.0, 0.0, 0.0, 0.0);
    v7 = vec4(7.0, 0.0, 0.0, 0.0);
    v8 = vec4(8.0, 0.0, 0.0, 0.0);
    v9 = vec4(9.0, 0.0, 0.0, 0.0);
    v10 = vec4(10.0, 0.0, 0.0, 0.0);
    v11 = vec4(11.0, 0.0, 0.0, 0.0);
    v12 = vec4(12.0, 0.0, 0.0, 0.0);
    v13 = vec4(13.0, 0.0, 0.0, 0.0);
    v14 = vec4(14.0, 0.0, 0.0, 0.0);
    v15 = vec4(15.0, 0.0, 0.0, 0.0);
    v16 = vec4(16.0, 0.0, 0.0, 0.0);
    v17 = vec4(17.0, 0.0, 0.0, 0.0);
    v18 = vec4(18.0, 0.0, 0.0, 0.0);
    v19 = vec4(19.0, 0.0, 0.0, 0.0);
    v20 = vec4(20.0, 0.0, 0.0, 0.0);
    v21 = vec4(21.0, 0.0, 0.0, 0.0);
    v22 = vec4(22.0, 0.0, 0.0, 0.0);
    v23 = vec4(23.0, 0.0, 0.0, 0.0);
    v24 = vec4(24.0, 0.0, 0.0, 0.0);
    v25 = vec4(25.0, 0.0, 0.0, 0.0);
    v26 = vec4(26.0, 0.0, 0.0, 0.0);
    v27 = vec4(27.0, 0.0, 0.0, 0.0);
    v28 = vec4(28.0, 0.0, 0.0, 0.0);
    v29 = vec4(29.0, 0.0, 0.0, 0.0);
    v30 = vec3(30.0, 0.0, 0.0);
}
