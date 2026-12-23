// SPDX-License-Identifier: GPL-2.0-or-later
// How the host's cameras become the wire's: their order, which run together,
// what the tier and the calibration allow, and the pages of the answers.

#include "calibration_store.hpp"
#include "camera_description.hpp"
#include "camera_ids.hpp"
#include "camera_plan.hpp"
#include "camera_zoom_model.hpp"
#include "front_tables.hpp"
#include "require.hpp"
#include "photo_dimensions.hpp"
#include "synthetic_camera.hpp"
#include "wire_bytes.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace uml::camera;
using namespace uml::platform;
using uml::testing::load;
using uml::testing::require;
namespace zoom = andarium::camera::zoom_model;

namespace {

struct Host {
    std::unique_ptr<SyntheticCamera> camera;
    std::vector<CameraInfo> infos;
    std::vector<std::vector<std::size_t>> sets;
    std::string model;
    explicit Host(SyntheticCameraProfile profile)
    {
        SyntheticCameraOptions options;
        options.profile = profile;
        camera = makeSyntheticCamera(options);
        infos = camera->cameras();
        sets = camera->concurrentSets();
        model = camera->hostModel();
    }
    std::vector<CameraDescription> arrange(CameraTier tier, const CalibrationStore& store = CalibrationStore(),
                                           std::function<std::uint32_t(const CameraInfo&)> orientation = {}) const
    {
        ArrangementOptions options;
        options.tier = tier;
        options.sensorOrientation = std::move(orientation);
        return arrangeCameras(infos, sets, model, store, options);
    }
};

bool bit(std::uint32_t mask, std::uint32_t index) { return (mask >> index & 1u) != 0; }

CameraColorData colorOf(std::uint32_t width, std::uint32_t height)
{
    CameraColorData data;
    data.bayer = BayerOrder::grbg;
    data.blackLevel = 64;
    data.whiteLevel = 1023;
    data.rawWidth = width;
    data.rawHeight = height;
    data.illuminant1 = 17;
    data.illuminant2 = 21;
    data.colorMatrix1 = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    data.focalLengthMillimetres = 6.9;
    data.intrinsics = {3000, 3000, 1008, 756};
    return data;
}

void testPhoneOrder()
{
    const Host host(SyntheticCameraProfile::phone);
    const auto cameras = host.arrange(CameraTier::small);
    require(cameras.size() == 4, "four cameras");
    // The wide lens, the front camera, then the other lenses: the host publishes no zoom camera.
    require(cameras[0].info.lens == CameraLensKind::wide && cameras[0].wire.lens == VIRTIO_VIDEO_CAMERA_LENS_WIDE &&
                cameras[0].wire.facing == VIRTIO_VIDEO_CAMERA_FACING_BACK,
            "camera 0 is the back wide lens");
    require(cameras[1].info.position == CameraPosition::front && cameras[1].wire.facing == VIRTIO_VIDEO_CAMERA_FACING_FRONT,
            "camera 1 is the front camera");
    require(cameras[2].info.lens == CameraLensKind::ultraWide && cameras[3].info.lens == CameraLensKind::telephoto,
            "then the ultra wide and telephoto lenses");
    for (std::uint32_t index = 0; index < cameras.size(); ++index)
        require(cameras[index].index == index && cameras[index].wire.index == index, "the index is the position");
    require(cameras[0].platformIndex == 0 && cameras[1].platformIndex == 3 && cameras[2].platformIndex == 1 &&
                cameras[3].platformIndex == 2,
            "the platform's index is kept");
    for (const auto& camera : cameras)
        require(camera.wire.lens != VIRTIO_VIDEO_CAMERA_LENS_ZOOM && camera.wire.constituent_mask == 0,
                "no camera is a zoom camera or made of others");

    // Only the wide lens runs with the front camera, as on the phone whose sets the profile has; the other lenses
    // conflict with the front camera and with each other.
    require(bit(cameras[1].wire.concurrent_mask, 0) && bit(cameras[0].wire.concurrent_mask, 1),
            "the front camera runs with the wide lens");
    for (const auto lens : {2u, 3u})
        require(bit(cameras[1].wire.conflict_mask, lens) && bit(cameras[lens].wire.conflict_mask, 1) &&
                    !bit(cameras[1].wire.concurrent_mask, lens),
                "and not with another lens");
    for (const auto [a, b] : {std::make_pair(0u, 2u), std::make_pair(0u, 3u), std::make_pair(2u, 3u)})
        require(bit(cameras[a].wire.conflict_mask, b) && bit(cameras[b].wire.conflict_mask, a), "two back lenses conflict");
    for (const auto& camera : cameras)
        require((camera.wire.conflict_mask & camera.wire.concurrent_mask) == 0 && !bit(camera.wire.conflict_mask, camera.index) &&
                    !bit(camera.wire.concurrent_mask, camera.index),
                "a camera is not its own neighbour, and a pair is one or the other");

    // The flags follow the camera.
    for (const auto lens : {0u, 2u, 3u})
        require((cameras[lens].wire.flags & VIRTIO_VIDEO_CAMERA_F_ZOOM) && (cameras[lens].wire.flags & VIRTIO_VIDEO_CAMERA_F_MANUAL_EXPOSURE) &&
                    (cameras[lens].wire.flags & VIRTIO_VIDEO_CAMERA_F_AUTOFOCUS),
                "a lens zooms, has manual exposure and focuses");
    require(!(cameras[1].wire.flags & VIRTIO_VIDEO_CAMERA_F_AUTOFOCUS), "the front camera does not focus");
    // Each lens zooms from 1.0, its own full field of view, up to the zoom the host states for it.
    require(cameras[0].wire.zoom_min_q16 == 65536 && cameras[0].wire.zoom_max_q16 == 6 * 65536, "the wide lens: 1 to 6");
    require(cameras[2].wire.zoom_min_q16 == 65536 && cameras[2].wire.zoom_max_q16 == 3 * 65536, "the ultra wide lens: 1 to 3");
    require(cameras[3].wire.zoom_min_q16 == 65536 && cameras[3].wire.zoom_max_q16 == 3 * 65536, "the telephoto lens: 1 to 3");
    require(cameras[0].wire.num_switch_overs == 0 && cameras[2].wire.num_switch_overs == 0 && cameras[3].wire.num_switch_overs == 0,
            "no lens switches to another");
    require(cameras[0].wire.sensor_orientation == 90 && cameras[1].wire.sensor_orientation == 270, "the sensor orientation");
    require(cameras[0].wire.focal_length_um > 0 && cameras[0].wire.sensor_width_um > 0, "the optics are stated");
    // A wider field of view gives a shorter focal length on the same sensor size.
    require(cameras[2].wire.focal_length_um < cameras[0].wire.focal_length_um &&
                cameras[3].wire.focal_length_um > cameras[0].wire.focal_length_um,
            "ultra wide is shorter, telephoto longer");
}

// A host lists its zoom cameras (virtual devices that switch between lenses), and the device publishes none: the wire
// is the same as without it, whatever sets name it.
void testAZoomCameraIsNotPublished()
{
    const Host phone(SyntheticCameraProfile::phone);
    CameraInfo triple = phone.infos[0];
    triple.identifier = "synthetic-back-triple";
    triple.lens = CameraLensKind::zoom;
    triple.zoomMinimum = 0.5f;
    triple.zoomMaximum = 123.75f;
    triple.switchOvers = {1.0f, 3.0f};
    triple.constituents = {phone.infos[1].identifier, phone.infos[0].identifier, phone.infos[2].identifier};
    triple.manualExposure = triple.manualFocus = triple.manualWhiteBalance = false;
    triple.rawStills = false;
    // The platform's order puts the zoom camera first of the back cameras; its set names the front camera too.
    std::vector<CameraInfo> listed {triple};
    listed.insert(listed.end(), phone.infos.begin(), phone.infos.end());
    const std::vector<std::vector<std::size_t>> sets {{0, 4}, {1, 4}};

    const auto cameras = arrangeCameras(listed, sets, phone.model, CalibrationStore(), {});
    const auto without = phone.arrange(CameraTier::small);
    require(cameras.size() == without.size() && cameras.size() == 4, "the same four cameras");
    for (std::size_t index = 0; index < cameras.size(); ++index) {
        require(cameras[index].info.identifier == without[index].info.identifier && cameras[index].info.lens != CameraLensKind::zoom &&
                    cameras[index].wire.lens != VIRTIO_VIDEO_CAMERA_LENS_ZOOM && cameras[index].wire.constituent_mask == 0,
                "in the same order, none of them the zoom camera");
        require(cameras[index].platformIndex == without[index].platformIndex + 1, "the platform's index counts the zoom camera");
        require(cameras[index].wire.zoom_min_q16 == without[index].wire.zoom_min_q16 &&
                    cameras[index].wire.zoom_max_q16 == without[index].wire.zoom_max_q16,
                "with the lens's own range");
    }
    require(bit(cameras[0].wire.concurrent_mask, 1) && bit(cameras[1].wire.concurrent_mask, 0),
            "the wide lens runs with the front camera, as the platform's set says");
    require(cameras[1].wire.conflict_mask == (1u << 2 | 1u << 3), "and the front camera conflicts with no zoom camera, only the other lenses");

    // The zoom camera alone is no camera, and a host with one lens and a virtual device publishes the lens.
    const auto only = arrangeCameras(std::vector<CameraInfo> {triple}, {}, phone.model, CalibrationStore(), {});
    require(only.empty(), "a virtual device is not published for want of a lens");
    const auto lensAndZoom = arrangeCameras(std::vector<CameraInfo> {triple, phone.infos[1]}, {}, phone.model, CalibrationStore(), {});
    require(lensAndZoom.size() == 1 && lensAndZoom[0].info.lens == CameraLensKind::ultraWide && lensAndZoom[0].index == 0 &&
                lensAndZoom[0].platformIndex == 1,
            "the one lens is the primary back camera, whichever it is");
}

// Android requires every camera's zoom ratio range to hold 1.0, and a single lens's 1.0 is its own full field of view:
// a client that rebinds a camera re-applies the ratio 1.0, so a lens whose range starts above it fails the client, and one
// whose range starts below it (an ultra wide stated as 0.5) opens at a crop of its own view. Every published camera is a
// single lens, so every range starts at 1.0.
void testEveryZoomRangeHoldsOne()
{
    for (const auto profile : {SyntheticCameraProfile::phone, SyntheticCameraProfile::tablet,
                               SyntheticCameraProfile::tabletDualFront, SyntheticCameraProfile::laptop}) {
        const Host host(profile);
        for (const auto tier : {CameraTier::small, CameraTier::large})
            for (const auto& camera : host.arrange(tier)) {
                require(camera.wire.zoom_min_q16 <= 65536 && camera.wire.zoom_max_q16 >= 65536,
                        "every described camera's zoom range holds 1.0");
                require(camera.wire.zoom_min_q16 == 65536, "a single lens's widest view is its ratio 1.0");
            }
    }
}

void testOtherHosts()
{
    const Host tablet(SyntheticCameraProfile::tablet);
    const auto cameras = tablet.arrange(CameraTier::small);
    require(cameras.size() == 2 && cameras[0].info.position == CameraPosition::back &&
                cameras[0].wire.lens == VIRTIO_VIDEO_CAMERA_LENS_WIDE && cameras[1].info.position == CameraPosition::front,
            "a tablet's back wide camera is camera 0, the front camera 1");
    require(bit(cameras[0].wire.concurrent_mask, 1) && bit(cameras[1].wire.concurrent_mask, 0), "they run together");
    require(cameras[0].wire.constituent_mask == 0 && cameras[0].wire.conflict_mask == 0, "and nothing conflicts");

    const Host laptop(SyntheticCameraProfile::laptop);
    const auto only = laptop.arrange(CameraTier::large);
    require(only.size() == 1 && only[0].wire.facing == VIRTIO_VIDEO_CAMERA_FACING_FRONT, "a laptop has one front camera");
    require(only[0].wire.concurrent_mask == 0 && only[0].wire.conflict_mask == 0, "alone");

    // The application states the sensor orientation when it knows better.
    const auto stated = tablet.arrange(CameraTier::small, CalibrationStore(), [](const CameraInfo& info) {
        return info.position == CameraPosition::front ? 180u : 0u;
    });
    require(stated[0].sensorOrientation == 0 && stated[0].wire.sensor_orientation == 0 && stated[1].wire.sensor_orientation == 180,
            "the application's orientation");

    // No cameras at all is a valid, empty device.
    require(arrangeCameras({}, {}, "none", CalibrationStore(), {}).empty(), "no cameras");

    // More than the wire holds are cut off, back cameras first.
    std::vector<CameraInfo> many;
    CameraInfo wide = tablet.infos[0];
    many.push_back(wide);
    for (int index = 0; index < 12; ++index) {
        CameraInfo external = tablet.infos[1];
        external.identifier = "external-" + std::to_string(index);
        external.position = CameraPosition::external;
        external.lens = CameraLensKind::external;
        many.push_back(external);
    }
    const auto capped = arrangeCameras(many, {}, "many", CalibrationStore(), {});
    require(capped.size() == VIRTIO_VIDEO_CAMERA_MAX_CAMERAS && capped[0].info.position == CameraPosition::back &&
                capped[1].wire.facing == VIRTIO_VIDEO_CAMERA_FACING_EXTERNAL,
            "at most eight cameras, the back one first");
}

void testTiers()
{
    const Host phone(SyntheticCameraProfile::phone);
    const auto small = phone.arrange(CameraTier::small);
    const auto large = phone.arrange(CameraTier::large);
    // The wide lens takes 48 MP stills only in the large tier.
    require(small[0].jpegSizes.front() == CameraStillSize {4032, 3024}, "12 MP at most in the small tier");
    require(large[0].jpegSizes.front() == CameraStillSize {8064, 6048}, "48 MP in the large tier");
    const auto largest = [](const CameraDescription& camera) {
        std::uint32_t width = 0, height = 0;
        for (const auto& mode : camera.video) {
            width = std::max(width, mode.width);
            height = std::max(height, mode.height);
        }
        return std::make_pair(width, height);
    };
    require(largest(small[0]) == std::make_pair(1920u, 1080u), "1080p video at most in the small tier");
    require(largest(large[0]) == std::make_pair(3840u, 2160u), "4K video in the large tier");
    // Every host is given the small tier for now, whatever its GPU budget: the cap is one constant, and the
    // tier the budget would earn is still the large one at 1 GiB.
    require(largestOfferedTier == CameraTier::small, "the cap");
    for (const std::uint64_t budget : {std::uint64_t {0}, (1ull << 30) - 1, 1ull << 30, 4ull << 30, ~std::uint64_t {0}})
        require(cameraTierForBudget(budget) == CameraTier::small, "every host composes the small tier");
    require(limitsOf(CameraTier::small).buffers == 4 && limitsOf(CameraTier::large).buffers == 6, "buffers");

    // The sizes include the usual ones the device scales to, never above the camera's own.
    const auto& modes = small[0].video;
    for (const auto size : {std::make_pair(1280u, 720u), std::make_pair(640u, 480u), std::make_pair(320u, 240u),
                            std::make_pair(176u, 144u)})
        require(std::any_of(modes.begin(), modes.end(), [&](const auto& mode) { return mode.width == size.first && mode.height == size.second; }),
                "a standard size is offered");
    for (const auto& mode : modes)
        require(mode.width % 2 == 0 && mode.height % 2 == 0 && mode.minimumFrameRate >= 1 && mode.maximumFrameRate >= mode.minimumFrameRate,
                "sizes are even and have a rate");
    for (std::size_t index = 1; index < modes.size(); ++index)
        require(std::uint64_t(modes[index - 1].width) * modes[index - 1].height >= std::uint64_t(modes[index].width) * modes[index].height,
                "largest first");
}

// An iPad mini's back camera as the platform reports it: the photo sizes belong to the format a camera runs in.
CameraInfo tabletCamera()
{
    CameraInfo info;
    info.identifier = "tablet-back";
    info.position = CameraPosition::back;
    info.lens = CameraLensKind::wide;
    info.captureFormats = {
        {1440, 1080, {{1, 30}}, {{1440, 1080}, {2016, 1512}}, true, true},
        {1920, 1440, {{1, 30}}, {{1920, 1440}, {4032, 3024}}, true, true},
        {4032, 3024, {{1, 30}}, {{4032, 3024}, {4224, 2376}}, true, false},
        {1920, 1080, {{1, 60}}, {{1920, 1080}, {2016, 1134}}, true, true},
    };
    for (const auto& format : info.captureFormats)
        info.videoFormats.push_back({format.width, format.height, 1, std::uint32_t(format.frameRates.front().maximum), format.multiCamera});
    // Every size some format makes, as the platform lists them.
    info.stillSizes = {{4032, 3024}, {2016, 1512}, {1920, 1440}, {1920, 1080}, {1440, 1080}, {2016, 1134}};
    return info;
}

std::uint32_t fastestRate(const CameraDescription& camera)
{
    std::uint32_t rate = 0;
    for (const auto& mode : camera.video) rate = std::max(rate, mode.maximumFrameRate);
    return rate;
}

ArrangementOptions optionsOf(CameraTier tier)
{
    ArrangementOptions options;
    options.tier = tier;
    return options;
}

// What a camera is offered is derived from its anchor, the one format it runs in: the sizes that format makes, the
// video sizes inside it and its rates up to the cap, so every offered run starts and every offered still is made.
void testOfferedStillsFollowTheAnchor()
{
    const std::vector<CameraInfo> infos {tabletCamera()};
    const auto cameras = arrangeCameras(infos, {}, "tablet", CalibrationStore(), {});
    require(cameras.size() == 1);
    const auto& camera = cameras[0];
    require(camera.anchor == std::optional<std::size_t>(1), "the 1920x1440 format: it makes the 12 MP photo and is smaller than the other that does");
    require(camera.jpegSizes == std::vector<CameraStillSize>({{4032, 3024}, {1920, 1440}}),
            "the sizes the 1920x1440 format makes: not 4224x2376, which only the 12 MP video format lists");
    require(camera.info.stillSizes == camera.jpegSizes, "the camera's own list is the offer");
    require(fastestRate(camera) == 30, "no stream above 30 fps: the cap, and the anchor's own");
    require(!camera.video.empty() && camera.video.front().width == 1920 && camera.video.front().height == 1080, "1080p video at most");
    // The offer holds for what remains: arranging the arranged camera changes nothing.
    const std::vector<CameraInfo> again {camera.info};
    const auto second = arrangeCameras(again, {}, "tablet", CalibrationStore(), {});
    require(second[0].jpegSizes == camera.jpegSizes && fastestRate(second[0]) == 30 && second[0].anchor == camera.anchor, "stable");
    // The guest's cap bounds the offer: the small tier's 12 MP, the large tier's 48 MP.
    require(arrangeCameras(infos, {}, "tablet", CalibrationStore(), optionsOf(CameraTier::large))[0].jpegSizes.front() ==
                CameraStillSize({4032, 3024}),
            "a camera that lists no 48 MP offers none");
}

// A camera that runs in an anchor is stated up to the zoom the system recommends for that format, and up to the
// platform's own limit where the format has none; every range holds 1.0.
void testZoomFollowsTheAnchorsRecommendation()
{
    // The tablet camera's anchor is its format 1 (testOfferedStillsFollowTheAnchor); the other formats advise otherwise.
    const auto advised = [](float anchorsAdvice, float othersAdvice) {
        auto info = tabletCamera();
        info.zoomMinimum = 1.0f;
        info.zoomMaximum = 123.75f;
        for (auto& format : info.captureFormats) format.recommendedZoomMaximum = othersAdvice;
        info.captureFormats[1].recommendedZoomMaximum = anchorsAdvice;
        const auto cameras = arrangeCameras(std::vector<CameraInfo> {info}, {}, "tablet", CalibrationStore(), {});
        require(cameras.size() == 1 && cameras[0].anchor == std::optional<std::size_t>(1), "the camera runs in its format 1");
        require(cameras[0].info.zoomMinimum == 1.0f, "from 1.0");
        return std::make_pair(cameras[0].wire.zoom_min_q16, cameras[0].wire.zoom_max_q16);
    };
    constexpr std::uint32_t one = 65536;
    require(advised(6.0f, 2.0f) == std::make_pair(one, 6 * one), "the anchor's recommended maximum, whatever the other formats say");
    require(advised(3.0f, 0.0f) == std::make_pair(one, 3 * one), "a recommendation under the platform's own limit");
    require(advised(200.0f, 0.0f).second == 200 * one, "one over it is the system's word for the format");
    require(advised(0.0f, 5.0f) == std::make_pair(one, std::uint32_t(123.75f * 65536.0f)),
            "no recommendation for the anchor: the platform's own maximum, whatever the other formats say");
    const auto below = advised(0.5f, 0.0f);
    require(below.first <= one && below.second >= one, "a recommendation under 1.0 still leaves a range that holds 1.0");
    require(below.second == one, "which is no zoom at all");

    // No recommendation (a front camera): the format the camera runs in states its own maximum, which is below the
    // device's largest over all its formats (128.875 on the phone, of which the format delivers 94.5). It is never
    // above the device's, and the range holds 1.0.
    const auto own = [](float anchorsMaximum, float othersMaximum, float deviceMaximum) {
        auto info = tabletCamera();
        info.zoomMinimum = 1.0f;
        info.zoomMaximum = deviceMaximum;
        for (auto& format : info.captureFormats) format.maximumZoom = othersMaximum;
        info.captureFormats[1].maximumZoom = anchorsMaximum;
        const auto cameras = arrangeCameras(std::vector<CameraInfo> {info}, {}, "phone", CalibrationStore(), {});
        require(cameras.size() == 1 && cameras[0].anchor == std::optional<std::size_t>(1), "the camera runs in its format 1");
        return std::make_pair(cameras[0].wire.zoom_min_q16, cameras[0].wire.zoom_max_q16);
    };
    require(own(94.5f, 128.875f, 128.875f) == std::make_pair(one, std::uint32_t(94.5f * 65536.0f)),
            "no recommendation: the anchor's own maximum, below the device's, whatever the other formats deliver");
    require(own(0.0f, 94.5f, 128.875f) == std::make_pair(one, std::uint32_t(128.875f * 65536.0f)),
            "a format that states none leaves the device's maximum");
    require(own(200.0f, 0.0f, 128.875f).second == std::uint32_t(128.875f * 65536.0f), "and the device's maximum is the ceiling");
    require(own(0.5f, 0.0f, 128.875f) == std::make_pair(one, one), "a maximum under 1.0 still leaves a range that holds 1.0");
    // A recommendation wins over the format's own maximum, as it does for the back lenses.
    auto lens = tabletCamera();
    lens.zoomMinimum = 1.0f;
    lens.zoomMaximum = 123.75f;
    for (auto& format : lens.captureFormats) format.maximumZoom = 94.5f;
    lens.captureFormats[1].recommendedZoomMaximum = 6.0f;
    const auto recommended = arrangeCameras(std::vector<CameraInfo> {lens}, {}, "phone", CalibrationStore(), {});
    require(recommended[0].wire.zoom_max_q16 == 6 * one, "a recommendation is the maximum, whatever the format delivers");
}

// A camera is stated with the sensitivity and the exposure time of the format it runs in: a device raises for a value
// that only another of its formats takes, so the range over all its formats is no range of the camera's.
void testTheExposureRangeIsTheAnchorsOwn()
{
    const auto arranged = [](auto&& shape) {
        auto info = tabletCamera();
        info.isoMinimum = 25;
        info.isoMaximum = 6400;
        info.exposureMinimumNanoseconds = 13'000;
        info.exposureMaximumNanoseconds = 2'000'000'000;
        for (auto& format : info.captureFormats) {
            format.isoMinimum = 25;
            format.isoMaximum = 6400;
            format.exposureMinimumNanoseconds = 13'000;
            format.exposureMaximumNanoseconds = 2'000'000'000;
        }
        shape(info.captureFormats[1]);
        const auto cameras = arrangeCameras(std::vector<CameraInfo> {info}, {}, "tablet", CalibrationStore(), {});
        require(cameras.size() == 1 && cameras[0].anchor == std::optional<std::size_t>(1), "the camera runs in its format 1");
        return cameras[0];
    };
    const auto own = arranged([](CameraCaptureFormat& format) {
        format.isoMinimum = 55;
        format.isoMaximum = 5280;
        format.exposureMinimumNanoseconds = 23'000;
        format.exposureMaximumNanoseconds = 1'000'000'000;
    });
    require(own.info.isoMinimum == 55 && own.info.isoMaximum == 5280, "the sensitivity range is the anchor's");
    require(own.info.exposureMinimumNanoseconds == 23'000 && own.info.exposureMaximumNanoseconds == 1'000'000'000,
            "and so is the exposure time's");
    require(own.wire.iso_min == 55 && own.wire.iso_max == 5280 && own.wire.exposure_min_ns == 23'000 &&
                own.wire.exposure_max_ns == 1'000'000'000,
            "which is what the guest is told");
    // A format that states none, or an inverted range, leaves the device's own.
    const auto none = arranged([](CameraCaptureFormat& format) {
        format.isoMinimum = format.isoMaximum = 0;
        format.exposureMinimumNanoseconds = format.exposureMaximumNanoseconds = 0;
    });
    require(none.info.isoMinimum == 25 && none.info.isoMaximum == 6400 && none.info.exposureMinimumNanoseconds == 13'000 &&
                none.info.exposureMaximumNanoseconds == 2'000'000'000,
            "a format that states no range leaves the device's");
    const auto inverted = arranged([](CameraCaptureFormat& format) {
        format.isoMinimum = 5280;
        format.isoMaximum = 55;
        format.exposureMinimumNanoseconds = 1'000'000'000;
        format.exposureMaximumNanoseconds = 23'000;
    });
    require(inverted.info.isoMinimum == 25 && inverted.info.isoMaximum == 6400 && inverted.info.exposureMinimumNanoseconds == 13'000 &&
                inverted.info.exposureMaximumNanoseconds == 2'000'000'000,
            "and so does an inverted one");
    // Each range is taken alone.
    const auto sensitivityOnly = arranged([](CameraCaptureFormat& format) {
        format.isoMinimum = 55;
        format.isoMaximum = 5280;
        format.exposureMinimumNanoseconds = format.exposureMaximumNanoseconds = 0;
    });
    require(sensitivityOnly.info.isoMaximum == 5280 && sensitivityOnly.info.exposureMaximumNanoseconds == 2'000'000'000,
            "a format that states its sensitivities and no times is stated by those");
}

// The reserve holds for what the platform delivers: for every stream a tier offers, at every rate, the format a
// camera runs in delivers a frame the capture pools were counted for.
void testTheFramesAnAnchorDeliversNeverExceedTheReservesBuffer()
{
    // A camera whose only 12 MP format is square, and which has a 1080p format that makes none: a 1080p stream from the
    // square one would be delivered 1920x1920, more than a buffer of the reserve holds, so no size that large is offered.
    CameraInfo square;
    square.identifier = "square";
    square.captureFormats = {
        {1920, 1920, {{1, 30}}, {{4032, 3024}}, true, true},
        {1920, 1080, {{1, 60}}, {{1920, 1080}}, true, true},
    };
    for (const auto& format : square.captureFormats)
        square.videoFormats.push_back({format.width, format.height, 1, std::uint32_t(format.frameRates.front().maximum), true});
    square.stillSizes = {{4032, 3024}, {1920, 1080}};
    for (const auto tier : {CameraTier::small, CameraTier::large}) {
        const auto limits = limitsOf(tier);
        for (const auto& info : {tabletCamera(), square}) {
            const auto cameras = arrangeCameras(std::vector<CameraInfo> {info}, {}, "tablet", CalibrationStore(), optionsOf(tier));
            require(cameras.size() == 1 && !cameras[0].video.empty() && cameras[0].anchor);
            const auto& anchor = info.captureFormats[*cameras[0].anchor];
            for (const auto& mode : cameras[0].video) {
                const auto delivered = deliveredFrameSize(anchor.width, anchor.height, mode.width, mode.height);
                require(deliveredFrameBytes(anchor, mode.width, mode.height, captureRowAlignment) <= maximumDeliveredFrameBytes(limits),
                        "the capture buffer of an offered stream is within the one the reserve counts");
                require(alignedFrameBytes(delivered.width, delivered.height) <= maximumDeliveredFrameBytes(limits),
                        "by the reserve's own function");
            }
        }
    }
    require(maximumDeliveredFrameBytes(limitsOf(CameraTier::small)) == 4'423'680 &&
                deliveredFrameBytes(tabletCamera().captureFormats[1], 1920, 1080, 0) == 1920ull * 1440 * 3 / 2,
            "and the iPad mini's 4:3 format at 1080p is 4,147,200 bytes in 4,423,680 of buffer");
    // 1802x1534 delivers 1802x1534 to every stream: 4,146,402 bytes tightly packed, under the old bound, but 4,712,448
    // in 256-byte rows, which the reserve does not count. A camera that has only it is not offered.
    CameraInfo odd;
    odd.identifier = "odd";
    odd.captureFormats = {{1802, 1534, {{1, 30}}, {{4032, 3024}}, true, true}};
    odd.videoFormats.push_back({1802, 1534, 1, 30, true});
    odd.stillSizes = {{4032, 3024}};
    require(arrangeCameras(std::vector<CameraInfo> {odd}, {}, "tablet", CalibrationStore(), optionsOf(CameraTier::small)).empty(),
            "a camera whose only format delivers more than the reserve counts is not offered");
}

// A camera runs with others only when the formats a multi-camera session takes offer as much as its best format.
void testAConcurrentCameraKeepsItsOfferOrRunsAlone()
{
    CameraInfo other = tabletCamera();
    other.identifier = "tablet-front";
    other.position = CameraPosition::front;
    const std::vector<std::vector<std::size_t>> together {{0, 1}};

    // The 12 MP-making format takes a multi-camera session too: the camera runs with the other and offers what it did.
    const std::vector<CameraInfo> both {tabletCamera(), other};
    const auto joined = arrangeCameras(both, together, "tablet", CalibrationStore(), {});
    require(joined[0].anchor == std::optional<std::size_t>(1) && joined[0].jpegSizes.front() == CameraStillSize({4032, 3024}) &&
                !joined[0].concurrencyDropped && bit(joined[0].wire.concurrent_mask, 1) && bit(joined[1].wire.concurrent_mask, 0),
            "they run together, in the anchor they have alone");

    // It does not: the best offer is a format no multi-camera session takes. The camera keeps the whole offer and runs
    // alone; the other camera, which would, conflicts with it.
    auto lonely = tabletCamera();
    lonely.captureFormats[1].multiCamera = false;
    const std::vector<CameraInfo> dropped {lonely, other};
    const auto apart = arrangeCameras(dropped, together, "tablet", CalibrationStore(), {});
    require(apart[0].anchor == std::optional<std::size_t>(1) && apart[0].jpegSizes.front() == CameraStillSize({4032, 3024}) &&
                apart[0].concurrencyDropped,
            "alone it offers its 12 MP photo, as it always did");
    require(!bit(apart[0].wire.concurrent_mask, 1) && bit(apart[0].wire.conflict_mask, 1) && !bit(apart[1].wire.concurrent_mask, 0) &&
                bit(apart[1].wire.conflict_mask, 0) && !apart[1].concurrencyDropped,
            "and conflicts with the other camera, which keeps its own offer");
    require(!anchorSummary(apart[0]).empty() && anchorSummary(apart[0]).find("not concurrent") != std::string::npos &&
                anchorSummary(apart[1]).find("not concurrent") == std::string::npos,
            "and the log line says so for that camera only");

    // A camera with no multi-camera format at all is no worse off than one whose formats offer less.
    auto none = tabletCamera();
    for (auto& format : none.captureFormats) format.multiCamera = false;
    require(arrangeCameras(std::vector<CameraInfo> {none, other}, together, "tablet", CalibrationStore(), {})[0].concurrencyDropped,
            "no multi-camera format: not concurrent");
    // A multi-camera format that offers as much (here the same 12 MP, in a larger format) keeps the camera concurrent.
    auto equal = tabletCamera();
    equal.captureFormats[1].multiCamera = false;
    equal.captureFormats[2].multiCamera = true;
    const auto kept = arrangeCameras(std::vector<CameraInfo> {equal, other}, together, "tablet", CalibrationStore(), {});
    require(!kept[0].concurrencyDropped && kept[0].anchor == std::optional<std::size_t>(2) && bit(kept[0].wire.concurrent_mask, 1),
            "a multi-camera format offering as much on the first three keys keeps concurrency, and anchors there");
}

// The iPhone 15 Pro Max as discovery lists it: three virtual cameras (triple, dual wide, dual), the three single
// lenses and the front camera, and the multi-camera sets AVFoundation names for them: the dual camera and the wide
// lens each with the front camera, and the dual wide camera with the front camera. No set holds the ultra wide or
// the telephoto lens, nor two single lenses.
std::vector<CameraInfo> proMaxCameras()
{
    const auto make = [](const char* identifier, CameraPosition position, CameraLensKind lens) {
        CameraInfo info = tabletCamera();
        info.identifier = identifier;
        info.position = position;
        info.lens = lens;
        return info;
    };
    return {make("triple", CameraPosition::back, CameraLensKind::zoom),     make("dual-wide", CameraPosition::back, CameraLensKind::zoom),
            make("dual", CameraPosition::back, CameraLensKind::zoom),       make("wide", CameraPosition::back, CameraLensKind::wide),
            make("ultra-wide", CameraPosition::back, CameraLensKind::ultraWide), make("telephoto", CameraPosition::back, CameraLensKind::telephoto),
            make("front", CameraPosition::front, CameraLensKind::wide)};
}

// What the image's HAL announces from the wire's masks (camera_ids.hpp): the largest sets of cameras in which each two
// run together, by wire index.
std::vector<std::vector<std::uint32_t>> halSetsOf(const std::vector<CameraDescription>& cameras)
{
    std::vector<andarium::camera::Concurrency> concurrency;
    for (const auto& camera : cameras)
        concurrency.push_back({camera.index, camera.index, camera.wire.concurrent_mask, camera.wire.conflict_mask});
    return andarium::camera::concurrent_sets(concurrency);
}

using Sets = std::vector<std::vector<std::uint32_t>>;

// The guest takes every group of cameras in which each two are told to run together as one it may run at once, and the
// device runs `concurrentCameras` at once: it refuses a third. So no group the guest is told is larger, whatever the
// platform lists; of the pairs a set names, the primary back camera with the front camera is kept first, then the
// other pairs with the front camera.
void testTheGuestIsToldNoMoreThanTheDeviceRuns()
{
    const auto infos = proMaxCameras();
    const auto arrange = [&](std::vector<std::vector<std::size_t>> sets, std::vector<CameraInfo> from = {}) {
        if (from.empty()) from = infos;
        return arrangeCameras(from, sets, "phone", CalibrationStore(), {});
    };
    const auto check = [&](const std::vector<CameraDescription>& cameras) {
        for (const auto& set : halSetsOf(cameras))
            require(set.size() <= concurrentCameras, "no more cameras are told to run together than the device runs");
        for (const auto& camera : cameras)
            for (const auto& other : cameras) {
                if (camera.index == other.index) continue;
                const bool together = bit(camera.wire.concurrent_mask, other.index);
                require(together == bit(other.wire.concurrent_mask, camera.index) && together != bit(camera.wire.conflict_mask, other.index) &&
                            bit(camera.wire.conflict_mask, other.index) == bit(other.wire.conflict_mask, camera.index),
                        "a pair is told as one or the other, the same from both cameras");
            }
    };

    // The phone's platform lists the wide, ultra wide and telephoto lenses and the front camera as one set (every pair
    // of them runs together). The guest is told two at once: the wide lens and the front camera, and the front camera
    // with each other lens; the lenses conflict with each other.
    const auto all = arrange({{3, 4, 5, 6}});
    require(all.size() == 4 && all[0].info.identifier == "wide" && all[1].info.identifier == "front" &&
                all[2].info.identifier == "ultra-wide" && all[3].info.identifier == "telephoto",
            "wide, front, ultra wide, telephoto");
    check(all);
    require(halSetsOf(all) == Sets({{0, 1}, {1, 2}, {1, 3}}), "the wide lens and the front camera, the front camera and each other lens");
    for (const auto [a, b] : {std::make_pair(0u, 2u), std::make_pair(0u, 3u), std::make_pair(2u, 3u)})
        require(bit(all[a].wire.conflict_mask, b) && bit(all[b].wire.conflict_mask, a), "the lenses conflict with each other");

    // The log says which pairs the guest is told and the sets they come from.
    const std::vector<std::vector<std::size_t>> allSets {{3, 4, 5, 6}};
    require(concurrencySummary(all, allSets) ==
                "Camera: runs together: 0+1, 1+2, 1+3 (the device runs 2 cameras at once); the platform's multi-camera sets: {3 4 5 6}",
            "the log names the pairs and the platform's sets");
    require(concurrencySummary(arrange({}), {}) ==
                "Camera: runs together: none (the device runs 2 cameras at once); the platform's multi-camera sets: none",
            "and says when there are none");

    // Pairs listed one by one, in any order, are the same host.
    const auto paired = arrange({{4, 5}, {3, 5}, {5, 6}, {4, 6}, {3, 4}, {3, 6}});
    check(paired);
    require(halSetsOf(paired) == halSetsOf(all), "pairs of a set are the set");

    // A platform that lists the wide lens with the front camera and nothing else: the one pair.
    const auto probed = arrange({{2, 6}, {3, 6}, {1, 6}});
    check(probed);
    require(halSetsOf(probed) == Sets({{0, 1}}), "the wide lens and the front camera alone");
    for (const std::uint32_t lens : {2u, 3u})
        for (std::uint32_t other = 0; other < 4; ++other)
            if (other != lens) require(bit(probed[lens].wire.conflict_mask, other), "a lens no set names conflicts with every camera");

    // No set names the primary back camera: the front camera keeps the pairs it has.
    const auto frontOnly = arrange({{4, 6}, {5, 6}});
    check(frontOnly);
    require(halSetsOf(frontOnly) == Sets({{1, 2}, {1, 3}}), "the front camera with the lenses a set names");

    // A host with no front camera: its back cameras pair in wire order, and no group is larger than the device runs.
    const auto back = arrange({{0, 1, 2}}, {infos[3], infos[4], infos[5]});
    check(back);
    require(halSetsOf(back) == Sets({{0, 1}, {0, 2}}), "back cameras alone pair with the first");
}

// The session is told the anchors by the platform's camera index, not the wire's: the front camera is wire camera 1
// whatever place the platform lists it in.
void testAnchorsAreNamedByThePlatformsCameraIndex()
{
    CameraInfo front = tabletCamera();
    front.identifier = "tablet-front";
    front.position = CameraPosition::front;
    // Its own anchor: the 1080p format alone (a front camera's 12 MP photos are above its still limit).
    front.captureFormats.erase(front.captureFormats.begin(), front.captureFormats.begin() + 3);
    CameraInfo noFormats = tabletCamera();
    noFormats.identifier = "plain";
    noFormats.position = CameraPosition::external;
    noFormats.lens = CameraLensKind::external;
    noFormats.captureFormats.clear();
    // The platform lists the front camera first, then a camera with no formats, then the back camera.
    const std::vector<CameraInfo> infos {front, noFormats, tabletCamera()};
    const auto cameras = arrangeCameras(infos, {}, "tablet", CalibrationStore(), {});
    require(cameras.size() == 3 && cameras[0].platformIndex == 2 && cameras[1].platformIndex == 0 && cameras[2].platformIndex == 1,
            "the wire's order is the back camera, the front camera, the others");
    const auto anchors = anchorsByPlatformCamera(cameras, infos.size());
    require(anchors.size() == 3 && anchors[2] == cameras[0].anchor && anchors[0] == cameras[1].anchor && !anchors[1] &&
                anchors[2] == std::optional<std::size_t>(1) && anchors[0] == std::optional<std::size_t>(0),
            "each anchor is at its camera's platform index; a camera with no formats has none");
    require(anchorsByPlatformCamera({}, 2) == std::vector<std::optional<std::size_t>>(2), "no cameras, no anchors");
}

// A camera none of whose formats carries a stream is not offered, and the rest are numbered without it.
void testACameraWithoutAnAnchorIsNotOffered()
{
    CameraInfo broken = tabletCamera();
    broken.identifier = "broken";
    for (auto& format : broken.captureFormats) format.frameRates = {{7.5, 7.9}};
    CameraInfo front = tabletCamera();
    front.identifier = "tablet-front";
    front.position = CameraPosition::front;
    const auto cameras = arrangeCameras(std::vector<CameraInfo> {broken, front}, {}, "tablet", CalibrationStore(), {});
    require(cameras.size() == 1 && cameras[0].info.identifier == "tablet-front" && cameras[0].index == 0 && cameras[0].platformIndex == 1,
            "only the camera with an anchor, as camera 0 with its platform index");
}

// A host with one format per camera states its sizes and nothing else: they are all offered up to the cap.
void testHostsWithoutCaptureFormatsOfferTheirSizesUpToTheCap()
{
    auto info = tabletCamera();
    info.captureFormats.clear();
    info.stillSizes = {{4032, 3024}, {8064, 6048}, {640, 480}};
    const auto cameras = arrangeCameras(std::vector<CameraInfo> {info}, {}, "plain", CalibrationStore(), {});
    require(cameras[0].jpegSizes == std::vector<CameraStillSize>({{4032, 3024}, {640, 480}}), "the sizes under the cap");
    require(fastestRate(cameras[0]) == 60 && !cameras[0].anchor, "and every rate, with no anchor");
}

void testRawNeedsCalibration()
{
    const Host phone(SyntheticCameraProfile::phone);
    CalibrationStore store;
    auto cameras = phone.arrange(CameraTier::small, store);
    for (const auto& camera : cameras)
        require(!camera.raw() && !(camera.wire.flags & VIRTIO_VIDEO_CAMERA_F_RAW) && camera.wire.bayer_order == VIRTIO_VIDEO_CAMERA_BAYER_NONE,
                "no RAW without calibration");

    const auto key = CalibrationStore::lensKey(phone.infos[0]);
    require(store.save(phone.model, key, colorOf(2016, 1512)), "calibrate the wide lens");
    cameras = phone.arrange(CameraTier::small, store);
    require(cameras[0].raw() && (cameras[0].wire.flags & VIRTIO_VIDEO_CAMERA_F_RAW) &&
                cameras[0].wire.bayer_order == VIRTIO_VIDEO_CAMERA_BAYER_GRBG && cameras[0].wire.raw_width == 2016 &&
                cameras[0].wire.raw_height == 1512 && cameras[0].wire.black_level == 64 && cameras[0].wire.white_level == 1023,
            "a calibrated lens has RAW");
    require(cameras[0].wire.color_matrix1_q16[0] == 65536 && cameras[0].wire.reference_illuminant1 == 17, "with its colour data");
    require(cameras[0].wire.focal_length_um == 6900, "and the focal length the still revealed");
    require(!cameras[2].raw() && !cameras[3].raw(), "another lens has none");

    // Data that cannot describe a sensor is not enough.
    auto bad = colorOf(2016, 1512);
    bad.whiteLevel = bad.blackLevel;
    require(store.save(phone.model, key, bad), "save bad data");
    require(!phone.arrange(CameraTier::small, store)[0].raw(), "a white level at the black level is not calibration");
    bad = colorOf(2016, 1512);
    bad.bayer = BayerOrder::none;
    require(store.save(phone.model, key, bad), "save data with no pattern");
    require(!phone.arrange(CameraTier::small, store)[0].raw(), "nor is a missing pattern");
    // A calibration beyond the tier's still size is not advertised either.
    require(store.save(phone.model, key, colorOf(8064, 6048)), "save a 48 MP calibration");
    require(!phone.arrange(CameraTier::small, store)[0].raw() && phone.arrange(CameraTier::large, store)[0].raw(),
            "48 MP RAW needs the large tier");
}

// The sensor size and the focal length a camera publishes are a pair that describes its field of view: the guest takes
// the lens labels (focal length over the sensor's diagonal) and the 35 mm equivalents from it. A lens that has learned its
// colour data publishes the physical focal length of its still, and the size then follows the field of view, so the pair
// is the same ratio before and after the first still.
void testTheCalibratedPairKeepsTheFieldOfView()
{
    const Host phone(SyntheticCameraProfile::phone);
    struct Lens {
        std::size_t platform;
        std::size_t wire;
        double focalMillimetres;
    };
    // A wide, an ultra wide and a telephoto lens, with the physical focal lengths of a phone's.
    const Lens lenses[] = {{0, 0, 6.8}, {1, 2, 2.2}, {2, 3, 15.7}};
    const auto before = phone.arrange(CameraTier::small);
    CalibrationStore store;
    for (const auto& lens : lenses) {
        auto color = colorOf(2016, 1512);
        color.focalLengthMillimetres = lens.focalMillimetres;
        require(store.save(phone.model, CalibrationStore::lensKey(phone.infos[lens.platform]), color), "calibrate the lens");
    }
    const auto after = phone.arrange(CameraTier::small, store);
    for (const auto& lens : lenses) {
        const auto& uncalibrated = before[lens.wire].wire;
        const auto& calibrated = after[lens.wire].wire;
        require(calibrated.focal_length_um == std::uint32_t(std::lround(lens.focalMillimetres * 1000.0)),
                "the calibrated lens publishes its physical focal length");
        const double ratioBefore = double(uncalibrated.focal_length_um) / uncalibrated.sensor_width_um;
        const double ratioAfter = double(calibrated.focal_length_um) / calibrated.sensor_width_um;
        require(std::abs(ratioAfter - ratioBefore) <= ratioBefore * 0.002,
                "the focal length over the sensor's width is the field of view's ratio, before and after the first still");
        // The size keeps the pixel array's shape, and the pair gives the field of view the host states.
        const double shape = double(calibrated.sensor_height_um) / calibrated.sensor_width_um;
        require(std::abs(shape - double(calibrated.pixel_array_height) / calibrated.pixel_array_width) < 0.001,
                "the sensor keeps the pixel array's shape");
        const double fieldOfView = 2.0 * std::atan(calibrated.sensor_width_um / 2.0 / calibrated.focal_length_um) * 180.0 / 3.14159265358979;
        require(std::abs(fieldOfView - after[lens.wire].info.horizontalFieldOfView) < 0.1, "and the pair's field of view is the host's");
    }
    // A lens with no field of view stated keeps the nominal size beside the calibration's focal length.
    auto unstated = phone.infos[0];
    unstated.horizontalFieldOfView = 0;
    auto color = colorOf(2016, 1512);
    color.focalLengthMillimetres = 6.8;
    require(store.save(phone.model, CalibrationStore::lensKey(unstated), color), "calibrate it");
    const auto none = arrangeCameras(std::vector<CameraInfo> {unstated}, {}, phone.model, store, {});
    require(none[0].wire.focal_length_um == 6800 && none[0].wire.sensor_width_um == std::uint32_t(std::lround(unstated.pixelArrayWidth * 1.2)),
            "where the host states none, the size is the nominal one");
}

// Colour data is a fact of the format it was learned in: a camera is offered RAW from data learned in its anchor, and
// learns again when it was learned in another format.
void testACalibrationIsAdvertisedOnlyForTheAnchorItWasLearnedIn()
{
    auto info = tabletCamera();
    info.rawStills = true;
    info.rawStillSize = {1008, 756};
    const auto key = CalibrationStore::lensKey(info);
    const auto arrangedRaw = [&](const CalibrationStore& store) {
        return arrangeCameras(std::vector<CameraInfo> {info}, {}, "tablet", store, {})[0].raw();
    };
    CalibrationStore store;
    require(!arrangedRaw(store), "nothing learned, no RAW");
    auto color = colorOf(1008, 756);
    color.anchorWidth = 1920;
    color.anchorHeight = 1440;
    require(store.save("tablet", key, color) && arrangedRaw(store), "learned in the anchor, 1920x1440: RAW");
    color.anchorWidth = 4032;
    color.anchorHeight = 3024;
    require(store.save("tablet", key, color) && !arrangedRaw(store), "learned in another format: not offered, to be learned again");
    color.anchorWidth = 0;
    color.anchorHeight = 0;
    require(store.save("tablet", key, color) && !arrangedRaw(store), "learned in none that is stated: the same");
    // A host that lists no formats has no anchor to disagree with.
    info.captureFormats.clear();
    require(arrangedRaw(store), "a camera without formats takes the data as it is");
}

// What a live session holds on the host outside the guest's RAM, which the GPU budget gives up (the pool is B less
// the reserve): derived from the tier's limits, so a larger tier needs more.
void testHostMemoryReserve()
{
    const auto small = cameraHostMemory(CameraTier::small);
    require(maximumDeliveredFrameBytes(limitsOf(CameraTier::small)) == 4'423'680,
            "the capture buffer of the frame a 4:3 format delivers to a 1080p stream");
    require(offerRulesOf(limitsOf(CameraTier::small)).limits.maximumFrameBytes == maximumDeliveredFrameBytes(limitsOf(CameraTier::small)) &&
                offerRulesOf(limitsOf(CameraTier::small)).limits.frameRowAlignment == captureRowAlignment,
            "the offer is bounded by the reserve's buffer, in the reserve's rows");
    require(alignedFrameBytes(1920, 1440) == 4'423'680 && alignedFrameBytes(640, 480) == 768ull * 480 * 3 / 2 && alignedFrameBytes(256, 2) == 768,
            "the capture buffer's rows are padded to 256 bytes: a 1920x1440 buffer is 4,423,680 bytes where its pixels are 4,147,200");
    require(heldFramesPerCamera == 6 && concurrentCameras == 2, "six frames of each of two cameras are held");
    require(small.capturePools == 4'423'680ull * 6 * 2, "the aligned buffer, six held, two cameras");
    require(small.staging == 1920ull * 1080 * 3 / 2, "one frame");
    require(small.transformerScratch == 3'110'400ull * 2 + 3'732'480ull,
            "the transformer's scratch: a scaled buffer and a rotation scratch of a frame each, and vImage's temporaries (3,691,696 bytes measured, counted as 1.2 frames)");
    require(small.transformerScratch >= 3'110'400ull * 2 + 3'691'696ull, "which is at least what was measured");
    // The stills are what the device admits at once (`stillAdmissionBytes`): a JPEG capture holds the file twice, a RAW
    // capture its pixels three times (the platform's, the copy, the DNG).
    const auto pixels = limitsOf(CameraTier::small).maximumStillPixels;
    require(pixels == 12'700'000ull && jpegBufferBytes(pixels) == pixels * 3 / 2 + 65'000,
            "the guest's JPEG buffer holds a byte and a half a pixel and the Exif gap");
    require(jpegBufferBytes(1008ull * 756) == 1008ull * 756 * 3 / 2 + exifGapLength, "which is the plane size the device states for the stream");
    require(maximumJpegBytes(pixels) == pixels * 3 / 2 - 4 && maximumJpegBytes(pixels) + exifGapLength + 4 == jpegBufferBytes(pixels),
            "a file larger than the buffer less the gap fails its capture before it is copied: the gap's payload and header fit with it");
    require(jpegCaptureBytes(pixels) == maximumJpegBytes(pixels) * 2 && rawCaptureBytes(pixels) == pixels * 2 * 3, "the costs of one capture of each kind");
    require(jpegCaptureBytes(pixels, 11) == maximumJpegBytes(pixels) * 2 + pixels * 11,
            "a source that holds working storage for each pixel adds it to its JPEG capture");
    const auto system = uml::platform::systemCameraStillWorkingBytesPerPixel;
    require(CameraUse {}.stillWorkingBytesPerPixel == system && system == 2, "the ceiling holds the system camera's working storage");
    require(small.stills == jpegCaptureBytes(pixels, system) + rawCaptureBytes(pixels), "the fullest capture: a JPEG with a RAW");
    // The still the host turns half around holds its encoder's buffers beside the file; the front camera's largest, which
    // is turned, costs the more for them and is still inside what the ceiling admits, with no RAW still to share it.
    const auto turned = uml::platform::systemCameraTurnedStillWorkingBytesPerPixel;
    require(turned == 4, "four bytes a pixel for the encoder's frame and its image");
    for (const auto tier : {CameraTier::small, CameraTier::large}) {
        const auto frontStill = encodedJpegCaptureBytes(uml::platform::frontStillMaximumPixels, system + turned);
        require(frontStill > jpegCaptureBytes(uml::platform::frontStillMaximumPixels, system), "a turned still costs more");
        require(frontStill <= stillAdmissionBytes(limitsOf(tier), CameraUse {2, false, system}),
                "and the ceiling of a tier admits it whatever else it holds");
    }
    require(small.total() == 53'084'160ull + 3'110'400ull + 9'953'280ull + small.stills, "the parts add up");
    require(cameraHostMemoryReserveMiB(CameraTier::small) == 197, "196.31 MiB, rounded up");
    // The ceiling is the fullest use: both cameras streaming together and a RAW still. A use that holds less is less.
    require(CameraUse {}.streams == concurrentCameras && CameraUse {}.rawStill, "the default use is the fullest");
    require(cameraHostMemory(CameraTier::small, {2, true, system}).total() == small.total(), "which is the ceiling");
    require(cameraHostMemory(CameraTier::small, {1, true, system}).total() == small.total() - 4'423'680ull * 6, "one stream fewer");
    // Without a RAW still the fullest capture is the photo the source encodes itself.
    require(encodedJpegCaptureBytes(pixels, system) == maximumJpegBytes(pixels) + pixels * system,
            "a still the source encodes holds the file once");
    require(cameraHostMemory(CameraTier::small, {2, false, system}).total() ==
                small.total() - small.stills + encodedJpegCaptureBytes(pixels, system + turned),
            "no RAW still");
    require(cameraHostMemory(CameraTier::small, {2, false, system, 0}).total() == small.total() - 76'200'000ull,
            "and a source that encodes none holds nothing for it");
    require(stillAdmissionBytes(limitsOf(CameraTier::small), {2, false, system}) == encodedJpegCaptureBytes(pixels, system + turned),
            "which the budget admits");
    // The largest still the cameras offer bounds what is held, below the tier's cap and never above it.
    constexpr std::uint64_t front = 2048ull * 1536;
    require(stillAdmissionBytes(limitsOf(CameraTier::small), {2, false, system, turned, front}) ==
                    encodedJpegCaptureBytes(front, system + turned) &&
                stillAdmissionBytes(limitsOf(CameraTier::small), {2, true, system, turned, front}) ==
                    jpegCaptureBytes(front, system) + rawCaptureBytes(front) &&
                stillAdmissionBytes(limitsOf(CameraTier::small), {2, false, system, turned, pixels + 1}) ==
                    encodedJpegCaptureBytes(pixels, system + turned),
            "the largest still the cameras offer");
    require(cameraHostMemoryReserveMiB(CameraTier::small, {1, false, system, turned, uml::platform::frontStillMaximumPixels}) == 61,
            "a front camera alone");
    require(cameraHostMemoryReserveMiB(CameraTier::small, {1, false, 0, 0}) == 75 && cameraHostMemoryReserveMiB(CameraTier::small, {1, true, 0, 0}) == 147 &&
                cameraHostMemoryReserveMiB(CameraTier::small, {2, false, 0, 0}) == 100 &&
                cameraHostMemoryReserveMiB(CameraTier::small, {2, true, 0, 0}) == 173,
            "the four figures of the small tier, for a source that holds nothing more");
    require(cameraHostMemoryReserveMiB(CameraTier::small, {1, false, system, 0}) == 99 &&
                cameraHostMemoryReserveMiB(CameraTier::small, {1, true, system, 0}) == 171 &&
                cameraHostMemoryReserveMiB(CameraTier::small, {2, false, system, 0}) == 124 &&
                cameraHostMemoryReserveMiB(CameraTier::small, {2, true, system, 0}) == 197,
            "and for the system camera's where the host encodes no still");
    require(cameraHostMemoryReserveMiB(CameraTier::small, {1, false, system}) == 129 &&
                cameraHostMemoryReserveMiB(CameraTier::small, {1, true, system}) == 171 &&
                cameraHostMemoryReserveMiB(CameraTier::small, {2, false, system}) == 154 &&
                cameraHostMemoryReserveMiB(CameraTier::small, {2, true, system}) == 197,
            "and where it encodes them, which only a layout without a RAW still pays for");
    require(cameraHostMemoryReserveMiB(CameraTier::small, {1, false, 11, 0}) == 208,
            "a source that holds 11 bytes a pixel while it makes a JPEG (the synthetic camera) holds more than the ceiling of one that does not");
    // The tier every host gets is the small one, whatever its budget, and so is the reserve it holds.
    require(cameraHostMemoryReserveMiB(cameraTierForBudget(534ull << 20)) == 197);
    require(cameraHostMemoryReserveMiB(cameraTierForBudget(1249ull << 20)) == 197);
    const auto large = cameraHostMemory(CameraTier::large);
    require(large.capturePools == alignedFrameBytes(3840, 2880) * 6 * 2 && large.staging == 3840ull * 2160 * 3 / 2);
    require(large.transformerScratch == 12'441'600ull * 2 + 14'929'920ull);
    require(cameraHostMemoryReserveMiB(CameraTier::large) > 598 && large.total() > small.total(),
            "lifting the cap raises it with the tier");
}

// The first buffer of a configuration is checked against what the reserve counts for it.
void testTheBufferCheckLine()
{
    const std::uint64_t reserved = maximumDeliveredFrameBytes(limitsOf(CameraTier::small));
    const auto line = bufferCheckLine(2, 1920, 1440, 4'423'680, 2048, reserved);
    require(line.find("camera 2") != std::string::npos && line.find("1920x1440") != std::string::npos &&
                line.find("the reserve counts 4423680 a buffer") != std::string::npos &&
                line.find("larger than the reserve counts") == std::string::npos,
            "a buffer the reserve counts for says so without complaint");
    require(bufferCheckLine(0, 1920, 1440, 4'423'681, 2048, reserved).find("larger than the reserve counts") != std::string::npos,
            "a buffer above the tier's reserved one says that it is larger");
    require(bufferCheckLine(0, 1920, 1440, 4'147'200, 1920, reserved).find("larger than the reserve counts") == std::string::npos,
            "a tightly packed one is below it");
    // The comparison is with the tier's buffer, not with what a frame of the delivered size would take: a 1802x1534
    // frame's buffer of 4,712,448 bytes is over it.
    require(bufferCheckLine(0, 1802, 1534, 4'712'448, 2048, reserved).find("larger than the reserve counts") != std::string::npos,
            "the check is against the reserved buffer, whatever the frame's size");
}

void testWireFormats()
{
    for (const auto order : {BayerOrder::rggb, BayerOrder::grbg, BayerOrder::gbrg, BayerOrder::bggr})
        require(bayerOrderOf(rawWireFormat(order)) == order, "a Bayer order round-trips through its format");
    require(rawWireFormat(BayerOrder::none) == 0 && bayerOrderOf(VIRTIO_VIDEO_FORMAT_NV12) == BayerOrder::none, "none is none");
}

void testQueryPages()
{
    const Host phone(SyntheticCameraProfile::phone);
    const auto cameras = phone.arrange(CameraTier::small);
    const auto whole = cameraQueryResponse(cameras, 0, 4096, 0);
    const auto header = load<virtio_video_camera_query_resp>(whole);
    require(header.hdr.type == VIRTIO_VIDEO_RESP_OK_CAMERA_QUERY && header.num_cameras == 4 && header.num_descs == 4 &&
                header.next_index == 0 && header.session_flags == 0 && header.desc_size == sizeof(virtio_video_camera_desc),
            "the whole answer fits");
    require(whole.size() == sizeof(header) + 4 * sizeof(virtio_video_camera_desc), "four records");
    const auto third = load<virtio_video_camera_desc>(whole, sizeof(header) + 2 * sizeof(virtio_video_camera_desc));
    require(third.index == 2 && third.lens == VIRTIO_VIDEO_CAMERA_LENS_ULTRA_WIDE, "records are in order");

    // The answer pages when the guest's buffer is short, and says it is blocked.
    const std::size_t room = sizeof(header) + 2 * sizeof(virtio_video_camera_desc);
    auto page = cameraQueryResponse(cameras, 0, room, VIRTIO_VIDEO_CAMERA_SESSION_F_BLOCKED);
    auto first = load<virtio_video_camera_query_resp>(page);
    require(first.num_descs == 2 && first.next_index == 2 && first.num_cameras == 4 &&
                (first.session_flags & VIRTIO_VIDEO_CAMERA_SESSION_F_BLOCKED) && page.size() == room,
            "the first page");
    page = cameraQueryResponse(cameras, 2, room, 0);
    first = load<virtio_video_camera_query_resp>(page);
    require(first.num_descs == 2 && first.next_index == 0, "the last page ends the walk");
    page = cameraQueryResponse(cameras, 3, room, 0);
    first = load<virtio_video_camera_query_resp>(page);
    require(first.num_descs == 1 && first.next_index == 0, "a walk may start on the last camera");
    page = cameraQueryResponse(cameras, 4, room, 0);
    require(load<virtio_video_camera_query_resp>(page).num_descs == 0, "past the end is empty");
    // A buffer with no room for a record is refused: "complete" would end the walk.
    bool refused = false;
    try {
        (void)cameraQueryResponse(cameras, 1, sizeof(header) + sizeof(virtio_video_camera_desc) - 1, 0);
    } catch (const std::invalid_argument&) {
        refused = true;
    }
    require(refused, "no room for a record is refused");
}

void testFormatAnswers()
{
    const Host phone(SyntheticCameraProfile::phone);
    CalibrationStore store;
    store.save(phone.model, CalibrationStore::lensKey(phone.infos[0]), colorOf(2016, 1512));
    const auto cameras = phone.arrange(CameraTier::small, store);

    const auto video = cameraFormatsResponse(cameras[0], VIRTIO_VIDEO_CAMERA_STREAM_VIDEO);
    auto header = load<virtio_video_query_capability_resp>(video);
    require(header.hdr.type == VIRTIO_VIDEO_RESP_OK_QUERY_CAPABILITY && header.num_descs == 1, "video is one format");
    std::size_t at = sizeof(header);
    const auto desc = load<virtio_video_format_desc>(video, at);
    require(desc.format == VIRTIO_VIDEO_FORMAT_NV12 && (desc.planes_layout & VIRTIO_VIDEO_PLANES_LAYOUT_SINGLE_BUFFER) &&
                desc.plane_align == 16 && desc.num_frames > 3,
            "NV12 in one buffer, rows at 16 bytes");
    at += sizeof(desc);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes;
    for (std::uint32_t frame = 0; frame < desc.num_frames; ++frame) {
        const auto record = load<virtio_video_format_frame>(video, at);
        require(record.width.min == record.width.max && record.height.min == record.height.max && record.num_rates >= 1,
                "a frame record is one size with its rates");
        sizes.emplace_back(record.width.min, record.height.min);
        at += sizeof(record);
        for (std::uint32_t rate = 0; rate < record.num_rates; ++rate) {
            const auto range = load<virtio_video_format_range>(video, at);
            require(range.min >= 1 && range.max >= range.min, "a rate range");
            at += sizeof(range);
        }
    }
    require(at == video.size(), "the answer holds exactly its records");
    require(std::find(sizes.begin(), sizes.end(), std::make_pair(1920u, 1080u)) != sizes.end() &&
                std::find(sizes.begin(), sizes.end(), std::make_pair(1280u, 720u)) != sizes.end(),
            "1080p and 720p are offered");

    // Stills: JPEG sizes, and RAW only for the calibrated lens.
    const auto walk = [](const std::vector<std::uint8_t>& bytes, std::vector<std::uint32_t>& formats,
                         std::vector<std::pair<std::uint32_t, std::uint32_t>>& stillSizes) {
        const auto head = load<virtio_video_query_capability_resp>(bytes);
        std::size_t pos = sizeof(head);
        for (std::uint32_t index = 0; index < head.num_descs; ++index) {
            const auto d = load<virtio_video_format_desc>(bytes, pos);
            pos += sizeof(d);
            formats.push_back(d.format);
            for (std::uint32_t frame = 0; frame < d.num_frames; ++frame) {
                const auto record = load<virtio_video_format_frame>(bytes, pos);
                stillSizes.emplace_back(record.width.min, record.height.min);
                pos += sizeof(record) + record.num_rates * sizeof(virtio_video_format_range);
            }
        }
        return pos == bytes.size();
    };
    std::vector<std::uint32_t> formats;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> stills;
    require(walk(cameraFormatsResponse(cameras[0], VIRTIO_VIDEO_CAMERA_STREAM_STILL), formats, stills), "the stills answer is whole");
    require(formats == std::vector<std::uint32_t> {VIRTIO_VIDEO_FORMAT_CAMERA_JPEG, VIRTIO_VIDEO_FORMAT_CAMERA_RAW16_GRBG},
            "JPEG, and RAW for the calibrated lens");
    require(stills.front() == std::make_pair(4032u, 3024u) && stills.back() == std::make_pair(2016u, 1512u), "their sizes");
    formats.clear();
    stills.clear();
    require(walk(cameraFormatsResponse(cameras[2], VIRTIO_VIDEO_CAMERA_STREAM_STILL), formats, stills), "another lens' answer");
    require(formats == std::vector<std::uint32_t> {VIRTIO_VIDEO_FORMAT_CAMERA_JPEG}, "JPEG only");
    // The kinds that carry no format list answer with an empty list.
    require(load<virtio_video_query_capability_resp>(cameraFormatsResponse(cameras[0], VIRTIO_VIDEO_CAMERA_STREAM_META)).num_descs == 0,
            "a metadata stream has no formats");
}

void testRates()
{
    const Host phone(SyntheticCameraProfile::phone);
    const auto cameras = phone.arrange(CameraTier::small);
    const auto& wide = cameras[0];
    require(supportedFrameRate(wide, 1280, 720, 30) == 30, "30 fps is run at 720p");
    require(supportedFrameRate(wide, 1280, 720, 240) == 120, "a rate above the camera's is the camera's highest");
    require(supportedFrameRate(wide, 1920, 1080, 120) == 60, "1080p runs at 60");
    require(supportedFrameRate(wide, 640, 480, 0) == 1, "and below, the lowest");
    require(supportedFrameRate(wide, 3840, 2160, 30) == 0 && supportedFrameRate(wide, 1281, 720, 30) == 0 &&
                supportedFrameRate(wide, 8, 8, 30) == 0,
            "a size the camera does not offer has no rate");
    require(videoSizeAllowed(wide, 320, 240) && videoSizeAllowed(wide, 1920, 1080) && !videoSizeAllowed(wide, 1922, 1080) &&
                !videoSizeAllowed(wide, 1919, 1080),
            "a size may be below the camera's but not above, and is even");
}

// An anchored camera offers its anchor's rates up to the cap at every size.
void testAnAnchoredCamerasRates()
{
    const auto cameras = arrangeCameras(std::vector<CameraInfo> {tabletCamera()}, {}, "tablet", CalibrationStore(), {});
    const auto& camera = cameras[0];
    require(supportedFrameRate(camera, 1920, 1080, 60) == 30, "60 fps is not offered: the cap");
    require(supportedFrameRate(camera, 1920, 1080, 30) == 30 && supportedFrameRate(camera, 640, 480, 0) == 1, "30, and the lowest");
    require(supportedFrameRate(camera, 4032, 3024, 30) == 0 && supportedFrameRate(camera, 1922, 1080, 30) == 0,
            "a size the anchor does not carry has no rate");
    require(videoSizeAllowed(camera, 1440, 1080) && !videoSizeAllowed(camera, 1920, 1440),
            "a size inside the anchor's box: a 1920x1440 stream is more than 1080p");
}

void testLayout()
{
    const Host phone(SyntheticCameraProfile::phone);
    const auto small = phone.arrange(CameraTier::small);
    auto layout = summarizeLayout(small, CameraTier::small);
    require(layout.back && layout.front && layout.autofocus && layout.flash && layout.manualSensor && !layout.raw && layout.concurrent &&
                layout.frontMaximumVideoHeight == 1080 && layout.tier == CameraTier::small,
            "a phone's layout");
    layout = summarizeLayout(phone.arrange(CameraTier::large), CameraTier::large);
    require(layout.frontMaximumVideoHeight == 2160, "the front camera's best height follows the tier");

    const Host laptop(SyntheticCameraProfile::laptop);
    layout = summarizeLayout(laptop.arrange(CameraTier::small), CameraTier::small);
    require(!layout.back && layout.front && !layout.autofocus && !layout.flash && !layout.concurrent, "a laptop's layout");
    layout = summarizeLayout({}, CameraTier::small);
    require(!layout.back && !layout.front && !layout.manualSensor && !layout.raw && !layout.concurrent, "no cameras");
}

// ---------------------------------------------------------------------------
// The front camera's still limit, as the guest is told
// ---------------------------------------------------------------------------

bool sameVideo(const std::vector<VideoMode>& a, const std::vector<VideoMode>& b)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const VideoMode& x, const VideoMode& y) {
        return x.width == y.width && x.height == y.height && x.minimumFrameRate == y.minimumFrameRate && x.maximumFrameRate == y.maximumFrameRate;
    });
}

