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

/*
 * Checks which EGL configs the 10-bit and half-float formats get and renders
 * into targets of them through EGL and Vulkan.
 *
 * Thirty-seven rows, one line each, then a count line:
 *
 *   PASS egl-rgba1010102-clear: <the chosen config or format, and the codes read>
 *   FAIL vulkan-rgba16f-draw: <why>; <what was chosen and read>
 *   PASS: 37 rows, 0 failed
 *
 * Fourteen config rows come first: config-first-{rgb888,rgb565,hwui}, alone and
 * -recordable and -target, require that an eight-bit config is the first one an
 * ordinary request gets; config-wide-{rgba1010102,rgba16f} that an explicit
 * request finds its config; config-attributes-{eight-bit,rgba1010102,rgba16f}
 * which configs are recordable and framebuffer targets.
 *
 * Sixteen rows follow, {egl, vulkan} x {rgba1010102, rgba16f} x {clear, draw,
 * sample, compose}. clear and draw write known values and read them back, in a
 * pbuffer of the chosen EGL config and a hardware buffer, or in a Vulkan image
 * over a hardware buffer. sample reads such a buffer through a shader. compose
 * shows six patches on a full-screen layer of the format, each compose row
 * starting at the next of them, then prints
 * "SHOWING <row> <width>x<height> patches <top> <height>" and waits, for at most
 * --hold-seconds, for a line on standard input, so that a caller can read the
 * composed screen. The compose row itself reports that the frames were
 * presented; the caller judges the pixels.
 *
 * Seven read rows come last. {egl, vulkan} x {rgba1010102, rgba16f},
 * egl-rgba16f-padded and egl-rgba8888 put the same six patches in a window that
 * an AImageReader owns,
 * and read an image on the CPU through AImage_getPlaneData, which locks the
 * buffer with the fence its producer queued it with. The reader's listener
 * drains every queued frame and closes each fence once; the row reads an image
 * that carried an acquire fence (frames without one are skipped, and the row
 * fails if none had one), and, once the window is closed, requires that no sync
 * file of its frames is left open. yuv420-read writes a YV12 frame with the CPU
 * and compares every sample of the reader's three planes. Each read row prints
 * "READING <row>" first, because a lock that goes wrong can end the process, and
 * the row it names is then the one that failed.
 *
 * Once a read row's images are deleted it unlocks their buffer once more and
 * prints "UNLOCKPROBE <pid>": the reader must have released every lock it took,
 * so the mapper logs for each probe that the buffer was not locked, and the
 * caller counts those lines.
 *
 * rgba16f and rgba8888 require a plane of eight and four bytes a pixel, a row
 * stride that is the hardware buffer's stride in bytes and a length of all its
 * rows, and judge the six patches through those strides. egl-rgba16f-padded
 * does so in a window of an odd width, whose rows the allocator makes longer
 * than their pixels: it requires that, draws the patches down to the last line,
 * and judges that line and its last pixel too. The NDK has no plane
 * layout for rgba1010102: that row requires the refusal
 * AMEDIA_ERROR_INVALID_PARAMETER, which follows a lock that worked, and fails on
 * any other code or on a plane. Each fenced row also requires that the plane
 * call leaves the process's open descriptors as they were.
 *
 * --configs-only runs the config rows alone. --control runs the ten rows of
 * the render targets on RGBA_8888 (the eight of the others and the two read
 * rows), which proves the method.
 * Exit status 0 if every row passed.
 */

#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <media/NdkImage.h>
#include <media/NdkMediaError.h>
#include <vulkan/vulkan.h>

#include "kernarium_wide_render_targets_reader.h"
#include "kernarium_wide_render_targets_spirv.h"
#include "kernarium_wide_render_targets_window.h"
#include "kernarium_wide_render_targets_yuv.h"

namespace {

constexpr int kExtent = 8;
constexpr int kPixel = 3;
constexpr int kPatches = 6;
constexpr int kPatchTop = 200;
constexpr int kPatchHeight = 100;
constexpr int kFrames = 4;
/* A read row renders more, so that it can skip frames that carry no fence. */
constexpr int kReadFrames = 16;
/* The window of a read row, and how long it waits for the reader's first image. */
constexpr int kReadWidth = 720;
constexpr int kReadHeight = 400;
constexpr int kReadWaitMilliseconds = 5000;

/*
 * The window of a read row. A padded one has an odd width, so that the allocator makes its rows
 * longer than their pixels, and its patches reach the last line, which the row judges too. The
 * pixel in its bottom-right corner has a colour of its own, so that a neighbour does not pass for
 * it.
 */
struct ReadWindow {
    int width;
    int height;
    bool padded;
};
constexpr ReadWindow kReadWindow = {kReadWidth, kReadHeight, false};
constexpr ReadWindow kPaddedWindow = {721, 401, true};
constexpr float kCornerColour[3] = {0.0f, 1.0f, 0.0f};

struct Format {
    const char* name;
    /* The AHardwareBuffer format, which is also the window's pixel format. */
    uint32_t hal;
    EGLint bits[4];
    bool isFloat;
    VkFormat vk;
};

constexpr Format kWideFormats[] = {
        {"rgba1010102", AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM, {10, 10, 10, 2}, false,
         VK_FORMAT_A2B10G10R10_UNORM_PACK32},
        {"rgba16f", AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT, {16, 16, 16, 16}, true,
         VK_FORMAT_R16G16B16A16_SFLOAT},
};
constexpr Format kControlFormats[] = {
        {"rgba8888", AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, {8, 8, 8, 8}, false,
         VK_FORMAT_R8G8B8A8_UNORM},
};

/* The values written. A UNORM target clamps them; a float target keeps them. */
constexpr float kUnormCases[][4] = {
        {-0.5f, 0.5f, 1.0f, 0.0f},       {0.0f, 0.5f, 1.0f, 1.0f / 3.0f},
        {0.25f, 0.5f, 0.75f, 2.0f / 3.0f}, {0.5f, 0.5f, 0.5f, 1.0f},
        {1.0f, 0.5f, 0.0f, 1.0f},        {1.5f, 0.5f, 0.0f, 0.0f},
};
constexpr float kFloatCases[][4] = {
        {-0.5f, 0.125f, 0.0625f, 1.0f},
        {0.25f, 0.75f, -2.0f, 0.5f},
        {1.5f, 2.0f, 3.0f, 0.25f},
        {4.0f, -1.0f, 0.5f, 1.0f},
};

int casesOf(const Format& format) {
    return format.isFloat ? 4 : 6;
}

const float* caseOf(const Format& format, int index) {
    return format.isFloat ? kFloatCases[index] : kUnormCases[index];
}

float clamp01(float value) {
    return value < 0.0f ? 0.0f : value > 1.0f ? 1.0f : value;
}

float codeOf(float value, int bits) {
    return floorf(clamp01(value) * static_cast<float>((1 << bits) - 1) + 0.5f);
}

struct Text {
    char data[1024] = {};
    size_t length = 0;

    void add(const char* format, ...) __attribute__((format(printf, 2, 3))) {
        va_list arguments;
        va_start(arguments, format);
        const int written = vsnprintf(data + length, sizeof(data) - length, format, arguments);
        va_end(arguments);
        if (written > 0) {
            length += static_cast<size_t>(written);
            if (length >= sizeof(data)) {
                length = sizeof(data) - 1;
            }
        }
    }
};

/* One result line. Only the first failure is kept: the later ones follow from it. */
struct Row {
    bool failed = false;
    Text why;
    Text seen;

    void fail(const char* format, ...) __attribute__((format(printf, 2, 3))) {
        if (failed) {
            return;
        }
        failed = true;
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(why.data, sizeof(why.data), format, arguments);
        va_end(arguments);
    }
};

int gRows = 0;
int gFailedRows = 0;

void report(const char* name, const Row& row) {
    ++gRows;
    if (row.failed) {
        ++gFailedRows;
        printf("FAIL %s: %s%s%s\n", name, row.why.data, row.seen.length ? "; " : "", row.seen.data);
    } else {
        printf("PASS %s: %s\n", name, row.seen.data);
    }
    fflush(stdout);
}

/*
 * The pixels read for every case, in the format's own units: codes for a UNORM
 * target, values for a float target.
 */
struct Readings {
    float pixel[6][4] = {};

    /* Judges one case and keeps what was read. */
    void check(Row* row, const Format& format, const char* where, int index, const float got[4]) {
        const float* written = caseOf(format, index);
        float expected[4];
        bool matches = true;
        for (int channel = 0; channel < 4; ++channel) {
            expected[channel] = format.isFloat ? written[channel]
                                               : codeOf(written[channel], format.bits[channel]);
            /* A code may round either way, except in a two-bit alpha. */
            const float slack = format.isFloat || format.bits[channel] == 2 ? 0.0f : 1.0f;
            if (!(fabsf(got[channel] - expected[channel]) <= slack)) {
                matches = false;
            }
            pixel[index][channel] = got[channel];
        }
        if (!matches) {
            row->fail("%s case %d: read %g,%g,%g,%g, want %g,%g,%g,%g", where, index, got[0], got[1],
                      got[2], got[3], expected[0], expected[1], expected[2], expected[3]);
        }
    }

