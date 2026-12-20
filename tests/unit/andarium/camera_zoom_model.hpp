// SPDX-License-Identifier: GPL-2.0-or-later
//
// A model of what stands between an application's zoom and the camera HAL's crop region, for the tests that follow a
// crop region from the application to the HAL and back (camera_crop_tests.cpp; the digital zoom sweep of
// tests/unit/camera/camera_description_tests.cpp). Its parts, in the order a request passes them:
//
//   1. the CTS digital zoom test's own crop regions and checks (CaptureRequestTest.digitalZoomTestByCamera);
//   2. the camera service's ZoomRatioMapper, which splits an application's crop region into a zoom ratio and a residual
//      region for a HAL that lists the zoom ratio, and joins them again in the result;
//   3. the HAL session layer's ZoomRatioMapper (google_camera_hal), which divides the request's region by the ratio
//      about the array's centre and multiplies the result's region by it;
//   4. the camera's own result_crop_region (camera_crop.hpp, the real header).
//
// Modelled: the 15 steps, their centred crop regions, the strict shrinking, the 5 percent likeness of width and height, the centring.
// Not modelled: the likeness check's comparison of the centres of the request's and the result's regions.
//
// What is exact and what is not. Part 3 is the arithmetic of the HAL's source, in the single precision it has. Part 2
// was NOT read from Android's source: it is the arithmetic that reproduces the one residual a device's log holds (the
// residual {77, 115, 3955, 2870} of a 52 x 38 request on a 4032 x 3024 array, ratio 77.5385, with a crop region's
// corners taken as inclusive pixels and scaled about (width / 2 - 1, height / 2 - 1)); that the ratio it sends is cut to
// the camera's maximum zoom is an assumption, which the logged request (below the maximum) does not test. Part 1 is the
// CTS test as described in its public source, which these tests could not fetch. A result centre within a pixel of the request's is the most the arithmetic
// here gives, and the device runs that this model is checked against show two errors per sweep, which a centre check of
// that strictness would not leave. The model reproduces what those runs showed (no error on arrays of 3088 x 2316 and
// 4032 x 3024 at the zoom of the front camera, two per sweep on 2016 x 1512), and its limits are the limits of those runs.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

#include "camera_crop.hpp"