const CameraDescription& ofPlatformCamera(const std::vector<CameraDescription>& cameras, std::size_t platform)
{
    for (const auto& camera : cameras)
        if (camera.platformIndex == platform) return camera;
    throw std::runtime_error("no such camera");
}

std::uint64_t areaOfStill(CameraStillSize size) { return std::uint64_t(size.width) * size.height; }

// The iPad mini's front camera (12 MP, ultra wide) with the tablet's back camera, as the platform lists them, the
// platform's concurrent set naming both.
CameraInfo frontCameraOf(const std::vector<CameraCaptureFormat>& formats, const char* identifier)
{
    CameraInfo front;
    front.identifier = identifier;
    front.position = CameraPosition::front;
    front.lens = CameraLensKind::wide;
    front.pixelArrayWidth = 4032;
    front.pixelArrayHeight = 3024;
    front.captureFormats = formats;
    for (const auto& format : front.captureFormats)
        front.videoFormats.push_back({format.width, format.height, 1, std::uint32_t(format.frameRates.front().maximum), format.multiCamera});
    // Every size some format makes, as the platform lists them.
    for (const auto& format : front.captureFormats)
        for (const auto& size : format.photoSizes)
            if (std::find(front.stillSizes.begin(), front.stillSizes.end(), size) == front.stillSizes.end()) front.stillSizes.push_back(size);
    return front;
}

