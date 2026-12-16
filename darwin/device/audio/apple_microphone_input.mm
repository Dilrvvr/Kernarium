// SPDX-License-Identifier: GPL-2.0-or-later

#include "microphone_capture_source.hpp"

#include "apple_microphone_relay.hpp"
#include "audio_session.hpp"
#include "capture_delivery_gate.hpp"
#include "microphone_actor.hpp"
#include "protocol.hpp"

#import <AVFAudio/AVFAudio.h>
#import <Foundation/Foundation.h>
#import <TargetConditionals.h>

#include <chrono>
#include <functional>
#include <memory>
#include <utility>

namespace uml::audio {
namespace {

// What the converter's output buffer holds, in frames of the guest's rate: the relay's longest run, 0.4 s, with room
// over.
constexpr AVAudioFrameCount maximumConvertedFrames = 24000;
/* The engine calls that report an error exist from iOS 27; below it a failed
 * call raises an exception, which the caller's catch turns into the same
 * refusal. iOS 27 deprecates the old call, which a host from iOS 27 on (macOS
 * included) never reaches. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
[[nodiscard]] bool connectInput(AVAudioEngine* engine, AVAudioNode* from, AVAudioNode* to,
    AVAudioFormat* format, NSError** error) {
    if (@available(iOS 27.0, *))
        return [engine connect:from to:to format:format error:error];
    [engine connect:from to:to format:format];
    return true;
}
#pragma clang diagnostic pop

/* The microphone's engine over the system: an AVAudioEngine whose input node
 * feeds a sink node, and the relay that moves what the sink node receives to
 * the capture ring. Nothing here exists until the actor builds it, and the
 * actor builds it only for a guest that records while the user's setting is on
 * and permitted, so no AVAudioEngine input node is touched otherwise. */
class AppleEngine final : public MicrophoneSystem::Engine {
public:
    AppleEngine(
        AVAudioEngine* engine, AVAudioSinkNode* sink, std::shared_ptr<MicrophoneRelay> relay)
        : engine_(engine), sink_(sink), relay_(std::move(relay)) {}

    ~AppleEngine() override {
        close();
    }

    void observeChanges(std::function<void()> changed) override {
        observer_ = [NSNotificationCenter.defaultCenter
            addObserverForName:AVAudioEngineConfigurationChangeNotification
                        object:engine_
                         queue:nil
                    usingBlock:^(NSNotification*) {
                      changed();
                    }];
    }

    bool start() override {
        @try {
            NSError* error = nil;
            return [engine_ startAndReturnError:&error];
        } @catch (NSException*) {
            return false;
        }
    }

    void close() noexcept override {
        if (observer_ != nil) {
            [NSNotificationCenter.defaultCenter removeObserver:observer_];
            observer_ = nil;
        }
        @try {
            if (engine_ != nil) {
                [engine_ stop];
                if (sink_ != nil)
                    [engine_ detachNode:sink_];
            }
        } @catch (NSException*) {
        }
        engine_ = nil;
        sink_ = nil;
        // The engine has stopped, so the real-time thread no longer calls the relay.
        if (relay_ != nullptr) {
            relay_->shutdown();
            relay_.reset();
        }
    }

private:
    AVAudioEngine* __strong engine_;
    AVAudioSinkNode* __strong sink_;
    std::shared_ptr<MicrophoneRelay> relay_;
    id __strong observer_{};
};

class AppleSystem final : public MicrophoneSystem {
public:
    AppleSystem()
        : queue_(dispatch_queue_create("microphone-engine",
              dispatch_queue_attr_make_with_qos_class(
                  DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0))) {}

    void post(std::function<void()> task) override {
        dispatch_async(queue_, ^{
          task();
        });
    }

    void runAndWait(std::function<void()> task) override {
        dispatch_sync(queue_, ^{
          task();
        });
    }

    session::Acquired acquire(session::Guard guard) noexcept override {
        return session::acquire(session::Client::capture, guard);
    }

    void release() noexcept override {
        session::release(session::Client::capture);
    }

    bool otherAudioPlaying() noexcept override {
        return session::otherAudioPlaying();
    }

