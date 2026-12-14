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
 * Shows one scene of full-screen layers in chosen colour encodings, so that
 * what the composer does with each can be read from outside.
 *
 * A scene is one or two opaque ASurfaceControl layers that cover every other
 * window. Each layer is grey with a patch of one colour, the sentinel: sRGB
 * red, written as the code values that mean it in the layer's dataspace
 * (the HDR scenes write the same code values, which mean another colour
 * there). A scene with a second layer puts it in a band of the upper half,
 * clear of the first layer's patch.
 *
 * Usage: kernarium_colour_layers --list
 *        kernarium_colour_layers SCENE
 *   --list   print the scene names
 *   SCENE    show the scene, print one line once it has been presented, then
 *            hold it until a line or the end of the input arrives (at most
 *            two minutes)
 * The line is:
 *   scene=NAME size=WxH brightness=VALUE layer=NAME:DATASPACE:X,Y:R,G,B ... shown
 * where X,Y is a point inside the layer's patch and VALUE is the display
 * brightness the scene set for SDR layers: "default", the SDR white to display
 * brightness ratio, or "refused:STATUS". The exit status is 0 when the scene
 * was shown, 1 when a buffer or layer could not be made and 2 for usage or a
 * missing display.
 */

#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <android/data_space.h>
#include <android/gui/DisplayBrightness.h>
#include <android/hardware_buffer.h>
#include <android/surface_control.h>
#include <gui/ISurfaceComposer.h>
#include <gui/Surface.h>
#include <gui/SurfaceComposerClient.h>
#include <ui/DisplayMode.h>
#include <ui/DisplayState.h>

using android::ISurfaceComposerClient;
using android::sp;
using android::String8;
using android::SurfaceComposerClient;
using android::SurfaceControl;

namespace {

constexpr int kHoldMilliseconds = 120 * 1000;
constexpr int kPresentSeconds = 10;
// The dimmed scene: SDR white at half of the display's brightness.
constexpr float kDisplayNits = 500.0F;
constexpr float kDimmedSdrRatio = 0.5F;

struct Colour {
    uint8_t r, g, b;
};

constexpr Colour kGrey = {128, 128, 128};
constexpr Colour kRed = {255, 0, 0};
// sRGB red as Display P3 code values.
constexpr Colour kRedInDisplayP3 = {234, 51, 35};

struct LayerSpec {
    int32_t dataspace;
    Colour sentinel;
};

struct Scene {
    const char* name;
    std::vector<LayerSpec> layers;  // bottom first
    bool dimmed;
};

const std::vector<Scene>& scenes() {
    static const std::vector<Scene> list = {
            {"srgb", {{ADATASPACE_SRGB, kRed}}, false},
            {"unknown", {{ADATASPACE_UNKNOWN, kRed}}, false},
            {"display-p3", {{ADATASPACE_DISPLAY_P3, kRedInDisplayP3}}, false},
            {"bt2020-pq", {{ADATASPACE_BT2020_PQ, kRed}}, false},
            {"bt2020-hlg", {{ADATASPACE_BT2020_HLG, kRed}}, false},
            {"extended-srgb", {{ADATASPACE_SCRGB, kRed}}, false},
            {"dimmed", {{ADATASPACE_SRGB, kRed}}, true},
            {"stack-display-p3",
             {{ADATASPACE_SRGB, kRed}, {ADATASPACE_DISPLAY_P3, kRedInDisplayP3}},
             false},
            {"stack-bt2020-pq", {{ADATASPACE_SRGB, kRed}, {ADATASPACE_BT2020_PQ, kRed}}, false},
    };
    return list;
}

struct Rect {
    int left, top, width, height;
};

AHardwareBuffer* makeBuffer(int width, int height, const Rect& patch, Colour sentinel) {
    AHardwareBuffer_Desc desc = {};
    desc.width = width;
    desc.height = height;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
            AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
    AHardwareBuffer* buffer = nullptr;
    if (AHardwareBuffer_allocate(&desc, &buffer) != 0) return nullptr;
    AHardwareBuffer_describe(buffer, &desc);
    void* address = nullptr;
    if (AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr,
                             &address) != 0) {
        AHardwareBuffer_release(buffer);
        return nullptr;
    }
    uint8_t* pixels = static_cast<uint8_t*>(address);
    for (int y = 0; y < height; ++y) {
        uint8_t* row = pixels + static_cast<size_t>(y) * desc.stride * 4;
        for (int x = 0; x < width; ++x) {
            const bool inside = x >= patch.left && x < patch.left + patch.width &&
                    y >= patch.top && y < patch.top + patch.height;
            const Colour colour = inside ? sentinel : kGrey;
            row[x * 4] = colour.r;
            row[x * 4 + 1] = colour.g;
            row[x * 4 + 2] = colour.b;
            row[x * 4 + 3] = 255;
        }
    }
    if (AHardwareBuffer_unlock(buffer, nullptr) != 0) {
        AHardwareBuffer_release(buffer);
        return nullptr;
    }
    return buffer;
}