std::vector<CameraInfo> miniCameras()
{
    CameraInfo back = tabletCamera();
    back.pixelArrayWidth = 4032;
    back.pixelArrayHeight = 3024;
    return {back, frontCameraOf(uml::testing::miniFrontFormats(), "mini-front")};
}

// What the guest is told of a front camera with the limit. The JPEG sizes it is offered are the limited ones (the guest
// can ask for nothing larger and the host makes every size it is offered). The pixel array it is told is scaled to the
// area of the largest of them, in its own shape: a camera without a Bayer still states its largest photo and its field
// of view in that array and the two must agree. The field of view is the sensor's, unchanged. A back camera's array is
// the sensor's where the 12 MP tier cap leaves it.
void testAFrontCameraIsToldItsLimitedStillsAndAPixelArrayThatAgreesWithThem()
{
    const auto infos = miniCameras();
    const auto cameras = arrangeCameras(infos, std::vector<std::vector<std::size_t>> {{0, 1}}, "tablet", CalibrationStore(), {});
    require(cameras.size() == 2);
    const auto& front = ofPlatformCamera(cameras, 1);
    require(front.info.position == CameraPosition::front && front.index == 1 && front.anchor, "the front camera is wire camera 1, anchored");
    const auto& anchor = infos[1].captureFormats[*front.anchor];
    require(anchor.width == 1920 && anchor.height == 1440 && anchor.multiCamera, "it runs in the 1920x1440 multi-camera format");
    require(front.jpegSizes == std::vector<CameraStillSize>({{2016, 1512}, {1920, 1440}}), "it offers 2016x1512 and 1920x1440, not 3088x2316");
    require(front.info.stillSizes == front.jpegSizes, "and its own list is the offer");
    for (const auto& size : front.jpegSizes) require(areaOfStill(size) <= uml::platform::frontStillMaximumPixels, "within the limit");
    require(front.wire.pixel_array_width == 2016 && front.wire.pixel_array_height == 1512,
            "the pixel array is that of its largest photo, in the shape of the sensor's");
    // The same table as a back camera: no front limit, so 3088x2316 is offered, and the array agrees with it all the same.
    auto asBack = infos[1];
    asBack.position = CameraPosition::back;
    asBack.identifier = "mini-as-back";
    const auto back = arrangeCameras(std::vector<CameraInfo> {asBack}, {}, "tablet", CalibrationStore(), {});
    require(back.size() == 1 && back[0].jpegSizes.front() == CameraStillSize({3088, 2316}) && back[0].wire.pixel_array_width == 3088 &&
                back[0].wire.pixel_array_height == 2316,
            "listed, the camera offers 3088x2316 and the pixel array of that");
    // The field of view the guest takes from the sensor's size and the focal length is the same.
    const double frontView = double(front.wire.focal_length_um) / front.wire.sensor_width_um;
    const double backView = double(back[0].wire.focal_length_um) / back[0].wire.sensor_width_um;
    require(std::abs(frontView - backView) < 0.001, "the field of view of the front camera is the sensor's");
    CameraInfo big;
    big.identifier = "big-back";
    big.position = CameraPosition::back;
    big.lens = CameraLensKind::wide;
    big.pixelArrayWidth = 8064;
    big.pixelArrayHeight = 6048;
    big.captureFormats = {{4032, 3024, {{1, 30}}, {{4032, 3024}, {8064, 6048}}, true, false}};
    big.videoFormats.push_back({4032, 3024, 1, 30, false});
    big.stillSizes = {{8064, 6048}, {4032, 3024}};
    // The session's reservation holds a smaller still still: no larger one is offered, where the platform lists capture
    // formats and where it does not.
    ArrangementOptions reserved = optionsOf(CameraTier::small);
    reserved.largestStillPixels = 2016 * 1512;
    for (const bool anchored : {true, false}) {
        CameraInfo attached = tabletCamera();
        attached.position = CameraPosition::back;
        if (!anchored) {
            attached.captureFormats.clear();
            attached.stillSizes = {{4032, 3024}, {2016, 1512}};
        }
        const auto held = arrangeCameras(std::vector<CameraInfo> {attached}, {}, "tablet", CalibrationStore(), reserved);
        require(held.size() == 1 && held[0].anchor.has_value() == anchored && !held[0].jpegSizes.empty(), "a camera with stills");
        for (const auto& size : held[0].jpegSizes)
            require(std::uint64_t(size.width) * size.height <= reserved.largestStillPixels, "none larger than the reservation");
        for (const auto& size : held[0].info.stillSizes)
            require(!anchored || std::uint64_t(size.width) * size.height <= reserved.largestStillPixels, "nor in what it states");
    }
    const auto capped = arrangeCameras(std::vector<CameraInfo> {big}, {}, "tablet", CalibrationStore(), optionsOf(CameraTier::small));
    require(capped.size() == 1 && capped[0].jpegSizes == std::vector<CameraStillSize>({{4032, 3024}}) &&
                capped[0].wire.pixel_array_width == 4032 && capped[0].wire.pixel_array_height == 3024,
            "a 48 MP back camera under the 12 MP tier cap: capped JPEG sizes, and the pixel array of the largest");
    // The wire's formats are the offer: the JPEG descriptors list the limited sizes only.
    const auto frontSummary = anchorSummary(front);
    require(frontSummary.find("offers stills 2016x1512 1920x1440") != std::string::npos, "and the log line shows them");
    // A camera that lists no size within the limit is offered no native JPEG at all: the ceiling has no exception. It
    // still has its anchor and its video (Android derives its standard JPEG sizes from the offered video); the same table
    // as a back camera keeps its 12 MP photo.
    CameraInfo only = infos[1];
    only.identifier = "only-large";
    for (auto& format : only.captureFormats) format.photoSizes = {{4032, 3024}};
    only.stillSizes = {{4032, 3024}};
    const auto large = arrangeCameras(std::vector<CameraInfo> {only}, {}, "tablet", CalibrationStore(), {});
    require(large.size() == 1 && large[0].anchor && large[0].jpegSizes.empty() && large[0].info.stillSizes.empty() && !large[0].video.empty() &&
                anchorSummary(large[0]).find("offers stills none") != std::string::npos,
            "a front camera with only large sizes is offered no native JPEG, and keeps its video");
    auto largeAsBack = only;
    largeAsBack.position = CameraPosition::back;
    const auto control = arrangeCameras(std::vector<CameraInfo> {largeAsBack}, {}, "tablet", CalibrationStore(), {});
    require(control.size() == 1 && control[0].jpegSizes == std::vector<CameraStillSize>({{4032, 3024}}) && sameVideo(control[0].video, large[0].video),
            "as a back camera it offers the 12 MP photo, and the same video");
}

