// SPDX-License-Identifier: GPL-2.0-or-later

#include "apple_microphone_relay.hpp"

#include <pthread.h>
#include <pthread/qos.h>

#include <algorithm>
#include <bit>
#include <utility>

namespace uml::audio {
namespace {

// The longest run the thread converts at once, in seconds of input: the converted run fits the converter's output
// buffer, which holds 0.4 s at the ring's rate.
constexpr double longestRunSeconds = 0.4;
// The most input frames of one block, whatever the rate.
constexpr std::size_t mostFramesPerRun = 8192;
// How much of the ring one call of the converter takes, in seconds of input. The converter keeps back part of a
// longer call and gives it up only with the next one, which would add its length to the age of the sound.
constexpr double convertedRunSeconds = 0.040;
// How much the ring keeps for a thread that is late, in seconds of input.
constexpr double ringSeconds = 0.5;
constexpr std::size_t blockCapacity = 512;

[[nodiscard]] bool takesFormat(
    AVAudioFormat* format, AVAudioPCMBuffer* converted, std::uint32_t outputRate) noexcept {
    return format != nil && format.commonFormat == AVAudioPCMFormatFloat32 &&
        !format.isInterleaved && format.channelCount >= 1 &&
        format.channelCount <= MicrophoneRelay::maximumChannels && format.sampleRate >= 8000.0 &&
        converted != nil &&
        converted.frameCapacity >= static_cast<AVAudioFrameCount>(longestRunSeconds * outputRate);
}

[[nodiscard]] std::size_t convertedRunFrames(AVAudioFormat* format) noexcept {
    return format == nil ? 1
                         : std::max<std::size_t>(1,
                               static_cast<std::size_t>(format.sampleRate * convertedRunSeconds));
}

[[nodiscard]] std::size_t runFrames(AVAudioFormat* format) noexcept {
    return format == nil
        ? 1
        : std::min(mostFramesPerRun,
              std::max<std::size_t>(
                  1, static_cast<std::size_t>(format.sampleRate * longestRunSeconds)));
}

} // namespace

MicrophoneRelay::MicrophoneRelay(AVAudioFormat* inputFormat, AVAudioConverter* converter,
    AVAudioPCMBuffer* converted, CaptureRing& ring, std::uint8_t channels, std::uint32_t outputRate,
    std::shared_ptr<CaptureDeliveryGate> gate)
    : channels_(inputFormat != nil ? std::min(inputFormat.channelCount, maximumChannels) : 0),
      maximumBlock_(runFrames(inputFormat)), convertedRun_(convertedRunFrames(inputFormat)),
      wakeFrames_(
          inputFormat != nil ? static_cast<std::size_t>(inputFormat.sampleRate * wakeSeconds) : 0),
      valid_(takesFormat(inputFormat, converted, outputRate) && converter != nil),
      raw_(channels_,
          inputFormat != nil ? static_cast<std::size_t>(inputFormat.sampleRate * ringSeconds) : 1,
          blockCapacity, maximumBlock_),
      scratch_(valid_ ? [[AVAudioPCMBuffer alloc]
                            initWithPCMFormat:inputFormat
                                frameCapacity:static_cast<AVAudioFrameCount>(maximumBlock_)]
                      : nil),
      tap_(converter, converted, ring, channels, outputRate), gate_(std::move(gate)),
      owner_(dispatch_semaphore_create(0)), wake_(owner_) {
    if (valid_ && scratch_ != nil && scratch_.floatChannelData != nullptr) {
        ready_ = true;
        thread_ = std::thread([this] { run(); });
    }
}

MicrophoneRelay::~MicrophoneRelay() {
    shutdown();
}

void MicrophoneRelay::capture(
    const AudioTimeStamp* stamp, UInt32 frames, const AudioBufferList* input) noexcept {
    const float* planes[maximumChannels];
    if (!ready_ || input == nullptr || input->mNumberBuffers != channels_) {
        malformed_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    for (std::uint32_t channel = 0; channel < channels_; ++channel) {
        const AudioBuffer& buffer = input->mBuffers[channel];
        if (buffer.mData == nullptr || buffer.mNumberChannels != 1 ||
            buffer.mDataByteSize < frames * sizeof(float)) {
            malformed_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        planes[channel] = static_cast<const float*>(buffer.mData);
    }
    const std::uint64_t time =
        stamp != nullptr && (stamp->mFlags & kAudioTimeStampHostTimeValid) != 0 ? stamp->mHostTime
                                                                                : 0;
    (void)raw_.push(planes, frames, time);
    if (raw_.held() >= wakeFrames_ && !signalled_.exchange(true, std::memory_order_acq_rel))
        dispatch_semaphore_signal(wake_);
}

void MicrophoneRelay::shutdown() noexcept {
    if (!thread_.joinable())
        return;
    stopping_.store(true, std::memory_order_release);
    dispatch_semaphore_signal(wake_);
    thread_.join();
}

void MicrophoneRelay::run() noexcept {
    pthread_setname_np("microphone-relay");
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    for (;;) {
        dispatch_semaphore_wait(wake_, DISPATCH_TIME_FOREVER);
        if (stopping_.load(std::memory_order_acquire))
            return;
        // Cleared before the ring is read: audio that arrives after the read signals again.
        signalled_.store(false, std::memory_order_seq_cst);
        deliver();
    }
}

void MicrophoneRelay::deliver() noexcept {
    @autoreleasepool {
        float* planes[maximumChannels];
        for (std::uint32_t channel = 0; channel < channels_; ++channel)
            planes[channel] = scratch_.floatChannelData[channel];
        std::uint64_t time = 0;
        bool afterDrop = false;
        while (const std::size_t frames = raw_.pop(planes, convertedRun_, time, &afterDrop)) {
            scratch_.frameLength = static_cast<AVAudioFrameCount>(frames);
            (void)gate_->deliver([&] {
                AVAudioTime* const when = time != 0 ? [AVAudioTime timeWithHostTime:time] : nil;
                tap_.receive(scratch_, when, afterDrop);
            });
        }
    }
}

} // namespace uml::audio