namespace andarium::camera::zoom_model {

// android.graphics.Rect as the model needs it: its origin and its extent in whole pixels (width() and height()).
struct Rect {
    std::int32_t left, top, width, height;
    friend bool operator==(const Rect&, const Rect&) = default;
};

// ---------------------------------------------------------------------------
// The HAL session layer (google_camera_hal, common/hal/utils: ConvertZoomRatio on a request, RevertZoomRatio on a result,
// ClampBoundary). A region is scaled about the array's centre by the ratio, rounded to whole pixels, and cut to the array
// (a request only for a ratio of 1 or more).
// ---------------------------------------------------------------------------

inline void clamp_boundary(const CropRegion& within, std::int32_t& x, std::int32_t& y, std::int32_t& width, std::int32_t& height)
{
    x = std::max(0, std::min(x, within.width - 1));
    y = std::max(0, std::min(y, within.height - 1));
    width = std::max(1, std::min(width, within.width - x));
    height = std::max(1, std::min(height, within.height - y));
}

inline Rect convert_zoom_ratio(float ratio, const CropRegion& within, Rect region)
{
    const float w = static_cast<float>(within.width), h = static_cast<float>(within.height);
    Rect out{};
    out.left = static_cast<std::int32_t>(std::round(static_cast<float>(region.left) / ratio + 0.5f * w * (1.0f - 1.0f / ratio)));
    out.top = static_cast<std::int32_t>(std::round(static_cast<float>(region.top) / ratio + 0.5f * h * (1.0f - 1.0f / ratio)));
    out.width = static_cast<std::int32_t>(std::round(static_cast<float>(region.width) / ratio));
    out.height = static_cast<std::int32_t>(std::round(static_cast<float>(region.height) / ratio));
    if (ratio >= 1.0f) clamp_boundary(within, out.left, out.top, out.width, out.height);
    return out;
}

inline Rect revert_zoom_ratio(float ratio, const CropRegion& within, Rect region)
{
    const float w = static_cast<float>(within.width), h = static_cast<float>(within.height);
    Rect out{};
    out.left = static_cast<std::int32_t>(std::round(static_cast<float>(region.left) * ratio - 0.5f * w * (ratio - 1.0f)));
    out.top = static_cast<std::int32_t>(std::round(static_cast<float>(region.top) * ratio - 0.5f * h * (ratio - 1.0f)));
    out.width = static_cast<std::int32_t>(std::round(static_cast<float>(region.width) * ratio));
    out.height = static_cast<std::int32_t>(std::round(static_cast<float>(region.height) * ratio));
    clamp_boundary(within, out.left, out.top, out.width, out.height);
    return out;
}

// What the application's crop region becomes between the session layer and the camera and back: the layer divides, the
// camera states its region (result_crop_region), the layer multiplies. `maximum` is the camera's advertised maximum
// digital zoom.
inline Rect through_the_camera(Rect asked, float ratio, double maximum, const CropRegion& within)
{
    const Rect seen = convert_zoom_ratio(ratio, within, asked);
    const std::int32_t entry[4] = {seen.left, seen.top, seen.width, seen.height};
    const CropRegion applied = result_crop_region(entry, 4, within, maximum);
    return revert_zoom_ratio(ratio, within, {applied.left, applied.top, applied.width, applied.height});
}

// ---------------------------------------------------------------------------
// The camera service (ZoomRatioMapper). For a HAL that lists the zoom ratio and an application that sets a crop region
// and leaves the ratio at 1, the service sends the ratio that the region asks for and the region as the residual of it,
// and unscales the result's region by the result's ratio. The arithmetic is the one that reproduces the logged residual
// (see the top of this file), not Android's source.
// ---------------------------------------------------------------------------

struct Split {
    Rect residual;
    float ratio;
};

// The pixel the service scales about: one before half the array, on each axis.
inline float scaling_centre(std::int32_t extent) { return static_cast<float>(extent / 2 - 1); }

// The ratio is the one the region asks for, and never more than the camera's maximum zoom `max_zoom`: a crop region of whole
// even pixels at a zoom just below the maximum can be a pixel smaller than the array holds at the maximum.
inline Split split_zoom_from_crop(Rect crop, const CropRegion& array, float max_zoom)
{
    const float ratio = std::min({static_cast<float>(array.width) / static_cast<float>(crop.width),
                                  static_cast<float>(array.height) / static_cast<float>(crop.height), max_zoom});
    const auto scaled = [&](std::int32_t value, std::int32_t extent) {
        const float centre = scaling_centre(extent);
        const float result = std::min(std::max((static_cast<float>(value) - centre) * ratio + centre, 0.0f), static_cast<float>(extent) - 1.0f);
        return static_cast<std::int32_t>(std::round(result));
    };
    const std::int32_t left = scaled(crop.left, array.width), top = scaled(crop.top, array.height);
    const std::int32_t right = scaled(crop.left + crop.width - 1, array.width);
    const std::int32_t bottom = scaled(crop.top + crop.height - 1, array.height);
    return {{left, top, right - left + 1, bottom - top + 1}, ratio};
}

inline Rect join_zoom_and_crop(Rect result, float ratio, const CropRegion& array)
{
    const auto unscaled = [&](std::int32_t value, std::int32_t extent) {
        const float centre = scaling_centre(extent);
        return static_cast<std::int32_t>(std::round((static_cast<float>(value) - centre) / ratio + centre));
    };
    const std::int32_t left = unscaled(result.left, array.width), top = unscaled(result.top, array.height);
    const std::int32_t right = unscaled(result.left + result.width - 1, array.width);
    const std::int32_t bottom = unscaled(result.top + result.height - 1, array.height);
    return {left, top, right - left + 1, bottom - top + 1};
}

// ---------------------------------------------------------------------------
// The CTS digital zoom test (CaptureRequestTest.digitalZoomTestByCamera) for a CENTER_ONLY camera, which has one zoom
// centre, (0.5, 0.5); the test repeats the sweep for each of its metering regions and passes, but the crop regions and
// the result do not depend on them.
// ---------------------------------------------------------------------------

inline constexpr int sweep_steps = 15;
// CROP_REGION_ERROR_PERCENT_DELTA of the test.
inline constexpr float similarity_tolerance = 0.05f;
// ZOOM_ERROR_MARGIN of the test: how far a region's centre may be from the array's, as a fraction of the array.
inline constexpr float centring_tolerance = 0.01f;

// The zoom of step `step` (the test's `(float) (1.0f + (maxZoom - 1.0) * i / ZOOM_STEPS)`).
inline float sweep_zoom(float max_zoom, int step)
{
    return static_cast<float>(1.0f + (static_cast<double>(max_zoom) - 1.0) * step / sweep_steps);
}

// getCropRegionForZoom at the centre of the array: the array divided by the zoom, cut to whole pixels, then the region
// from the centre by half of that size (whole pixels again), so that each side is even.
inline Rect crop_region_for_zoom(float zoom, std::int32_t width, std::int32_t height)
{
    const auto crop_width = static_cast<std::int32_t>(static_cast<float>(width) / zoom);
    const auto crop_height = static_cast<std::int32_t>(static_cast<float>(height) / zoom);
    return {width / 2 - crop_width / 2, height / 2 - crop_height / 2, 2 * (crop_width / 2), 2 * (crop_height / 2)};
}

struct SweepErrors {
    int shrinking = 0;   // a step's region did not shrink in both directions, nor stay the same
    int likeness = 0;    // the result's width or height is not within 5 percent of the request's
    int centring = 0;    // the result's centre is more than 1 percent of the array from the array's
    std::string steps;   // which steps, for a failure message
    [[nodiscard]] int total() const noexcept { return shrinking + likeness + centring; }
};

// One sweep of a camera whose active array is `array` and whose maximum digital zoom is `max_zoom` (what the HAL reads
// from the camera's description: the maximum of the zoom ratio range, as a float). The test returns at once for a
// camera that has no zoom to speak of.
inline SweepErrors digital_zoom_sweep(const CropRegion& array, float max_zoom)
{
    SweepErrors errors;
    if (std::fabs(max_zoom - 1.0f) < 0.01f) return errors;
    Rect previous{};
    for (int step = 0; step < sweep_steps; ++step) {
        const float zoom = sweep_zoom(max_zoom, step);
        const Rect asked = crop_region_for_zoom(zoom, array.width, array.height);
        const Split split = split_zoom_from_crop(asked, array, max_zoom);
        const Rect got = join_zoom_and_crop(through_the_camera(split.residual, split.ratio, max_zoom, array), split.ratio, array);
        const auto note = [&](const char* what) {
            errors.steps += "step " + std::to_string(step) + " " + what + " asked " + std::to_string(asked.width) + "x" +
                std::to_string(asked.height) + " got " + std::to_string(got.width) + "x" + std::to_string(got.height) + "; ";
        };
        if (step > 0 && !(previous == got || (previous.width > got.width && previous.height > got.height))) {
            ++errors.shrinking;
            note("did not shrink");
        }
        const auto alike = [](std::int32_t wanted, std::int32_t actual) {
            return std::fabs(static_cast<float>(actual - wanted)) <= similarity_tolerance * static_cast<float>(wanted);
        };
        if (!alike(asked.width, got.width) || !alike(asked.height, got.height)) {
            ++errors.likeness;
            note("not alike");
        }
        const float off_x = std::fabs(static_cast<float>(got.left) + static_cast<float>(got.width) / 2.0f - static_cast<float>(array.width) / 2.0f);
        const float off_y = std::fabs(static_cast<float>(got.top) + static_cast<float>(got.height) / 2.0f - static_cast<float>(array.height) / 2.0f);
        if (off_x > centring_tolerance * static_cast<float>(array.width) || off_y > centring_tolerance * static_cast<float>(array.height)) {
            ++errors.centring;
            note("not centred");
        }
        previous = got;
    }
    return errors;
}

} // namespace andarium::camera::zoom_model