// The pixel array agrees with the photos a camera offers whether or not the platform lists capture formats for it
// (a host with one format per camera has none, so the camera has no anchor), and for a back camera as for a front one.
// A camera with a Bayer still keeps the sensor's array: the guest states that camera's array by the still's own size.
void testThePixelArrayOfACameraWithoutABayerStillAgreesWithItsPhotos()
{
    CameraInfo front = tabletCamera();
    front.identifier = "plain-front";
    front.position = CameraPosition::front;
    front.captureFormats.clear();
    front.stillSizes = {{4032, 3024}, {2016, 1512}, {1008, 756}};
    front.pixelArrayWidth = 4032;
    front.pixelArrayHeight = 3024;
    const auto plainFront = arrangeCameras(std::vector<CameraInfo> {front}, {}, "plain", CalibrationStore(), {});
    require(plainFront.size() == 1 && !plainFront[0].anchor && plainFront[0].jpegSizes == std::vector<CameraStillSize>({{2016, 1512}, {1008, 756}}),
            "a front camera with no capture formats is offered the sizes within its limit");
    require(plainFront[0].wire.pixel_array_width == 2016 && plainFront[0].wire.pixel_array_height == 1512,
            "and a pixel array of its largest");

    CameraInfo back = tabletCamera();
    back.identifier = "plain-back";
    back.captureFormats.clear();
    back.rawStills = true;
    back.rawStillSize = {2016, 1512};
    back.stillSizes = {{8064, 6048}, {4032, 3024}, {2016, 1512}};
    back.pixelArrayWidth = 8064;
    back.pixelArrayHeight = 6048;
    CalibrationStore store;
    const auto uncalibrated = arrangeCameras(std::vector<CameraInfo> {back}, {}, "plain", store, {});
    require(uncalibrated.size() == 1 && !uncalibrated[0].raw() && uncalibrated[0].jpegSizes.front() == CameraStillSize({4032, 3024}) &&
                uncalibrated[0].wire.pixel_array_width == 4032 && uncalibrated[0].wire.pixel_array_height == 3024,
            "a back camera whose RAW is not advertised takes the array of its largest photo, 12 MP under the cap");
    require(store.save("plain", CalibrationStore::lensKey(back), colorOf(2016, 1512)), "calibrate the back camera");
    const auto calibrated = arrangeCameras(std::vector<CameraInfo> {back}, {}, "plain", store, {});
    require(calibrated.size() == 1 && calibrated[0].raw() && calibrated[0].wire.pixel_array_width == 8064 &&
                calibrated[0].wire.pixel_array_height == 6048,
            "with RAW advertised, the sensor's array is left as it is (the still's own size states it)");

    // The array covers every photo in both directions: a 16:9 photo on a 4:3 sensor is wider than the area alone leaves,
    // and the array is a whole even number each way.
    CameraInfo wide = tabletCamera();
    wide.identifier = "plain-wide";
    wide.position = CameraPosition::front;
    wide.captureFormats.clear();
    wide.stillSizes = {{4032, 3024}, {2304, 1296}};
    wide.pixelArrayWidth = 4032;
    wide.pixelArrayHeight = 3024;
    const auto wideFront = arrangeCameras(std::vector<CameraInfo> {wide}, {}, "plain", CalibrationStore(), {});
    require(wideFront.size() == 1 && wideFront[0].jpegSizes == std::vector<CameraStillSize>({{2304, 1296}}),
            "a front camera whose largest photo is 16:9");
    require(wideFront[0].wire.pixel_array_width == 2304 && wideFront[0].wire.pixel_array_height == 1728,
            "is stated an array as wide as the photo, in the sensor's own shape");
    for (const auto& camera : {wideFront[0], plainFront[0], uncalibrated[0]})
        for (const auto& photo : camera.jpegSizes)
            require(camera.wire.pixel_array_width >= photo.width && camera.wire.pixel_array_height >= photo.height &&
                        camera.wire.pixel_array_width % 2 == 0 && camera.wire.pixel_array_height % 2 == 0,
                    "no photo is larger than the array it is taken from, and the array is even");

    // The video is taken from the array too: a video wider than any photo widens the array, and a camera with no photo at all
    // is fitted to its video.
    CameraInfo small = tabletCamera();
    small.identifier = "plain-small-photos";
    small.position = CameraPosition::front;
    small.captureFormats.clear();
    small.stillSizes = {{4032, 3024}, {1600, 1200}};
    small.pixelArrayWidth = 4032;
    small.pixelArrayHeight = 3024;
    CameraInfo none = small;
    none.identifier = "plain-no-photos";
    none.stillSizes.clear();
    const auto smallFront = arrangeCameras(std::vector<CameraInfo> {small}, {}, "plain", CalibrationStore(), {});
    const auto noPhotos = arrangeCameras(std::vector<CameraInfo> {none}, {}, "plain", CalibrationStore(), {});
    require(smallFront.size() == 1 && smallFront[0].jpegSizes == std::vector<CameraStillSize>({{1600, 1200}}) && !smallFront[0].video.empty(),
            "a front camera whose photos are smaller than its video");
    require(noPhotos.size() == 1 && noPhotos[0].jpegSizes.empty() && !noPhotos[0].video.empty(), "and one that has no photo");
    for (const auto& camera : {smallFront[0], noPhotos[0]}) {
        for (const auto& mode : camera.video)
            require(camera.wire.pixel_array_width >= mode.width && camera.wire.pixel_array_height >= mode.height,
                    "no video size is larger than the array it is taken from");
        require(camera.wire.pixel_array_width == 1920 && camera.wire.pixel_array_height == 1440,
                "the array is as wide as the widest video, in the sensor's own shape");
    }
}

