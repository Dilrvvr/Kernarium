// SPDX-License-Identifier: GPL-2.0-or-later

// The microphone's relay from the sink node's block to the capture ring, run on the real AVAudioConverter, fed blocks
// a test makes the way the real-time thread is fed them: nothing here opens the microphone, an audio engine or an
// audio session.

#include "apple_microphone_relay.hpp"
#include "capture_delivery_gate.hpp"
#include "capture_ring.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "wait_until.hpp"

#import <AVFAudio/AVFAudio.h>
#import <CoreAudioTypes/CoreAudioTypes.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <time.h>

namespace {

namespace protocol = uml::audio::protocol;

using uml::audio::CaptureDeliveryGate;
using uml::audio::CaptureRing;
using uml::audio::MicrophoneRelay;
using uml::testing::require;
using uml::testing::waitUntil;

using namespace std::chrono_literals;

constexpr float earlierLevel = 0.5f;
constexpr float recordingLevel = 0.05f;
constexpr int earlierThreshold = 8000;
constexpr std::uint64_t millisecond = 1'000'000ULL;

// Allocations made by the thread that asks to be watched: the real-time call must make none.
thread_local bool watching = false;
std::atomic<std::size_t> allocations{0};

} // namespace

void* operator new(std::size_t size) {
    if (watching)
        allocations.fetch_add(1, std::memory_order_relaxed);
    if (void* const memory = std::malloc(size))
        return memory;
    throw std::bad_alloc();
}

void operator delete(void* memory) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}