// Waits for SurfaceFlinger to report that a transaction's frame was presented.
struct Presented {
    std::mutex lock;
    std::condition_variable changed;
    bool done = false;

    static void report(void* context, ASurfaceTransactionStats* /*stats*/) {
        auto* self = static_cast<Presented*>(context);
        std::lock_guard<std::mutex> guard(self->lock);
        self->done = true;
        self->changed.notify_all();
    }

    bool wait() {
        std::unique_lock<std::mutex> guard(lock);
        return changed.wait_for(guard, std::chrono::seconds(kPresentSeconds),
                                [this] { return done; });
    }
};

std::string setBrightness(const sp<android::IBinder>& token, float sdrRatio) {
    android::gui::DisplayBrightness brightness;
    brightness.sdrWhitePoint = sdrRatio;
    brightness.sdrWhitePointNits = kDisplayNits * sdrRatio;
    brightness.displayBrightness = 1.0F;
    brightness.displayBrightnessNits = kDisplayNits;
    const android::status_t status = SurfaceComposerClient::setDisplayBrightness(token, brightness);
    char text[32];
    if (status != android::NO_ERROR) {
        snprintf(text, sizeof(text), "refused:%d", static_cast<int>(status));
    } else {
        snprintf(text, sizeof(text), "%.3f", sdrRatio);
    }
    return text;
}

// Holds the scene until the caller says so or goes away.
void hold() {
    struct pollfd input = {STDIN_FILENO, POLLIN, 0};
    char byte = 0;
    while (poll(&input, 1, kHoldMilliseconds) > 0) {
        if (read(STDIN_FILENO, &byte, 1) <= 0 || byte == '\n') return;
    }
}

// libgui keeps process-wide state and a binder thread that calls back into it,
// so the tool leaves with _exit and these are never destroyed under it. A
// report may still arrive after a wait for it has given up.
sp<SurfaceComposerClient> gClient;
sp<SurfaceControl> gRoot;
sp<android::Surface> gSurface;
Presented gPresented;

