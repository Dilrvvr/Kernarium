// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* The YUV control read of kernarium_wide_render_targets. */

#include <stddef.h>
#include <string.h>
#include <unistd.h>

#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>

#include "kernarium_wide_render_targets_reader.h"
#include "kernarium_wide_render_targets_yuv.h"

namespace {

constexpr uint8_t kChromaU = 90;
constexpr uint8_t kChromaV = 200;
constexpr int kWaitMilliseconds = 5000;

uint8_t lumaAt(int x, int width) {
    return static_cast<uint8_t>(16 + 40 * (x * 6 / width));
}

/* One frame: the luma plane, then V, then U, each chroma stride half the luma one rounded up to 16. */
bool postFrame(ANativeWindow* window, int width, int height) {
    ANativeWindow_Buffer buffer = {};
    if (ANativeWindow_lock(window, &buffer, nullptr) != 0) {
        return false;
    }
    const bool fits = buffer.bits != nullptr && buffer.width == width && buffer.height == height &&
                      buffer.stride >= width && buffer.format == kYv12;
    if (fits) {
        uint8_t* luma = static_cast<uint8_t*>(buffer.bits);
        const size_t lumaStride = static_cast<size_t>(buffer.stride);
        const size_t chromaStride = (lumaStride / 2 + 15) & ~static_cast<size_t>(15);
        const size_t chromaSize = chromaStride * static_cast<size_t>(height / 2);
        for (int line = 0; line < height; ++line) {
            for (int x = 0; x < width; ++x) {
                luma[static_cast<size_t>(line) * lumaStride + static_cast<size_t>(x)] =
                        lumaAt(x, width);
            }
        }
        uint8_t* chromaV = luma + lumaStride * static_cast<size_t>(height);
        memset(chromaV, kChromaV, chromaSize);
        memset(chromaV + chromaSize, kChromaU, chromaSize);
    }
    return ANativeWindow_unlockAndPost(window) == 0 && fits;
}

void judgePlanes(AImage* image, YuvImage* seen) {
    uint8_t* data[3] = {};
    bool readable = true;
    for (int plane = 0; plane < 3; ++plane) {
        if (AImage_getPlaneData(image, plane, &data[plane], &seen->length[plane]) != AMEDIA_OK ||
            AImage_getPlanePixelStride(image, plane, &seen->pixelStride[plane]) != AMEDIA_OK ||
            AImage_getPlaneRowStride(image, plane, &seen->rowStride[plane]) != AMEDIA_OK) {
            return;
        }
        const long columns = plane == 0 ? seen->width : seen->width / 2;
        const long rows = plane == 0 ? seen->height : seen->height / 2;
        const long pixel = seen->pixelStride[plane];
        const long line = seen->rowStride[plane];
        const long last = (rows - 1) * line + (columns - 1) * pixel;
        readable = readable && data[plane] != nullptr && columns > 0 && rows > 0 && pixel > 0 &&
                   line > (columns - 1) * pixel && last < seen->length[plane];
    }
    if (!readable) {
        return;
    }
    seen->readable = true;
    for (int plane = 0; plane < 3; ++plane) {
        const int columns = plane == 0 ? seen->width : seen->width / 2;
        const int rows = plane == 0 ? seen->height : seen->height / 2;
        for (int line = 0; line < rows; ++line) {
            for (int x = 0; x < columns; ++x) {
                const uint8_t got =
                        data[plane][static_cast<long>(line) * seen->rowStride[plane] +
                                    static_cast<long>(x) * seen->pixelStride[plane]];
                const uint8_t wanted = plane == 0   ? lumaAt(x, seen->width)
                                       : plane == 1 ? kChromaU
                                                    : kChromaV;
                seen->wrong += got != wanted ? 1 : 0;
            }
        }
    }
}

}  // namespace

const char* readYuvImage(int width, int height, YuvImage* seen) {
    AImageReader* reader = nullptr;
    if (AImageReader_new(width, height, AIMAGE_FORMAT_YUV_420_888, 2, &reader) != AMEDIA_OK ||
        reader == nullptr) {
        return "AImageReader_new failed";
    }
    const char* problem = nullptr;
    AImage* image = nullptr;
    ANativeWindow* window = nullptr;
    if (AImageReader_getWindow(reader, &window) != AMEDIA_OK || window == nullptr) {
        problem = "AImageReader_getWindow failed";
    } else if (ANativeWindow_setBuffersGeometry(window, width, height, kYv12) != 0) {
        problem = "the window refused YV12 buffers";
    } else if (!postFrame(window, width, height)) {
        problem = "a YV12 frame could not be written into the window";
    } else {
        for (int waited = 0; waited <= kWaitMilliseconds; waited += 10) {
            if (AImageReader_acquireNextImage(reader, &image) == AMEDIA_OK && image != nullptr) {
                break;
            }
            image = nullptr;
            usleep(10 * 1000);
        }
        if (image == nullptr) {
            problem = "no image reached the reader";
        }
    }
    AHardwareBuffer* locked = nullptr;
    if (image != nullptr) {
        AImage_getFormat(image, &seen->format);
        AImage_getWidth(image, &seen->width);
        AImage_getHeight(image, &seen->height);
        AImage_getNumberOfPlanes(image, &seen->planes);
        if (seen->planes == 3) {
            judgePlanes(image, seen);
            AHardwareBuffer* buffer = nullptr;
            if (seen->readable && AImage_getHardwareBuffer(image, &buffer) == AMEDIA_OK &&
                buffer != nullptr) {
                AHardwareBuffer_acquire(buffer);
                locked = buffer;
            }
        }
        AImage_delete(image);
    }
    AImageReader_delete(reader);
    if (locked != nullptr) {
        probeUnlock(locked);
    }
    return problem;
}
