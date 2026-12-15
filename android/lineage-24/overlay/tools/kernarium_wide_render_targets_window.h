// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <android/native_window.h>

struct TestWindow {
    ANativeWindow* window = nullptr;
    int width = 0;
    int height = 0;
};

/*
 * Shows a full-screen SurfaceFlinger layer of the given pixel format above
 * every other layer. Returns nullptr, or why it could not.
 */
const char* showTestWindow(int format, TestWindow* shown);

/* Removes the layer that showTestWindow made. */
void closeTestWindow();