// Decision 3, concurrency is unchanged from before the limit. Whether a camera keeps it is decided on the formats as
// the platform lists them. The same table as a back camera is the control: the limit applies to the front camera only,
// so what the control is told is what the front camera was told before, and the front camera is told the same.
void testTheFrontStillLimitChangesNoConcurrency()
{
    const auto infos = miniCameras();
    const std::vector<std::vector<std::size_t>> together {{0, 1}};
    const auto limited = arrangeCameras(infos, together, "tablet", CalibrationStore(), {});
    const auto& front = ofPlatformCamera(limited, 1);
    // The listed formats do not keep the front camera's concurrency (its best format makes a 12 MP photo and no
    // multi-camera format does), and the limit does not change that.
    require(front.concurrencyDropped && !bit(front.wire.concurrent_mask, ofPlatformCamera(limited, 0).index) &&
                !bit(ofPlatformCamera(limited, 0).wire.concurrent_mask, front.index) && bit(front.wire.conflict_mask, ofPlatformCamera(limited, 0).index),
            "the front camera still runs alone and conflicts with the back camera, as before");
    require(anchorSummary(front).find("not concurrent") != std::string::npos, "and its log line says so");
    // The control: the same camera, listed as a back one, is not limited. Its concurrency is what the front camera's
    // was before the limit; the two agree, as do the back camera's.
    auto control = infos;
    control[1].position = CameraPosition::back;
    control[1].identifier = "mini-front-as-back";
    const auto unlimited = arrangeCameras(control, together, "tablet", CalibrationStore(), {});
    const auto& same = ofPlatformCamera(unlimited, 1);
    require(same.concurrencyDropped == front.concurrencyDropped && same.jpegSizes.front() == CameraStillSize({3088, 2316}),
            "the control is not limited, and drops its concurrency");
    // The whole video offer is the control's, although the anchor moved (2016x1512 to 1920x1440): only the stills differ.
    require(sameVideo(front.video, same.video) && front.video.front().width == 1920 && front.video.front().height == 1080,
            "the video offer, sizes and rates, is what it was");
    // The platform session's own predicate for the pair (the anchor's multi-camera flag) changes with the anchor, but the
    // device runs at most the cameras of its use: the layout of this pair is not concurrent, so it composes one slot (the
    // camera-device test testTheDeviceRunsOnlyTheCamerasItsUseAllows shows the second camera of such a use refused, whatever
    // the platform would run, and camera-layout that a pair which does not run together composes use.streams == 1).
    const auto layout = summarizeLayout(limited, CameraTier::small);
    const auto controlLayout = summarizeLayout(unlimited, CameraTier::small);
    require(!layout.concurrent && layout.concurrent == controlLayout.concurrent && layout.back && layout.front,
            "the layout of the pair is not concurrent, as it was");
    const auto& backBefore = ofPlatformCamera(unlimited, 0);
    const auto& backNow = ofPlatformCamera(limited, 0);
    require(backBefore.concurrencyDropped == backNow.concurrencyDropped && backBefore.jpegSizes == backNow.jpegSizes && backBefore.anchor == backNow.anchor &&
                backBefore.video.size() == backNow.video.size(),
            "the back camera is told what it was told");
    // The tables where the listed formats keep it: it stays, in a format that makes the same stills as the limit leaves.
    auto keeps = infos;
    for (auto& format : keeps[1].captureFormats)
        if (format.width == 1920 && format.height == 1440 && format.multiCamera) format.photoSizes = {{1920, 1440}, {2016, 1512}, {3088, 2316}};
    const auto kept = arrangeCameras(keeps, together, "tablet", CalibrationStore(), {});
    const auto& keptFront = ofPlatformCamera(kept, 1);
    require(!keptFront.concurrencyDropped && bit(keptFront.wire.concurrent_mask, ofPlatformCamera(kept, 0).index) && !bit(keptFront.wire.conflict_mask, ofPlatformCamera(kept, 0).index),
            "a front camera whose multi-camera format lists the photo as much as its best keeps its concurrency");
    require(keptFront.jpegSizes == std::vector<CameraStillSize>({{2016, 1512}, {1920, 1440}}), "and offers the limited stills, in a multi-camera format");
    require(keeps[1].captureFormats[*keptFront.anchor].multiCamera, "in a multi-camera format");
    // The rest of what the tests model: a table's concurrency as a front camera and as a back camera agree.
    for (const auto& table : {tabletCamera(), miniCameras()[1]}) {
        for (const bool dropOne : {false, true}) {
            auto asFront = table;
            asFront.identifier = "front";
            asFront.position = CameraPosition::front;
            if (dropOne)
                for (auto& format : asFront.captureFormats) format.multiCamera = format.multiCamera && format.width < 1500;
            auto asBack = asFront;
            asBack.identifier = "back";
            asBack.position = CameraPosition::back;
            CameraInfo partner = tabletCamera();
            partner.identifier = "partner";
            partner.position = CameraPosition::back;
            partner.lens = CameraLensKind::ultraWide;
            const auto f = arrangeCameras(std::vector<CameraInfo> {asFront, partner}, together, "tablet", CalibrationStore(), {});
            const auto b = arrangeCameras(std::vector<CameraInfo> {asBack, partner}, together, "tablet", CalibrationStore(), {});
            require(ofPlatformCamera(f, 0).concurrencyDropped == ofPlatformCamera(b, 0).concurrencyDropped,
                    "the same concurrency as the unlimited control");
        }
    }
}

