// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "capture_ring.hpp"
#include "capture_source.hpp"
#include "microphone_switch.hpp"
#include "period_clock.hpp"

#include <cstdint>
#include <memory>

namespace uml::audio {

/* The part of microphone capture that touches the system. */
class MicrophoneInput {
public:
    virtual ~MicrophoneInput() = default;

    /* Asks for the microphone and delivers its audio, as interleaved 48 kHz
     * signed 16-bit frames of `channels` channels, to `ring.write()` from an
     * audio thread of its own. Returns false only if the request cannot be
     * made; the system's part (the session, the engine) may finish after it
     * returns, and one that fails is asked for again by revive(), so the
     * caller never waits for the system. */
    [[nodiscard]] virtual bool start(std::uint8_t channels, CaptureRing& ring) noexcept = 0;
    /* Stops the microphone: the system's recording indicator goes out as the
     * engine closes, without the caller waiting for it. No delivery is
     * running, and none will be, when it returns. */
    virtual void stop() noexcept = 0;
    /* Called while the guest records: asks again if the microphone was
     * started and has no engine, without being stopped or interrupted. It is
     * cheap when nothing is wrong, and limits its own retries. */
    virtual void revive() noexcept {}
    /* The guest starts a recording on a microphone that is open already (the
     * switch's standby opened it). Like revive(), except that an interruption
     * that nothing has ended does not hold a new recording back: a start
     * never is, and a recording that begins on an open microphone is as new. */
    virtual void recordingStarted() noexcept {
        revive();
    }
};

/* A capture source that records from the real microphone while the guest
 * records and the user's `MicrophoneSwitch` is on and permitted, and delivers
 * nothing otherwise, so the guest records silence. The input is started only
 * then, and stopped when the guest stops, the switch turns off, or the device
 * resets. While the switch's standby holds (a camera of the guest is in video
 * mode) the input is open before the guest records, so that its first period
 * is not lost to the system opening the microphone; it delivers nothing until
 * the guest starts, and then only audio captured after the start. The switch's
 * wake-up reaches the transport worker through `waker`, which calls
 * handleEvents(). */
[[nodiscard]] std::unique_ptr<CaptureSource> makeMicrophoneCaptureSource(
    std::shared_ptr<MicrophoneSwitch> microphone, std::unique_ptr<MicrophoneInput> input,
    std::shared_ptr<const Waker> waker);

/* The same over the Apple microphone (AVAudioEngine's input node). */
[[nodiscard]] std::unique_ptr<MicrophoneInput> makeAppleMicrophoneInput();

} // namespace uml::audio
