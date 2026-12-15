// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

/* HAL_PIXEL_FORMAT_YV12, which the NDK has no name for: the format the frame is written in and the image reports. */
constexpr int32_t kYv12 = 0x32315659;

/*
 * A control for the read rows: a YUV 4:2:0 image read on the CPU through an
 * AImageReader. The tool writes one YV12 frame into the reader's window with
 * the CPU, reads it back through AImage's three planes at the strides they
 * report, and compares every sample.
 */
struct YuvImage {
    int format = 0;
    int width = 0;
    int height = 0;
    int planes = 0;
    int pixelStride[3] = {};
    int rowStride[3] = {};
    int length[3] = {};
    /* Whether each plane's samples fit its strides and length, and how many samples differ. */
    bool readable = false;
    long wrong = 0;
};

/* Returns nullptr, or why no image was read. */
const char* readYuvImage(int width, int height, YuvImage* image);