namespace {

struct Case {
    double inputRate;
    std::uint8_t channels;
    // The guest's channel count, when it is not the microphone's (zero: the same).
    std::uint8_t guestChannels = 0;
};

constexpr Case cases[] = {
    {48000, 1},
    {44100, 1},
    {16000, 1},
    {48000, 2},
    {44100, 2},
};

[[nodiscard]] std::uint64_t uptime() {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

[[nodiscard]] std::uint64_t hostTime(std::uint64_t nanoseconds) {
    return [AVAudioTime hostTimeForSeconds:static_cast<double>(nanoseconds) / 1e9];
}

/* The relay as the engine builds it, and a way to hand it blocks the way the sink node's block is called. */
struct Rig {
    explicit Rig(const Case& config, std::shared_ptr<CaptureDeliveryGate> shared = nullptr)
        : channels(config.channels),
          guestChannels(config.guestChannels != 0 ? config.guestChannels : config.channels),
          gate(shared ? std::move(shared) : std::make_shared<CaptureDeliveryGate>()),
          input([[AVAudioFormat alloc] initStandardFormatWithSampleRate:config.inputRate
                                                               channels:config.channels]),
          output([[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatInt16
                                                  sampleRate:protocol::sampleRate
                                                    channels:guestChannels
                                                 interleaved:YES]),
          converter([[AVAudioConverter alloc] initFromFormat:input toFormat:output]),
          converted([[AVAudioPCMBuffer alloc] initWithPCMFormat:output frameCapacity:24000]),
          ring(1U << 20),
          list(sizeof(AudioBufferList) + (config.channels - 1U) * sizeof(AudioBuffer)) {
        require(gate->open(gate->next()), "the gate opens");
        relay = std::make_unique<MicrophoneRelay>(
            input, converter, converted, ring, guestChannels, protocol::sampleRate, gate);
        require(relay->valid(), "the relay takes the format");
    }

    /* What the engine does when the microphone is opened again: the relay that was stopped goes, and a new one,
     * with its own converter and its own raw ring, takes its place on the same ring and gate. */
    void reopen() {
        relay->shutdown();
        relay.reset();
        converter = [[AVAudioConverter alloc] initFromFormat:input toFormat:output];
        relay = std::make_unique<MicrophoneRelay>(
            input, converter, converted, ring, guestChannels, protocol::sampleRate, gate);
        require(relay->valid(), "the reopened relay takes the format");
    }

    /* A block of `milliseconds` of input at `level`, captured from `capturedNanoseconds`. */
    void capture(unsigned milliseconds, float level, std::uint64_t capturedNanoseconds) {
        const auto frames = static_cast<std::size_t>(input.sampleRate * milliseconds / 1000);
        planes.assign(channels, std::vector<float>(frames, level));
        auto* buffers = reinterpret_cast<AudioBufferList*>(list.data());
        buffers->mNumberBuffers = channels;
        for (std::uint8_t channel = 0; channel < channels; ++channel) {
            buffers->mBuffers[channel].mNumberChannels = 1;
            buffers->mBuffers[channel].mDataByteSize = static_cast<UInt32>(frames * sizeof(float));
            buffers->mBuffers[channel].mData = planes[channel].data();
        }
        AudioTimeStamp stamp{};
        stamp.mFlags = kAudioTimeStampHostTimeValid;
        stamp.mHostTime = hostTime(capturedNanoseconds);
        relay->capture(&stamp, static_cast<UInt32>(frames), buffers);
    }

    [[nodiscard]] std::vector<std::int16_t> drain() {
        std::vector<std::int16_t> samples(ring.size() / sizeof(std::int16_t));
        const auto count = ring.read(std::span(reinterpret_cast<std::uint8_t*>(samples.data()),
            samples.size() * sizeof(std::int16_t)));
        require(count == samples.size() * sizeof(std::int16_t), "the ring held whole samples");
        return samples;
    }

    [[nodiscard]] std::string name(const char* what) const {
        return std::string(what) + " at " + std::to_string(static_cast<int>(input.sampleRate)) +
            " Hz, " + std::to_string(channels) + " channel(s)";
    }

    std::uint8_t channels;
    std::uint8_t guestChannels;
    std::shared_ptr<CaptureDeliveryGate> gate;
    AVAudioFormat* input;
    AVAudioFormat* output;
    AVAudioConverter* converter;
    AVAudioPCMBuffer* converted;
    CaptureRing ring;
    std::vector<std::uint8_t> list;
    std::vector<std::vector<float>> planes;
    std::unique_ptr<MicrophoneRelay> relay;
};

[[nodiscard]] std::size_t loudSamples(const std::vector<std::int16_t>& samples) {
    return static_cast<std::size_t>(std::count_if(samples.begin(), samples.end(),
        [](std::int16_t sample) { return std::abs(static_cast<int>(sample)) > earlierThreshold; }));
}

[[nodiscard]] std::size_t recordingSamples(const std::vector<std::int16_t>& samples) {
    constexpr int level = static_cast<int>(recordingLevel * 32768.0f);
    return static_cast<std::size_t>(std::count_if(samples.begin(), samples.end(),
        [](std::int16_t sample) { return std::abs(static_cast<int>(sample) - level) < 400; }));
}

/* Blocks of a few milliseconds, as an I/O cycle delivers them, reach the ring converted, at every rate and channel
 * count a microphone has, as one stream. */
void smallBlocksReachTheRingConverted() {
    for (const Case& config : cases) {
        Rig rig(config);
        const std::uint64_t now = uptime();
        for (int block = 0; block < 50; ++block)
            rig.capture(
                10, recordingLevel, now + static_cast<std::uint64_t>(block) * 10 * millisecond);
        // 500 ms in. The converter keeps back what is under one of its own blocks (4096 frames) and gives it up
        // with the next audio, so a stream that has ended is that much short.
        const std::size_t expected = 24000U * config.channels * sizeof(std::int16_t);
        const std::size_t held = 4096U * config.channels * sizeof(std::int16_t);
        require(waitUntil([&] { return rig.ring.size() + held >= expected; }, 10s),
            rig.name("the audio reaches the ring"));
        std::this_thread::sleep_for(50ms);
        const auto kept = rig.drain();
        require(kept.size() * sizeof(std::int16_t) <= expected + 16,
            rig.name("no more than was delivered"));
        require(recordingSamples(kept) >= kept.size() * 9 / 10,
            rig.name("the samples are the input's level"));
    }
}

/* What was captured before the recording's boundary is left out, whenever the thread gets to convert it. */
void whatWasCapturedBeforeTheBoundaryIsLeftOut() {
    for (const Case& config : cases) {
        Rig rig(config);
        const std::uint64_t now = uptime();
        for (int block = 0; block < 20; ++block)
            rig.capture(10, earlierLevel,
                now - 200 * millisecond + static_cast<std::uint64_t>(block) * 10 * millisecond);
        rig.ring.restart(now);
        for (int block = 0; block < 20; ++block)
            rig.capture(
                10, recordingLevel, now + static_cast<std::uint64_t>(block) * 10 * millisecond);
        require(waitUntil([&] { return rig.ring.size() > 10000; }, 10s),
            rig.name("the recording reaches the ring"));
        std::this_thread::sleep_for(50ms);
        const auto kept = rig.drain();
        require(
            loudSamples(kept) == 0, rig.name("no sample of the earlier sound is in the recording"));
        require(recordingSamples(kept) > 100, rig.name("the recording's own audio is"));
    }
}

/* A block the raw ring dropped leaves a mark: the audio after it is a new run for the boundary, whose own time
 * places the cut. Without it the 200 ms the first block was behind the boundary would still be owed when the
 * recording's blocks come, and they would be left out as the continuation of a stream they are not. */
void aDropMarksTheRecordingsFirstBlock() {
    for (const Case& config : cases) {
        // Only at 48 kHz is 180 ms more than the raw ring's block limit (8,192 frames).
        if (config.inputRate != 48000)
            continue;
        Rig rig(config);
        const std::uint64_t boundary = uptime();
        rig.ring.restart(boundary);
        // 20 ms 200 ms before the boundary: the tap owes 200 ms of the stream, and takes 20 of them.
        rig.capture(20, earlierLevel, boundary - 200 * millisecond);
        // 180 ms, the rest of that stretch in one block: 8,640 frames, which the raw ring does not take.
        rig.capture(180, earlierLevel, boundary - 180 * millisecond);
        for (int block = 0; block < 12; ++block)
            rig.capture(10, recordingLevel,
                boundary + static_cast<std::uint64_t>(block) * 10 * millisecond);
        require(
            rig.relay->dropped() == 8640, rig.name("the block over the limit is dropped, whole"));
        require(waitUntil([&] { return rig.ring.size() > 1000; }, 10s),
            rig.name("the recording after the drop reaches the ring"));
        std::this_thread::sleep_for(50ms);
        const auto kept = rig.drain();
        require(loudSamples(kept) == 0, rig.name("none of the earlier sound is in the recording"));
        require(recordingSamples(kept) > 100, rig.name("the recording's own audio is"));
    }
}

/* The real-time call allocates nothing, locks nothing of its own, and is the same call for a block the ring cannot
 * take. */
void theRealTimeCallAllocatesNothing() {
    Rig rig({48000, 2});
    const std::uint64_t now = uptime();
    constexpr std::size_t frames = 480;
    std::vector<std::vector<float>> planes(2, std::vector<float>(frames, recordingLevel));
    std::vector<std::uint8_t> list(sizeof(AudioBufferList) + sizeof(AudioBuffer));
    auto* buffers = reinterpret_cast<AudioBufferList*>(list.data());
    buffers->mNumberBuffers = 2;
    for (int channel = 0; channel < 2; ++channel) {
        buffers->mBuffers[channel].mNumberChannels = 1;
        buffers->mBuffers[channel].mDataByteSize = frames * sizeof(float);
        buffers->mBuffers[channel].mData = planes[static_cast<std::size_t>(channel)].data();
    }
    AudioTimeStamp stamp{};
    stamp.mFlags = kAudioTimeStampHostTimeValid;
    stamp.mHostTime = hostTime(now);
    allocations.store(0);
    for (int block = 0; block < 500; ++block) {
        watching = true;
        rig.relay->capture(&stamp, frames, buffers);
        watching = false;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    require(allocations.load() == 0, "capture() allocated on the real-time thread");
    require(rig.relay->malformed() == 0);
}

/* The stop of a microphone is final: the gate closed by the transport thread keeps what the relay still holds from
 * the ring, and the relay's own shutdown joins its thread. */
void nothingReachesTheRingAfterTheGateClosed() {
    auto gate = std::make_shared<CaptureDeliveryGate>();
    Rig rig({48000, 1}, gate);
    const std::uint64_t now = uptime();
    for (int block = 0; block < 10; ++block)
        rig.capture(10, recordingLevel, now + static_cast<std::uint64_t>(block) * 10 * millisecond);
    require(waitUntil([&] { return rig.ring.size() > 0; }, 10s),
        "the audio reaches the ring while the gate is open");
    (void)gate->next();
    rig.ring.clear();
    for (int block = 10; block < 40; ++block)
        rig.capture(10, recordingLevel, now + static_cast<std::uint64_t>(block) * 10 * millisecond);
    std::this_thread::sleep_for(200ms);
    require(rig.ring.size() == 0, "nothing is written once the gate is closed");
    rig.relay->shutdown();
    rig.capture(10, recordingLevel, now);
    std::this_thread::sleep_for(50ms);
    require(rig.ring.size() == 0, "and nothing after the relay is shut down");
}

/* Audio that arrives after a delivery is delivered too: the thread is woken again, whatever it did before. */
void audioThatArrivesLaterIsDeliveredToo() {
    for (const Case& config : cases) {
        Rig rig(config);
        const std::uint64_t now = uptime();
        for (int block = 0; block < 10; ++block)
            rig.capture(
                10, recordingLevel, now + static_cast<std::uint64_t>(block) * 10 * millisecond);
        require(waitUntil([&] { return rig.ring.size() > 0; }, 10s),
            rig.name("the first audio reaches the ring"));
        std::this_thread::sleep_for(100ms);
        require(!rig.drain().empty());
        for (int block = 10; block < 20; ++block)
            rig.capture(
                10, recordingLevel, now + static_cast<std::uint64_t>(block) * 10 * millisecond);
        require(waitUntil([&] { return rig.ring.size() > 0; }, 3s),
            rig.name("the audio that came later reaches the ring"));
    }
}

/* The thread is woken when 20 ms are held, not for every block: less audio than that waits for the next. */
void aShortBlockWaitsForTheNext() {
    for (const Case& config : cases) {
        Rig rig(config);
        const std::uint64_t now = uptime();
        rig.capture(10, recordingLevel, now);
        std::this_thread::sleep_for(150ms);
        require(rig.ring.size() == 0, rig.name("10 ms of audio does not wake the thread"));
        rig.capture(10, recordingLevel, now + 10 * millisecond);
        require(waitUntil([&] { return rig.ring.size() > 0; }, 10s),
            rig.name("the next block brings the first into the ring"));
    }
}

/* What is queued while the thread is busy is converted in runs of at most 40 ms, so that the converter, which keeps
 * back part of a longer run until its next call, has given up all it was handed once the thread has caught up. */
void aBacklogIsConvertedInSmallRuns() {
    for (const Case& config : cases) {
        // At 16 kHz the converter keeps back about 40 ms by itself, which would hide what this looks for.
        if (config.inputRate < 20000)
            continue;
        Rig rig(config);
        const std::uint64_t now = uptime();
        // A long block keeps the thread converting while the rest of the stream is queued behind it.
        rig.capture(150, recordingLevel, now);
        for (int block = 0; block < 40; ++block)
            rig.capture(10, recordingLevel,
                now + (150 + static_cast<std::uint64_t>(block) * 10) * millisecond);
        // 550 ms in. What the converter still holds back is under 10 ms of the output, which is its own delay.
        const std::size_t expected = 26400U * config.channels * sizeof(std::int16_t);
        const std::size_t tolerance = 480U * config.channels * sizeof(std::int16_t);
        require(waitUntil([&] { return rig.ring.size() + tolerance >= expected; }, 10s),
            rig.name("the backlog reaches the ring but for the converter's own delay"));
    }
}

/* A mono microphone for a stereo guest, and the other way about: the converter changes the channel count, and each
 * guest channel carries the level (a mono input is the same in both; a stereo input of one level downmixes to it). */
void theGuestsChannelCountIsNotTheMicrophones() {
    constexpr Case mixed[] = {
        {48000, 1, 2}, {44100, 1, 2}, {16000, 1, 2}, {48000, 2, 1}, {44100, 2, 1}};
    for (const Case& config : mixed) {
        Rig rig(config);
        const std::uint64_t now = uptime();
        for (int block = 0; block < 50; ++block)
            rig.capture(
                10, recordingLevel, now + static_cast<std::uint64_t>(block) * 10 * millisecond);
        const std::size_t expected = 24000U * rig.guestChannels * sizeof(std::int16_t);
        const std::size_t held = 4096U * rig.guestChannels * sizeof(std::int16_t);
        require(waitUntil([&] { return rig.ring.size() + held >= expected; }, 10s),
            rig.name("the audio reaches the ring"));
        std::this_thread::sleep_for(50ms);
        const auto kept = rig.drain();
        require(
            kept.size() % rig.guestChannels == 0, rig.name("whole frames of the guest's channels"));
        require(kept.size() * sizeof(std::int16_t) <= expected + 16,
            rig.name("no more than was delivered"));
        require(recordingSamples(kept) >= kept.size() * 9 / 10,
            rig.name("every channel of the guest carries the input's level"));
        // The channels of a frame are the same level: no channel is silent.
        std::size_t silent = 0;
        for (std::size_t sample = rig.guestChannels - 1; sample < kept.size();
            sample += rig.guestChannels)
            silent += std::abs(static_cast<int>(kept[sample])) < 100 ? 1 : 0;
        require(silent < kept.size() / rig.guestChannels / 10,
            rig.name("the last channel is not silent"));
    }
}

/* What comes out is the input stream, once and in order, whatever the thread's runs: each 10 ms of the input has
 * its own level, and the levels in the output never go back. A run delivered twice, or after the one that followed
 * it, shows as a step down. */
void theStreamComesOutOnceAndInOrder() {
    for (const Case& config : cases) {
        Rig rig(config);
        const std::uint64_t now = uptime();
        // 400 ms: the raw ring holds half a second.
        constexpr int blocks = 40;
        for (int block = 0; block < blocks; ++block)
            rig.capture(10, 0.02f + 0.01f * static_cast<float>(block),
                now + static_cast<std::uint64_t>(block) * 10 * millisecond);
        // The converter keeps back some of the end of what it was given; most of it comes out.
        const std::size_t expected = 19200U * config.channels * sizeof(std::int16_t);
        require(waitUntil([&] { return rig.ring.size() >= expected * 7 / 10; }, 10s),
            rig.name("the audio reaches the ring"));
        std::this_thread::sleep_for(50ms);
        const auto kept = rig.drain();
        // The mean of each 10 ms of the output; the levels rise by 328 of the 16-bit sample a block.
        const std::size_t window = 480U * config.channels;
        double previous = -1.0;
        std::size_t windows = 0;
        for (std::size_t first = 0; first + window <= kept.size(); first += window) {
            double sum = 0.0;
            for (std::size_t sample = first; sample < first + window; ++sample)
                sum += kept[sample];
            const double mean = sum / static_cast<double>(window);
            require(mean >= previous - 60.0, rig.name("the levels never go back"));
            previous = mean;
            ++windows;
        }
        require(windows >= 14, rig.name("a good part of the stream came out"));
        require(previous > 0.02 * 32768.0 + 10 * 328, rig.name("and it came out far enough"));
    }
}

/* Opening the microphone again makes a relay of its own: what the stopped one held, below the wake threshold, goes
 * with it and is not delivered by the next. */
void whatAStoppedRelayHeldIsNotDeliveredByTheNext() {
    for (const Case& config : cases) {
        Rig rig(config);
        const std::uint64_t now = uptime();
        // 10 ms of the earlier sound: under the 20 ms the thread waits for, so it stays in the relay.
        rig.capture(10, earlierLevel, now);
        std::this_thread::sleep_for(100ms);
        require(rig.ring.size() == 0, rig.name("the relay holds what is under its threshold"));
        rig.reopen();
        for (int block = 0; block < 10; ++block)
            rig.capture(10, recordingLevel,
                now + 20 * millisecond + static_cast<std::uint64_t>(block) * 10 * millisecond);
        require(waitUntil([&] { return rig.ring.size() > 1000; }, 10s),
            rig.name("the reopened relay delivers"));
        std::this_thread::sleep_for(50ms);
        const auto kept = rig.drain();
        require(
            loudSamples(kept) == 0, rig.name("none of what the stopped relay held is delivered"));
        require(recordingSamples(kept) > 100, rig.name("the new relay's own audio is"));
    }
}

/* A block the relay cannot take is counted and never queued. */
void aMalformedBlockIsCountedNotQueued() {
    Rig rig({48000, 2});
    const std::uint64_t now = uptime();
    constexpr std::size_t frames = 480;
    std::vector<std::vector<float>> planes(2, std::vector<float>(frames, recordingLevel));
    std::vector<std::uint8_t> list(sizeof(AudioBufferList) + sizeof(AudioBuffer));
    auto* buffers = reinterpret_cast<AudioBufferList*>(list.data());
    AudioTimeStamp stamp{};
    stamp.mFlags = kAudioTimeStampHostTimeValid;
    stamp.mHostTime = hostTime(now);
    const auto fill = [&] {
        buffers->mNumberBuffers = 2;
        for (int channel = 0; channel < 2; ++channel) {
            buffers->mBuffers[channel].mNumberChannels = 1;
            buffers->mBuffers[channel].mDataByteSize = frames * sizeof(float);
            buffers->mBuffers[channel].mData = planes[static_cast<std::size_t>(channel)].data();
        }
    };
    std::uint64_t counted = 0;
    const auto refused = [&](const char* what) {
        rig.relay->capture(&stamp, frames, buffers);
        require(rig.relay->malformed() == ++counted, what);
    };
    fill();
    buffers->mNumberBuffers = 1;
    refused("a list with fewer buffers than channels is counted");
    fill();
    buffers->mBuffers[1].mNumberChannels = 2;
    refused("an interleaved buffer is counted");
    fill();
    buffers->mBuffers[1].mDataByteSize = (frames - 1) * sizeof(float);
    refused("a buffer too short for the frames is counted");
    fill();
    buffers->mBuffers[0].mData = nullptr;
    refused("a buffer without data is counted");
    fill();
    rig.relay->capture(&stamp, 0, nullptr);
    require(rig.relay->malformed() == ++counted, "no list at all is counted");
    std::this_thread::sleep_for(150ms);
    require(rig.ring.size() == 0, "none of them reached the ring");
}

/* A format the relay does not take is refused when it is made, and its block is counted, not queued. */
void aFormatItDoesNotTakeIsRefused() {
    AVAudioFormat* const integer = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatInt16
                                                                    sampleRate:48000
                                                                      channels:1
                                                                   interleaved:YES];
    AVAudioFormat* const output = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatInt16
                                                                   sampleRate:protocol::sampleRate
                                                                     channels:1
                                                                  interleaved:YES];
    AVAudioConverter* const converter = [[AVAudioConverter alloc] initFromFormat:integer
                                                                        toFormat:output];
    AVAudioPCMBuffer* const converted = [[AVAudioPCMBuffer alloc] initWithPCMFormat:output
                                                                      frameCapacity:24000];
    CaptureRing ring(1U << 16);
    MicrophoneRelay relay(integer, converter, converted, ring, 1, protocol::sampleRate,
        std::make_shared<CaptureDeliveryGate>());
    require(!relay.valid(), "a relay of 16-bit samples is not made");
    relay.capture(nullptr, 0, nullptr);
    require(relay.malformed() == 1, "a block it cannot take is counted");
    relay.shutdown();
}

} // namespace

int main() {
    @autoreleasepool {
        smallBlocksReachTheRingConverted();
        whatWasCapturedBeforeTheBoundaryIsLeftOut();
        aDropMarksTheRecordingsFirstBlock();
        theRealTimeCallAllocatesNothing();
        nothingReachesTheRingAfterTheGateClosed();
        audioThatArrivesLaterIsDeliveredToo();
        aShortBlockWaitsForTheNext();
        aBacklogIsConvertedInSmallRuns();
        theGuestsChannelCountIsNotTheMicrophones();
        theStreamComesOutOnceAndInOrder();
        whatAStoppedRelayHeldIsNotDeliveredByTheNext();
        aMalformedBlockIsCountedNotQueued();
        aFormatItDoesNotTakeIsRefused();
    }
    return EXIT_SUCCESS;
}