int show(const Scene& scene) {
    gClient = sp<SurfaceComposerClient>::make();
    if (gClient->initCheck() != android::NO_ERROR) {
        fprintf(stderr, "no SurfaceFlinger connection\n");
        return 2;
    }
    const auto ids = SurfaceComposerClient::getPhysicalDisplayIds();
    if (ids.empty()) {
        fprintf(stderr, "no physical display\n");
        return 2;
    }
    const auto token = SurfaceComposerClient::getPhysicalDisplayToken(ids.front());
    android::ui::DisplayMode mode;
    android::ui::DisplayState state;
    if (token == nullptr ||
        SurfaceComposerClient::getActiveDisplayMode(token, &mode) != android::NO_ERROR ||
        SurfaceComposerClient::getDisplayState(token, &state) != android::NO_ERROR) {
        fprintf(stderr, "no display mode\n");
        return 2;
    }
    int width = mode.resolution.getWidth();
    int height = mode.resolution.getHeight();
    if (state.orientation == android::ui::ROTATION_90 ||
        state.orientation == android::ui::ROTATION_270) {
        std::swap(width, height);
    }

    gRoot = gClient->createSurface(String8("kernarium-colour-root"), width, height,
                                   android::PIXEL_FORMAT_RGBA_8888, ISurfaceComposerClient::eOpaque);
    if (gRoot == nullptr || !gRoot->isValid()) {
        fprintf(stderr, "cannot create the root layer\n");
        return 1;
    }
    SurfaceComposerClient::Transaction{}.setLayer(gRoot, 0x7FFFFFFF).show(gRoot).apply();
    gSurface = gRoot->getSurface();
    if (gSurface == nullptr) {
        fprintf(stderr, "the root layer has no surface\n");
        return 1;
    }

    std::string layers;
    ASurfaceTransaction* transaction = ASurfaceTransaction_create();
    std::vector<ASurfaceControl*> controls;
    for (size_t i = 0; i < scene.layers.size(); ++i) {
        const LayerSpec& spec = scene.layers[i];
        // The bottom layer fills the screen, its patch in the middle. A second
        // layer is a band of the upper half that is all patch.
        const Rect area = i == 0 ? Rect{0, 0, width, height}
                                 : Rect{0, height / 8, width, height / 4};
        const Rect patch = i == 0 ? Rect{width / 4, height * 3 / 8, width / 2, height / 4}
                                  : Rect{0, 0, area.width, area.height};
        const std::string name =
                "kernarium-colour-" + std::string(scene.name) + "-" + std::to_string(i);
        ASurfaceControl* control =
                ASurfaceControl_createFromWindow(gSurface.get(), name.c_str());
        AHardwareBuffer* buffer = makeBuffer(area.width, area.height, patch, spec.sentinel);
        if (control == nullptr || buffer == nullptr) {
            fprintf(stderr, "cannot create layer %zu\n", i);
            return 1;
        }
        controls.push_back(control);
        ASurfaceTransaction_setBuffer(transaction, control, buffer, -1);
        ASurfaceTransaction_setBufferDataSpace(transaction, control,
                                               static_cast<ADataSpace>(spec.dataspace));
        ASurfaceTransaction_setBufferTransparency(transaction, control,
                                                  ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
        ASurfaceTransaction_setPosition(transaction, control, area.left, area.top);
        ASurfaceTransaction_setZOrder(transaction, control, static_cast<int32_t>(i) + 1);
        ASurfaceTransaction_setVisibility(transaction, control,
                                          ASURFACE_TRANSACTION_VISIBILITY_SHOW);

        char text[160];
        snprintf(text, sizeof(text), " layer=%s:0x%08x:%d,%d:%u,%u,%u", name.c_str(),
                 static_cast<unsigned>(spec.dataspace), area.left + patch.left + patch.width / 2,
                 area.top + patch.top + patch.height / 2, spec.sentinel.r, spec.sentinel.g,
                 spec.sentinel.b);
        layers += text;
    }
    // Dimmed only once the layers exist, so that no failure above leaves the
    // display dimmed.
    std::string brightness = "default";
    if (scene.dimmed) brightness = setBrightness(token, kDimmedSdrRatio);
    ASurfaceTransaction_setOnComplete(transaction, &gPresented, &Presented::report);
    ASurfaceTransaction_apply(transaction);
    ASurfaceTransaction_delete(transaction);
    const bool shown = gPresented.wait();
    if (shown) {
        printf("scene=%s size=%dx%d brightness=%s%s shown\n", scene.name, width, height,
               brightness.c_str(), layers.c_str());
        fflush(stdout);
        hold();
    } else {
        fprintf(stderr, "the scene was not presented within %d seconds\n", kPresentSeconds);
    }

    if (scene.dimmed) setBrightness(token, 1.0F);
    SurfaceComposerClient::Transaction{}.hide(gRoot).apply(true);
    return shown ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "--list") == 0) {
        for (const Scene& scene : scenes()) printf("%s\n", scene.name);
        return 0;
    }
    if (argc == 2) {
        for (const Scene& scene : scenes()) {
            if (strcmp(argv[1], scene.name) == 0) {
                const int status = show(scene);
                fflush(stdout);
                _exit(status);
            }
        }
    }
    fprintf(stderr, "usage: kernarium_colour_layers --list | SCENE\n");
    return 2;
}