    void describe(Row* row, const Format& format, const char* where) const {
        row->seen.add(", %s R", where);
        for (int index = 0; index < casesOf(format); ++index) {
            row->seen.add("%c%g", index ? ',' : ' ', pixel[index][0]);
        }
        row->seen.add(" A");
        for (int index = 0; index < casesOf(format); ++index) {
            row->seen.add("%c%g", index ? ',' : ' ', pixel[index][3]);
        }
    }
};

void unpack1010102(uint32_t word, float out[4]) {
    out[0] = static_cast<float>(word & 1023u);
    out[1] = static_cast<float>((word >> 10) & 1023u);
    out[2] = static_cast<float>((word >> 20) & 1023u);
    out[3] = static_cast<float>(word >> 30);
}

float halfToFloat(uint16_t half) {
    const int exponent = (half >> 10) & 31;
    const int mantissa = half & 1023;
    const float value = exponent == 0 ? static_cast<float>(mantissa) / 16777216.0f
                                      : ldexpf(1.0f + static_cast<float>(mantissa) / 1024.0f,
                                               exponent - 15);
    return (half & 0x8000) != 0 ? -value : value;
}

/* The 8-bit colour of the pixel, and the one it was drawn with. */
struct PatchColour {
    int got[3];
    int wanted[3];
    bool matches;
};

PatchColour readColour(bool half, const uint8_t* pixel, const float* drawn) {
    PatchColour colour = {{0, 0, 0}, {0, 0, 0}, true};
    for (int channel = 0; channel < 3; ++channel) {
        float value;
        if (half) {
            uint16_t bits;
            memcpy(&bits, pixel + channel * 2, sizeof(bits));
            value = halfToFloat(bits);
        } else {
            value = static_cast<float>(pixel[channel]) / 255.0f;
        }
        colour.got[channel] = static_cast<int>(clamp01(value) * 255.0f + 0.5f);
        colour.wanted[channel] = static_cast<int>(clamp01(drawn[channel]) * 255.0f + 0.5f);
        colour.matches = colour.matches && abs(colour.got[channel] - colour.wanted[channel]) <= 1;
    }
    return colour;
}

/*
 * Judges the image the reader window gave. The half-float values and the 8-bit control's bytes
 * are compared at each patch's centre with what the compose rows draw, clamped to 0..1, within one
 * code. RGBA_1010102 has no plane layout in the NDK: its row asserts the refusal.
 *
 * Both are judged on the NDK's own report: its pixel stride must be the format's pixel size, its
 * row stride the hardware buffer's stride in bytes and its length all of the image's rows, and
 * the patches are read through these strides.
 */
void judgeReadBack(const Format& format, const ReaderPixels& pixels, const ReadWindow& asked,
                   Row* row) {
    row->seen.add(", %d frames drained in %d listener calls (at most %d queued at once), %d with an "
                  "acquire fence, the one read %s, image format %d %dx%d, %d descriptors open "
                  "before the plane call and %d after",
                  pixels.images, pixels.drainCalls, pixels.largestDrain, pixels.fencedImages,
                  pixels.fenceSignalled ? "already signalled" : "still pending", pixels.format,
                  pixels.width, pixels.height, pixels.descriptorsBefore, pixels.descriptorsAfter);
    if (!pixels.roomBefore || !pixels.roomAfter) {
        row->fail("the descriptor table was full %s the plane call: a lock that cannot duplicate the "
                  "fence goes on without one, so this row proves nothing (descriptor exhaustion)",
                  pixels.roomBefore ? "after" : "before");
    }
    if (pixels.deadFences != 0) {
        row->fail("the reader handed back %d fence descriptors that were not open",
                  pixels.deadFences);
    }
    if (pixels.format != static_cast<int>(format.hal) || pixels.width != asked.width ||
        pixels.height != asked.height) {
        row->fail("the image is format %d %dx%d, not format %u %dx%d", pixels.format, pixels.width,
                  pixels.height, format.hal, asked.width, asked.height);
    }
    if (!pixels.described) {
        row->fail("the image has no hardware buffer to describe");
        return;
    }
    row->seen.add(", hardware buffer format %u %ux%u stride %u pixels", pixels.bufferFormat,
                  pixels.bufferWidth, pixels.bufferHeight, pixels.bufferStride);
    if (pixels.bufferFormat != format.hal ||
        pixels.bufferWidth != static_cast<uint32_t>(asked.width) ||
        pixels.bufferHeight != static_cast<uint32_t>(asked.height) ||
        pixels.bufferStride < pixels.bufferWidth) {
        row->fail("the hardware buffer is format %u %ux%u stride %u, not format %u %dx%d with a "
                  "stride of at least its width",
                  pixels.bufferFormat, pixels.bufferWidth, pixels.bufferHeight,
                  pixels.bufferStride, format.hal, asked.width, asked.height);
        return;
    }
    if (asked.padded && pixels.bufferStride == pixels.bufferWidth) {
        row->fail("the allocator did not pad the rows of a buffer %u pixels wide, so this row "
                  "proves nothing",
                  pixels.bufferWidth);
        return;
    }
    if (pixels.descriptorsAfter != pixels.descriptorsBefore) {
        row->fail("AImage_getPlaneData changed the open descriptors from %d to %d",
                  pixels.descriptorsBefore, pixels.descriptorsAfter);
    }
    if (format.hal == AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM) {
        /* The refusal of a plane that does not exist, which comes after a lock that worked. */
        if (pixels.planeStatus == AMEDIA_OK) {
            row->fail("AImage_getPlaneData gave a plane of %d bytes for RGBA_1010102, which the "
                      "NDK has no layout for: judge its layout and pixels here",
                      pixels.length);
        } else if (pixels.planeStatus != AMEDIA_ERROR_INVALID_PARAMETER) {
            row->fail("AImage_getPlaneData returned %d for RGBA_1010102, not %d, the refusal of a "
                      "plane that does not exist (%d is a lock that failed)",
                      pixels.planeStatus, AMEDIA_ERROR_INVALID_PARAMETER,
                      AMEDIA_IMGREADER_CANNOT_LOCK_IMAGE);
        } else {
            row->seen.add(", AImage_getPlaneData refused the plane (%d) after the lock, no pixels "
                          "read",
                          pixels.planeStatus);
        }
        return;
    }
    if (pixels.planeStatus != AMEDIA_OK) {
        row->fail("AImage_getPlaneData returned %d", pixels.planeStatus);
        return;
    }
    if (pixels.data == nullptr) {
        row->fail("AImage_getPlaneData returned no pointer");
        return;
    }
    row->seen.add(", NDK plane row stride %d, pixel stride %d, length %d", pixels.rowStride,
                  pixels.pixelStride, pixels.length);
    if (pixels.rowStrideStatus != AMEDIA_OK || pixels.pixelStrideStatus != AMEDIA_OK) {
        row->fail("the stride queries returned %d and %d", pixels.rowStrideStatus,
                  pixels.pixelStrideStatus);
        return;
    }
    const bool half = format.hal == AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT;
    const long bytesPerPixel = half ? 8 : 4;
    const int width = static_cast<int>(pixels.bufferWidth);
    const int height = static_cast<int>(pixels.bufferHeight);
    const int sampleRow = kPatchTop + kPatchHeight / 2;
    if (width <= 0 || height <= 0 || sampleRow >= height) {
        row->fail("the image is %dx%d: the patches are not in it", width, height);
        return;
    }
    /* The plane is the buffer's: its pixels, the buffer's stride in bytes, and every row of it. */
    const long rowBytes = static_cast<long>(pixels.bufferStride) * bytesPerPixel;
    if (pixels.pixelStride != bytesPerPixel || pixels.rowStride != rowBytes ||
        pixels.length != rowBytes * height) {
        row->fail("the plane has pixel stride %d, row stride %d and length %d, not %ld, %ld and %ld",
                  pixels.pixelStride, pixels.rowStride, pixels.length, bytesPerPixel, rowBytes,
                  rowBytes * height);
        return;
    }
    row->seen.add(", patches");
    const uint8_t* line = pixels.data + static_cast<long>(sampleRow) * pixels.rowStride;
    for (int i = 0; i < kPatches; ++i) {
        const int x = i * width / kPatches + width / (2 * kPatches);
        const PatchColour colour = readColour(
                half, line + static_cast<long>(x) * pixels.pixelStride, kUnormCases[i]);
        row->seen.add(" (%d,%d,%d)", colour.got[0], colour.got[1], colour.got[2]);
        if (!colour.matches) {
            row->fail("patch %d is (%d,%d,%d), not (%d,%d,%d)", i, colour.got[0], colour.got[1],
                      colour.got[2], colour.wanted[0], colour.wanted[1], colour.wanted[2]);
        }
    }
    if (!asked.padded) {
        return;
    }
    /* A padded window's patches reach its last line, whose last pixel is the corner's. */
    const uint8_t* last = pixels.data + static_cast<long>(height - 1) * pixels.rowStride;
    for (int i = 0; i < kPatches; ++i) {
        const int x = i * width / kPatches + width / (2 * kPatches);
        const PatchColour colour = readColour(
                half, last + static_cast<long>(x) * pixels.pixelStride, kUnormCases[i]);
        if (!colour.matches) {
            row->fail("patch %d of the last line is (%d,%d,%d), not (%d,%d,%d)", i, colour.got[0],
                      colour.got[1], colour.got[2], colour.wanted[0], colour.wanted[1],
                      colour.wanted[2]);
        }
    }
    const PatchColour corner = readColour(
            half, last + static_cast<long>(width - 1) * pixels.pixelStride, kCornerColour);
    row->seen.add(", last pixel (%d,%d,%d)", corner.got[0], corner.got[1], corner.got[2]);
    if (!corner.matches) {
        row->fail("the last pixel is (%d,%d,%d), not (%d,%d,%d)", corner.got[0], corner.got[1],
                  corner.got[2], corner.wanted[0], corner.wanted[1], corner.wanted[2]);
    }
}

/* The marker comes first: the lock can end the process, and the runner names the row it was in. */
void readBackRow(const Format& format, const char* name, const ReadWindow& asked, Row* row) {
    printf("READING %s\n", name);
    fflush(stdout);
    ReaderPixels pixels;
    const char* problem = readReaderWindow(kReadWaitMilliseconds, &pixels);
    if (problem != nullptr) {
        row->fail("%s", problem);
        return;
    }
    judgeReadBack(format, pixels, asked, row);
}

/* The YUV control: three planes whose samples are the ones written, at the strides they report. */
void yuvReadRow(const char* name, Row* row) {
    printf("READING %s\n", name);
    fflush(stdout);
    YuvImage image;
    const char* problem = readYuvImage(kReadWidth, kReadHeight, &image);
    if (problem != nullptr) {
        row->fail("%s", problem);
        return;
    }
    row->seen.add("image format %d %dx%d, planes %d", image.format, image.width, image.height,
                  image.planes);
    for (int plane = 0; plane < 3 && plane < image.planes; ++plane) {
        row->seen.add(", plane %d pixel stride %d row stride %d length %d", plane,
                      image.pixelStride[plane], image.rowStride[plane], image.length[plane]);
    }
    if (image.format != kYv12 || image.width != kReadWidth || image.height != kReadHeight ||
        image.planes != 3) {
        row->fail("the image is not a %dx%d YV12 one with three planes", kReadWidth, kReadHeight);
    } else if (!image.readable) {
        row->fail("a plane gave no samples that fit its strides and length");
    } else if (image.wrong != 0) {
        row->fail("%ld samples differ from what was written", image.wrong);
    } else {
        row->seen.add(", every sample as written");
    }
}

void announceWindow(const char* name, const TestWindow& window, int holdSeconds) {
    printf("SHOWING %s %dx%d patches %d %d\n", name, window.width, window.height, kPatchTop,
           kPatchHeight);
    fflush(stdout);
    if (holdSeconds <= 0) {
        return;
    }
    struct pollfd input = {STDIN_FILENO, POLLIN, 0};
    if (poll(&input, 1, holdSeconds * 1000) > 0) {
        char line[64];
        const ssize_t length = read(STDIN_FILENO, line, sizeof(line));
        static_cast<void>(length);
    }
}

/* ------------------------------------------------------------------ EGL */

struct Egl {
    EGLDisplay display = EGL_NO_DISPLAY;
    bool floatExtension = false;
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC clientBuffer = nullptr;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTarget = nullptr;
};

bool hasWord(const char* list, const char* word) {
    const size_t length = strlen(word);
    for (const char* at = list; at != nullptr && (at = strstr(at, word)) != nullptr; at += length) {
        if ((at == list || at[-1] == ' ') && (at[length] == ' ' || at[length] == '\0')) {
            return true;
        }
    }
    return false;
}

bool initEgl(Egl* egl) {
    egl->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (egl->display == EGL_NO_DISPLAY || !eglInitialize(egl->display, nullptr, nullptr)) {
        return false;
    }
    egl->floatExtension =
            hasWord(eglQueryString(egl->display, EGL_EXTENSIONS), "EGL_EXT_pixel_format_float");
    egl->clientBuffer = reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(
            eglGetProcAddress("eglGetNativeClientBufferANDROID"));
    egl->createImage =
            reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    egl->destroyImage =
            reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    egl->imageTarget = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    return eglBindAPI(EGL_OPENGL_ES_API) && egl->clientBuffer != nullptr &&
           egl->createImage != nullptr && egl->destroyImage != nullptr &&
           egl->imageTarget != nullptr;
}

/*
 * The first config of exactly the format's sizes that serves the surface type. A
 * float format asks for the float component type; the others leave it at its
 * default, fixed point.
 */
bool chooseConfig(const Egl& egl, const Format& format, EGLint surfaceType, EGLConfig* chosen,
                  Row* row) {
    const EGLint attributes[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_SURFACE_TYPE, surfaceType,
            EGL_RED_SIZE, format.bits[0], EGL_GREEN_SIZE, format.bits[1],
            EGL_BLUE_SIZE, format.bits[2], EGL_ALPHA_SIZE, format.bits[3],
            format.isFloat ? EGL_COLOR_COMPONENT_TYPE_EXT : EGL_NONE,
            EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT, EGL_NONE};
    EGLConfig configs[256];
    EGLint count = 0;
    if (!eglChooseConfig(egl.display, attributes, configs, 256, &count)) {
        row->fail("eglChooseConfig error 0x%x (EGL_EXT_pixel_format_float %s)", eglGetError(),
                  egl.floatExtension ? "advertised" : "not advertised");
        return false;
    }
    for (EGLint i = 0; i < count; ++i) {
        EGLint bits[4] = {};
        const EGLint sizes[4] = {EGL_RED_SIZE, EGL_GREEN_SIZE, EGL_BLUE_SIZE, EGL_ALPHA_SIZE};
        bool exact = true;
        for (int channel = 0; channel < 4; ++channel) {
            eglGetConfigAttrib(egl.display, configs[i], sizes[channel], &bits[channel]);
            exact = exact && bits[channel] == format.bits[channel];
        }
        if (!exact) {
            continue;
        }
        EGLint id = 0;
        EGLint type = EGL_COLOR_COMPONENT_TYPE_FIXED_EXT;
        eglGetConfigAttrib(egl.display, configs[i], EGL_CONFIG_ID, &id);
        if (egl.floatExtension &&
            !eglGetConfigAttrib(egl.display, configs[i], EGL_COLOR_COMPONENT_TYPE_EXT, &type)) {
            row->fail("config %d has no component type: EGL error 0x%x", id, eglGetError());
            return false;
        }
        const bool isFloat = type == EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT;
        row->seen.add("config %d (%d/%d/%d/%d %s)", id, bits[0], bits[1], bits[2], bits[3],
                      isFloat ? "float" : "fixed");
        if (format.isFloat && (!egl.floatExtension || !isFloat)) {
            row->fail("not a float config, EGL_EXT_pixel_format_float %s",
                      egl.floatExtension ? "advertised" : "not advertised");
            return false;
        }
        *chosen = configs[i];
        return true;
    }
    row->fail("no config of %d/%d/%d/%d among %d (EGL_EXT_pixel_format_float %s)", format.bits[0],
              format.bits[1], format.bits[2], format.bits[3], count,
              egl.floatExtension ? "advertised" : "not advertised");
    return false;
}

/* A request an ordinary app makes; a size of 0 is not asked for. */
struct Request {
    const char* name;
    EGLint bits[4];
    /* The framework's own renderer also asks for a stencil and no caveat. */
    bool hwui;
    /* The native visual of the config that has to come first. */
    EGLint visual;
};

constexpr Request kRequests[] = {
        {"rgb888", {8, 8, 8, 0}, false, AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM},
        {"rgb565", {5, 6, 5, 0}, false, AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM},
        {"hwui", {8, 8, 8, 8}, true, AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM},
};

/* The first config of a request, with attribute (unless EGL_NONE) asked to be true. */
void firstConfigRow(const Egl& egl, const Request& request, EGLint attribute, Row* row) {
    EGLint attributes[24];
    int length = 0;
    const auto ask = [&](EGLint name, EGLint value) {
        attributes[length++] = name;
        attributes[length++] = value;
    };
    ask(EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT);
    ask(EGL_SURFACE_TYPE, EGL_WINDOW_BIT);
    ask(EGL_RED_SIZE, request.bits[0]);
    ask(EGL_GREEN_SIZE, request.bits[1]);
    ask(EGL_BLUE_SIZE, request.bits[2]);
    if (request.bits[3] != 0) {
        ask(EGL_ALPHA_SIZE, request.bits[3]);
    }
    if (request.hwui) {
        ask(EGL_DEPTH_SIZE, 0);
        ask(EGL_STENCIL_SIZE, 8);
        ask(EGL_CONFIG_CAVEAT, EGL_NONE);
    }
    if (attribute != EGL_NONE) {
        ask(attribute, EGL_TRUE);
    }
    attributes[length] = EGL_NONE;
    EGLConfig config = nullptr;
    EGLint count = 0;
    if (!eglChooseConfig(egl.display, attributes, &config, 1, &count) || count != 1) {
        row->fail("no config: EGL error 0x%x", eglGetError());
        return;
    }
    EGLint id = 0;
    EGLint visual = 0;
    EGLint bits[4] = {};
    eglGetConfigAttrib(egl.display, config, EGL_CONFIG_ID, &id);
    eglGetConfigAttrib(egl.display, config, EGL_NATIVE_VISUAL_ID, &visual);
    eglGetConfigAttrib(egl.display, config, EGL_RED_SIZE, &bits[0]);
    eglGetConfigAttrib(egl.display, config, EGL_GREEN_SIZE, &bits[1]);
    eglGetConfigAttrib(egl.display, config, EGL_BLUE_SIZE, &bits[2]);
    eglGetConfigAttrib(egl.display, config, EGL_ALPHA_SIZE, &bits[3]);
    row->seen.add("config %d (%d/%d/%d/%d), visual %d", id, bits[0], bits[1], bits[2], bits[3],
                  visual);
    if (visual != request.visual) {
        row->fail("the first config's native visual is not %d", request.visual);
    }
}

/* An explicit request for a wide format has to find a config of its visual. */
void wideConfigRow(const Egl& egl, const Format& format, Row* row) {
    EGLConfig config = nullptr;
    if (!chooseConfig(egl, format, EGL_WINDOW_BIT, &config, row)) {
        return;
    }
    EGLint visual = 0;
    eglGetConfigAttrib(egl.display, config, EGL_NATIVE_VISUAL_ID, &visual);
    row->seen.add(", visual %d", visual);
    if (visual != static_cast<EGLint>(format.hal)) {
        row->fail("the config's native visual is not %u", format.hal);
    }
}

/*
 * How many configs an explicit window request for the format returns, with
 * attribute (unless EGL_NONE) asked to be true. The renderable type is asked
 * for: its default, ES1, is one no config deeper than eight bits has.
 */
EGLint countWide(const Egl& egl, const Format& format, EGLint attribute) {
    const EGLint attributes[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, format.bits[0],
            EGL_GREEN_SIZE, format.bits[1], EGL_BLUE_SIZE, format.bits[2],
            EGL_ALPHA_SIZE, format.bits[3], EGL_COLOR_COMPONENT_TYPE_EXT,
            format.isFloat ? EGL_COLOR_COMPONENT_TYPE_FLOAT_EXT
                           : EGL_COLOR_COMPONENT_TYPE_FIXED_EXT,
            attribute, EGL_TRUE, EGL_NONE};
    EGLint count = -1;
    if (!eglChooseConfig(egl.display, attributes, nullptr, 0, &count)) {
        return -1;
    }
    return count;
}

/*
 * Every config of the visuals is recordable and a framebuffer target, or none
 * is, as wanted. The visuals end at a 0.
 */
void attributesRow(const Egl& egl, const EGLint* visuals, EGLint wanted, Row* row) {
    EGLConfig configs[512];
    EGLint total = 0;
    if (!eglGetConfigs(egl.display, configs, 512, &total) || total == 512) {
        row->fail("eglGetConfigs: %d configs, EGL error 0x%x", total, eglGetError());
        return;
    }
    int found = 0;
    for (EGLint i = 0; i < total; ++i) {
        EGLint visual = 0;
        eglGetConfigAttrib(egl.display, configs[i], EGL_NATIVE_VISUAL_ID, &visual);
        bool listed = false;
        for (const EGLint* at = visuals; *at != 0; ++at) {
            listed = listed || visual == *at;
        }
        if (!listed) {
            continue;
        }
        EGLint id = 0;
        EGLint recordable = -1;
        EGLint target = -1;
        eglGetConfigAttrib(egl.display, configs[i], EGL_CONFIG_ID, &id);
        eglGetConfigAttrib(egl.display, configs[i], EGL_RECORDABLE_ANDROID, &recordable);
        eglGetConfigAttrib(egl.display, configs[i], EGL_FRAMEBUFFER_TARGET_ANDROID, &target);
        if (recordable != wanted || target != wanted) {
            row->fail("config %d (visual %d): recordable %d, framebuffer target %d, not %d", id,
                      visual, recordable, target, wanted);
        }
        ++found;
    }
    if (found == 0) {
        row->fail("no config of visual %d", visuals[0]);
        return;
    }
    row->seen.add("%d configs of visual %d", found, visuals[0]);
    for (const EGLint* at = visuals + 1; *at != 0; ++at) {
        row->seen.add(" or %d", *at);
    }
    if (!row->failed) {
        row->seen.add(", recordable and framebuffer target %d", wanted);
    }
}

void configRows(const Egl& egl, bool eglReady) {
    const struct {
        const char* suffix;
        EGLint attribute;
    } variants[] = {{"", EGL_NONE},
                    {"-recordable", EGL_RECORDABLE_ANDROID},
                    {"-target", EGL_FRAMEBUFFER_TARGET_ANDROID}};
    const auto emit = [&](const char* kind, const char* name, const char* suffix, Row* row) {
        char full[64];
        snprintf(full, sizeof(full), "config-%s-%s%s", kind, name, suffix);
        report(full, *row);
    };
    const auto start = [&](Row* row) {
        if (!eglReady) {
            row->fail("EGL does not start: error 0x%x", eglGetError());
        }
        return eglReady;
    };
    for (const Request& request : kRequests) {
        for (const auto& variant : variants) {
            Row row;
            if (start(&row)) {
                firstConfigRow(egl, request, variant.attribute, &row);
            }
            emit("first", request.name, variant.suffix, &row);
        }
    }
    for (const Format& format : kWideFormats) {
        Row row;
        if (start(&row)) {
            wideConfigRow(egl, format, &row);
        }
        emit("wide", format.name, "", &row);
    }
    {
        const EGLint visuals[] = {AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
                                  AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM,
                                  AHARDWAREBUFFER_FORMAT_R5G6B5_UNORM, 0};
        Row row;
        if (start(&row)) {
            attributesRow(egl, visuals, EGL_TRUE, &row);
        }
        emit("attributes", "eight-bit", "", &row);
    }
    for (const Format& format : kWideFormats) {
        const EGLint visuals[] = {static_cast<EGLint>(format.hal), 0};
        Row row;
        if (start(&row)) {
            attributesRow(egl, visuals, EGL_FALSE, &row);
            if (!row.failed && countWide(egl, format, EGL_NONE) <= 0) {
                row.fail("the plain request returns no config");
            }
            for (int i = 1; !row.failed && i < 3; ++i) {
                const EGLint count = countWide(egl, format, variants[i].attribute);
                if (count != 0) {
                    row.fail("the %s request returns %d configs", variants[i].suffix + 1, count);
                }
            }
        }
        emit("attributes", format.name, "", &row);
    }
}

const char* const kVertexSource =
        "#version 300 es\n"
        "void main() {\n"
        "    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
        "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
        "}\n";
const char* const kColourSource =
        "#version 300 es\n"
        "precision highp float;\n"
        "uniform vec4 colour;\n"
        "out vec4 result;\n"
        "void main() { result = colour; }\n";
const char* const kSampleSource =
        "#version 300 es\n"
        "precision highp float;\n"
        "uniform highp sampler2D source;\n"
        "out vec4 result;\n"
        "void main() { result = texture(source, vec2(0.5, 0.5)); }\n";

GLuint buildProgram(const char* fragment) {
    const GLuint program = glCreateProgram();
    const char* const sources[2] = {kVertexSource, fragment};
    const GLenum stages[2] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
    for (int i = 0; i < 2; ++i) {
        const GLuint shader = glCreateShader(stages[i]);
        glShaderSource(shader, 1, &sources[i], nullptr);
        glCompileShader(shader);
        glAttachShader(program, shader);
        glDeleteShader(shader);
    }
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    return linked == GL_TRUE ? program : 0;
}

/* The centre pixel of the bound framebuffer, in the format's own units. */
bool readGl(const Format& format, float out[4]) {
    if (format.isFloat) {
        glReadPixels(kPixel, kPixel, 1, 1, GL_RGBA, GL_FLOAT, out);
    } else if (format.bits[0] == 10) {
        uint32_t word = 0;
        glReadPixels(kPixel, kPixel, 1, 1, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, &word);
        unpack1010102(word, out);
    } else {
        uint8_t bytes[4] = {};
        glReadPixels(kPixel, kPixel, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bytes);
        for (int channel = 0; channel < 4; ++channel) {
            out[channel] = bytes[channel];
        }
    }
    return glGetError() == GL_NO_ERROR;
}

/* Writes one case into the framebuffer by a clear or by a draw. */
void writeGl(const Format& format, GLuint framebuffer, GLuint colourProgram, bool draw,
             int index) {
    const float* value = caseOf(format, index);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glViewport(0, 0, kExtent, kExtent);
    if (draw) {
        glUseProgram(colourProgram);
        glUniform4fv(glGetUniformLocation(colourProgram, "colour"), 1, value);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    } else {
        glClearColor(value[0], value[1], value[2], value[3]);
        glClear(GL_COLOR_BUFFER_BIT);
    }
}

/* The clear and draw rows over one target. */
void writeAndRead(const Format& format, GLuint framebuffer, GLuint colourProgram, bool draw,
                  const char* where, Row* row) {
    Readings readings;
    for (int index = 0; index < casesOf(format); ++index) {
        writeGl(format, framebuffer, colourProgram, draw, index);
        float got[4] = {};
        if (!readGl(format, got)) {
            row->fail("%s case %d: GL error", where, index);
            return;
        }
        readings.check(row, format, where, index, got);
    }
    readings.describe(row, format, where);
}

/* Draws each case into the hardware buffer and reads it back through a sampler. */
void sampleGl(const Format& format, GLuint framebuffer, GLuint texture, GLuint colourProgram,
              Row* row) {
    const GLuint program = buildProgram(kSampleSource);
    GLuint target = 0;
    GLuint targetFramebuffer = 0;
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32F, 1, 1);
    glGenFramebuffers(1, &targetFramebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, targetFramebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    if (program == 0 || glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        row->fail("cannot build the sampling program or its float target");
        return;
    }
    Readings readings;
    for (int index = 0; index < casesOf(format); ++index) {
        writeGl(format, framebuffer, colourProgram, true, index);
        glBindFramebuffer(GL_FRAMEBUFFER, targetFramebuffer);
        glViewport(0, 0, 1, 1);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        glUseProgram(program);
        glUniform1i(glGetUniformLocation(program, "source"), 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        float sampled[4] = {};
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, sampled);
        if (glGetError() != GL_NO_ERROR) {
            row->fail("sample case %d: GL error", index);
            break;
        }
        if (!format.isFloat) {
            for (int channel = 0; channel < 4; ++channel) {
                sampled[channel] = codeOf(sampled[channel], format.bits[channel]);
            }
        }
        readings.check(row, format, "sampled", index, sampled);
    }
    readings.describe(row, format, "sampled");
    glDeleteFramebuffers(1, &targetFramebuffer);
    glDeleteTextures(1, &target);
    glDeleteProgram(program);
}

AHardwareBuffer* allocateBuffer(const Format& format, Row* row) {
    AHardwareBuffer_Desc description = {};
    description.width = kExtent;
    description.height = kExtent;
    description.layers = 1;
    description.format = format.hal;
    /* What the Vulkan loader asks for its swapchain images. */
    description.usage = AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY |
                        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                        AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER;
    AHardwareBuffer* buffer = nullptr;
    const int status = AHardwareBuffer_allocate(&description, &buffer);
    if (status != 0 || buffer == nullptr) {
        /* Whether the allocator cannot make such a buffer, where it can make an ordinary one. */
        const int supported = AHardwareBuffer_isSupported(&description);
        description.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        row->fail("AHardwareBuffer_allocate returned %d (isSupported %d, RGBA_8888 %d)", status,
                  supported, AHardwareBuffer_isSupported(&description));
        return nullptr;
    }
    return buffer;
}

void eglBufferRows(const Egl& egl, const Format& format, Row* clear, Row* draw, Row* sample) {
    Row* const rows[3] = {clear, draw, sample};
    EGLConfig config = nullptr;
    bool chosen = true;
    for (Row* row : rows) {
        chosen = chooseConfig(egl, format, EGL_PBUFFER_BIT, &config, row) && chosen;
    }
    if (!chosen) {
        return;
    }
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    const EGLint size[] = {EGL_WIDTH, kExtent, EGL_HEIGHT, kExtent, EGL_NONE};
    const EGLContext context = eglCreateContext(egl.display, config, EGL_NO_CONTEXT, version);
    const EGLSurface pbuffer = eglCreatePbufferSurface(egl.display, config, size);
    if (context == EGL_NO_CONTEXT || pbuffer == EGL_NO_SURFACE ||
        !eglMakeCurrent(egl.display, pbuffer, pbuffer, context)) {
        const EGLint error = eglGetError();
        for (Row* row : rows) {
            row->fail("no current pbuffer context: EGL error 0x%x", error);
        }
        return;
    }
    const GLuint colourProgram = buildProgram(kColourSource);

    Row import;
    AHardwareBuffer* const buffer = allocateBuffer(format, &import);
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0;
    GLuint framebuffer = 0;
    if (buffer != nullptr) {
        const EGLint preserved[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
        image = egl.createImage(egl.display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                                egl.clientBuffer(buffer), preserved);
        if (image == EGL_NO_IMAGE_KHR) {
            import.fail("eglCreateImageKHR error 0x%x", eglGetError());
        }
    }
    if (image != EGL_NO_IMAGE_KHR) {
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        egl.imageTarget(GL_TEXTURE_2D, image);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE || glGetError() != GL_NO_ERROR) {
            import.fail("hardware buffer framebuffer status 0x%x", status);
        }
    }

    if (colourProgram == 0) {
        for (Row* row : rows) {
            row->fail("cannot build the colour program");
        }
    } else {
        writeAndRead(format, 0, colourProgram, false, "pbuffer", clear);
        writeAndRead(format, 0, colourProgram, true, "pbuffer", draw);
        if (import.failed) {
            for (Row* row : rows) {
                row->fail("%s", import.why.data);
            }
        } else {
            writeAndRead(format, framebuffer, colourProgram, false, "hardware buffer", clear);
            writeAndRead(format, framebuffer, colourProgram, true, "hardware buffer", draw);
            sampleGl(format, framebuffer, texture, colourProgram, sample);
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &texture);
    glDeleteProgram(colourProgram);
    if (image != EGL_NO_IMAGE_KHR) {
        egl.destroyImage(egl.display, image);
    }
    if (buffer != nullptr) {
        AHardwareBuffer_release(buffer);
    }
    eglMakeCurrent(egl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(egl.display, pbuffer);
    eglDestroyContext(egl.display, context);
}

/*
 * The window and its producer are gone: none of the fence descriptors of its frames may be left open.
 * A frame's fence that nobody closed stays a sync file of the process.
 */
void checkNoFenceLeft(Row* row) {
    if (readerStalled()) {
        return;
    }
    const int before = readerSyncFilesAtOpen();
    const int after = countSyncFiles();
    row->seen.add(", %d sync files open before the window and %d after it closed", before, after);
    if (after > before) {
        row->fail("%d fence descriptors of the window's frames were left open", after - before);
    }
}

/*
 * Renders the six patches into a window of the format: a layer of the screen that the caller
 * reads (readBack false), or a window that an AImageReader owns, which this row reads.
 */
void eglWindowRow(const Egl& egl, const Format& format, const char* name, int shift,
                  int holdSeconds, bool readBack, Row* row,
                  const ReadWindow& asked = kReadWindow) {
    EGLConfig config = nullptr;
    if (!chooseConfig(egl, format, EGL_WINDOW_BIT, &config, row)) {
        return;
    }
    TestWindow window;
    const char* problem =
            readBack ? openReaderWindow(static_cast<int>(format.hal), asked.width, asked.height,
                                        &window)
                     : showTestWindow(static_cast<int>(format.hal), &window);
    if (problem != nullptr) {
        row->fail("%s", problem);
        return;
    }
    EGLint visual = 0;
    eglGetConfigAttrib(egl.display, config, EGL_NATIVE_VISUAL_ID, &visual);
    row->seen.add(", window format %d", visual);
    ANativeWindow_setBuffersGeometry(window.window, 0, 0, visual);
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    const EGLContext context = eglCreateContext(egl.display, config, EGL_NO_CONTEXT, version);
    const EGLSurface surface = eglCreateWindowSurface(egl.display, config, window.window, nullptr);
    if (context == EGL_NO_CONTEXT || surface == EGL_NO_SURFACE ||
        !eglMakeCurrent(egl.display, surface, surface, context)) {
        row->fail("no current window context: EGL error 0x%x", eglGetError());
    } else if (visual != static_cast<EGLint>(format.hal)) {
        row->fail("the config's native visual is %d, not %u", visual, format.hal);
    } else {
        EGLint width = 0;
        EGLint height = 0;
        eglQuerySurface(egl.display, surface, EGL_WIDTH, &width);
        eglQuerySurface(egl.display, surface, EGL_HEIGHT, &height);
        window.width = width;
        window.height = height;
        glViewport(0, 0, width, height);
        int presented = 0;
        const int frames = readBack ? kReadFrames : kFrames;
        for (; presented < frames; ++presented) {
            glDisable(GL_SCISSOR_TEST);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            glEnable(GL_SCISSOR_TEST);
            /* The patches are a band of the window; those of a padded one fill it. */
            const int top = asked.padded ? 0 : kPatchTop;
            const int tall = asked.padded ? height : kPatchHeight;
            for (int i = 0; i < kPatches; ++i) {
                const float* value = kUnormCases[(i + shift) % kPatches];
                const int left = i * width / kPatches;
                glScissor(left, height - top - tall, (i + 1) * width / kPatches - left, tall);
                glClearColor(value[0], value[1], value[2], 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            if (asked.padded) {
                /* GL counts lines from the bottom: this is the last pixel of the image. */
                glScissor(width - 1, 0, 1, 1);
                glClearColor(kCornerColour[0], kCornerColour[1], kCornerColour[2], 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            if (!eglSwapBuffers(egl.display, surface)) {
                row->fail("eglSwapBuffers error 0x%x at frame %d", eglGetError(), presented);
                break;
            }
        }
        row->seen.add(", %d frames of %dx%d presented", presented, width, height);
        if (!row->failed) {
            glFinish();
            if (readBack) {
                readBackRow(format, name, asked, row);
            } else {
                announceWindow(name, window, holdSeconds);
            }
        }
    }
    eglMakeCurrent(egl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(egl.display, surface);
    eglDestroyContext(egl.display, context);
    if (readBack) {
        closeReaderWindow();
        checkNoFenceLeft(row);
    } else {
        closeTestWindow();
    }
}

/* ---------------------------------------------------------------- Vulkan */

struct Vulkan {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID bufferProperties = nullptr;
};

bool vkOk(VkResult result, const char* call, Row* row) {
    if (result == VK_SUCCESS) {
        return true;
    }
    row->fail("%s returned %d", call, static_cast<int>(result));
    return false;
}

bool initVulkan(Vulkan* vk, Row* why) {
    const char* const instanceExtensions[] = {VK_KHR_SURFACE_EXTENSION_NAME,
                                              VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    VkApplicationInfo application = {};
    application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    application.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo instance = {};
    instance.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instance.pApplicationInfo = &application;
    instance.enabledExtensionCount = 2;
    instance.ppEnabledExtensionNames = instanceExtensions;
    if (!vkOk(vkCreateInstance(&instance, nullptr, &vk->instance), "vkCreateInstance", why)) {
        return false;
    }
    uint32_t count = 1;
    const VkResult found = vkEnumeratePhysicalDevices(vk->instance, &count, &vk->physicalDevice);
    if ((found != VK_SUCCESS && found != VK_INCOMPLETE) || count == 0) {
        why->fail("no Vulkan device");
        return false;
    }
    VkQueueFamilyProperties families[8];
    uint32_t familyCount = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(vk->physicalDevice, &familyCount, families);
    while (vk->family < familyCount &&
           (families[vk->family].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) {
        ++vk->family;
    }
    if (vk->family == familyCount) {
        why->fail("no graphics queue");
        return false;
    }
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue = {};
    queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue.queueFamilyIndex = vk->family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    const char* const deviceExtensions[] = {
            VK_KHR_SWAPCHAIN_EXTENSION_NAME,
            VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
            VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
    VkDeviceCreateInfo device = {};
    device.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    device.queueCreateInfoCount = 1;
    device.pQueueCreateInfos = &queue;
    device.enabledExtensionCount = 3;
    device.ppEnabledExtensionNames = deviceExtensions;
    if (!vkOk(vkCreateDevice(vk->physicalDevice, &device, nullptr, &vk->device), "vkCreateDevice",
              why)) {
        return false;
    }
    vkGetDeviceQueue(vk->device, vk->family, 0, &vk->queue);
    VkCommandPoolCreateInfo pool = {};
    pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = vk->family;
    if (!vkOk(vkCreateCommandPool(vk->device, &pool, nullptr, &vk->pool), "vkCreateCommandPool",
              why)) {
        return false;
    }
    VkCommandBufferAllocateInfo allocate = {};
    allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocate.commandPool = vk->pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    vk->bufferProperties = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
            vkGetDeviceProcAddr(vk->device, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    if (vk->bufferProperties == nullptr) {
        why->fail("no vkGetAndroidHardwareBufferPropertiesANDROID");
        return false;
    }
    return vkOk(vkAllocateCommandBuffers(vk->device, &allocate, &vk->commands),
                "vkAllocateCommandBuffers", why);
}

uint32_t memoryType(const Vulkan& vk, uint32_t allowed, VkMemoryPropertyFlags wanted) {
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(vk.physicalDevice, &memory);
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        if ((allowed & (1u << i)) != 0 && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
            return i;
        }
    }
    return 0;
}

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

constexpr VkImageSubresourceRange kColourRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

bool createView(const Vulkan& vk, VkImage image, VkFormat format, VkImageView* view, Row* row) {
    VkImageViewCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    info.image = image;
    info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    info.format = format;
    info.subresourceRange = kColourRange;
    return vkOk(vkCreateImageView(vk.device, &info, nullptr, view), "vkCreateImageView", row);
}

/* An image of the format, over the hardware buffer when there is one. */
bool createImage(const Vulkan& vk, const Format& format, AHardwareBuffer* buffer, Image* out,
                 Row* row) {
    VkExternalMemoryImageCreateInfo external = {};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkImageCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.pNext = buffer != nullptr ? &external : nullptr;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format.vk;
    info.extent = {kExtent, kExtent, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkAndroidHardwareBufferFormatPropertiesANDROID formatProperties = {};
    formatProperties.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
    VkAndroidHardwareBufferPropertiesANDROID properties = {};
    properties.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    properties.pNext = &formatProperties;
    if (buffer != nullptr) {
        if (!vkOk(vk.bufferProperties(vk.device, buffer, &properties),
                  "vkGetAndroidHardwareBufferPropertiesANDROID", row)) {
            return false;
        }
        if (formatProperties.format != format.vk) {
            row->fail("the hardware buffer's VkFormat is %d, not %d",
                      static_cast<int>(formatProperties.format), static_cast<int>(format.vk));
            return false;
        }
    }
    if (!vkOk(vkCreateImage(vk.device, &info, nullptr, &out->image), "vkCreateImage", row)) {
        return false;
    }

    VkImportAndroidHardwareBufferInfoANDROID import = {};
    import.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
    import.buffer = buffer;
    VkMemoryDedicatedAllocateInfo dedicated = {};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.pNext = &import;
    dedicated.image = out->image;
    VkMemoryAllocateInfo allocate = {};
    allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    if (buffer != nullptr) {
        allocate.pNext = &dedicated;
        allocate.allocationSize = properties.allocationSize;
        allocate.memoryTypeIndex = memoryType(vk, properties.memoryTypeBits, 0);
    } else {
        VkMemoryRequirements requirements;
        vkGetImageMemoryRequirements(vk.device, out->image, &requirements);
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = memoryType(vk, requirements.memoryTypeBits, 0);
    }
    return vkOk(vkAllocateMemory(vk.device, &allocate, nullptr, &out->memory), "vkAllocateMemory",
                row) &&
           vkOk(vkBindImageMemory(vk.device, out->image, out->memory, 0), "vkBindImageMemory", row) &&
           createView(vk, out->image, format.vk, &out->view, row);
}

void destroyImage(const Vulkan& vk, const Image& image) {
    vkDestroyImageView(vk.device, image.view, nullptr);
    vkDestroyImage(vk.device, image.image, nullptr);
    vkFreeMemory(vk.device, image.memory, nullptr);
}

/* One fullscreen-triangle pipeline: it writes a constant colour or samples set 0. */
struct Pipeline {
    VkRenderPass pass = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
};

bool createShader(const Vulkan& vk, const uint32_t* words, size_t bytes, VkShaderModule* module,
                  Row* row) {
    VkShaderModuleCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    info.codeSize = bytes;
    info.pCode = words;
    return vkOk(vkCreateShaderModule(vk.device, &info, nullptr, module), "vkCreateShaderModule", row);
}

bool createPipeline(const Vulkan& vk, VkFormat format, bool sample, VkImageLayout finalLayout,
                    Pipeline* out, Row* row) {
    VkAttachmentDescription attachment = {};
    attachment.format = format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = finalLayout;
    const VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &reference;
    VkSubpassDependency dependency = {};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo pass = {};
    pass.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    pass.attachmentCount = 1;
    pass.pAttachments = &attachment;
    pass.subpassCount = 1;
    pass.pSubpasses = &subpass;
    pass.dependencyCount = 1;
    pass.pDependencies = &dependency;
    if (!vkOk(vkCreateRenderPass(vk.device, &pass, nullptr, &out->pass), "vkCreateRenderPass", row)) {
        return false;
    }

    VkDescriptorSetLayoutBinding binding = {};
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    const VkPushConstantRange constants = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 * sizeof(float)};
    VkPipelineLayoutCreateInfo layout = {};
    layout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    if (sample) {
        VkDescriptorSetLayoutCreateInfo set = {};
        set.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        set.bindingCount = 1;
        set.pBindings = &binding;
        if (!vkOk(vkCreateDescriptorSetLayout(vk.device, &set, nullptr, &out->setLayout),
                  "vkCreateDescriptorSetLayout", row)) {
            return false;
        }
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &out->setLayout;
    } else {
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &constants;
    }
    if (!vkOk(vkCreatePipelineLayout(vk.device, &layout, nullptr, &out->layout),
              "vkCreatePipelineLayout", row)) {
        return false;
    }

    VkShaderModule vertex = VK_NULL_HANDLE;
    VkShaderModule fragment = VK_NULL_HANDLE;
    if (!createShader(vk, kVertexSpirv, sizeof(kVertexSpirv), &vertex, row) ||
        !createShader(vk, sample ? kSampleSpirv : kColourSpirv,
                      sample ? sizeof(kSampleSpirv) : sizeof(kColourSpirv), &fragment, row)) {
        return false;
    }
    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex;
    stages[0].pName = "main";
    stages[1] = stages[0];
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment;
    VkPipelineVertexInputStateCreateInfo input = {};
    input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo assembly = {};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport = {};
    viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster = {};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample = {};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blendAttachment = {};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend = {};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &blendAttachment;
    const VkDynamicState dynamicStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic = {};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamicStates;
    VkGraphicsPipelineCreateInfo pipeline = {};
    pipeline.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipeline.stageCount = 2;
    pipeline.pStages = stages;
    pipeline.pVertexInputState = &input;
    pipeline.pInputAssemblyState = &assembly;
    pipeline.pViewportState = &viewport;
    pipeline.pRasterizationState = &raster;
    pipeline.pMultisampleState = &multisample;
    pipeline.pColorBlendState = &blend;
    pipeline.pDynamicState = &dynamic;
    pipeline.layout = out->layout;
    pipeline.renderPass = out->pass;
    const bool built = vkOk(vkCreateGraphicsPipelines(vk.device, VK_NULL_HANDLE, 1, &pipeline,
                                                      nullptr, &out->pipeline),
                            "vkCreateGraphicsPipelines", row);
    vkDestroyShaderModule(vk.device, vertex, nullptr);
    vkDestroyShaderModule(vk.device, fragment, nullptr);
    return built;
}

void destroyPipeline(const Vulkan& vk, const Pipeline& pipeline) {
    vkDestroyPipeline(vk.device, pipeline.pipeline, nullptr);
    vkDestroyPipelineLayout(vk.device, pipeline.layout, nullptr);
    vkDestroyDescriptorSetLayout(vk.device, pipeline.setLayout, nullptr);
    vkDestroyRenderPass(vk.device, pipeline.pass, nullptr);
}

bool createFramebuffer(const Vulkan& vk, const Pipeline& pipeline, VkImageView view,
                       VkExtent2D extent, VkFramebuffer* framebuffer, Row* row) {
    VkFramebufferCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    info.renderPass = pipeline.pass;
    info.attachmentCount = 1;
    info.pAttachments = &view;
    info.width = extent.width;
    info.height = extent.height;
    info.layers = 1;
    return vkOk(vkCreateFramebuffer(vk.device, &info, nullptr, framebuffer), "vkCreateFramebuffer",
                row);
}

bool beginCommands(const Vulkan& vk, Row* row) {
    VkCommandBufferBeginInfo begin = {};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    return vkOk(vkResetCommandBuffer(vk.commands, 0), "vkResetCommandBuffer", row) &&
           vkOk(vkBeginCommandBuffer(vk.commands, &begin), "vkBeginCommandBuffer", row);
}

bool finishCommands(const Vulkan& vk, Row* row) {
    if (!vkOk(vkEndCommandBuffer(vk.commands), "vkEndCommandBuffer", row)) {
        return false;
    }
    VkSubmitInfo submit = {};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &vk.commands;
    return vkOk(vkQueueSubmit(vk.queue, 1, &submit, VK_NULL_HANDLE), "vkQueueSubmit", row) &&
           vkOk(vkQueueWaitIdle(vk.queue), "vkQueueWaitIdle", row);
}

/* Orders everything before against everything after. */
void fullBarrier(const Vulkan& vk) {
    VkMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(vk.commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

void bindDraw(const Vulkan& vk, const Pipeline& pipeline, VkFramebuffer framebuffer,
              VkExtent2D extent) {
    VkRenderPassBeginInfo begin = {};
    begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin.renderPass = pipeline.pass;
    begin.framebuffer = framebuffer;
    begin.renderArea.extent = extent;
    vkCmdBeginRenderPass(vk.commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(vk.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.pipeline);
    const VkViewport viewport = {0.0f, 0.0f, static_cast<float>(extent.width),
                                 static_cast<float>(extent.height), 0.0f, 1.0f};
    const VkRect2D scissor = {{0, 0}, extent};
    vkCmdSetViewport(vk.commands, 0, 1, &viewport);
    vkCmdSetScissor(vk.commands, 0, 1, &scissor);
}

void drawColour(const Vulkan& vk, const Pipeline& pipeline, const float colour[4]) {
    vkCmdPushConstants(vk.commands, pipeline.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       4 * sizeof(float), colour);
    vkCmdDraw(vk.commands, 3, 1, 0, 0);
}

struct HostBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* data = nullptr;
};

bool createHostBuffer(const Vulkan& vk, HostBuffer* out, Row* row) {
    VkBufferCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = kExtent * kExtent * 8;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (!vkOk(vkCreateBuffer(vk.device, &info, nullptr, &out->buffer), "vkCreateBuffer", row)) {
        return false;
    }
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(vk.device, out->buffer, &requirements);
    VkMemoryAllocateInfo allocate = {};
    allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex =
            memoryType(vk, requirements.memoryTypeBits,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    return vkOk(vkAllocateMemory(vk.device, &allocate, nullptr, &out->memory), "vkAllocateMemory",
                row) &&
           vkOk(vkBindBufferMemory(vk.device, out->buffer, out->memory, 0), "vkBindBufferMemory",
                row) &&
           vkOk(vkMapMemory(vk.device, out->memory, 0, VK_WHOLE_SIZE, 0, &out->data), "vkMapMemory",
                row);
}

/* Records the copy of an image in the GENERAL layout into the host buffer. */
void copyOut(const Vulkan& vk, VkImage image, const HostBuffer& host) {
    VkBufferImageCopy region = {};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kExtent, kExtent, 1};
    vkCmdCopyImageToBuffer(vk.commands, image, VK_IMAGE_LAYOUT_GENERAL, host.buffer, 1, &region);
    VkBufferMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = host.buffer;
    barrier.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(vk.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         0, nullptr, 1, &barrier, 0, nullptr);
}

/* The centre pixel of the copied image, in the format's own units. */
void readVk(const Format& format, const HostBuffer& host, float out[4]) {
    constexpr int kOffset = kPixel * kExtent + kPixel;
    if (format.isFloat) {
        const uint16_t* halves = static_cast<const uint16_t*>(host.data) + kOffset * 4;
        for (int channel = 0; channel < 4; ++channel) {
            out[channel] = halfToFloat(halves[channel]);
        }
    } else if (format.bits[0] == 10) {
        unpack1010102(static_cast<const uint32_t*>(host.data)[kOffset], out);
    } else {
        const uint8_t* bytes = static_cast<const uint8_t*>(host.data) + kOffset * 4;
        for (int channel = 0; channel < 4; ++channel) {
            out[channel] = bytes[channel];
        }
    }
}

/* The clear row: transfer clears of the image over the hardware buffer. */
void vkClearRow(const Vulkan& vk, const Format& format, const Image& image, const HostBuffer& host,
                Row* row) {
    Readings readings;
    for (int index = 0; index < casesOf(format); ++index) {
        if (!beginCommands(vk, row)) {
            return;
        }
        VkImageMemoryBarrier barrier = {};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = index == 0 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image.image;
        barrier.subresourceRange = kColourRange;
        vkCmdPipelineBarrier(vk.commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        VkClearColorValue value = {};
        memcpy(value.float32, caseOf(format, index), sizeof(value.float32));
        vkCmdClearColorImage(vk.commands, image.image, VK_IMAGE_LAYOUT_GENERAL, &value, 1,
                             &kColourRange);
        fullBarrier(vk);
        copyOut(vk, image.image, host);
        if (!finishCommands(vk, row)) {
            return;
        }
        float got[4];
        readVk(format, host, got);
        readings.check(row, format, "image", index, got);
    }
    readings.describe(row, format, "image");
}

/* The draw and sample rows over the image on the hardware buffer. */
void vkDrawRows(const Vulkan& vk, const Format& format, const Image& image, const HostBuffer& host,
                Row* draw, Row* sample) {
    const VkExtent2D extent = {kExtent, kExtent};
    Pipeline colour;
    Pipeline sampling;
    Image target;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkFramebuffer targetFramebuffer = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorPool descriptors = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;

    if (!createPipeline(vk, format.vk, false, VK_IMAGE_LAYOUT_GENERAL, &colour, draw) ||
        !createFramebuffer(vk, colour, image.view, extent, &framebuffer, draw)) {
        sample->fail("%s", draw->why.data);
        return;
    }
    Readings drawn;
    for (int index = 0; index < casesOf(format); ++index) {
        if (!beginCommands(vk, draw)) {
            break;
        }
        fullBarrier(vk);
        bindDraw(vk, colour, framebuffer, extent);
        drawColour(vk, colour, caseOf(format, index));
        vkCmdEndRenderPass(vk.commands);
        fullBarrier(vk);
        copyOut(vk, image.image, host);
        if (!finishCommands(vk, draw)) {
            break;
        }
        float got[4];
        readVk(format, host, got);
        drawn.check(draw, format, "image", index, got);
    }
    drawn.describe(draw, format, "image");

    VkSamplerCreateInfo samplerInfo = {};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    const VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo pool = {};
    pool.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool.maxSets = 1;
    pool.poolSizeCount = 1;
    pool.pPoolSizes = &size;
    bool ready = createImage(vk, format, nullptr, &target, sample) &&
                 createPipeline(vk, format.vk, true, VK_IMAGE_LAYOUT_GENERAL, &sampling, sample) &&
                 createFramebuffer(vk, sampling, target.view, extent, &targetFramebuffer, sample) &&
                 vkOk(vkCreateSampler(vk.device, &samplerInfo, nullptr, &sampler),
                      "vkCreateSampler", sample) &&
                 vkOk(vkCreateDescriptorPool(vk.device, &pool, nullptr, &descriptors),
                      "vkCreateDescriptorPool", sample);
    if (ready) {
        VkDescriptorSetAllocateInfo allocate = {};
        allocate.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocate.descriptorPool = descriptors;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &sampling.setLayout;
        ready = vkOk(vkAllocateDescriptorSets(vk.device, &allocate, &set),
                     "vkAllocateDescriptorSets", sample);
    }
    if (ready) {
        const VkDescriptorImageInfo info = {sampler, image.view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet write = {};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = set;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &info;
        vkUpdateDescriptorSets(vk.device, 1, &write, 0, nullptr);
        Readings sampled;
        for (int index = 0; index < casesOf(format); ++index) {
            if (!beginCommands(vk, sample)) {
                break;
            }
            fullBarrier(vk);
            bindDraw(vk, colour, framebuffer, extent);
            drawColour(vk, colour, caseOf(format, index));
            vkCmdEndRenderPass(vk.commands);
            fullBarrier(vk);
            bindDraw(vk, sampling, targetFramebuffer, extent);
            vkCmdBindDescriptorSets(vk.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, sampling.layout, 0,
                                    1, &set, 0, nullptr);
            vkCmdDraw(vk.commands, 3, 1, 0, 0);
            vkCmdEndRenderPass(vk.commands);
            fullBarrier(vk);
            copyOut(vk, target.image, host);
            if (!finishCommands(vk, sample)) {
                break;
            }
            float got[4];
            readVk(format, host, got);
            sampled.check(sample, format, "sampled", index, got);
        }
        sampled.describe(sample, format, "sampled");
    }

    vkDestroyDescriptorPool(vk.device, descriptors, nullptr);
    vkDestroySampler(vk.device, sampler, nullptr);
    vkDestroyFramebuffer(vk.device, targetFramebuffer, nullptr);
    vkDestroyFramebuffer(vk.device, framebuffer, nullptr);
    destroyPipeline(vk, sampling);
    destroyPipeline(vk, colour);
    destroyImage(vk, target);
}

void vkBufferRows(const Vulkan& vk, const Format& format, Row* clear, Row* draw, Row* sample) {
    Row* const rows[3] = {clear, draw, sample};
    for (Row* row : rows) {
        row->seen.add("format %d", static_cast<int>(format.vk));
    }
    Row setup;
    AHardwareBuffer* const buffer = allocateBuffer(format, &setup);
    Image image;
    HostBuffer host;
    if (buffer != nullptr && createImage(vk, format, buffer, &image, &setup) &&
        createHostBuffer(vk, &host, &setup)) {
        vkClearRow(vk, format, image, host, clear);
        vkDrawRows(vk, format, image, host, draw, sample);
    } else {
        for (Row* row : rows) {
            row->fail("%s", setup.why.data);
        }
    }
    vkDestroyBuffer(vk.device, host.buffer, nullptr);
    vkFreeMemory(vk.device, host.memory, nullptr);
    destroyImage(vk, image);
    if (buffer != nullptr) {
        AHardwareBuffer_release(buffer);
    }
}

void vkPresentPatches(const Vulkan& vk, const Format& format, const char* name, TestWindow window,
                      VkSurfaceKHR surface, int shift, int holdSeconds, bool readBack, Row* row) {
    VkBool32 supported = VK_FALSE;
    VkSurfaceCapabilitiesKHR capabilities = {};
    VkSurfaceFormatKHR formats[64];
    uint32_t formatCount = 64;
    if (!vkOk(vkGetPhysicalDeviceSurfaceSupportKHR(vk.physicalDevice, vk.family, surface,
                                                   &supported),
              "vkGetPhysicalDeviceSurfaceSupportKHR", row) ||
        !vkOk(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.physicalDevice, surface, &capabilities),
              "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", row)) {
        return;
    }
    if (supported != VK_TRUE) {
        row->fail("queue family %u does not present to the surface", vk.family);
        return;
    }
    const VkResult listed = vkGetPhysicalDeviceSurfaceFormatsKHR(vk.physicalDevice, surface,
                                                                 &formatCount, formats);
    if (listed != VK_SUCCESS) {
        row->fail("vkGetPhysicalDeviceSurfaceFormatsKHR returned %d after %u formats",
                  static_cast<int>(listed), formatCount);
        return;
    }
    bool offered = false;
    bool ordinary = false;
    for (uint32_t i = 0; i < formatCount; ++i) {
        if (formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            offered = offered || formats[i].format == format.vk;
            ordinary = ordinary || formats[i].format == VK_FORMAT_R8G8B8A8_UNORM;
        }
    }
    if (!ordinary) {
        row->fail("the surface does not offer RGBA_8888 for sRGB among %u formats", formatCount);
        return;
    }
    if (!offered) {
        row->fail("the surface does not offer format %d for sRGB among %u formats",
                  static_cast<int>(format.vk), formatCount);
        return;
    }
    VkExtent2D extent = capabilities.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent = {static_cast<uint32_t>(window.width), static_cast<uint32_t>(window.height)};
    }
    window.width = static_cast<int>(extent.width);
    window.height = static_cast<int>(extent.height);

    VkSwapchainCreateInfoKHR info = {};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = surface;
    info.minImageCount = capabilities.minImageCount < 3 ? 3 : capabilities.minImageCount;
    if (capabilities.maxImageCount != 0 && info.minImageCount > capabilities.maxImageCount) {
        info.minImageCount = capabilities.maxImageCount;
    }
    info.imageFormat = format.vk;
    info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform =
            (capabilities.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0
                    ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                    : capabilities.currentTransform;
    info.compositeAlpha =
            (capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) != 0
                    ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                    : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    if (!vkOk(vkCreateSwapchainKHR(vk.device, &info, nullptr, &swapchain), "vkCreateSwapchainKHR",
              row)) {
        return;
    }

    VkImage images[8];
    uint32_t imageCount = 8;
    VkImageView views[8] = {};
    VkFramebuffer framebuffers[8] = {};
    Pipeline colour;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkSemaphore rendered = VK_NULL_HANDLE;
    VkSemaphoreCreateInfo semaphore = {};
    semaphore.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    bool ready =
            vkOk(vkGetSwapchainImagesKHR(vk.device, swapchain, &imageCount, images),
                 "vkGetSwapchainImagesKHR", row) &&
            createPipeline(vk, format.vk, false, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, &colour, row) &&
            vkOk(vkCreateSemaphore(vk.device, &semaphore, nullptr, &acquired), "vkCreateSemaphore",
                 row) &&
            vkOk(vkCreateSemaphore(vk.device, &semaphore, nullptr, &rendered), "vkCreateSemaphore",
                 row);
    for (uint32_t i = 0; ready && i < imageCount; ++i) {
        ready = createView(vk, images[i], format.vk, &views[i], row) &&
                createFramebuffer(vk, colour, views[i], extent, &framebuffers[i], row);
    }

    int presented = 0;
    const int frames = readBack ? kReadFrames : kFrames;
    for (; ready && presented < frames; ++presented) {
        uint32_t index = 0;
        const VkResult got = vkAcquireNextImageKHR(vk.device, swapchain, 5000000000ull, acquired,
                                                   VK_NULL_HANDLE, &index);
        if (got != VK_SUCCESS && got != VK_SUBOPTIMAL_KHR) {
            row->fail("vkAcquireNextImageKHR returned %d at frame %d", static_cast<int>(got),
                      presented);
            break;
        }
        if (!beginCommands(vk, row)) {
            break;
        }
        bindDraw(vk, colour, framebuffers[index], extent);
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        drawColour(vk, colour, black);
        for (int i = 0; i < kPatches; ++i) {
            const uint32_t left = static_cast<uint32_t>(i) * extent.width / kPatches;
            const uint32_t right = static_cast<uint32_t>(i + 1) * extent.width / kPatches;
            const VkRect2D patch = {{static_cast<int32_t>(left), kPatchTop},
                                    {right - left, kPatchHeight}};
            const float* written = kUnormCases[(i + shift) % kPatches];
            const float value[4] = {written[0], written[1], written[2], 1.0f};
            vkCmdSetScissor(vk.commands, 0, 1, &patch);
            drawColour(vk, colour, value);
        }
        vkCmdEndRenderPass(vk.commands);
        if (!vkOk(vkEndCommandBuffer(vk.commands), "vkEndCommandBuffer", row)) {
            break;
        }
        const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo submit = {};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &acquired;
        submit.pWaitDstStageMask = &waitStage;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &vk.commands;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &rendered;
        VkPresentInfoKHR present = {};
        present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &rendered;
        present.swapchainCount = 1;
        present.pSwapchains = &swapchain;
        present.pImageIndices = &index;
        if (!vkOk(vkQueueSubmit(vk.queue, 1, &submit, VK_NULL_HANDLE), "vkQueueSubmit", row)) {
            break;
        }
        const VkResult shown = vkQueuePresentKHR(vk.queue, &present);
        if (shown != VK_SUCCESS && shown != VK_SUBOPTIMAL_KHR) {
            row->fail("vkQueuePresentKHR returned %d at frame %d", static_cast<int>(shown),
                      presented);
            break;
        }
        if (!vkOk(vkQueueWaitIdle(vk.queue), "vkQueueWaitIdle", row)) {
            break;
        }
    }
    row->seen.add(", %d frames of %dx%d presented", presented, window.width, window.height);
    if (!row->failed) {
        if (readBack) {
            readBackRow(format, name, kReadWindow, row);
        } else {
            announceWindow(name, window, holdSeconds);
        }
    }

    vkDeviceWaitIdle(vk.device);
    vkDestroySemaphore(vk.device, acquired, nullptr);
    vkDestroySemaphore(vk.device, rendered, nullptr);
    for (uint32_t i = 0; i < 8; ++i) {
        vkDestroyFramebuffer(vk.device, framebuffers[i], nullptr);
        vkDestroyImageView(vk.device, views[i], nullptr);
    }
    destroyPipeline(vk, colour);
    vkDestroySwapchainKHR(vk.device, swapchain, nullptr);
}

void vkWindowRow(const Vulkan& vk, const Format& format, const char* name, int shift,
                 int holdSeconds, bool readBack, Row* row) {
    row->seen.add("format %d", static_cast<int>(format.vk));
    TestWindow window;
    const char* problem =
            readBack ? openReaderWindow(static_cast<int>(format.hal), kReadWidth, kReadHeight,
                                        &window)
                     : showTestWindow(static_cast<int>(format.hal), &window);
    if (problem != nullptr) {
        row->fail("%s", problem);
        return;
    }
    VkAndroidSurfaceCreateInfoKHR info = {};
    info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    info.window = window.window;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    if (vkOk(vkCreateAndroidSurfaceKHR(vk.instance, &info, nullptr, &surface),
             "vkCreateAndroidSurfaceKHR", row)) {
        vkPresentPatches(vk, format, name, window, surface, shift, holdSeconds, readBack, row);
        vkDestroySurfaceKHR(vk.instance, surface, nullptr);
    }
    if (readBack) {
        closeReaderWindow();
        checkNoFenceLeft(row);
    } else {
        closeTestWindow();
    }
}

/* ------------------------------------------------------------- the rows */

const char* const kSteps[4] = {"clear", "draw", "sample", "compose"};

void reportRows(const char* api, const Format& format, const Row rows[4]) {
    for (int step = 0; step < 4; ++step) {
        char name[64];
        snprintf(name, sizeof(name), "%s-%s-%s", api, format.name, kSteps[step]);
        report(name, rows[step]);
    }
}

int finish() {
    printf("%s: %d rows, %d failed\n", gFailedRows == 0 ? "PASS" : "FAIL", gRows, gFailedRows);
    return gFailedRows == 0 ? 0 : 1;
}

/*
 * A listener that is still inside its callback cannot be torn down under: the row fails, and the tool
 * leaves at once, without the teardown of the rest.
 */
void leaveIfStalled(const char* name, Row* row) {
    if (!readerStalled()) {
        return;
    }
    row->fail("the reader's listener was still inside a callback after the quiet wait of 3 s");
    report(name, *row);
    finish();
    fflush(nullptr);
    _exit(1);
}

/* The config rows (configs) and the rows of each of the formats. */
int run(bool configs, const Format* formats, int formatCount, int holdSeconds) {
    Egl egl;
    const bool eglReady = initEgl(&egl);
    if (configs) {
        configRows(egl, eglReady);
    }
    for (int i = 0; i < formatCount; ++i) {
        const Format& format = formats[i];
        Row rows[4];
        if (eglReady) {
            char name[64];
            snprintf(name, sizeof(name), "egl-%s-compose", format.name);
            eglBufferRows(egl, format, &rows[0], &rows[1], &rows[2]);
            eglWindowRow(egl, format, name, i, holdSeconds, false, &rows[3]);
        } else {
            for (Row& row : rows) {
                row.fail("EGL does not start: error 0x%x", eglGetError());
            }
        }
        reportRows("egl", format, rows);
    }
    if (formatCount == 0) {
        return finish();
    }
    Vulkan vk;
    Row startup;
    const bool vulkanReady = initVulkan(&vk, &startup);
    for (int i = 0; i < formatCount; ++i) {
        const Format& format = formats[i];
        Row rows[4];
        if (vulkanReady) {
            char name[64];
            snprintf(name, sizeof(name), "vulkan-%s-compose", format.name);
            vkBufferRows(vk, format, &rows[0], &rows[1], &rows[2]);
            vkWindowRow(vk, format, name, formatCount + i, holdSeconds, false, &rows[3]);
        } else {
            for (Row& row : rows) {
                row.fail("Vulkan does not start: %s", startup.why.data);
            }
        }
        reportRows("vulkan", format, rows);
    }

    /* Last, because a lock that goes wrong can end the process and every row before it is printed. */
    for (int i = 0; i < formatCount; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "egl-%s-read", formats[i].name);
        Row row;
        if (eglReady) {
            eglWindowRow(egl, formats[i], name, 0, 0, true, &row);
            leaveIfStalled(name, &row);
        } else {
            row.fail("EGL does not start: error 0x%x", eglGetError());
        }
        report(name, row);
    }
    for (int i = 0; i < formatCount; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "vulkan-%s-read", formats[i].name);
        Row row;
        if (vulkanReady) {
            vkWindowRow(vk, formats[i], name, 0, 0, true, &row);
            leaveIfStalled(name, &row);
        } else {
            row.fail("Vulkan does not start: %s", startup.why.data);
        }
        report(name, row);
    }
    if (formats == kWideFormats) {
        /* A half-float window of an odd width, whose rows are longer than their pixels. */
        const char* paddedName = "egl-rgba16f-padded-read";
        Row padded;
        if (eglReady) {
            eglWindowRow(egl, kWideFormats[1], paddedName, 0, 0, true, &padded, kPaddedWindow);
            leaveIfStalled(paddedName, &padded);
        } else {
            padded.fail("EGL does not start: error 0x%x", eglGetError());
        }
        report(paddedName, padded);
        /* Reads that applications make today, as controls beside the wide ones. */
        const char* name = "egl-rgba8888-read";
        Row row;
        if (eglReady) {
            eglWindowRow(egl, kControlFormats[0], name, 0, 0, true, &row);
            leaveIfStalled(name, &row);
        } else {
            row.fail("EGL does not start: error 0x%x", eglGetError());
        }
        report(name, row);
        Row yuv;
        yuvReadRow("yuv420-read", &yuv);
        report("yuv420-read", yuv);
    }
    return finish();
}

}  // namespace

int main(int argc, char** argv) {
    bool control = false;
    bool configsOnly = false;
    int holdSeconds = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--control") == 0) {
            control = true;
        } else if (strcmp(argv[i], "--configs-only") == 0) {
            configsOnly = true;
        } else if (strcmp(argv[i], "--hold-seconds") == 0 && i + 1 < argc) {
            holdSeconds = atoi(argv[++i]);
        } else {
            fprintf(stderr, "usage: %s [--control | --configs-only] [--hold-seconds N]\n", argv[0]);
            return 2;
        }
    }
    const int status = control       ? run(false, kControlFormats, 1, holdSeconds)
                       : configsOnly ? run(true, kWideFormats, 0, holdSeconds)
                                     : run(true, kWideFormats, 2, holdSeconds);
    /* libgui's static state is not safe to destroy under its binder thread. */
    fflush(nullptr);
    _exit(status);
}
