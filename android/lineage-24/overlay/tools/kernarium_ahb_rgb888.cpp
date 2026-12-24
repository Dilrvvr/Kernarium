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
 * Checks the 24-bit RGB hardware buffer (AHARDWAREBUFFER_FORMAT_R8G8B8_UNORM, HAL_PIXEL_FORMAT_RGB_888).
 *
 * The host has no 24-bit pixel format, so the buffer allocator backs a buffer that only the GPU touches with the
 * four-byte format that has no alpha channel, keeps one that only the CPU touches as three bytes a pixel, and refuses
 * every buffer that both share. An application that draws into such buffers (a 3DS emulator keeps its two screens in
 * them) needs the first to work, one that reads or writes such a buffer itself needs the second, and one that asks for
 * both needs a no instead of corrupted memory.
 *
 * For each of the sizes 240x400, 241x400 and 240x320 (an odd width has a row padded to the pixel stride) a buffer
 * with the usage GPU_SAMPLED_IMAGE | GPU_FRAMEBUFFER is checked for:
 *
 *  - supported, allocated, and described with the format, the size, the layer count and the usage that were asked
 *    for, at the stride of the four-byte plane that backs the buffer: a row of four bytes a pixel, padded to
 *    16 bytes (240, 244 and 240 pixels for the sizes below);
 *  - an OpenGL ES texture over it whose internal format is GL_RGB8, by glEGLImageTargetTexture2DOES and by
 *    glEGLImageTargetTexStorageEXT where the driver offers it;
 *  - a complete framebuffer over the texture, and over a renderbuffer, and a clear whose alpha is below one that
 *    reads back with alpha 255, as the texture samples with alpha 255;
 *  - one storage behind the texture and the renderbuffer: what a clear through the renderbuffer leaves is read
 *    back, and sampled, through the texture before it is rewritten, and the texture's rewrite is read through the
 *    renderbuffer. Every sampling draw starts from a sentinel in its target and is followed by a glGetError;
 *  - glTexSubImage2D with GL_RGB over the texture, and glCopyImageSubDataOES to and from a GL_RGB8 texture, read
 *    back pixel for pixel;
 *  - a CPU lock refused.
 *
 * Beside them: a buffer that is also for the CPU is refused (neither supported nor allocated), and so is one for the
 * video encoder, which the allocator would otherwise take for a CPU buffer; a buffer for the CPU alone is allocated at
 * a stride of 16 pixels or a multiple and holds what is written to it at three bytes a pixel, locked whole and in part,
 * and a buffer for the GPU and the display's overlay allocates.
 *
 * Of the buffers for the CPU alone:
 *
 *  - cpu-reaches-host: what is written, whole and in part, is in the host's image. A lock reads the guest's pages alone,
 *    so the probe imports the buffer through the render node, writes other bytes into the pages and transfers the image
 *    from the host again;
 *  - cpu-planes: AHardwareBuffer_lockPlanes gives one plane of three bytes a pixel with those bytes;
 *  - cpu-width-limit: the host's image is three times as wide as the padded rows of pixels, so the widest buffer is a
 *    third of the largest texture: that one holds what is written to it, and a wider one, 6000 pixels among them, is
 *    refused;
 *  - front-buffer-refused: a front buffer usage, alone or with the CPU's, is refused, as the display reads such a buffer.
 *
 * The Vulkan driver must not call such a buffer importable. The renderer has no 24-bit image, so for a GPU buffer of
 * this format the driver refuses what a Vulkan application asks about it:
 *
 *  - vulkan-query-refused: the image-format query over a hardware buffer answers VK_ERROR_FORMAT_NOT_SUPPORTED and
 *    leaves zeros in the limits, in an output that an accepted query of a four-byte format filled first;
 *  - vulkan-properties-refused: the properties of a buffer that was allocated anyway answer
 *    VK_ERROR_INVALID_EXTERNAL_HANDLE, as a format that cannot be sampled has no sampled-image feature to report;
 *  - vulkan-import-fails: an import tried anyway, with the allocation size and a memory type that the buffer's
 *    properties name, creates its image and fails at the allocation with VK_ERROR_INITIALIZATION_FAILED, and the
 *    process lives on;
 *  - vulkan-controls-accepted: in the same run, the four-byte buffers of the two formats that back this one are
 *    accepted: R8G8B8A8 by the query, the properties and the import, R8G8B8X8 by the properties and the import,
 *    so that the refusals above are not a driver that refuses everything;
 *  - vulkan-query-subset and vulkan-properties-sampled hold for every format of the driver's equivalence table (the
 *    "matrix" notes show each): the query over a hardware buffer accepts no usage and flag combination that the
 *    plain query refuses, and every successful answer about the properties of a 64x64 GPU buffer that allocates
 *    includes the sampled-image feature. Only the 24-bit format differs between a driver that has the refusals and
 *    one that has not.
 *
 * Every check prints one line, "PASS name" or "FAIL name: why", and a line that starts with two spaces is a note of
 * the case above it. The last line is "PASS: N checks, M failed" or "FAIL: N checks, M failed". The exit status is 0
 * when every check passed and 1 otherwise. A run with no OpenGL ES context fails the checks that need one.
 *
 * Usage: kernarium_ahb_rgb888
 */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <drm/drm.h>
#include <drm/virtgpu_drm.h>
#include <vndk/hardware_buffer.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

