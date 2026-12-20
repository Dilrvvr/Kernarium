// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "apple_microphone_tap.hpp"
#include "capture_block_ring.hpp"
#include "capture_delivery_gate.hpp"

#import <AVFAudio/AVFAudio.h>
#import <CoreAudioTypes/CoreAudioTypes.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>

namespace uml::audio {

/* From the microphone's sink node to the capture ring: what the system
 * delivers each I/O cycle, converted off the real-time thread.
 *
 * The sink node's block runs on the real-time thread of the input, so
 * capture() only copies the cycle's float samples into a CaptureBlockRing and,
 * once a few milliseconds are held, wakes the relay's own thread; it allocates
 * nothing and takes no lock, and the one call it makes outside the ring is the
 * thread's semaphore signal. The thread converts what is held with the
 * microphone's tap (the same code, now fed in small blocks: the system's
 * input tap delivers 100 ms at a time, a sink node what a cycle holds), and
 * the gate decides whether a converted block may still be written to the
 * ring.
 *
 * The relay is made for one input format. A route change, such as a Bluetooth
 * headset joining at another rate, stops the engine, and the microphone then
 * builds a new relay: nothing the real-time thread runs ever sees a format
 * change, and the converter for the new format is made off that thread. */
class MicrophoneRelay final {
public:
    /* The most channels an input may have. */
    static constexpr std::uint32_t maximumChannels = 8;
    /* How much audio is held before the thread is woken. */
    static constexpr double wakeSeconds = 0.020;

    /* `inputFormat` is the sink node's: 32-bit float, one buffer per channel. `converted` holds at least 0.4 s of the
     * ring's format. The thread starts at once, if the format is one the relay takes (valid()). */
    MicrophoneRelay(AVAudioFormat* inputFormat, AVAudioConverter* converter,
        AVAudioPCMBuffer* converted, CaptureRing& ring, std::uint8_t channels,
        std::uint32_t outputRate, std::shared_ptr<CaptureDeliveryGate> gate);
    ~MicrophoneRelay();

    MicrophoneRelay(const MicrophoneRelay&) = delete;
    MicrophoneRelay& operator=(const MicrophoneRelay&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return ready_;
    }

    /* The sink node's block, on the real-time thread. */
    void capture(const AudioTimeStamp* stamp, UInt32 frames, const AudioBufferList* input) noexcept;

    /* Stops the thread, which delivers nothing more once this returns. */
    void shutdown() noexcept;

    /* Frames dropped for want of room, and blocks that were not in the format. */
    [[nodiscard]] std::uint64_t dropped() const noexcept {
        return raw_.dropped();
    }
    [[nodiscard]] std::uint64_t malformed() const noexcept {
        return malformed_.load(std::memory_order_relaxed);
    }

private:
    void run() noexcept;
    void deliver() noexcept;

    const std::uint32_t channels_;
    const std::size_t maximumBlock_;
    const std::size_t convertedRun_;
    const std::size_t wakeFrames_;
    const bool valid_;
    // Set once, by the constructor, when the thread runs; capture() runs only after it.
    bool ready_{};
    CaptureBlockRing raw_;
    AVAudioPCMBuffer* __strong scratch_;
    MicrophoneTap tap_;
    std::shared_ptr<CaptureDeliveryGate> gate_;
    // The signal is made from the real-time thread, through an unretained copy, so that it retains nothing there.
    dispatch_semaphore_t __strong owner_;
    dispatch_semaphore_t __unsafe_unretained wake_;
    std::atomic<bool> signalled_{};
    std::atomic<bool> stopping_{};
    std::atomic<std::uint64_t> malformed_{};
    std::thread thread_;
};

} // namespace uml::audio
