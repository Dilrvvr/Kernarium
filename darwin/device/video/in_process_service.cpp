// SPDX-License-Identifier: GPL-2.0-or-later

#include "in_process_service.hpp"

#include "streams_exit_drain.hpp"
#include "video_decoder.hpp"
#include "video_encoder.hpp"
#include "vhost_user_server.hpp"
#include "virtio_video_device.hpp"
#include "virtio_video_encoder_device.hpp"

#include <cstdio>
#include <stdexcept>
#include <utility>

namespace uml::video {

namespace {

/* The drain that closes the service's streams at an exit that unwinds nothing,
 * or null when it has no slot: the service then serves as before and a line
 * says so. The service's device factory keeps it, so that it lives as long as
 * the service does. */
std::shared_ptr<StreamsExitDrain> closeStreamsAtExit(
    const std::shared_ptr<uml::gpu::RequestGate>& gate)
{
    try {
        return std::make_shared<StreamsExitDrain>(gate);
    } catch (const std::length_error&) {
        std::fputs("Video: no exit drain slot is free; the service's streams are not closed "
                   "at an exit that unwinds nothing\n", stderr);
        return {};
    }
}

} // namespace

std::unique_ptr<uml::gpu::InProcessVhostUserService> makeInProcessService(
    std::shared_ptr<uml::virtio::SharedMemoryRegions> regions)
{
    auto gate = std::make_shared<uml::gpu::RequestGate>();
    auto streamsExit = closeStreamsAtExit(gate);
    return std::make_unique<uml::gpu::InProcessVhostUserService>(
        "Virtio video", "uml-video",
        [streamsExit = std::move(streamsExit)] {
            if (streamsExit)
                streamsExit->bindServiceThread();
            return std::make_unique<VirtioVideoDevice>(
                uml::platform::videoDecodeCapabilities(),
                uml::platform::makeVideoDecoder);
        },
        std::move(regions), std::move(gate));
}

std::unique_ptr<uml::gpu::InProcessVhostUserService> makeInProcessEncoderService(
    std::shared_ptr<uml::virtio::SharedMemoryRegions> regions)
{
    /* Discovery runs on a background thread from here, so the capability
     * query the guest sends at probe rarely waits for it. */
    uml::platform::prepareVideoEncodeCapabilities();
    auto gate = std::make_shared<uml::gpu::RequestGate>();
    auto streamsExit = closeStreamsAtExit(gate);
    return std::make_unique<uml::gpu::InProcessVhostUserService>(
        "Virtio video encoder", "uml-video-encoder",
        [streamsExit = std::move(streamsExit)] {
            if (streamsExit)
                streamsExit->bindServiceThread();
            return std::make_unique<VirtioVideoEncoderDevice>(
                uml::platform::videoEncodeCapabilities(),
                uml::platform::makeVideoEncoder);
        },
        std::move(regions), std::move(gate));
}

} // namespace uml::video