// The second real front table (an iPhone 15 Pro Max's): the camera keeps its concurrency listed, so it keeps it with the
// limit, runs with the other camera in a multi-camera format, and is offered the limited stills; as a back camera (the
// control, unlimited) its concurrency, anchor and video are the same.
void testTheFrontStillLimitOnTheSecondRealFrontTable()
{
    CameraInfo back = tabletCamera();
    back.pixelArrayWidth = 4032;
    back.pixelArrayHeight = 3024;
    const auto front = frontCameraOf(uml::testing::phoneFrontFormats(), "phone-front");
    const std::vector<std::vector<std::size_t>> together {{0, 1}};
    const auto limited = arrangeCameras(std::vector<CameraInfo> {back, front}, together, "phone", CalibrationStore(), {});
    const auto& camera = ofPlatformCamera(limited, 1);
    require(!camera.concurrencyDropped && bit(camera.wire.concurrent_mask, ofPlatformCamera(limited, 0).index) &&
                !bit(camera.wire.conflict_mask, ofPlatformCamera(limited, 0).index),
            "it keeps its concurrency");
    require(camera.anchor && front.captureFormats[*camera.anchor].multiCamera && front.captureFormats[*camera.anchor].width == 1920 &&
                front.captureFormats[*camera.anchor].height == 1440,
            "in a 1920x1440 multi-camera format");
    require(camera.jpegSizes == std::vector<CameraStillSize>({{2016, 1512}, {1920, 1440}}), "it offers 2016x1512 and 1920x1440");
    require(camera.wire.pixel_array_width == 2016 && camera.wire.pixel_array_height == 1512, "the pixel array is that of its largest photo");
    auto asBack = front;
    asBack.position = CameraPosition::back;
    asBack.identifier = "phone-front-as-back";
    const auto unlimited = arrangeCameras(std::vector<CameraInfo> {back, asBack}, together, "phone", CalibrationStore(), {});
    const auto& control = ofPlatformCamera(unlimited, 1);
    require(control.concurrencyDropped == camera.concurrencyDropped && control.concurrencyDropped == false &&
                control.wire.concurrent_mask == camera.wire.concurrent_mask && control.wire.conflict_mask == camera.wire.conflict_mask,
            "the same concurrency as the unlimited control");
    require(control.anchor && front.captureFormats[*control.anchor].multiCamera && sameVideo(control.video, camera.video) &&
                control.jpegSizes == std::vector<CameraStillSize>({{4032, 3024}, {1920, 1440}}),
            "whose video offer is the same and whose stills are the 12 MP and 1920x1440 ones");
    require(front.captureFormats[*control.anchor].width == front.captureFormats[*camera.anchor].width &&
                front.captureFormats[*control.anchor].height == front.captureFormats[*camera.anchor].height,
            "and whose anchor is a format of the same size");
}

// A front camera's format that the limit leaves with no photo size, and the ranking as it is. A (1080p at 1-30 fps, a 12 MP
// photo) beats B (VGA, a VGA photo at 1-15 fps) before the limit and after it: it keeps its video and loses its native
// JPEG, which Android derives from the video. When B runs at 1-30 fps too, A's lost photo makes B win: the video offer
// falls from 1080p to VGA and the camera is offered B's photo. Both are what the ranking does on these tables, stated here;
// the iPad mini's and the iPhone's front tables are not like this (their anchors keep their video).
void testAFormatThatTheLimitLeavesWithNoPhotoMayStillBeTheAnchor()
{
    const auto camera = [](CameraPosition position, std::uint32_t slowMaximum) {
        CameraInfo info;
        info.identifier = "two-formats";
        info.position = position;
        info.lens = CameraLensKind::wide;
        info.captureFormats = {
            {1920, 1080, {{1, 30}}, {{4032, 3024}}, true, false},
            {640, 480, {{1, double(slowMaximum)}}, {{640, 480}}, true, false},
        };
        for (const auto& format : info.captureFormats)
            info.videoFormats.push_back({format.width, format.height, 1, std::uint32_t(format.frameRates.front().maximum), format.multiCamera});
        info.stillSizes = {{4032, 3024}, {640, 480}};
        return info;
    };
    const auto arranged = [&](CameraPosition position, std::uint32_t slowMaximum) {
        return arrangeCameras(std::vector<CameraInfo> {camera(position, slowMaximum)}, {}, "tablet", CalibrationStore(), {});
    };
    // B at 1-15 fps: A wins before (as a back camera) and after (as a front one).
    const auto controlA = arranged(CameraPosition::back, 15);
    const auto limitedA = arranged(CameraPosition::front, 15);
    require(controlA.size() == 1 && limitedA.size() == 1 && controlA[0].anchor == std::optional<std::size_t>(0) &&
                limitedA[0].anchor == std::optional<std::size_t>(0),
            "A wins before and after");
    require(controlA[0].jpegSizes == std::vector<CameraStillSize>({{4032, 3024}}) && limitedA[0].jpegSizes.empty(), "A's photo is offered before, not after");
    require(sameVideo(controlA[0].video, limitedA[0].video) && limitedA[0].video.front().width == 1920 && limitedA[0].video.front().height == 1080 &&
                limitedA[0].video.front().maximumFrameRate == 30,
            "and its video, 1080p at 1-30 fps, is the offer either way");
    require(anchorSummary(limitedA[0]).find("offers stills none") != std::string::npos, "the log line says no stills");
    // B at 1-30 fps: B wins after the limit.
    const auto controlB = arranged(CameraPosition::back, 30);
    const auto limitedB = arranged(CameraPosition::front, 30);
    require(controlB[0].anchor == std::optional<std::size_t>(0) && controlB[0].video.front().width == 1920, "A wins before");
    require(limitedB[0].anchor == std::optional<std::size_t>(1), "B wins after");
    require(limitedB[0].jpegSizes == std::vector<CameraStillSize>({{640, 480}}), "the camera is offered B's photo");
    require(!limitedB[0].video.empty() && limitedB[0].video.front().width == 640 && limitedB[0].video.front().height == 480 &&
                std::all_of(limitedB[0].video.begin(), limitedB[0].video.end(), [](const VideoMode& mode) { return mode.width <= 640 && mode.height <= 480; }),
            "and its video falls from 1080p to VGA");
}

// A front camera without capture formats (the synthetic phone's) offers a flat list of sizes, and the limit applies to that
// list too, with the tier's cap; a back camera's list has the tier's cap alone.
void testAFrontCameraWithoutFormatsIsLimitedToo()
{
    const Host phone(SyntheticCameraProfile::phone);
    const auto cameras = phone.arrange(CameraTier::small);
    std::size_t checked = 0;
    for (const auto& camera : cameras) {
        if (camera.info.position == CameraPosition::front) {
            require(camera.info.captureFormats.empty() && camera.jpegSizes == std::vector<CameraStillSize>({{2016, 1512}, {1008, 756}}),
                    "the front camera's flat list loses its 12 MP size");
            ++checked;
        } else if (camera.info.lens == CameraLensKind::wide) {
            require(camera.jpegSizes.front() == CameraStillSize({4032, 3024}), "the back wide camera's list has the tier's cap alone");
            ++checked;
        }
    }
    require(checked == 2, "both cameras were seen");
}

// The zoom a guest is told, as the ratio the camera HAL reads from the wire (never below 1), and the digital zoom sweep of
// the CTS through the crop round trip of the camera service and the HAL, over the array the guest is told.
float maximumDigitalZoomOf(const CameraDescription& camera)
{
    return std::max(1.0f, float(camera.wire.zoom_max_q16) / 65536.0f);
}

zoom::SweepErrors sweepOf(const CameraDescription& camera)
{
    return zoom::digital_zoom_sweep({0, 0, std::int32_t(camera.wire.pixel_array_width), std::int32_t(camera.wire.pixel_array_height)},
                                    maximumDigitalZoomOf(camera));
}

// A front camera as the iPhone and the iPad mini state it on iOS: every format delivers a digital zoom of 94.5 (the iPhone
// front camera's own maximum in its 1920x1440 multi-camera format; 94.5 stands for the iPad mini's, which is not known), and
// the device raises for more in another format. The camera is stated in the shape of its largest limited photo, 2016x1512
// of a 4032x3024 (3088x2316) sensor, so zoom 94.5 would leave a crop of 21 x 16 pixels.
std::vector<CameraInfo> frontCamerasWithTheFormatsZoom(const std::vector<CameraCaptureFormat>& formats, float formatMaximum)
{
    CameraInfo back = tabletCamera();
    back.pixelArrayWidth = 4032;
    back.pixelArrayHeight = 3024;
    back.zoomMaximum = 123.75f;
    for (auto& format : back.captureFormats) format.recommendedZoomMaximum = 6.0f;
    auto front = frontCameraOf(formats, "front");
    front.zoomMaximum = 128.875f;
    for (auto& format : front.captureFormats) format.maximumZoom = formatMaximum;
    return {back, front};
}

