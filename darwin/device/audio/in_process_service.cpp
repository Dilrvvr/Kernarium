// SPDX-License-Identifier: GPL-2.0-or-later

#include "in_process_service.hpp"

#include "capture_source.hpp"
#include "microphone_capture_source.hpp"
#include "period_clock.hpp"
#include "playback_sink.hpp"
#include "vhost_user_server.hpp"
#include "virtio_sound_device.hpp"

#include <pthread.h>
#include <pthread/qos.h>

namespace uml::audio {

std::unique_ptr<uml::gpu::InProcessVhostUserService> makeInProcessService(
    const ServiceOptions& options)
{
    return std::make_unique<uml::gpu::InProcessVhostUserService>(
        "Virtio Sound", "uml-audio", [options] {
            // This thread carries every period between the guest and the
            // host's output, a few milliseconds of slack at a time: it runs
            // above the default so that a busy host does not hold a period
            // back. Never real-time, which the system may take away from a
            // thread that holds the CPU.
            (void)::pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
            // The device's construction is busy from its first statement: the
            // host's hold does not stop its thread between the sink, the
            // microphone source and the device, whose constructors take locks
            // that other threads use.
            const AudioBackground::HoldBusy busy(options.background);
            auto clock = makePeriodClock();
            // One output for each of the guest's two playback streams: the
            // host mixes them. The second is made when the guest first sets
            // its stream up, so that a guest that plays on one stream never
            // has a second output in the audio session.
            const auto makeSink = [options, clock](PlaybackOutput output) {
                return options.output == OutputMode::null
                    ? makeNullPlaybackSink()
                    : makeApplePlaybackSink(clock, options.background, output);
            };
            auto sink = makeSink(PlaybackOutput::first);
            PlaybackSinkFactory secondSink = [makeSink] {
                return makeSink(PlaybackOutput::second);
            };
            auto capture = options.microphone
                ? makeMicrophoneCaptureSource(
                      options.microphone, makeAppleMicrophoneInput(), clock)
                : makeSilentCaptureSource();
            return std::make_unique<VirtioSoundDevice>(
                std::move(sink), std::move(secondSink), std::move(capture),
                std::move(clock), options.background);
        });
}

} // namespace uml::audio