    std::int64_t steadyNanoseconds() noexcept override {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    /* The relay for the new format is made here, on the queue, never on the
     * real-time thread. */
    std::unique_ptr<MicrophoneSystem::Engine> build(std::uint8_t channels, CaptureRing& ring,
        const std::shared_ptr<CaptureDeliveryGate>& gate) override {
        @try {
            AVAudioEngine* created = [[AVAudioEngine alloc] init];
            AVAudioInputNode* input = created.inputNode;
            AVAudioFormat* inputFormat = [input outputFormatForBus:0];
            if (inputFormat == nil || inputFormat.sampleRate <= 0 || inputFormat.channelCount == 0)
                return nullptr;
            // The sink node takes what the input produces, as 32-bit float with a buffer for each channel.
            AVAudioFormat* sinkFormat =
                [[AVAudioFormat alloc] initStandardFormatWithSampleRate:inputFormat.sampleRate
                                                               channels:inputFormat.channelCount];
            AVAudioFormat* outputFormat =
                [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatInt16
                                                 sampleRate:protocol::sampleRate
                                                   channels:channels
                                                interleaved:YES];
            AVAudioConverter* converter = [[AVAudioConverter alloc] initFromFormat:sinkFormat
                                                                          toFormat:outputFormat];
            AVAudioPCMBuffer* converted =
                [[AVAudioPCMBuffer alloc] initWithPCMFormat:outputFormat
                                              frameCapacity:maximumConvertedFrames];
            if (sinkFormat == nil || outputFormat == nil || converter == nil || converted == nil)
                return nullptr;
            const auto relay = std::make_shared<MicrophoneRelay>(
                sinkFormat, converter, converted, ring, channels, protocol::sampleRate, gate);
            if (!relay->valid())
                return nullptr;
            AVAudioSinkNode* sink = [[AVAudioSinkNode alloc]
                initWithReceiverBlock:^OSStatus(const AudioTimeStamp* stamp,
                    AVAudioFrameCount frames, const AudioBufferList* data) {
                  relay->capture(stamp, frames, data);
                  return noErr;
                }];
            [created attachNode:sink];
            NSError* error = nil;
            if (!connectInput(created, input, sink, sinkFormat, &error)) {
                relay->shutdown();
                return nullptr;
            }
            // No prepare here: it may activate the session, and the actor has not yet asked, just
            // before the engine starts (which prepares), whether this open is still wanted.
            return std::make_unique<AppleEngine>(created, sink, relay);
        } @catch (NSException*) {
            return nullptr;
        }
    }

private:
    dispatch_queue_t __strong queue_;
};

class AppleMicrophoneInput final : public MicrophoneInput {
public:
    AppleMicrophoneInput() : capture_(MicrophoneActor::make(std::make_unique<AppleSystem>())) {
#if TARGET_OS_IPHONE
        const std::weak_ptr<MicrophoneActor> weak = capture_;
        if (@available(iOS 27.0, *)) {
            /* iOS 27 replaces the interruption notification with two, which
             * the playback sink observes too: the session becoming inactive,
             * which also reports the app's own deactivations (its release of
             * the session when the microphone stops), and the system's
             * resumption recommendation. An interruption is a deactivation
             * that carries an interruption context. */
            deactivationObserver_ = [NSNotificationCenter.defaultCenter
                addObserverForName:AVAudioSessionDidBecomeInactiveNotification
                            object:[AVAudioSession sharedInstance]
                             queue:nil
                        usingBlock:^(NSNotification* notification) {
                          const auto capture = weak.lock();
                          if (!capture)
                              return;
                          const AVAudioSessionDeactivationContext* context =
                              notification.userInfo[AVAudioSessionDeactivationContextKey];
                          if (context.interruptionContext != nil)
                              capture->interrupt();
                        }];
            resumptionObserver_ = [NSNotificationCenter.defaultCenter
                addObserverForName:AVAudioSessionResumptionRecommendationNotification
                            object:[AVAudioSession sharedInstance]
                             queue:nil
                        usingBlock:^(NSNotification* notification) {
                          const auto capture = weak.lock();
                          if (!capture)
                              return;
                          const AVAudioSessionResumptionContext* context =
                              notification.userInfo[AVAudioSessionResumptionContextKey];
                          capture->resume(context.recommendation ==
                              AVAudioSessionResumptionRecommendationShouldResume);
                        }];
        } else {
            /* Before iOS 27 one notification reports an interruption's
             * beginning and its end, and the end carries the system's advice
             * in its options. iOS 27 deprecates it, which a system from iOS 27
             * on never reaches here. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            interruptionObserver_ = [NSNotificationCenter.defaultCenter
                addObserverForName:AVAudioSessionInterruptionNotification
                            object:[AVAudioSession sharedInstance]
                             queue:nil
                        usingBlock:^(NSNotification* notification) {
                          const auto capture = weak.lock();
                          if (!capture)
                              return;
                          const NSNumber* type =
                              notification.userInfo[AVAudioSessionInterruptionTypeKey];
                          if (type.unsignedIntegerValue == AVAudioSessionInterruptionTypeBegan) {
                              capture->interrupt();
                              return;
                          }
                          const NSNumber* options =
                              notification.userInfo[AVAudioSessionInterruptionOptionKey];
                          capture->resume((options.unsignedIntegerValue &
                                              AVAudioSessionInterruptionOptionShouldResume) != 0);
                        }];
#pragma clang diagnostic pop
        }
#endif
    }

    ~AppleMicrophoneInput() override {
#if TARGET_OS_IPHONE
        for (id observer : {deactivationObserver_, resumptionObserver_, interruptionObserver_}) {
            if (observer != nil)
                [NSNotificationCenter.defaultCenter removeObserver:observer];
        }
#endif
        capture_->shutdown();
    }

    [[nodiscard]] bool start(std::uint8_t channels, CaptureRing& ring) noexcept override {
        return capture_->start(channels, ring);
    }

    void stop() noexcept override {
        capture_->stop();
    }

    void revive() noexcept override {
        capture_->revive();
    }

    void recordingStarted() noexcept override {
        capture_->recordingStarted();
    }

private:
    std::shared_ptr<MicrophoneActor> capture_;
#if TARGET_OS_IPHONE
    // iOS 27 posts two notifications for an interruption (the first two
    // observers) and earlier systems one (the third).
    id __strong deactivationObserver_;
    id __strong resumptionObserver_;
    id __strong interruptionObserver_;
#endif
};

} // namespace

std::unique_ptr<MicrophoneInput> makeAppleMicrophoneInput() {
    return std::make_unique<AppleMicrophoneInput>();
}

} // namespace uml::audio