// A camera's digital zoom ends where its pixel array can still be cropped to the ratio the application asks for. The array
// of a camera without a Bayer still is fitted to its photos (the front camera's is 2016x1512 of a 4032x3024 sensor) and
// the zoom the platform states for the format is the sensor's: the CTS digital zoom test asks for crops of 15 ratios up
// to the stated maximum and the guest hands back a crop of a pixel or two off at the end of the range, which a crop of
// 22 x 16 pixels (a quarter of the 94.5 of the iPhone's front camera) is too small to absorb within 5 percent. A camera
// whose array was fitted is stated up to what its array honours, and a camera whose array is the sensor's is not touched.
void testTheZoomOfAFittedArrayIsWhatTheArrayHonours()
{
    constexpr std::uint32_t one = 65536;
    struct Row {
        const char* name;
        std::vector<CameraCaptureFormat> formats;
        float formatMaximum;
    };
    for (const auto& row : {Row {"phone front", uml::testing::phoneFrontFormats(), 94.5f},
                            Row {"mini front", uml::testing::miniFrontFormats(), 94.5f},
                            Row {"mini front, a greater zoom", uml::testing::miniFrontFormats(), 100.5f},
                            Row {"mini front, the greatest zoom", uml::testing::miniFrontFormats(), 123.75f}}) {
        const auto infos = frontCamerasWithTheFormatsZoom(row.formats, row.formatMaximum);
        const auto cameras = arrangeCameras(infos, std::vector<std::vector<std::size_t>> {{0, 1}}, "phone", CalibrationStore(), {});
        require(cameras.size() == 2, row.name);
        const auto& front = ofPlatformCamera(cameras, 1);
        require(front.wire.pixel_array_width == 2016 && front.wire.pixel_array_height == 1512, "the front camera's array is fitted");
        // The zoom the platform states for the format, honoured by the array the guest is told: nothing of the sweep fails,
        // and the zoom is no more than the array's shorter side over 32 pixels.
        const auto errors = sweepOf(front);
        require(errors.total() == 0, std::string(row.name) + ": " + std::to_string(errors.total()) + " errors in the sweep of the front camera's " +
                                         std::to_string(maximumDigitalZoomOf(front)) + ": " + errors.steps);
        require(front.wire.zoom_max_q16 == std::uint32_t(47.25f * float(one)), "the front camera zooms to its array's 47.25");
        require(front.info.zoomMaximum == 47.25f && front.wire.zoom_min_q16 == one, "from 1.0");
        // The same array stated up to the platform's zoom is what the CTS found: two errors a sweep at 94.5 (the model is
        // checked against the logged residual in camera_crop_tests.cpp).
        const auto platform = zoom::digital_zoom_sweep({0, 0, 2016, 1512}, row.formatMaximum);
        require(platform.total() > 0 && (row.formatMaximum != 94.5f || platform.total() == 2),
                "at the platform's own maximum the sweep fails: " + platform.steps);
        // The back camera's array is the sensor's and its zoom the anchor's recommendation, unchanged.
        const auto& back = ofPlatformCamera(cameras, 0);
        require(back.wire.pixel_array_width == 4032 && back.wire.pixel_array_height == 3024, "the back camera's array is the sensor's");
        require(back.wire.zoom_max_q16 == 6 * one && back.info.zoomMaximum == 6.0f, "the back camera zooms to the anchor's 6");
        require(sweepOf(back).total() == 0, "the sweep of the back camera has no error");
    }
}

// The bound is the arithmetic of the sweep. The model leaves a crop of 26 pixels or more on the shorter side within 5
// percent through the camera service and the HAL, and a crop below that fails on its rounding, in whatever shape the array
// is; 32 is the margin. Every array of every common shape and size is honoured to its stated maximum, and a bound of the
// shorter side over 24 fails the real arrays, so the bound does not hold by being low.
void testTheMaximumZoomOfAPixelArrayHoldsTheSweepInEveryShape()
{
    require(maximumZoomOfPixelArray(2016, 1512) == 47.25f, "the front camera's array");
    require(maximumZoomOfPixelArray(4032, 3024) == 94.5f, "a 12 MP array");
    require(maximumZoomOfPixelArray(1512, 2016) == 47.25f, "a portrait array");
    require(maximumZoomOfPixelArray(1920, 1080) == 33.75f && maximumZoomOfPixelArray(3840, 2160) == 67.5f, "16:9 arrays");
    require(maximumZoomOfPixelArray(0, 0) == 1.0f && maximumZoomOfPixelArray(640, 0) == 1.0f && maximumZoomOfPixelArray(16, 16) == 1.0f &&
                maximumZoomOfPixelArray(32, 32) == 1.0f && maximumZoomOfPixelArray(64, 64) == 2.0f,
            "an array too small to zoom has no zoom, and never a ratio below 1");
    const std::pair<int, int> shapes[] = {{4, 3}, {16, 9}, {16, 10}, {3, 2}, {5, 4}, {1, 1}, {3, 4}, {9, 16}};
    // The shapes' arrays of whole even sides (several units make one array of a shape whose width is a multiple of 16).
    std::set<std::pair<std::uint32_t, std::uint32_t>> arrays;
    for (const auto& [wide, high] : shapes)
        for (int unit = 120; unit <= 2016; unit += 8) {
            const std::uint32_t width = std::uint32_t(unit / wide * wide) & ~1u, height = std::uint32_t(unit / wide * high) & ~1u;
            if (width < 256 || height < 256 || width > 8064 || height > 8064) continue;
            if (!arrays.emplace(width, height).second) continue;
            const float maximum = maximumZoomOfPixelArray(width, height);
            // The shorter side over 32 never falls below the ratio 1: the sweep of 15 steps is only for a camera that zooms.
            const auto errors = zoom::digital_zoom_sweep({0, 0, std::int32_t(width), std::int32_t(height)}, maximum);
            require(errors.total() == 0, "the sweep of a " + std::to_string(width) + "x" + std::to_string(height) +
                                             " array at its maximum " + std::to_string(maximum) + ": " + errors.steps);
        }
    require(arrays.size() == 1464, "many arrays were swept");
    // On the real arrays no maximum from 2 up to the bound fails (the bound is not a lucky one; a range under about 1.05 has
    // steps of under two pixels, which the strict shrinking of the sweep fails), and the sweep fails at some maximum between
    // the bound and the shorter side over 24 (the arithmetic is not met by a lower bound than 32).
    for (const auto& [width, height] : {std::pair<std::int32_t, std::int32_t> {2016, 1512}, {3088, 2316}, {4032, 3024}}) {
        const float bound = maximumZoomOfPixelArray(std::uint32_t(width), std::uint32_t(height));
        for (float maximum = 2.0f; maximum <= bound; maximum += 0.25f)
            require(zoom::digital_zoom_sweep({0, 0, width, height}, maximum).total() == 0,
                    "the sweep of a " + std::to_string(width) + "x" + std::to_string(height) + " array at " + std::to_string(maximum));
        bool failed = false;
        for (float maximum = bound + 0.25f; maximum <= float(std::min(width, height)) / 24.0f; maximum += 0.25f)
            failed = failed || zoom::digital_zoom_sweep({0, 0, width, height}, maximum).total() > 0;
        require(failed, "a bound of the shorter side over 24 would fail the real arrays, and the sweep shows it");
    }
}

// The camera whose array is the sensor's keeps the platform's zoom whatever its size: nothing was fitted, so nothing
// is said of the zoom. (A camera that keeps a Bayer still keeps the sensor's array too, and so its zoom.)
void testAnArrayThatWasNotFittedKeepsThePlatformsZoom()
{
    constexpr std::uint32_t one = 65536;
    // A back camera whose sensor is the 2016x1512 of its largest photo: nothing to fit, so nothing is said of the zoom.
    CameraInfo small;
    small.identifier = "small-back";
    small.position = CameraPosition::back;
    small.lens = CameraLensKind::wide;
    small.pixelArrayWidth = 2016;
    small.pixelArrayHeight = 1512;
    small.zoomMaximum = 128.875f;
    small.captureFormats = {{1920, 1440, {{1, 30}}, {{2016, 1512}, {1920, 1440}}, true, false}};
    small.captureFormats[0].maximumZoom = 94.5f;
    small.videoFormats.push_back({1920, 1440, 1, 30, false});
    small.stillSizes = {{2016, 1512}, {1920, 1440}};
    const auto kept = arrangeCameras(std::vector<CameraInfo> {small}, {}, "phone", CalibrationStore(), {});
    require(kept.size() == 1 && kept[0].wire.pixel_array_width == 2016 && kept[0].wire.pixel_array_height == 1512,
            "its array is its largest photo's, as the sensor gave it");
    require(kept[0].wire.zoom_max_q16 == std::uint32_t(94.5f * float(one)), "and its zoom is the platform's");
    // The same camera on a 4032x3024 sensor has its array fitted to the photos, and so its zoom.
    auto sensor = small;
    sensor.pixelArrayWidth = 4032;
    sensor.pixelArrayHeight = 3024;
    const auto fitted = arrangeCameras(std::vector<CameraInfo> {sensor}, {}, "phone", CalibrationStore(), {});
    require(fitted.size() == 1 && fitted[0].wire.pixel_array_width == 2016 && fitted[0].wire.pixel_array_height == 1512 &&
                fitted[0].wire.zoom_max_q16 == std::uint32_t(47.25f * float(one)),
            "fitted to 2016x1512, it is stated up to 47.25");
    // The cap is a ceiling and not a value: a zoom under it is the platform's, and a camera that does not zoom stays one.
    sensor.captureFormats[0].maximumZoom = 10.0f;
    const auto low = arrangeCameras(std::vector<CameraInfo> {sensor}, {}, "phone", CalibrationStore(), {});
    require(low.size() == 1 && low[0].wire.pixel_array_width == 2016 && low[0].wire.zoom_max_q16 == 10 * one,
            "a zoom the array honours is left as it is");
    sensor.captureFormats[0].maximumZoom = 1.0f;
    sensor.zoomMaximum = 1.0f;
    const auto flat = arrangeCameras(std::vector<CameraInfo> {sensor}, {}, "phone", CalibrationStore(), {});
    require(flat.size() == 1 && flat[0].wire.zoom_min_q16 == one && flat[0].wire.zoom_max_q16 == one,
            "a camera without a zoom has none after the fit, and its range holds 1.0");
    // A small array is stated up to its own shorter side over 32 pixels, and one too small to zoom at all at 1.0, never below.
    for (const auto& [width, height, expected] : {std::tuple<std::uint32_t, std::uint32_t, float> {160, 120, 3.75f}, {32, 24, 1.0f}}) {
        CameraInfo tiny = sensor;
        tiny.identifier = "tiny";
        tiny.zoomMaximum = 128.875f;
        tiny.captureFormats = {{width, height, {{1, 30}}, {{width, height}}, true, false}};
        tiny.captureFormats[0].maximumZoom = 94.5f;
        tiny.videoFormats = {{width, height, 1, 30, false}};
        tiny.stillSizes = {{width, height}};
        const auto cut = arrangeCameras(std::vector<CameraInfo> {tiny}, {}, "phone", CalibrationStore(), {});
        require(cut.size() == 1 && cut[0].wire.pixel_array_width == width && cut[0].wire.zoom_min_q16 == one &&
                    cut[0].wire.zoom_max_q16 == std::uint32_t(expected * float(one)),
                "a small fitted array is stated up to its shorter side over 32 pixels, and never under 1.0");
    }
    // The ceiling never takes the range under its own minimum.
    CameraInfo raised = sensor;
    raised.identifier = "raised";
    raised.zoomMinimum = 2.0f;
    raised.zoomMaximum = 128.875f;
    raised.captureFormats = {{32, 24, {{1, 30}}, {{32, 24}}, true, false}};
    raised.captureFormats[0].maximumZoom = 94.5f;
    raised.videoFormats = {{32, 24, 1, 30, false}};
    raised.stillSizes = {{32, 24}};
    const auto floor = arrangeCameras(std::vector<CameraInfo> {raised}, {}, "phone", CalibrationStore(), {});
    require(floor.size() == 1 && floor[0].wire.zoom_min_q16 == 2 * one && floor[0].wire.zoom_max_q16 == 2 * one,
            "a ceiling under the range's own minimum leaves the minimum");
}

// A camera that lists no capture formats, of a sensor of the size given, that offers the photo and video sizes given and whose
// platform zoom is far beyond any array's (200).
CameraInfo cameraOfASensor(CameraPosition position, std::uint32_t width, std::uint32_t height, std::vector<CameraStillSize> stills,
                           std::vector<CameraVideoFormat> video, float zoomMaximum = 200.0f)
{
    CameraInfo info;
    info.identifier = "sensor";
    info.position = position;
    info.lens = CameraLensKind::wide;
    info.pixelArrayWidth = width;
    info.pixelArrayHeight = height;
    info.zoomMaximum = zoomMaximum;
    info.stillSizes = std::move(stills);
    info.videoFormats = std::move(video);
    return info;
}

CameraDescription describedAlone(const CameraInfo& info, CameraTier tier, const CalibrationStore& store = CalibrationStore())
{
    ArrangementOptions options;
    options.tier = tier;
    const auto cameras = arrangeCameras(std::vector<CameraInfo> {info}, {}, "sensor", store, options);
    require(cameras.size() == 1, "the camera is described");
    return cameras[0];
}

// The cap engages where the platform's zoom is beyond what the array honours, which no synthetic camera's is: a front camera
// of a 48 MP sensor takes the array of its largest photo or its largest video, whichever the tier lets be larger, and its zoom
// ends at the shorter side of that array over 32, in the tier that makes the array larger as in the one that makes it smaller.
// A portrait array is cropped by its shorter side, which is its width. Neither the platform's zoom nor the sensor's array states
// any of it.
void testAFittedArrayIsCappedInEveryTierAndShape()
{
    constexpr std::uint32_t one = 65536;
    const auto front = cameraOfASensor(CameraPosition::front, 8064, 6048, {{8064, 6048}, {2016, 1512}, {1008, 756}},
                                       {{640, 480, 1, 30, false}, {1920, 1080, 1, 60, false}, {3840, 2160, 1, 30, false}});
    struct Row {
        CameraTier tier;
        std::uint32_t width, height;
        float zoom;
    };
    for (const auto& row : {Row {CameraTier::small, 2016, 1512, 47.25f}, Row {CameraTier::large, 3840, 2880, 90.0f}}) {
        const auto camera = describedAlone(front, row.tier);
        const std::string which = row.tier == CameraTier::small ? "small tier: " : "large tier: ";
        require(camera.wire.pixel_array_width == row.width && camera.wire.pixel_array_height == row.height, which + "the array is fitted");
        require(camera.wire.zoom_max_q16 == std::uint32_t(row.zoom * float(one)) && camera.info.zoomMaximum == row.zoom,
                which + "the zoom ends at the shorter side of the array over 32, and not at the platform's 200");
        require(sweepOf(camera).total() == 0, which + "and the sweep holds: " + sweepOf(camera).steps);
        require(zoom::digital_zoom_sweep({0, 0, std::int32_t(row.width), std::int32_t(row.height)}, 200.0f).total() > 0,
                which + "the platform's 200 would fail it");
    }

    // A portrait array: the same photos and video turned, from a sensor that is taller than it is wide.
    const auto portrait = cameraOfASensor(CameraPosition::back, 3024, 4032, {{1512, 2016}, {756, 1008}}, {{640, 480, 1, 30, false}}, 94.5f);
    for (const auto tier : {CameraTier::small, CameraTier::large}) {
        const auto camera = describedAlone(portrait, tier);
        require(camera.wire.pixel_array_width == 1512 && camera.wire.pixel_array_height == 2016, "the portrait array is fitted");
        require(camera.wire.zoom_max_q16 == std::uint32_t(47.25f * float(one)),
                "a portrait array zooms as far as its width, the shorter side, honours: 47.25, and not its height's 63");
        require(sweepOf(camera).total() == 0 && zoom::digital_zoom_sweep({0, 0, 1512, 2016}, 94.5f).total() > 0,
                "the sweep holds at 47.25 and fails at the platform's 94.5");
    }
    // A square one, whose sides are the same.
    const auto square = describedAlone(cameraOfASensor(CameraPosition::back, 4032, 4032, {{1512, 1512}}, {{640, 480, 1, 30, false}}),
                                       CameraTier::small);
    require(square.wire.pixel_array_width == 1512 && square.wire.pixel_array_height == 1512 &&
                square.wire.zoom_max_q16 == std::uint32_t(47.25f * float(one)),
            "a square array's shorter side is either");

    // A camera that lists its formats, in the large tier: the formats of the phone's front camera.
    const auto infos = frontCamerasWithTheFormatsZoom(uml::testing::phoneFrontFormats(), 94.5f);
    ArrangementOptions options;
    options.tier = CameraTier::large;
    const auto cameras = arrangeCameras(infos, std::vector<std::vector<std::size_t>> {{0, 1}}, "phone", CalibrationStore(), options);
    const auto& anchored = ofPlatformCamera(cameras, 1);
    require(anchored.anchor && anchored.wire.pixel_array_width == 2016 && anchored.wire.pixel_array_height == 1512 &&
                anchored.wire.zoom_max_q16 == std::uint32_t(47.25f * float(one)),
            "an anchored front camera of the large tier is fitted and capped as well");
    require(sweepOf(anchored).total() == 0, "and the sweep holds: " + sweepOf(anchored).steps);
}

