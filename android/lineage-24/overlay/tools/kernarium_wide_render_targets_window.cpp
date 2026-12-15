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

/* The SurfaceFlinger layer of kernarium_wide_render_targets. */

#include <utility>

#include <gui/ISurfaceComposer.h>
#include <gui/Surface.h>
#include <gui/SurfaceComposerClient.h>
#include <ui/DisplayMode.h>
#include <ui/DisplayState.h>

#include "kernarium_wide_render_targets_window.h"

using android::ISurfaceComposerClient;
using android::sp;
using android::String8;
using android::SurfaceComposerClient;
using android::SurfaceControl;

namespace {

/*
 * libgui keeps process-wide state and a binder thread that calls back into it,
 * so the tool leaves with _exit and these are never destroyed under it.
 */
sp<SurfaceComposerClient> gClient;
sp<SurfaceControl> gControl;
sp<android::Surface> gSurface;

}  // namespace

const char* showTestWindow(int format, TestWindow* shown) {
    if (gClient == nullptr) {
        gClient = sp<SurfaceComposerClient>::make();
    }
    if (gClient->initCheck() != android::NO_ERROR) {
        return "no SurfaceFlinger connection";
    }
    const auto ids = SurfaceComposerClient::getPhysicalDisplayIds();
    if (ids.empty()) {
        return "no physical display";
    }
    const auto token = SurfaceComposerClient::getPhysicalDisplayToken(ids.front());
    android::ui::DisplayMode mode;
    android::ui::DisplayState state;
    if (token == nullptr ||
        SurfaceComposerClient::getActiveDisplayMode(token, &mode) != android::NO_ERROR ||
        SurfaceComposerClient::getDisplayState(token, &state) != android::NO_ERROR) {
        return "no display mode";
    }
    int width = mode.resolution.getWidth();
    int height = mode.resolution.getHeight();
    if (state.orientation == android::ui::ROTATION_90 ||
        state.orientation == android::ui::ROTATION_270) {
        std::swap(width, height);
    }
    gControl = gClient->createSurface(String8("kernarium-wide-render-targets"), width, height, format,
                                      ISurfaceComposerClient::eOpaque);
    if (gControl == nullptr || !gControl->isValid()) {
        return "cannot create a layer";
    }
    SurfaceComposerClient::Transaction{}.setLayer(gControl, 0x7FFFFFFF).show(gControl).apply();
    gSurface = gControl->getSurface();
    if (gSurface == nullptr) {
        return "the layer has no surface";
    }
    shown->window = gSurface.get();
    shown->width = width;
    shown->height = height;
    return nullptr;
}

void closeTestWindow() {
    if (gControl != nullptr) {
        /* Applied before the next window is made, so that its patches are not under these. */
        SurfaceComposerClient::Transaction{}.hide(gControl).apply(true);
    }
    gSurface = nullptr;
    gControl = nullptr;
}