namespace {

constexpr uint32_t kFormat = AHARDWAREBUFFER_FORMAT_R8G8B8_UNORM;
constexpr uint64_t kGpuUsage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER;
constexpr int kColorTolerance = 1;
constexpr uint32_t kProbeSize = 16;

struct Size {
    uint32_t width;
    uint32_t height;
};
constexpr Size kSizes[] = {{240, 400}, {241, 400}, {240, 320}};

struct Tally {
    int checks = 0;
    int failed = 0;
};
Tally gTally;

void note(const char* format, ...) __attribute__((format(printf, 1, 2)));
void note(const char* format, ...) {
    printf("  ");
    va_list arguments;
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\n");
}

// One check, one line. `why` is the reason of a failure and is not printed for a pass.
void verdict(bool ok, const char* name, const char* why) {
    gTally.checks++;
    if (ok) {
        printf("PASS %s\n", name);
        return;
    }
    gTally.failed++;
    printf("FAIL %s: %s\n", name, why[0] ? why : "failed");
}

struct Gl {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    GLuint program = 0;
    GLint textureLocation = -1;
    GLuint probeTexture = 0;
    GLuint probeFramebuffer = 0;
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC getClientBuffer = nullptr;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTarget = nullptr;
    PFNGLEGLIMAGETARGETTEXSTORAGEEXTPROC imageStorage = nullptr;
    PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC imageRenderbuffer = nullptr;
    PFNGLCOPYIMAGESUBDATAOESPROC copyImage = nullptr;
};

void drainErrors() {
    while (glGetError() != GL_NO_ERROR) {
    }
}

// The vertex shader covers the viewport with one triangle; the fragment shader writes the texel at the middle of the
// texture it samples, so that what the sampler returns for the buffer (its alpha above all) is read back.
const char* kVertexShader =
        "#version 300 es\n"
        "void main() {\n"
        "    vec2 corner = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
        "    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);\n"
        "}\n";
const char* kFragmentShader =
        "#version 300 es\n"
        "precision highp float;\n"
        "uniform sampler2D source;\n"
        "out vec4 color;\n"
        "void main() {\n"
        "    color = texture(source, vec2(0.5, 0.5));\n"
        "}\n";

GLuint compile(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint status = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (!status) {
        char log[512] = {};
        glGetShaderInfoLog(shader, sizeof log - 1, nullptr, log);
        note("shader: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

void nearest(GLuint texture) {
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

bool createGl(Gl* g) {
    g->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0, minor = 0;
    if (g->display == EGL_NO_DISPLAY || !eglInitialize(g->display, &major, &minor)) {
        note("eglInitialize failed (0x%x)", eglGetError());
        return false;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint configAttributes[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                       EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                       EGL_NONE};
    EGLConfig config = nullptr;
    EGLint configs = 0;
    if (!eglChooseConfig(g->display, configAttributes, &config, 1, &configs) || configs == 0) {
        note("no OpenGL ES 3 pbuffer config (0x%x)", eglGetError());
        return false;
    }
    const EGLint surfaceAttributes[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    g->surface = eglCreatePbufferSurface(g->display, config, surfaceAttributes);
    const EGLint contextAttributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    g->context = eglCreateContext(g->display, config, EGL_NO_CONTEXT, contextAttributes);
    if (g->surface == EGL_NO_SURFACE || g->context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(g->display, g->surface, g->surface, g->context)) {
        note("no current OpenGL ES 3 context (0x%x)", eglGetError());
        return false;
    }
    g->getClientBuffer = reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(
            eglGetProcAddress("eglGetNativeClientBufferANDROID"));
    g->createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    g->destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    g->imageTarget = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    g->imageStorage = reinterpret_cast<PFNGLEGLIMAGETARGETTEXSTORAGEEXTPROC>(
            eglGetProcAddress("glEGLImageTargetTexStorageEXT"));
    g->imageRenderbuffer = reinterpret_cast<PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC>(
            eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES"));
    g->copyImage = reinterpret_cast<PFNGLCOPYIMAGESUBDATAOESPROC>(eglGetProcAddress("glCopyImageSubDataOES"));
    if (!g->getClientBuffer || !g->createImage || !g->destroyImage || !g->imageTarget || !g->imageRenderbuffer ||
        !g->copyImage) {
        note("the driver lacks EGL images over hardware buffers, the renderbuffer target or the image copy");
        return false;
    }

    GLuint vertex = compile(GL_VERTEX_SHADER, kVertexShader);
    GLuint fragment = compile(GL_FRAGMENT_SHADER, kFragmentShader);
    if (!vertex || !fragment) return false;
    g->program = glCreateProgram();
    glAttachShader(g->program, vertex);
    glAttachShader(g->program, fragment);
    glLinkProgram(g->program);
    GLint linked = 0;
    glGetProgramiv(g->program, GL_LINK_STATUS, &linked);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    if (!linked) {
        note("the shader program did not link");
        return false;
    }
    g->textureLocation = glGetUniformLocation(g->program, "source");

    // The target of the sampling check: a plain RGBA texture, which keeps whatever alpha the sampler returned.
    glGenTextures(1, &g->probeTexture);
    glBindTexture(GL_TEXTURE_2D, g->probeTexture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, kProbeSize, kProbeSize);
    glGenFramebuffers(1, &g->probeFramebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, g->probeFramebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g->probeTexture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE || glGetError() != GL_NO_ERROR) {
        note("the RGBA8 target of the sampling check is not a complete framebuffer");
        return false;
    }
    return true;
}

// What the byte `channel` of the pixel at (x, y) holds in the picture of `seed`.
uint8_t pixel(uint32_t seed, uint32_t x, uint32_t y, uint32_t channel) {
    return static_cast<uint8_t>(seed * 53 + x * 3 + y * 7 + channel * 61 + 11);
}

// A hardware buffer as an OpenGL ES texture and a framebuffer that renders into it.
struct Import {
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    GLuint texture = 0;
    GLuint framebuffer = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

void destroyImport(const Gl& g, Import* im) {
    if (im->framebuffer) glDeleteFramebuffers(1, &im->framebuffer);
    if (im->texture) glDeleteTextures(1, &im->texture);
    if (im->image != EGL_NO_IMAGE_KHR) g.destroyImage(g.display, im->image);
    *im = Import();
}

bool importBuffer(const Gl& g, AHardwareBuffer* buffer, uint32_t width, uint32_t height, Import* im, char* why,
                  size_t whySize) {
    im->width = width;
    im->height = height;
    drainErrors();
    const EGLint attributes[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    im->image = g.createImage(g.display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, g.getClientBuffer(buffer),
                              attributes);
    if (im->image == EGL_NO_IMAGE_KHR) {
        snprintf(why, whySize, "eglCreateImageKHR failed (0x%x)", eglGetError());
        return false;
    }
    glGenTextures(1, &im->texture);
    nearest(im->texture);
    g.imageTarget(GL_TEXTURE_2D, static_cast<GLeglImageOES>(im->image));
    const GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        snprintf(why, whySize, "glEGLImageTargetTexture2DOES -> GL error 0x%x", error);
        return false;
    }
    glGenFramebuffers(1, &im->framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, im->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, im->texture, 0);
    return true;
}

// The row stride in pixels that the allocator reports for a buffer of `width`: the buffer is backed by a four-byte
// pixel, and the row of it is padded to 16 bytes. A stride of three bytes a pixel (241 for a width of 241) would put
// a row that a consumer indexes at the wrong place.
uint32_t expectedStride(uint32_t width) {
    const uint32_t rowBytes = (width * 4 + 15) / 16 * 16;
    return rowBytes / 4;
}

bool closeTo(int got, int want) {
    return got >= want - kColorTolerance && got <= want + kColorTolerance;
}

bool pixelIs(const uint8_t* got, int r, int g, int b, int a) {
    return closeTo(got[0], r) && closeTo(got[1], g) && closeTo(got[2], b) && got[3] == a;
}

// Reads the middle pixel of the bound framebuffer, which is `width` by `height`; the GL error, if any.
GLenum readMiddle(uint32_t width, uint32_t height, uint8_t* out) {
    glFinish();
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    drainErrors();
    glReadPixels(static_cast<GLint>(width / 2), static_cast<GLint>(height / 2), 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
    return glGetError();
}

// Clears the bound framebuffer to a colour with alpha below one and reads the middle pixel.
GLenum clearAndRead(uint32_t width, uint32_t height, const GLfloat* color, uint8_t* out) {
    drainErrors();
    glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    glDisable(GL_SCISSOR_TEST);
    glClearColor(color[0], color[1], color[2], color[3]);
    glClear(GL_COLOR_BUFFER_BIT);
    const GLenum cleared = glGetError();
    const GLenum read = readMiddle(width, height, out);
    return cleared != GL_NO_ERROR ? cleared : read;
}

// What the sampling target holds before each draw. No check expects it, and its alpha is not 255, so a draw that
// never happened, or that a GL error cut short, shows as this value and not as the colour of an earlier draw.
constexpr uint8_t kSentinel[4] = {1, 2, 3, 4};

// Clears the RGBA8 target to the sentinel, draws the middle texel of `texture` into it and reads it; the GL error of
// the draw and the read, if any.
GLenum sampleMiddle(const Gl& g, GLuint texture, uint8_t* out) {
    drainErrors();
    glBindFramebuffer(GL_FRAMEBUFFER, g.probeFramebuffer);
    glViewport(0, 0, kProbeSize, kProbeSize);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(kSentinel[0] / 255.0f, kSentinel[1] / 255.0f, kSentinel[2] / 255.0f, kSentinel[3] / 255.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(g.program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glUniform1i(g.textureLocation, 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    const GLenum drawn = glGetError();
    drainErrors();
    const GLenum read = readMiddle(kProbeSize, kProbeSize, out);
    return drawn != GL_NO_ERROR ? drawn : read;
}

// Uploads the picture of `seed` as tightly packed GL_RGB rows into the bound texture.
bool uploadRgb(GLuint texture, uint32_t width, uint32_t height, uint32_t seed) {
    uint8_t* rows = static_cast<uint8_t*>(malloc(static_cast<size_t>(width) * height * 3));
    if (!rows) return false;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            for (uint32_t c = 0; c < 3; c++) rows[(static_cast<size_t>(y) * width + x) * 3 + c] = pixel(seed, x, y, c);
        }
    }
    drainErrors();
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), GL_RGB,
                    GL_UNSIGNED_BYTE, rows);
    free(rows);
    glFinish();
    return glGetError() == GL_NO_ERROR;
}

// Reads the framebuffer back and compares every pixel with the picture of `seed`; alpha has to be 255.
bool framebufferHolds(GLuint framebuffer, uint32_t width, uint32_t height, uint32_t seed, char* why, size_t whySize) {
    uint8_t* bytes = static_cast<uint8_t*>(malloc(static_cast<size_t>(width) * height * 4));
    if (!bytes) {
        snprintf(why, whySize, "no memory for the read-back");
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    drainErrors();
    glReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), GL_RGBA, GL_UNSIGNED_BYTE, bytes);
    const GLenum error = glGetError();
    uint64_t wrong = 0;
    uint32_t firstX = 0, firstY = 0;
    uint8_t firstGot[4] = {}, firstWant[4] = {};
    for (uint32_t y = 0; y < height && error == GL_NO_ERROR; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const uint8_t* got = bytes + (static_cast<size_t>(y) * width + x) * 4;
            const uint8_t want[4] = {pixel(seed, x, y, 0), pixel(seed, x, y, 1), pixel(seed, x, y, 2), 255};
            if (memcmp(got, want, 4) != 0) {
                if (!wrong) {
                    firstX = x;
                    firstY = y;
                    memcpy(firstGot, got, 4);
                    memcpy(firstWant, want, 4);
                }
                wrong++;
            }
        }
    }
    free(bytes);
    if (error != GL_NO_ERROR) {
        snprintf(why, whySize, "glReadPixels -> GL error 0x%x", error);
        return false;
    }
    if (wrong) {
        snprintf(why, whySize, "%llu pixels differ, first at (%u,%u): read (%u,%u,%u,%u), wanted (%u,%u,%u,%u)",
                 static_cast<unsigned long long>(wrong), firstX, firstY, firstGot[0], firstGot[1], firstGot[2],
                 firstGot[3], firstWant[0], firstWant[1], firstWant[2], firstWant[3]);
        return false;
    }
    return true;
}

GLuint makeRgb8Texture(uint32_t width, uint32_t height) {
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGB8, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    nearest(texture);
    return texture;
}

GLuint framebufferOver(GLuint texture) {
    GLuint framebuffer = 0;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    return framebuffer;
}

// The GL checks of one imported buffer, each named after its size.
void checkGl(const Gl& g, AHardwareBuffer* buffer, uint32_t width, uint32_t height) {
    char name[96], why[512];
    Import im;
    why[0] = 0;
    const bool imported = importBuffer(g, buffer, width, height, &im, why, sizeof why);
    snprintf(name, sizeof name, "texture-format-%ux%u", width, height);
    if (!imported) {
        verdict(false, name, why);
        static const char* const dependent[] = {"framebuffer-texture", "framebuffer-renderbuffer", "alpha-clear",
                                                "shared-storage",      "alpha-sampled",            "upload",
                                                "copy"};
        for (const char* d : dependent) {
            snprintf(name, sizeof name, "%s-%ux%u", d, width, height);
            verdict(false, name, "the buffer could not be imported");
        }
        destroyImport(g, &im);
        return;
    }

    // Internal format of the texture over the buffer, both ways of making it.
    {
        GLint fromTarget = 0, fromStorage = 0;
        glBindTexture(GL_TEXTURE_2D, im.texture);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &fromTarget);
        bool storageOk = true;
        if (g.imageStorage) {
            GLuint storageTexture = 0;
            glGenTextures(1, &storageTexture);
            nearest(storageTexture);
            drainErrors();
            g.imageStorage(GL_TEXTURE_2D, static_cast<GLeglImageOES>(im.image), nullptr);
            const GLenum error = glGetError();
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &fromStorage);
            storageOk = error == GL_NO_ERROR && fromStorage == GL_RGB8;
            glDeleteTextures(1, &storageTexture);
        } else {
            note("glEGLImageTargetTexStorageEXT is not offered");
        }
        note("internal format 0x%x by glEGLImageTargetTexture2DOES, 0x%x by glEGLImageTargetTexStorageEXT", fromTarget,
             fromStorage);
        snprintf(why, sizeof why, "internal format 0x%x (target) and 0x%x (storage), wanted GL_RGB8 (0x%x)", fromTarget,
                 fromStorage, GL_RGB8);
        verdict(fromTarget == GL_RGB8 && storageOk, name, why);
    }

    // The texture as a framebuffer attachment.
    glBindFramebuffer(GL_FRAMEBUFFER, im.framebuffer);
    const GLenum textureStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    const bool textureComplete = textureStatus == GL_FRAMEBUFFER_COMPLETE;
    snprintf(name, sizeof name, "framebuffer-texture-%ux%u", width, height);
    snprintf(why, sizeof why, "glCheckFramebufferStatus 0x%x, wanted GL_FRAMEBUFFER_COMPLETE", textureStatus);
    verdict(textureComplete, name, why);

    // The renderbuffer over the same image, as a framebuffer attachment.
    GLuint renderbuffer = 0, renderbufferFramebuffer = 0;
    glGenRenderbuffers(1, &renderbuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
    drainErrors();
    g.imageRenderbuffer(GL_RENDERBUFFER, static_cast<GLeglImageOES>(im.image));
    const GLenum renderbufferError = glGetError();
    glGenFramebuffers(1, &renderbufferFramebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, renderbufferFramebuffer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, renderbuffer);
    const GLenum renderbufferStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    const bool renderbufferComplete = renderbufferError == GL_NO_ERROR && renderbufferStatus == GL_FRAMEBUFFER_COMPLETE;
    snprintf(name, sizeof name, "framebuffer-renderbuffer-%ux%u", width, height);
    snprintf(why, sizeof why, "glEGLImageTargetRenderbufferStorageOES -> GL error 0x%x, glCheckFramebufferStatus 0x%x",
             renderbufferError, renderbufferStatus);
    verdict(renderbufferComplete, name, why);

    // The format has no alpha channel: a clear with alpha below one reads back with alpha 255, through the texture
    // and, with another colour, through the renderbuffer.
    const GLfloat textureColor[4] = {64.0f / 255.0f, 128.0f / 255.0f, 192.0f / 255.0f, 64.0f / 255.0f};
    const GLfloat renderbufferColor[4] = {200.0f / 255.0f, 100.0f / 255.0f, 50.0f / 255.0f, 10.0f / 255.0f};
    uint8_t textureRead[4] = {}, renderbufferRead[4] = {};
    if (textureComplete) {
        glBindFramebuffer(GL_FRAMEBUFFER, im.framebuffer);
        clearAndRead(width, height, textureColor, textureRead);
    }
    if (renderbufferComplete) {
        glBindFramebuffer(GL_FRAMEBUFFER, renderbufferFramebuffer);
        clearAndRead(width, height, renderbufferColor, renderbufferRead);
    }
    snprintf(name, sizeof name, "alpha-clear-%ux%u", width, height);
    snprintf(why, sizeof why, "texture (%u,%u,%u,%u), renderbuffer (%u,%u,%u,%u), wanted (64,128,192,255) and "
             "(200,100,50,255)", textureRead[0], textureRead[1], textureRead[2], textureRead[3], renderbufferRead[0],
             renderbufferRead[1], renderbufferRead[2], renderbufferRead[3]);
    verdict(pixelIs(textureRead, 64, 128, 192, 255) && pixelIs(renderbufferRead, 200, 100, 50, 255), name, why);

    // One storage behind both views. The renderbuffer's clear, which nothing has rewritten, is what the texture holds:
    // read through the texture's framebuffer and sampled through the texture. Then the texture's framebuffer is
    // cleared again and the renderbuffer reads that. Views with storage of their own (each clear and each read passes
    // above) would show the texture's earlier clear and the renderbuffer's.
    snprintf(name, sizeof name, "shared-storage-%ux%u", width, height);
    if (textureComplete && renderbufferComplete) {
        uint8_t throughTexture[4] = {}, sampledRenderbuffer[4] = {}, throughRenderbuffer[4] = {};
        glBindFramebuffer(GL_FRAMEBUFFER, im.framebuffer);
        const GLenum readError = readMiddle(width, height, throughTexture);
        const GLenum sampleError = sampleMiddle(g, im.texture, sampledRenderbuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, im.framebuffer);
        const GLenum clearError = clearAndRead(width, height, textureColor, textureRead);
        glBindFramebuffer(GL_FRAMEBUFFER, renderbufferFramebuffer);
        const GLenum renderbufferReadError = readMiddle(width, height, throughRenderbuffer);
        snprintf(why, sizeof why,
                 "the renderbuffer cleared (200,100,50,10): read through the texture (%u,%u,%u,%u), sampled (%u,%u,%u,%u); "
                 "then the texture cleared (64,128,192,64): read through the renderbuffer (%u,%u,%u,%u); GL errors 0x%x "
                 "0x%x 0x%x 0x%x; wanted (200,100,50,255) twice, then (64,128,192,255)",
                 throughTexture[0], throughTexture[1], throughTexture[2], throughTexture[3], sampledRenderbuffer[0],
                 sampledRenderbuffer[1], sampledRenderbuffer[2], sampledRenderbuffer[3], throughRenderbuffer[0],
                 throughRenderbuffer[1], throughRenderbuffer[2], throughRenderbuffer[3], readError, sampleError,
                 clearError, renderbufferReadError);
        verdict(readError == GL_NO_ERROR && sampleError == GL_NO_ERROR && clearError == GL_NO_ERROR &&
                        renderbufferReadError == GL_NO_ERROR && pixelIs(throughTexture, 200, 100, 50, 255) &&
                        pixelIs(sampledRenderbuffer, 200, 100, 50, 255) && pixelIs(throughRenderbuffer, 64, 128, 192, 255),
                name, why);
    } else {
        verdict(false, name, "the texture and the renderbuffer are not both complete framebuffers");
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &renderbufferFramebuffer);
    glDeleteRenderbuffers(1, &renderbuffer);

    // The texture as the sampler reads it, after the texture's own clear: alpha 1, and no GL error.
    uint8_t sampled[4] = {};
    const GLenum samplerError = textureComplete ? sampleMiddle(g, im.texture, sampled) : GL_INVALID_OPERATION;
    snprintf(name, sizeof name, "alpha-sampled-%ux%u", width, height);
    snprintf(why, sizeof why, "sampled (%u,%u,%u,%u) with GL error 0x%x, wanted (64,128,192,255) and none", sampled[0],
             sampled[1], sampled[2], sampled[3], samplerError);
    verdict(samplerError == GL_NO_ERROR && pixelIs(sampled, 64, 128, 192, 255), name, why);

    // glTexSubImage2D with GL_RGB over the texture, read back pixel for pixel.
    snprintf(name, sizeof name, "upload-%ux%u", width, height);
    why[0] = 0;
    bool uploaded = uploadRgb(im.texture, width, height, 1);
    if (!uploaded) snprintf(why, sizeof why, "glTexSubImage2D with GL_RGB -> GL error");
    verdict(uploaded && framebufferHolds(im.framebuffer, width, height, 1, why, sizeof why), name, why);

    // glCopyImageSubDataOES from a GL_RGB8 texture into the buffer's texture and from it into another GL_RGB8 one.
    snprintf(name, sizeof name, "copy-%ux%u", width, height);
    why[0] = 0;
    bool copied = false;
    {
        GLuint plainIn = makeRgb8Texture(width, height);
        GLuint plainOut = makeRgb8Texture(width, height);
        GLuint plainOutFramebuffer = framebufferOver(plainOut);
        copied = uploadRgb(plainIn, width, height, 2);
        drainErrors();
        if (copied) {
            g.copyImage(plainIn, GL_TEXTURE_2D, 0, 0, 0, 0, im.texture, GL_TEXTURE_2D, 0, 0, 0, 0,
                        static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1);
            const GLenum into = glGetError();
            copied = into == GL_NO_ERROR;
            if (!copied) snprintf(why, sizeof why, "the copy into the buffer's texture -> GL error 0x%x", into);
        } else {
            snprintf(why, sizeof why, "the upload of the source picture failed");
        }
        glFinish();
        copied = copied && framebufferHolds(im.framebuffer, width, height, 2, why, sizeof why);
        if (copied) {
            copied = uploadRgb(im.texture, width, height, 3);
            if (copied) {
                g.copyImage(im.texture, GL_TEXTURE_2D, 0, 0, 0, 0, plainOut, GL_TEXTURE_2D, 0, 0, 0, 0,
                            static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1);
                const GLenum from = glGetError();
                copied = from == GL_NO_ERROR;
                if (!copied) snprintf(why, sizeof why, "the copy out of the buffer's texture -> GL error 0x%x", from);
            } else {
                snprintf(why, sizeof why, "the second upload failed");
            }
            glFinish();
            copied = copied && framebufferHolds(plainOutFramebuffer, width, height, 3, why, sizeof why);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &plainOutFramebuffer);
        glDeleteTextures(1, &plainIn);
        glDeleteTextures(1, &plainOut);
    }
    verdict(copied, name, why);

    destroyImport(g, &im);
}

// The allocator's answer for a buffer of the format: isSupported and allocate.
struct Answer {
    int supported;
    int rc;
    AHardwareBuffer* buffer;
};

Answer ask(uint32_t width, uint32_t height, uint64_t usage) {
    AHardwareBuffer_Desc desc = {};
    desc.width = width;
    desc.height = height;
    desc.layers = 1;
    desc.format = kFormat;
    desc.usage = usage;
    Answer answer = {};
    answer.supported = AHardwareBuffer_isSupported(&desc);
    answer.rc = AHardwareBuffer_allocate(&desc, &answer.buffer);
    if (answer.rc != 0) answer.buffer = nullptr;
    return answer;
}

// Whether every usage of the list is refused: not supported, and not allocated.
bool allRefused(const uint64_t* usages, size_t count, char* why, size_t whySize) {
    bool ok = true;
    size_t used = 0;
    why[0] = 0;
    for (size_t i = 0; i < count; i++) {
        const Answer answer = ask(240, 400, usages[i]);
        note("usage 0x%llx: isSupported=%d allocate=%d", static_cast<unsigned long long>(usages[i]), answer.supported,
             answer.rc);
        if (answer.supported != 0 || answer.buffer) {
            ok = false;
            if (used < whySize) {
                used += snprintf(why + used, whySize - used, "%susage 0x%llx: supported %d, allocate %d",
                                 used ? "; " : "", static_cast<unsigned long long>(usages[i]), answer.supported,
                                 answer.rc);
            }
        }
        if (answer.buffer) AHardwareBuffer_release(answer.buffer);
    }
    return ok;
}

// The stride of a CPU-only buffer: its rows are padded to 16 pixels or a multiple, which is a whole number of pixels
// and, at 48 bytes or a multiple, a pitch the host imports.
uint32_t expectedCpuStride(uint32_t width) {
    return (width + 15) & ~15u;
}

// Fills a rectangle of a locked CPU buffer at three bytes a pixel. The address is the buffer's, not the rectangle's.
void fill(uint8_t* mapped, uint32_t stride, const ARect& rect, uint32_t seed) {
    for (int y = rect.top; y < rect.bottom; y++) {
        for (int x = rect.left; x < rect.right; x++) {
            for (int c = 0; c < 3; c++) {
                mapped[(static_cast<size_t>(y) * stride + x) * 3 + c] = pixel(seed, x, y, c);
            }
        }
    }
}

constexpr uint64_t kCpuUsage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;

// The part that is written second: it starts at an odd pixel.
ARect writtenPart(uint32_t width, uint32_t height) {
    return {3, 5, static_cast<int32_t>(width) - 2, static_cast<int32_t>(height) - 7};
}

// Allocates a CPU-only buffer of a size, at the stride of its pixels' rows, and writes it whole, then in part.
AHardwareBuffer* writtenBuffer(uint32_t width, uint32_t height, uint32_t* stride, char* why, size_t whySize) {
    const Answer answer = ask(width, height, kCpuUsage);
    AHardwareBuffer_Desc described = {};
    if (answer.buffer) AHardwareBuffer_describe(answer.buffer, &described);
    note("usage 0x%llx %ux%u: isSupported=%d allocate=%d stride %u", static_cast<unsigned long long>(kCpuUsage), width,
         height, answer.supported, answer.rc, described.stride);
    if (answer.supported != 1 || !answer.buffer || described.stride != expectedCpuStride(width)) {
        snprintf(why, whySize, "%ux%u: supported %d, allocate %d, stride %u, wanted %u", width, height,
                 answer.supported, answer.rc, described.stride, expectedCpuStride(width));
        if (answer.buffer) AHardwareBuffer_release(answer.buffer);
        return nullptr;
    }
    *stride = described.stride;

    const ARect whole = {0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
    const ARect part = writtenPart(width, height);
    const struct {
        const ARect* rect;
        const ARect& area;
        uint32_t seed;
    } writes[] = {{nullptr, whole, 1}, {&part, part, 2}};
    for (const auto& write : writes) {
        void* mapped = nullptr;
        const int rc = AHardwareBuffer_lock(answer.buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, write.rect,
                                            &mapped);
        if (rc != 0 || !mapped) {
            snprintf(why, whySize, "%ux%u: lock to write -> %d", width, height, rc);
            AHardwareBuffer_release(answer.buffer);
            return nullptr;
        }
        fill(static_cast<uint8_t*>(mapped), described.stride, write.area, write.seed);
        AHardwareBuffer_unlock(answer.buffer, nullptr);
    }
    return answer.buffer;
}

// Whether the rows at `bytes`, `rowBytes` apart, hold what writtenBuffer wrote.
bool holdsWritten(const uint8_t* bytes, size_t rowBytes, uint32_t width, uint32_t height, char* why, size_t whySize) {
    const ARect part = writtenPart(width, height);
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const bool inPart = static_cast<int>(x) >= part.left && static_cast<int>(x) < part.right &&
                    static_cast<int>(y) >= part.top && static_cast<int>(y) < part.bottom;
            for (uint32_t c = 0; c < 3; c++) {
                const uint8_t got = bytes[y * rowBytes + x * 3 + c];
                const uint8_t want = pixel(inPart ? 2 : 1, x, y, c);
                if (got == want) continue;
                snprintf(why, whySize, "%ux%u: pixel %u,%u channel %u reads %u, wanted %u", width, height, x, y, c,
                         got, want);
                return false;
            }
        }
    }
    return true;
}

// A CPU-only buffer of one size holds what is written to it, read back by a lock.
bool cpuBufferHolds(uint32_t width, uint32_t height, char* why, size_t whySize) {
    uint32_t stride = 0;
    AHardwareBuffer* buffer = writtenBuffer(width, height, &stride, why, whySize);
    if (!buffer) return false;
    void* mapped = nullptr;
    const int rc = AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &mapped);
    bool ok = rc == 0 && mapped;
    if (!ok) snprintf(why, whySize, "%ux%u: lock to read -> %d", width, height, rc);
    if (ok) ok = holdsWritten(static_cast<const uint8_t*>(mapped), size_t{stride} * 3, width, height, why, whySize);
    if (rc == 0) AHardwareBuffer_unlock(buffer, nullptr);
    AHardwareBuffer_release(buffer);
    return ok;
}

// The same bytes by AHardwareBuffer_lockPlanes: one plane, three bytes a pixel.
bool cpuBufferPlanes(uint32_t width, uint32_t height, char* why, size_t whySize) {
    uint32_t stride = 0;
    AHardwareBuffer* buffer = writtenBuffer(width, height, &stride, why, whySize);
    if (!buffer) return false;
    AHardwareBuffer_Planes planes = {};
    const int rc = AHardwareBuffer_lockPlanes(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &planes);
    const AHardwareBuffer_Plane& plane = planes.planes[0];
    note("lockPlanes %ux%u -> %d: %u plane, pixel stride %u, row stride %u", width, height, rc, planes.planeCount,
         plane.pixelStride, plane.rowStride);
    bool ok = rc == 0 && planes.planeCount == 1 && plane.data && plane.pixelStride == 3 &&
            plane.rowStride == stride * 3;
    if (!ok) {
        snprintf(why, whySize, "%ux%u: lockPlanes -> %d, %u planes, pixel stride %u, row stride %u, wanted 1, 3, %u",
                 width, height, rc, planes.planeCount, plane.pixelStride, plane.rowStride, stride * 3);
    } else {
        ok = holdsWritten(static_cast<const uint8_t*>(plane.data), plane.rowStride, width, height, why, whySize);
    }
    if (rc == 0) AHardwareBuffer_unlock(buffer, nullptr);
    AHardwareBuffer_release(buffer);
    return ok;
}

// A second view of a buffer past the allocator, through the render node: the guest pages of its image, and the
// transfer of the whole image, three times as wide as the stride, from the host into them.
class HostImage {
  public:
    ~HostImage() {
        if (pages_ != MAP_FAILED) munmap(pages_, size_);
        if (handle_ != 0) {
            drm_gem_close close_handle = {};
            close_handle.handle = handle_;
            ioctl(node_, DRM_IOCTL_GEM_CLOSE, &close_handle);
        }
        if (node_ >= 0) close(node_);
    }

    bool open(const AHardwareBuffer* buffer, uint32_t stride, uint32_t height) {
        stride_ = stride;
        height_ = height;
        size_ = size_t{stride} * 3 * height;
        const native_handle_t* native = AHardwareBuffer_getNativeHandle(buffer);
        if (!native || native->numFds < 1) return failed("the buffer's native handle");
        node_ = ::open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        if (node_ < 0) return failed("open of the render node");
        drm_prime_handle prime = {};
        prime.fd = native->data[0];
        if (ioctl(node_, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) != 0) return failed("import of the buffer");
        handle_ = prime.handle;
        drm_virtgpu_map map = {};
        map.handle = handle_;
        if (ioctl(node_, DRM_IOCTL_VIRTGPU_MAP, &map) != 0) return failed("DRM_IOCTL_VIRTGPU_MAP");
        pages_ = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, node_, map.offset);
        if (pages_ == MAP_FAILED) return failed("mmap of the buffer");
        return true;
    }

    // Returns when the transfers asked so far have ended.
    bool wait() {
        drm_virtgpu_3d_wait request = {};
        request.handle = handle_;
        return ioctl(node_, DRM_IOCTL_VIRTGPU_WAIT, &request) == 0 || failed("DRM_IOCTL_VIRTGPU_WAIT");
    }

    bool readFromHost() {
        drm_virtgpu_3d_transfer_from_host transfer = {};
        transfer.bo_handle = handle_;
        transfer.box.w = stride_ * 3;
        transfer.box.h = height_;
        transfer.box.d = 1;
        if (ioctl(node_, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &transfer) != 0) {
            return failed("DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST");
        }
        return wait();
    }

    uint8_t* bytes() const { return static_cast<uint8_t*>(pages_); }
    size_t size() const { return size_; }
    const char* problem() const { return problem_; }

  private:
    bool failed(const char* step) {
        snprintf(problem_, sizeof problem_, "%s: %s", step, strerror(errno));
        return false;
    }

    int node_ = -1;
    uint32_t handle_ = 0;
    uint32_t stride_ = 0;
    uint32_t height_ = 0;
    size_t size_ = 0;
    void* pages_ = MAP_FAILED;
    char problem_[160] = {};
};

// What the CPU wrote to a buffer reached the host's image: read back from it over pages that hold other bytes.
bool cpuBufferReaches(uint32_t width, uint32_t height, char* why, size_t whySize) {
    uint32_t stride = 0;
    AHardwareBuffer* buffer = writtenBuffer(width, height, &stride, why, whySize);
    if (!buffer) return false;
    HostImage image;
    // The wait comes first: the transfer to the host reads these pages.
    bool ok = image.open(buffer, stride, height) && image.wait();
    if (ok) {
        memset(image.bytes(), 0xa5, image.size());
        ok = image.readFromHost();
    }
    if (!ok) snprintf(why, whySize, "%ux%u: %s", width, height, image.problem());
    if (ok) ok = holdsWritten(image.bytes(), size_t{stride} * 3, width, height, why, whySize);
    AHardwareBuffer_release(buffer);
    return ok;
}

// The host's image of a CPU-only buffer is three times as wide as its rows of pixels, so the widest one is a third of
// the largest texture: that one holds what is written to it, and a wider one is neither supported nor allocated.
bool cpuWidthLimit(uint32_t largestTexture, char* why, size_t whySize) {
    const uint32_t widest = largestTexture / 48 * 16;
    note("largest texture %u: widest CPU-only buffer %u", largestTexture, widest);
    if (widest == 0) {
        snprintf(why, whySize, "no largest texture size");
        return false;
    }
    if (!cpuBufferHolds(widest, 16, why, whySize) || !cpuBufferReaches(widest, 16, why, whySize)) return false;
    bool ok = true;
    const uint32_t wider[] = {widest + 1, 6000};
    for (uint32_t width : wider) {
        if (width <= widest) continue;
        const Answer answer = ask(width, 16, kCpuUsage);
        note("usage 0x%llx %ux16: isSupported=%d allocate=%d", static_cast<unsigned long long>(kCpuUsage), width,
             answer.supported, answer.rc);
        if (answer.supported != 0 || answer.buffer) {
            snprintf(why, whySize, "%ux16: supported %d, allocate %d, wanted neither", width, answer.supported,
                     answer.rc);
            ok = false;
        }
        if (answer.buffer) AHardwareBuffer_release(answer.buffer);
    }
    return ok;
}

// A buffer for the CPU in one direction alone: allocated, and locked in that direction.
bool cpuBufferLocks(uint64_t usage, char* why, size_t whySize) {
    const Answer answer = ask(240, 400, usage);
    void* mapped = nullptr;
    const int rc = answer.buffer ? AHardwareBuffer_lock(answer.buffer, usage, -1, nullptr, &mapped) : -1;
    note("usage 0x%llx: isSupported=%d allocate=%d lock=%d", static_cast<unsigned long long>(usage), answer.supported,
         answer.rc, rc);
    if (rc == 0) AHardwareBuffer_unlock(answer.buffer, nullptr);
    if (answer.buffer) AHardwareBuffer_release(answer.buffer);
    if (answer.supported == 1 && rc == 0 && mapped) return true;
    snprintf(why, whySize, "usage 0x%llx: supported %d, allocate %d, lock %d",
             static_cast<unsigned long long>(usage), answer.supported, answer.rc, rc);
    return false;
}

// The checks of one size. The ones that need a buffer or a context fail with the reason when there is none.
void checkBuffer(const Gl* g, uint32_t width, uint32_t height) {
    char name[96], why[320];
    AHardwareBuffer_Desc desc = {};
    desc.width = width;
    desc.height = height;
    desc.layers = 1;
    desc.format = kFormat;
    desc.usage = kGpuUsage;
    const int supported = AHardwareBuffer_isSupported(&desc);
    snprintf(name, sizeof name, "supported-%ux%u", width, height);
    snprintf(why, sizeof why, "AHardwareBuffer_isSupported -> %d", supported);
    verdict(supported == 1, name, why);

    AHardwareBuffer* buffer = nullptr;
    const int rc = AHardwareBuffer_allocate(&desc, &buffer);
    snprintf(name, sizeof name, "allocated-%ux%u", width, height);
    snprintf(why, sizeof why, "AHardwareBuffer_allocate -> %d (0x%08x)", rc, static_cast<unsigned>(rc));
    verdict(rc == 0 && buffer, name, why);
    if (rc != 0 || !buffer) {
        static const char* const dependent[] = {"described",     "texture-format",
                                                "framebuffer-texture",   "framebuffer-renderbuffer",
                                                "alpha-clear",   "shared-storage",
                                                "alpha-sampled", "upload",
                                                "copy",          "lock-refused"};
        for (const char* check : dependent) {
            snprintf(name, sizeof name, "%s-%ux%u", check, width, height);
            verdict(false, name, "no buffer");
        }
        return;
    }

    AHardwareBuffer_Desc described = {};
    AHardwareBuffer_describe(buffer, &described);
    note("described %ux%u layers %u format %u usage 0x%llx stride %u", described.width, described.height,
         described.layers, described.format, static_cast<unsigned long long>(described.usage), described.stride);
    snprintf(name, sizeof name, "described-%ux%u", width, height);
    snprintf(why, sizeof why,
             "described %ux%u layers %u format %u usage 0x%llx stride %u, wanted %ux%u layers 1 format %u usage 0x%llx "
             "and a stride of %u (a four-byte row padded to 16 bytes)",
             described.width, described.height, described.layers, described.format,
             static_cast<unsigned long long>(described.usage), described.stride, width, height, kFormat,
             static_cast<unsigned long long>(kGpuUsage), expectedStride(width));
    verdict(described.width == width && described.height == height && described.layers == 1 &&
                    described.format == kFormat && described.usage == kGpuUsage &&
                    described.stride == expectedStride(width),
            name, why);

    if (g) {
        checkGl(*g, buffer, width, height);
    } else {
        static const char* const needGl[] = {"texture-format", "framebuffer-texture", "framebuffer-renderbuffer",
                                             "alpha-clear",    "shared-storage",      "alpha-sampled",
                                             "upload",         "copy"};
        for (const char* check : needGl) {
            snprintf(name, sizeof name, "%s-%ux%u", check, width, height);
            verdict(false, name, "no OpenGL ES context");
        }
    }

    // A buffer that was not asked for with CPU usage is not lockable: the lock is refused for reading and for
    // writing, and gives no address.
    const uint64_t lockUsages[] = {AHARDWAREBUFFER_USAGE_CPU_READ_RARELY, AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY};
    bool refused = true;
    char locks[128] = {};
    size_t used = 0;
    for (uint64_t usage : lockUsages) {
        void* mapped = nullptr;
        const int lockRc = AHardwareBuffer_lock(buffer, usage, -1, nullptr, &mapped);
        if (lockRc == 0) AHardwareBuffer_unlock(buffer, nullptr);
        if (lockRc == 0 || mapped) refused = false;
        used += snprintf(locks + used, sizeof locks - used, "%slock 0x%llx -> %d", used ? ", " : "",
                         static_cast<unsigned long long>(usage), lockRc);
    }
    note("%s", locks);
    snprintf(name, sizeof name, "lock-refused-%ux%u", width, height);
    snprintf(why, sizeof why, "a CPU lock of a GPU-only buffer succeeded (%s)", locks);
    verdict(refused, name, why);
    AHardwareBuffer_release(buffer);
}

// ---------------------------------------------------------------------------------------------------------------
// Vulkan: what the driver says about the same buffers. A GPU buffer of this format is backed by a four-byte format
// the renderer has no 24-bit image for, so the driver must not call the buffer importable or describe it with
// features that make the import fail.

const char* resultName(VkResult result) {
    switch (result) {
        case VK_SUCCESS:
            return "VK_SUCCESS";
        case VK_ERROR_FORMAT_NOT_SUPPORTED:
            return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        case VK_ERROR_INVALID_EXTERNAL_HANDLE:
            return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
        case VK_ERROR_OUT_OF_HOST_MEMORY:
            return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
            return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED:
            return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST:
            return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_UNKNOWN:
            return "VK_ERROR_UNKNOWN";
        case VK_RESULT_MAX_ENUM:
            return "not reached";
        default: {
            static char text[32];
            snprintf(text, sizeof text, "VkResult(%d)", static_cast<int>(result));
            return text;
        }
    }
}

struct Vk {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID getProperties = nullptr;
    char problem[160] = {};
};

constexpr uint32_t kMaxExtensions = 256;

bool createVk(Vk* vk) {
    VkApplicationInfo app = {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo instanceInfo = {};
    instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instanceInfo.pApplicationInfo = &app;
    VkResult r = vkCreateInstance(&instanceInfo, nullptr, &vk->instance);
    if (r != VK_SUCCESS) {
        snprintf(vk->problem, sizeof vk->problem, "vkCreateInstance -> %s", resultName(r));
        return false;
    }
    uint32_t count = 1;
    r = vkEnumeratePhysicalDevices(vk->instance, &count, &vk->physical);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || count == 0) {
        snprintf(vk->problem, sizeof vk->problem, "no physical device (%s)", resultName(r));
        return false;
    }

    static VkExtensionProperties offered[kMaxExtensions];
    uint32_t offeredCount = kMaxExtensions;
    vkEnumerateDeviceExtensionProperties(vk->physical, nullptr, &offeredCount, offered);
    if (offeredCount > kMaxExtensions) offeredCount = kMaxExtensions;
    bool haveBuffer = false, haveForeign = false;
    for (uint32_t i = 0; i < offeredCount; i++) {
        if (!strcmp(offered[i].extensionName, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME)) {
            haveBuffer = true;
        }
        if (!strcmp(offered[i].extensionName, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) haveForeign = true;
    }
    if (!haveBuffer) {
        snprintf(vk->problem, sizeof vk->problem, "the driver does not offer %s",
                 VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
        return false;
    }

    const char* extensions[2];
    uint32_t extensionCount = 0;
    extensions[extensionCount++] = VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME;
    if (haveForeign) extensions[extensionCount++] = VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;

    VkPhysicalDeviceSamplerYcbcrConversionFeatures offeredYcbcr = {};
    offeredYcbcr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES;
    VkPhysicalDeviceFeatures2 features = {};
    features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features.pNext = &offeredYcbcr;
    vkGetPhysicalDeviceFeatures2(vk->physical, &features);
    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcr = {};
    ycbcr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES;
    ycbcr.samplerYcbcrConversion = offeredYcbcr.samplerYcbcrConversion;

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo = {};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = 0;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;
    VkDeviceCreateInfo deviceInfo = {};
    deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    deviceInfo.pNext = &ycbcr;
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = &queueInfo;
    deviceInfo.enabledExtensionCount = extensionCount;
    deviceInfo.ppEnabledExtensionNames = extensions;
    r = vkCreateDevice(vk->physical, &deviceInfo, nullptr, &vk->device);
    if (r != VK_SUCCESS) {
        snprintf(vk->problem, sizeof vk->problem, "vkCreateDevice -> %s", resultName(r));
        return false;
    }
    vk->getProperties = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
            vkGetDeviceProcAddr(vk->device, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    if (!vk->getProperties) {
        snprintf(vk->problem, sizeof vk->problem, "no vkGetAndroidHardwareBufferPropertiesANDROID");
        return false;
    }
    return true;
}

void destroyVk(Vk* vk) {
    if (vk->device != VK_NULL_HANDLE) vkDestroyDevice(vk->device, nullptr);
    if (vk->instance != VK_NULL_HANDLE) vkDestroyInstance(vk->instance, nullptr);
    *vk = Vk();
}

// The output of an image-format query, kept by the caller: a refused query is run into an output that an accepted one
// has filled, as an application that reuses its structure does.
struct ImageQuery {
    VkExternalImageFormatProperties external;
    VkImageFormatProperties2 properties;
    ImageQuery() {
        external = {};
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
        properties = {};
        properties.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
    }
};

// The answer to "can an image of this format be created over a hardware buffer, or, with `asBuffer` false, plainly",
// written into `output` when there is one.
VkResult queryImage(const Vk& vk, VkFormat format, VkImageUsageFlags usage, VkImageCreateFlags flags, bool asBuffer,
                    ImageQuery* output = nullptr) {
    ImageQuery local;
    ImageQuery* query = output ? output : &local;
    VkPhysicalDeviceExternalImageFormatInfo external = {};
    external.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
    external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkPhysicalDeviceImageFormatInfo2 info = {};
    info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
    info.pNext = asBuffer ? &external : nullptr;
    info.format = format;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.flags = flags;
    query->properties.pNext = asBuffer ? &query->external : nullptr;
    return vkGetPhysicalDeviceImageFormatProperties2(vk.physical, &info, &query->properties);
}

// The fields of `limits` that are not zero, as text, empty when the zeros that a refused query leaves are all there.
void nonZeroFields(const VkImageFormatProperties& limits, char* text, size_t size) {
    size_t used = 0;
    text[0] = 0;
    const struct {
        const char* name;
        uint64_t value;
    } fields[] = {{"maxExtent.width", limits.maxExtent.width},   {"maxExtent.height", limits.maxExtent.height},
                  {"maxExtent.depth", limits.maxExtent.depth},   {"maxMipLevels", limits.maxMipLevels},
                  {"maxArrayLayers", limits.maxArrayLayers},     {"sampleCounts", limits.sampleCounts},
                  {"maxResourceSize", limits.maxResourceSize}};
    for (const auto& field : fields) {
        if (field.value != 0 && used < size) {
            used += snprintf(text + used, size - used, "%s%s %llu", used ? ", " : "", field.name,
                             static_cast<unsigned long long>(field.value));
        }
    }
}

struct BufferProperties {
    VkResult result;
    VkFormat format;
    VkFormatFeatureFlags features;
};

BufferProperties describeBuffer(const Vk& vk, AHardwareBuffer* buffer) {
    VkAndroidHardwareBufferFormatPropertiesANDROID format = {};
    format.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
    VkAndroidHardwareBufferPropertiesANDROID properties = {};
    properties.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    properties.pNext = &format;
    BufferProperties out = {};
    out.result = vk.getProperties(vk.device, buffer, &properties);
    out.format = format.format;
    out.features = format.formatFeatures;
    return out;
}

// The query for a GPU buffer of this format is refused, whatever the usage, and leaves the zeros the specification
// names in the output the caller passed: the output is filled by an accepted query of a four-byte format first, so
// that a refusal that leaves it alone shows that format's limits. A control that is not accepted fails the check.
bool queryRefused(const Vk& vk, char* why, size_t whySize) {
    const VkImageUsageFlags usages[] = {
            VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    bool ok = true, listed = false;
    size_t used = 0;
    why[0] = 0;
    for (VkImageUsageFlags usage : usages) {
        ImageQuery output;
        const VkResult control = queryImage(vk, VK_FORMAT_R8G8B8A8_UNORM, usage, 0, true, &output);
        const uint32_t prefilled = output.properties.imageFormatProperties.maxExtent.width;
        const VkResult result = queryImage(vk, VK_FORMAT_R8G8B8_UNORM, usage, 0, true, &output);
        char stale[160];
        nonZeroFields(output.properties.imageFormatProperties, stale, sizeof stale);
        note("query R8G8B8_UNORM over a hardware buffer, usage 0x%x, after R8G8B8A8_UNORM %s (max width %u): "
             "%s, output %s%s",
             static_cast<unsigned>(usage), resultName(control), prefilled, resultName(result),
             stale[0] ? "not zero: " : "zero", stale);
        if (control != VK_SUCCESS || prefilled == 0 || result != VK_ERROR_FORMAT_NOT_SUPPORTED || stale[0]) {
            ok = false;
            if (used < whySize) {
                used += snprintf(why + used, whySize - used,
                                 "%susage 0x%x: the four-byte control gave %s (max width %u), the 24-bit query %s, "
                                 "output %s%s",
                                 used ? "; " : "", static_cast<unsigned>(usage), resultName(control), prefilled,
                                 resultName(result), stale[0] ? "not zero" : "zero",
                                 stale[0] && !listed ? ": " : "");
                if (stale[0] && !listed && used < whySize) used += snprintf(why + used, whySize - used, "%s", stale);
                if (stale[0]) listed = true;
            }
        }
    }
    return ok;
}

// The same buffer exists anyway (an application allocated it): its properties are refused.
bool propertiesRefused(const Vk& vk, AHardwareBuffer* buffer, char* why, size_t whySize) {
    if (!buffer) {
        snprintf(why, whySize, "no buffer");
        return false;
    }
    const BufferProperties properties = describeBuffer(vk, buffer);
    note("properties of the buffer: %s format %d features 0x%x", resultName(properties.result),
         static_cast<int>(properties.format), static_cast<unsigned>(properties.features));
    snprintf(why, whySize, "vkGetAndroidHardwareBufferPropertiesANDROID -> %s (format %d, features 0x%x), wanted %s",
             resultName(properties.result), static_cast<int>(properties.format),
             static_cast<unsigned>(properties.features), resultName(VK_ERROR_INVALID_EXTERNAL_HANDLE));
    return properties.result == VK_ERROR_INVALID_EXTERNAL_HANDLE;
}

// What an import of a buffer does, step by step, the way an application does it: the allocation size and a memory
// type of the base properties (nothing chained), an image of `format` over the buffer, a dedicated allocation that
// imports it, and the bind. A step that was not reached holds VK_RESULT_MAX_ENUM and is printed as "not reached".
struct VkImport {
    VkResult base = VK_RESULT_MAX_ENUM;
    VkResult createImage = VK_RESULT_MAX_ENUM;
    VkResult allocate = VK_RESULT_MAX_ENUM;
    VkResult bind = VK_RESULT_MAX_ENUM;
    VkDeviceSize size = 0;
    uint32_t memoryType = 0;
};

VkImport importBuffer(const Vk& vk, AHardwareBuffer* buffer, VkFormat format) {
    VkImport out;
    AHardwareBuffer_Desc desc = {};
    AHardwareBuffer_describe(buffer, &desc);
    VkAndroidHardwareBufferPropertiesANDROID base = {};
    base.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    out.base = vk.getProperties(vk.device, buffer, &base);
    if (out.base != VK_SUCCESS) return out;
    if (base.memoryTypeBits == 0) {
        out.base = VK_ERROR_INVALID_EXTERNAL_HANDLE;
        return out;
    }
    out.size = base.allocationSize;
    while (!(base.memoryTypeBits & (1u << out.memoryType))) out.memoryType++;

    VkExternalMemoryImageCreateInfo external = {};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    VkImageCreateInfo imageInfo = {};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.pNext = &external;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format;
    imageInfo.extent = {desc.width, desc.height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    out.createImage = vkCreateImage(vk.device, &imageInfo, nullptr, &image);
    if (out.createImage != VK_SUCCESS) return out;

    VkImportAndroidHardwareBufferInfoANDROID import = {};
    import.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
    import.buffer = buffer;
    VkMemoryDedicatedAllocateInfo dedicated = {};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.pNext = &import;
    dedicated.image = image;
    VkMemoryAllocateInfo allocation = {};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.pNext = &dedicated;
    allocation.allocationSize = out.size;
    allocation.memoryTypeIndex = out.memoryType;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    out.allocate = vkAllocateMemory(vk.device, &allocation, nullptr, &memory);
    if (out.allocate != VK_SUCCESS) {
        vkDestroyImage(vk.device, image, nullptr);
        return out;
    }
    out.bind = vkBindImageMemory(vk.device, image, memory, 0);
    vkFreeMemory(vk.device, memory, nullptr);
    vkDestroyImage(vk.device, image, nullptr);
    return out;
}

void noteImport(const char* name, const VkImport& import) {
    note("import of %s: base properties %s (size %llu, memory type %u), vkCreateImage %s, vkAllocateMemory %s, "
         "vkBindImageMemory %s",
         name, resultName(import.base), static_cast<unsigned long long>(import.size), import.memoryType,
         resultName(import.createImage), resultName(import.allocate), resultName(import.bind));
}

// An import tried anyway fails where the driver fails it, and the process lives on (a crash leaves no verdict line):
// the image is created, and the allocation that imports the buffer answers VK_ERROR_INITIALIZATION_FAILED, with the
// size and a memory type that the buffer's base properties name. A refused size or type, a lost device or any other
// error is not that failure.
bool importFails(const Vk& vk, AHardwareBuffer* buffer, char* why, size_t whySize) {
    if (!buffer) {
        snprintf(why, whySize, "no buffer");
        return false;
    }
    const VkImport import = importBuffer(vk, buffer, VK_FORMAT_R8G8B8_UNORM);
    noteImport("the 24-bit buffer", import);
    snprintf(why, whySize,
             "base properties %s, vkCreateImage %s, vkAllocateMemory %s, vkBindImageMemory %s; wanted the base "
             "properties and vkCreateImage to succeed and vkAllocateMemory to answer %s",
             resultName(import.base), resultName(import.createImage), resultName(import.allocate),
             resultName(import.bind), resultName(VK_ERROR_INITIALIZATION_FAILED));
    return import.base == VK_SUCCESS && import.createImage == VK_SUCCESS &&
           import.allocate == VK_ERROR_INITIALIZATION_FAILED;
}

// The four-byte controls are accepted in this same run, so that the refusals above cannot be a driver that refuses
// everything: a four-byte format with alpha, which has a Vulkan format to ask about, and the one without alpha that
// backs the 24-bit buffer. Each GPU buffer of 240x400 allocates, is described with its format and the sampled-image
// feature, and imports; the first also passes the image-format query over a hardware buffer.
bool controlsAccepted(const Vk& vk, char* why, size_t whySize) {
    struct Control {
        uint32_t format;
        const char* name;
        bool queried;
    };
    const Control controls[] = {{AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8", true},
                                {AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM, "R8G8B8X8", false}};
    bool ok = true;
    size_t used = 0;
    why[0] = 0;
    for (const Control& control : controls) {
        char failure[200] = {};
        AHardwareBuffer_Desc desc = {};
        desc.width = 240;
        desc.height = 400;
        desc.layers = 1;
        desc.format = control.format;
        desc.usage = kGpuUsage;
        AHardwareBuffer* buffer = nullptr;
        if (AHardwareBuffer_allocate(&desc, &buffer) != 0 || !buffer) {
            snprintf(failure, sizeof failure, "the buffer does not allocate");
            buffer = nullptr;
        }
        if (buffer && control.queried) {
            const VkResult query = queryImage(
                    vk, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0, true);
            note("control %s: image-format query over a hardware buffer %s", control.name, resultName(query));
            if (query != VK_SUCCESS) snprintf(failure, sizeof failure, "the query answers %s", resultName(query));
        }
        if (buffer && !failure[0]) {
            const BufferProperties properties = describeBuffer(vk, buffer);
            note("control %s: properties %s format %d features 0x%x", control.name, resultName(properties.result),
                 static_cast<int>(properties.format), static_cast<unsigned>(properties.features));
            if (properties.result != VK_SUCCESS || properties.format == VK_FORMAT_UNDEFINED ||
                !(properties.features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
                snprintf(failure, sizeof failure, "the properties are %s (format %d, features 0x%x)",
                         resultName(properties.result), static_cast<int>(properties.format),
                         static_cast<unsigned>(properties.features));
            } else {
                const VkImport import = importBuffer(vk, buffer, properties.format);
                noteImport(control.name, import);
                if (import.base != VK_SUCCESS || import.createImage != VK_SUCCESS || import.allocate != VK_SUCCESS ||
                    import.bind != VK_SUCCESS) {
                    snprintf(failure, sizeof failure,
                             "the import: base %s, vkCreateImage %s, vkAllocateMemory %s, bind %s",
                             resultName(import.base), resultName(import.createImage), resultName(import.allocate),
                             resultName(import.bind));
                }
            }
        }
        if (buffer) AHardwareBuffer_release(buffer);
        if (failure[0]) {
            ok = false;
            if (used < whySize) {
                used += snprintf(why + used, whySize - used, "%s%s: %s", used ? "; " : "", control.name, failure);
            }
        }
    }
    return ok;
}

struct MatrixFormat {
    VkFormat vk;
    uint32_t ahb;
    const char* name;
    bool depthStencil;
    bool queried;  // false where no Vulkan format maps to the buffer format (X8 is the four-byte format with alpha)
};

// The AHB formats that have a Vulkan equivalent, as the driver's equivalence table lists them. The buffer format of
// the last (BGRA, HAL_PIXEL_FORMAT_BGRA_8888) is not in the NDK.
constexpr MatrixFormat kMatrixFormats[] = {
        {VK_FORMAT_R8G8B8A8_UNORM, AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM, "R8G8B8A8", false, true},
        {VK_FORMAT_R8G8B8A8_UNORM, AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM, "R8G8B8X8", false, false},
        {VK_FORMAT_R8G8B8_UNORM, AHARDWAREBUFFER_FORMAT_R8G8B8_UNORM, "R8G8B8", false, true},
        {VK_FORMAT_R5G6B5_UNORM_PACK16, AHARDWAREBUFFER_FORMAT_R5G6B5_UNORM, "R5G6B5", false, true},
        {VK_FORMAT_R16G16B16A16_SFLOAT, AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16F", false, true},
        {VK_FORMAT_A2B10G10R10_UNORM_PACK32, AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2", false, true},
        {VK_FORMAT_D16_UNORM, AHARDWAREBUFFER_FORMAT_D16_UNORM, "D16", true, true},
        {VK_FORMAT_X8_D24_UNORM_PACK32, AHARDWAREBUFFER_FORMAT_D24_UNORM, "D24", true, true},
        {VK_FORMAT_D24_UNORM_S8_UINT, AHARDWAREBUFFER_FORMAT_D24_UNORM_S8_UINT, "D24S8", true, true},
        {VK_FORMAT_D32_SFLOAT, AHARDWAREBUFFER_FORMAT_D32_FLOAT, "D32F", true, true},
        {VK_FORMAT_D32_SFLOAT_S8_UINT, AHARDWAREBUFFER_FORMAT_D32_FLOAT_S8_UINT, "D32FS8", true, true},
        {VK_FORMAT_S8_UINT, AHARDWAREBUFFER_FORMAT_S8_UINT, "S8", true, true},
        {VK_FORMAT_R8_UNORM, AHARDWAREBUFFER_FORMAT_R8_UNORM, "R8", false, true},
        {VK_FORMAT_B8G8R8A8_UNORM, 5, "B8G8R8A8", false, true},
};

// For every format and every usage and flag combination a conformance test draws from, the buffer query agrees with
// the plain query (whatever it accepts, the renderer accepts), and the properties of a 64x64 GPU buffer that the
// allocator gives are refused or include the sampled-image feature, whatever format they name. A row of notes shows
// both for each format.
void matrixChecks(const Vk& vk, bool* queryOk, char* queryWhy, size_t queryWhySize, bool* sampledOk, char* sampledWhy,
                  size_t sampledWhySize) {
    *queryOk = true;
    *sampledOk = true;
    size_t queryUsed = 0, sampledUsed = 0;
    queryWhy[0] = 0;
    sampledWhy[0] = 0;
    for (const MatrixFormat& format : kMatrixFormats) {
        const VkImageUsageFlags usageBits[5] = {
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_USAGE_SAMPLED_BIT,
                VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT,
                format.depthStencil ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                    : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
        const VkImageCreateFlags flagBits[3] = {VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                                                VK_IMAGE_CREATE_EXTENDED_USAGE_BIT,
                                                VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT};
        int tested = 0, bufferOk = 0, bothOk = 0, bufferOnly = 0, rendererOnly = 0;
        if (format.queried) {
            for (unsigned combo = 0; combo < 256; combo++) {
                VkImageUsageFlags usage = 0;
                VkImageCreateFlags flags = 0;
                for (int i = 0; i < 5; i++) {
                    if (combo & (1u << i)) usage |= usageBits[i];
                }
                for (int i = 0; i < 3; i++) {
                    if (combo & (1u << (5 + i))) flags |= flagBits[i];
                }
                // No usage is not a query a conformance test makes, and the specification does not define it.
                if (!usage) continue;
                const bool drawn = usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                                            usageBits[4]);
                if (!drawn && !(flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) continue;
                tested++;
                const VkResult asBuffer = queryImage(vk, format.vk, usage, flags, true);
                const VkResult plain = queryImage(vk, format.vk, usage, flags, false);
                if (asBuffer == VK_SUCCESS) bufferOk++;
                if (asBuffer == VK_SUCCESS && plain == VK_SUCCESS) bothOk++;
                if (asBuffer == VK_SUCCESS && plain != VK_SUCCESS) bufferOnly++;
                if (asBuffer != VK_SUCCESS && plain == VK_SUCCESS) rendererOnly++;
            }
        }
        if (bufferOnly > 0) {
            *queryOk = false;
            if (queryUsed < queryWhySize) {
                queryUsed += snprintf(queryWhy + queryUsed, queryWhySize - queryUsed, "%s%s: %d of %d combinations",
                                      queryUsed ? "; " : "", format.name, bufferOnly, tested);
            }
        }

        AHardwareBuffer_Desc desc = {};
        desc.width = 64;
        desc.height = 64;
        desc.layers = 1;
        desc.format = format.ahb;
        desc.usage = format.depthStencil ? AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER
                                         : AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
        AHardwareBuffer* buffer = nullptr;
        char properties[96] = "not allocated";
        if (AHardwareBuffer_allocate(&desc, &buffer) == 0 && buffer) {
            const BufferProperties described = describeBuffer(vk, buffer);
            const bool unsampled = described.result == VK_SUCCESS &&
                                   !(described.features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
            snprintf(properties, sizeof properties, "%s format %d features 0x%x%s", resultName(described.result),
                     static_cast<int>(described.format), static_cast<unsigned>(described.features),
                     unsampled ? " (no sampled-image feature)" : "");
            if (unsampled) {
                *sampledOk = false;
                if (sampledUsed < sampledWhySize) {
                    sampledUsed += snprintf(sampledWhy + sampledUsed, sampledWhySize - sampledUsed,
                                            "%s%s: format %d features 0x%x", sampledUsed ? "; " : "", format.name,
                                            static_cast<int>(described.format),
                                            static_cast<unsigned>(described.features));
                }
            }
            AHardwareBuffer_release(buffer);
        }
        note("matrix %-13s combinations %3d: buffer-supported %3d, renderer-supported too %3d, buffer-only %3d, "
             "renderer-only %3d | 64x64 buffer: %s",
             format.name, tested, bufferOk, bothOk, bufferOnly, rendererOnly, properties);
    }
}

// The six checks of the driver's side. Without a device each fails with the reason there is none.
void vulkanChecks(const Vk* vk, const char* problem) {
    static const char* const names[] = {"vulkan-query-refused",    "vulkan-properties-refused",
                                        "vulkan-import-fails",     "vulkan-controls-accepted",
                                        "vulkan-query-subset",     "vulkan-properties-sampled"};
    char why[640];
    if (!vk) {
        snprintf(why, sizeof why, "no Vulkan device: %s", problem);
        for (const char* name : names) verdict(false, name, why);
        return;
    }
    verdict(queryRefused(*vk, why, sizeof why), names[0], why);

    // The buffer of the usage the check of each size allocates, and the driver's answers about it.
    AHardwareBuffer_Desc desc = {};
    desc.width = 240;
    desc.height = 400;
    desc.layers = 1;
    desc.format = kFormat;
    desc.usage = kGpuUsage;
    AHardwareBuffer* buffer = nullptr;
    if (AHardwareBuffer_allocate(&desc, &buffer) != 0) buffer = nullptr;
    if (!buffer) note("the GPU buffer of this format does not allocate: there is nothing to describe or import");
    verdict(propertiesRefused(*vk, buffer, why, sizeof why), names[1], why);
    verdict(importFails(*vk, buffer, why, sizeof why), names[2], why);
    if (buffer) AHardwareBuffer_release(buffer);
    verdict(controlsAccepted(*vk, why, sizeof why), names[3], why);

    bool queryOk = false, sampledOk = false;
    char sampledWhy[320];
    matrixChecks(*vk, &queryOk, why, sizeof why, &sampledOk, sampledWhy, sizeof sampledWhy);
    verdict(queryOk, names[4], why);
    verdict(sampledOk, names[5], sampledWhy);
}

}  // namespace

int main() {
    // A line at a time, so that a crash leaves the lines before it.
    setvbuf(stdout, nullptr, _IOLBF, 0);
    Gl gl;
    const bool haveGl = createGl(&gl);
    if (!haveGl) note("no usable OpenGL ES context: the checks over the texture, the framebuffer and the copies fail");

    for (const Size& size : kSizes) checkBuffer(haveGl ? &gl : nullptr, size.width, size.height);

    char why[320];
    // A buffer for the GPU and the CPU alike is refused: its callers index a locked row at three bytes a pixel.
    const uint64_t withCpu[] = {
            kGpuUsage | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_READ_RARELY,
            AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER | AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY,
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY |
                    AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
            AHARDWAREBUFFER_USAGE_VIDEO_ENCODE,
    };
    verdict(allRefused(withCpu, sizeof withCpu / sizeof withCpu[0], why, sizeof why), "gpu-cpu-refused", why);

    // A front buffer is read by the display while it is written, so it is not the CPU's alone.
    const uint64_t frontBuffer[] = {
            kCpuUsage | AHARDWAREBUFFER_USAGE_FRONT_BUFFER,
            AHARDWAREBUFFER_USAGE_FRONT_BUFFER,
            // The allocator's own front rendering bit.
            kCpuUsage | AHARDWAREBUFFER_USAGE_VENDOR_0,
    };
    verdict(allRefused(frontBuffer, sizeof frontBuffer / sizeof frontBuffer[0], why, sizeof why),
            "front-buffer-refused", why);

    // A buffer for the CPU alone is bytes to it, three a pixel: of the sizes, the odd width has a padded row.
    bool cpuOnly = true;
    why[0] = 0;
    for (const Size& size : kSizes) cpuOnly = cpuOnly && cpuBufferHolds(size.width, size.height, why, sizeof why);
    cpuOnly = cpuOnly && cpuBufferLocks(AHARDWAREBUFFER_USAGE_CPU_READ_RARELY, why, sizeof why);
    cpuOnly = cpuOnly && cpuBufferLocks(AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY, why, sizeof why);
    verdict(cpuOnly, "cpu-only-lockable", why);

    bool reaches = true;
    why[0] = 0;
    for (const Size& size : kSizes) reaches = reaches && cpuBufferReaches(size.width, size.height, why, sizeof why);
    verdict(reaches, "cpu-reaches-host", why);

    why[0] = 0;
    verdict(cpuBufferPlanes(241, 400, why, sizeof why), "cpu-planes", why);

    GLint largestTexture = 0;
    if (haveGl) glGetIntegerv(GL_MAX_TEXTURE_SIZE, &largestTexture);
    why[0] = 0;
    verdict(cpuWidthLimit(static_cast<uint32_t>(largestTexture), why, sizeof why), "cpu-width-limit", why);

    // The display's overlay is a GPU usage: the buffer allocates, as a scanout that the host cannot show is dropped.
    {
        const Answer answer = ask(240, 400, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                                                    AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY);
        note("overlay: isSupported=%d allocate=%d", answer.supported, answer.rc);
        snprintf(why, sizeof why, "isSupported %d, allocate %d (0x%08x)", answer.supported, answer.rc,
                 static_cast<unsigned>(answer.rc));
        verdict(answer.supported == 1 && answer.buffer, "overlay-allocates", why);
        if (answer.buffer) AHardwareBuffer_release(answer.buffer);
    }

    {
        Vk vk;
        const bool haveVk = createVk(&vk);
        if (!haveVk) note("no usable Vulkan device: %s", vk.problem);
        vulkanChecks(haveVk ? &vk : nullptr, vk.problem);
        destroyVk(&vk);
    }

    printf("%s: %d checks, %d failed\n", gTally.failed ? "FAIL" : "PASS", gTally.checks, gTally.failed);
    return gTally.failed ? 1 : 0;
}