// A camera whose RAW is advertised keeps the sensor's array (the Bayer still's own size states it), and so the platform's
// zoom, even where the zoom is beyond what the array of its photos would honour: the same camera without RAW is fitted and
// capped.
void testACalibratedRawCameraKeepsItsZoom()
{
    constexpr std::uint32_t one = 65536;
    auto back = cameraOfASensor(CameraPosition::back, 8064, 6048, {{8064, 6048}, {4032, 3024}, {2016, 1512}}, {{640, 480, 1, 30, false}},
                                128.875f);
    back.rawStills = true;
    back.rawStillSize = {2016, 1512};
    CalibrationStore store;
    const auto uncalibrated = describedAlone(back, CameraTier::small, store);
    require(!uncalibrated.raw() && uncalibrated.wire.pixel_array_width == 4032 && uncalibrated.wire.pixel_array_height == 3024 &&
                uncalibrated.wire.zoom_max_q16 == std::uint32_t(94.5f * float(one)),
            "without RAW the array is fitted to the largest photo of the tier, and the zoom is capped to 94.5");
    require(store.save("sensor", CalibrationStore::lensKey(back), colorOf(2016, 1512)), "calibrate the camera");
    const auto calibrated = describedAlone(back, CameraTier::small, store);
    require(calibrated.raw() && calibrated.wire.pixel_array_width == 8064 && calibrated.wire.pixel_array_height == 6048,
            "with RAW the sensor's array is left as it is");
    require(calibrated.wire.zoom_max_q16 == std::uint32_t(128.875f * float(one)) && calibrated.info.zoomMaximum == 128.875f,
            "and so is the platform's zoom, which is more than the same camera's fitted array honours");
    require(sweepOf(calibrated).total() == 0, "which the sweep of the sensor's array holds: " + sweepOf(calibrated).steps);
}

// A camera described again is described as it was: what the description states of a camera (its info) is a camera the device
// describes the same. The zoom of a fitted camera must not come back: the system recommends a zoom for the format a camera runs
// in (94.5 on the phone's front camera, in the frames of its format), which is more than its fitted array honours.
void testAFittedCameraDescribedAgainKeepsItsZoom()
{
    constexpr std::uint32_t one = 65536;
    const auto describedAgain = [](const std::vector<CameraDescription>& cameras, const std::vector<std::vector<std::size_t>>& sets) {
        std::vector<CameraInfo> infos;
        for (const auto& camera : cameras) infos.push_back(camera.info);
        return arrangeCameras(infos, sets, "phone", CalibrationStore(), {});
    };
    // The phone's front camera with a recommendation for every one of its formats, and the back camera's own.
    auto infos = frontCamerasWithTheFormatsZoom(uml::testing::phoneFrontFormats(), 94.5f);
    for (auto& format : infos[1].captureFormats) format.recommendedZoomMaximum = 94.5f;
    const std::vector<std::vector<std::size_t>> sets {{0, 1}};
    const auto first = arrangeCameras(infos, sets, "phone", CalibrationStore(), {});
    const auto& front = ofPlatformCamera(first, 1);
    require(front.wire.pixel_array_width == 2016 && front.wire.pixel_array_height == 1512 &&
                front.wire.zoom_max_q16 == std::uint32_t(47.25f * float(one)),
            "the front camera is fitted and capped to 47.25, whatever the system recommends of its format");
    const auto second = describedAgain(first, sets);
    const auto third = describedAgain(second, sets);
    for (const auto* again : {&second, &third}) {
        const auto& camera = ofPlatformCamera(*again, 1);
        require(camera.wire.pixel_array_width == 2016 && camera.wire.pixel_array_height == 1512,
                "described again, its array is the one it was fitted to");
        require(camera.wire.zoom_max_q16 == std::uint32_t(47.25f * float(one)) && camera.info.zoomMaximum == 47.25f,
                "and its zoom is still 47.25 and not the system's 94.5");
        require(sweepOf(camera).total() == 0, "so the sweep still holds: " + sweepOf(camera).steps);
        require(ofPlatformCamera(*again, 0).wire.zoom_max_q16 == 6 * one, "the back camera's zoom is its own");
        require(again->size() == first.size(), "the same cameras");
        for (std::size_t index = 0; index < first.size(); ++index)
            require(std::memcmp(&(*again)[index].wire, &first[index].wire, sizeof(virtio_video_camera_desc)) == 0,
                    "and every camera is stated as it was");
    }
    // A camera of no formats, whose zoom is the platform's and whose array is fitted to its photos, is described the same.
    const auto plain = cameraOfASensor(CameraPosition::front, 4032, 3024, {{2016, 1512}, {1008, 756}}, {{640, 480, 1, 30, false}}, 94.5f);
    const auto alone = describedAlone(plain, CameraTier::small);
    const auto aloneAgain = describedAlone(alone.info, CameraTier::small);
    require(alone.wire.zoom_max_q16 == std::uint32_t(47.25f * float(one)) && aloneAgain.wire.zoom_max_q16 == alone.wire.zoom_max_q16,
            "a camera with no formats keeps its zoom as well");
}

// Every synthetic host: whatever zoom a described camera is stated up to, the sweep of the CTS holds on the array it is
// stated with, with the tier's caps on the photos and on the array.
void testEveryDescribedCameraZoomsOnlyAsFarAsItsArrayHonours()
{
    std::size_t swept = 0;
    for (const auto profile : {SyntheticCameraProfile::phone, SyntheticCameraProfile::tablet,
                               SyntheticCameraProfile::tabletDualFront, SyntheticCameraProfile::laptop}) {
        const Host host(profile);
        for (const auto tier : {CameraTier::small, CameraTier::large})
            for (const auto& camera : host.arrange(tier)) {
                const auto errors = sweepOf(camera);
                require(errors.total() == 0, "the sweep of a described camera's zoom: " + errors.steps);
                // A back camera keeps the zoom its lens is stated with: the array's bound is not what ends its range.
                if (camera.info.position == CameraPosition::back)
                    require(maximumDigitalZoomOf(camera) < maximumZoomOfPixelArray(camera.wire.pixel_array_width, camera.wire.pixel_array_height),
                            "the array's bound is not the end of a back camera's range");
                swept += maximumDigitalZoomOf(camera) > 1.0f;
            }
    }
    require(swept > 0, "cameras that zoom were swept");
}

// The range of sensitivities the guest is told is the camera's anchor's (a value only another format takes is refused by
// the device), and every sensitivity a frame or a photo states is held within it: a photo's
// ISO speed rating (it counts the gain a fusion adds) and a device between formats read what the anchor does not take, and
// an application checks every result against the one range.
void testASensitivityIsStatedWithinTheRangeTheGuestWasTold()
{
    // The iPhone's front camera: its 1920x1440 multi-camera anchor takes 20 to 1920 and its other formats up to 3202, and the
    // device's own range is the union.
    auto infos = frontCamerasWithTheFormatsZoom(uml::testing::phoneFrontFormats(), 94.5f);
    auto& front = infos[1];
    front.manualExposure = true;
    front.exposureMinimumNanoseconds = 20'000;
    front.exposureMaximumNanoseconds = 1'000'000'000;
    front.isoMinimum = 20;
    front.isoMaximum = 3202;
    for (auto& format : front.captureFormats) {
        format.isoMinimum = 25;
        format.isoMaximum = 3202;
    }
    for (auto& format : front.captureFormats)
        if (format.width == 1920 && format.height == 1440 && format.multiCamera) {
            format.isoMinimum = 20;
            format.isoMaximum = 1920;
        }
    const auto cameras = arrangeCameras(infos, std::vector<std::vector<std::size_t>> {{0, 1}}, "phone", CalibrationStore(), {});
    const auto& described = ofPlatformCamera(cameras, 1);
    require(described.anchor && front.captureFormats[*described.anchor].isoMaximum == 1920, "the front camera runs in the 1920x1440 format");
    require(described.wire.iso_min == 20 && described.wire.iso_max == 1920, "it is stated with its anchor's 20 to 1920");
    const auto& wire = described.wire;
    require(sensitivityRangeOf(wire).lowest == 20 && sensitivityRangeOf(wire).highest == 1920, "and the range the guest is told is that");
    require(sensitivityWithinRange(wire, 3202) == 1920, "3202, a reading of another format or of a photo, is stated as the most it takes");
    require(sensitivityWithinRange(wire, 1921) == 1920 && sensitivityWithinRange(wire, 1920) == 1920, "to the last value");
    require(sensitivityWithinRange(wire, 19) == 20 && sensitivityWithinRange(wire, 20) == 20 && sensitivityWithinRange(wire, 1) == 20,
            "and 19 as the least");
    require(sensitivityWithinRange(wire, 800) == 800 && sensitivityWithinRange(wire, 21) == 21 && sensitivityWithinRange(wire, 1919) == 1919,
            "a sensitivity within the range is as it was");
    require(sensitivityWithinRange(wire, 0) == 0, "a reading not given is not given");
    require(sensitivityWithinRange(wire, 0xffffffffu) == 1920, "whatever the reading");

    // The range the camera HAL states: the camera's own, widened to hold 100.
    virtio_video_camera_desc narrow {};
    narrow.iso_min = 200;
    narrow.iso_max = 3200;
    require(sensitivityRangeOf(narrow).lowest == 100 && sensitivityRangeOf(narrow).highest == 3200 &&
                sensitivityWithinRange(narrow, 50) == 100 && sensitivityWithinRange(narrow, 150) == 150,
            "a range that starts above 100 is widened down to it");
    narrow.iso_min = 25;
    narrow.iso_max = 50;
    require(sensitivityRangeOf(narrow).lowest == 25 && sensitivityRangeOf(narrow).highest == 100 && sensitivityWithinRange(narrow, 400) == 100,
            "and one that ends below it up to it");
    virtio_video_camera_desc none {};
    require(sensitivityRangeOf(none).lowest == 1 && sensitivityRangeOf(none).highest == 100 && sensitivityWithinRange(none, 3202) == 100 &&
                sensitivityWithinRange(none, 1) == 1,
            "a camera that states none is told 1 to 100, and no more is stated of it");

    // Every camera of every host: no sensitivity leaves its range, and the range holds 100.
    std::size_t seen = 0;
    for (const auto profile : {SyntheticCameraProfile::phone, SyntheticCameraProfile::tablet,
                               SyntheticCameraProfile::tabletDualFront, SyntheticCameraProfile::laptop}) {
        const Host host(profile);
        for (const auto tier : {CameraTier::small, CameraTier::large})
            for (const auto& camera : host.arrange(tier)) {
                const auto range = sensitivityRangeOf(camera.wire);
                require(range.lowest >= 1 && range.lowest <= 100 && range.highest >= 100 && range.lowest <= range.highest,
                        "the range holds 100");
                for (const std::uint32_t reading : {1u, 24u, 99u, 100u, 101u, 1000u, 3200u, 3202u, 6400u, 1'000'000u}) {
                    const auto stated = sensitivityWithinRange(camera.wire, reading);
                    require(stated >= range.lowest && stated <= range.highest, "a stated sensitivity is within the range");
                    require(stated == reading || reading < range.lowest || reading > range.highest, "and only a reading outside it is changed");
                }
                ++seen;
            }
    }
    require(seen > 0, "cameras were seen");
}

// The range the guest is told is the range the camera HAL states from the same description: the formula is written twice, in the
// host and in the HAL, and a camera's wire read by the HAL (its own copy of the layout) gives the same range, whatever the
// description holds. The cameras of every host and a grid of ranges, from none to above 100 at both ends.
void testTheSensitivityRangeIsTheOneTheHalStates()
{
    static_assert(sizeof(virtio_video_camera_desc) == sizeof(andarium::camera::abi::Desc), "the HAL's copy of the wire");
    const auto same = [](const virtio_video_camera_desc& wire) {
        andarium::camera::abi::Desc desc;
        std::memcpy(&desc, &wire, sizeof(desc));
        const auto range = sensitivityRangeOf(wire);
        return range.lowest == std::uint32_t(andarium::camera::sensitivity_min(desc)) &&
               range.highest == std::uint32_t(andarium::camera::sensitivity_max(desc));
    };
    std::size_t checked = 0;
    for (const auto profile : {SyntheticCameraProfile::phone, SyntheticCameraProfile::tablet, SyntheticCameraProfile::tabletDualFront,
                               SyntheticCameraProfile::laptop})
        for (const auto& camera : Host(profile).arrange(CameraTier::small)) {
            require(same(camera.wire), "a described camera's range is the HAL's");
            ++checked;
        }
    // The HAL's maximum is a signed value, so the grid's highest stays within it; its minimum is clamped to 100 and takes the
    // largest unsigned one.
    const std::uint32_t lows[] = {0, 1, 20, 25, 32, 99, 100, 101, 200, 800, 1920, 3200, 102400, 2'000'000'000u, 0xffffffffu};
    const std::uint32_t highs[] = {0, 1, 20, 25, 32, 99, 100, 101, 200, 800, 1920, 3200, 102400, 2'000'000'000u};
    for (const auto low : lows)
        for (const auto high : highs) {
            virtio_video_camera_desc wire {};
            wire.iso_min = low;
            wire.iso_max = high;
            require(same(wire), "the range of " + std::to_string(low) + " to " + std::to_string(high) + " is the HAL's");
            ++checked;
        }
    require(checked > 100, "many ranges were compared");
}

} // namespace

int main()
{
    testPhoneOrder();
    testAZoomCameraIsNotPublished();
    testEveryZoomRangeHoldsOne();
    testOtherHosts();
    testTiers();
    testOfferedStillsFollowTheAnchor();
    testZoomFollowsTheAnchorsRecommendation();
    testTheExposureRangeIsTheAnchorsOwn();
    testTheFramesAnAnchorDeliversNeverExceedTheReservesBuffer();
    testAConcurrentCameraKeepsItsOfferOrRunsAlone();
    testTheGuestIsToldNoMoreThanTheDeviceRuns();
    testAnchorsAreNamedByThePlatformsCameraIndex();
    testACameraWithoutAnAnchorIsNotOffered();
    testHostsWithoutCaptureFormatsOfferTheirSizesUpToTheCap();
    testHostMemoryReserve();
    testTheBufferCheckLine();
    testRawNeedsCalibration();
    testTheCalibratedPairKeepsTheFieldOfView();
    testACalibrationIsAdvertisedOnlyForTheAnchorItWasLearnedIn();
    testWireFormats();
    testQueryPages();
    testFormatAnswers();
    testRates();
    testAnAnchoredCamerasRates();
    testLayout();
    testAFrontCameraIsToldItsLimitedStillsAndAPixelArrayThatAgreesWithThem();
    testThePixelArrayOfACameraWithoutABayerStillAgreesWithItsPhotos();
    testTheFrontStillLimitChangesNoConcurrency();
    testTheFrontStillLimitOnTheSecondRealFrontTable();
    testAFormatThatTheLimitLeavesWithNoPhotoMayStillBeTheAnchor();
    testAFrontCameraWithoutFormatsIsLimitedToo();
    testTheZoomOfAFittedArrayIsWhatTheArrayHonours();
    testTheMaximumZoomOfAPixelArrayHoldsTheSweepInEveryShape();
    testAnArrayThatWasNotFittedKeepsThePlatformsZoom();
    testAFittedArrayIsCappedInEveryTierAndShape();
    testACalibratedRawCameraKeepsItsZoom();
    testAFittedCameraDescribedAgainKeepsItsZoom();
    testEveryDescribedCameraZoomsOnlyAsFarAsItsArrayHonours();
    testASensitivityIsStatedWithinTheRangeTheGuestWasTold();
    testTheSensitivityRangeIsTheOneTheHalStates();
    return 0;
}
