// SPDX-License-Identifier: GPL-2.0-or-later

#include "microphone_capture_source.hpp"

#include "apple_microphone_relay.hpp"
#include "audio_session.hpp"
#include "capture_delivery_gate.hpp"
#include "protocol.hpp"

#import <AVFAudio/AVFAudio.h>
#import <Foundation/Foundation.h>
#import <TargetConditionals.h>

#include <atomic>
#include <chrono>
#include <memory>

namespace uml::audio {
namespace {

// What the converter's output buffer holds, in frames of the guest's rate: the relay's longest run, 0.4 s, with room
// over.
constexpr AVAudioFrameCount maximumConvertedFrames = 24000;
// How soon a microphone that lost its engine tries to open it again.
constexpr auto reviveInterval = std::chrono::seconds(1);

[[nodiscard]] std::int64_t steadyNanoseconds() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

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

/* The microphone's engine. Nothing here exists until start() is called, and
 * start() is called only for a guest that records while the user's setting is
 * on and permitted, so no AVAudioEngine input node is touched otherwise.
 *
 * The system takes its time to open and close the microphone: the session's
 * category changes (a hundred milliseconds or more, and the output's engine
 * restarts under it), and the engine starts. The guest's transport thread
 * must not wait for that, because it feeds the guest's playback, so every
 * call that changes what is open only records what is wanted and asks the
 * microphone's own queue to make it so. The queue owns the engine, the sink
 * node, the relay and the session claim and runs one task at a time; the
 * transport thread and the notifications' threads touch only the atomics
 * below. A task makes the engine what is wanted when it runs, so tasks that
 * were made for a want that has changed since, or that follow each other for
 * one, do nothing.
 *
 * The capture ring belongs to the capture source, which may be gone once the
 * transport thread has stopped the microphone: the delivery gate closes with
 * every start and stop, and stop() returns once no converted audio can reach
 * the ring any more, whatever the queue is doing. */
struct Capture final : std::enable_shared_from_this<Capture> {
    Capture()
        : queue_(dispatch_queue_create("microphone-engine",
              dispatch_queue_attr_make_with_qos_class(
                  DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0))),
          gate_(std::make_shared<CaptureDeliveryGate>()) {}

    /* The transport thread. Returns at once: whether the microphone opens is
     * seen by revive(), which opens it again if it did not. */
    [[nodiscard]] bool start(std::uint8_t channelCount, CaptureRing& target) noexcept {
        channels_.store(channelCount, std::memory_order_relaxed);
        ring_.store(&target, std::memory_order_release);
        interrupted_.store(false, std::memory_order_relaxed);
        wanted_.store(true, std::memory_order_seq_cst);
        lastAttempt_.store(steadyNanoseconds(), std::memory_order_relaxed);
        (void)gate_->next();
        settleLater();
        return true;
    }

    /* The transport thread. The microphone's indicator goes out when the
     * queue has closed the engine and the session, a moment after this
     * returns; no audio reaches the ring after it. */
    void stop() noexcept {
        wanted_.store(false, std::memory_order_seq_cst);
        (void)gate_->next();
        settleLater();
    }

    /* Another app took the session: the engine stops and the session is
     * released, so the system's recording indicator goes out. */
    void interrupt() noexcept {
        if (!wanted_.load(std::memory_order_acquire))
            return;
        interrupted_.store(true, std::memory_order_seq_cst);
        settleLater();
    }

    /* The system recommends resuming after an interruption. The microphone
     * starts again if the guest still records. Starting it takes the session,
     * and the microphone must never take the session from an app that is
     * playing or recording, such as a call: the system's advice to resume
     * settles that, and without the advice another app that plays keeps it. A
     * microphone left closed then starts again with the next recommendation
     * or the guest's next recording, and one whose reopen failed after the
     * advice is opened again by revive(). */
    void resume(bool recommended) noexcept {
        const auto self = shared_from_this();
        dispatch_async(queue_, ^{
          if (!self->wanted_.load(std::memory_order_acquire) || self->engine_ != nil)
              return;
          if (!recommended && session::otherAudioPlaying())
              return;
          // The interruption is over whether or not the engine opens now: if
          // it does not (the route is not back yet), revive() asks again.
          self->interrupted_.store(false, std::memory_order_seq_cst);
          self->settle();
        });
    }

    /* A rebuild that could not take the session back (the system had not
     * given the route back yet) leaves the microphone wanted and without an
     * engine, and nothing else would build one before the guest records
     * again. The capture source calls this while the guest records: it opens
     * the engine again, at most once a second. A microphone that another app
     * interrupted waits for the system's advice instead. */
    void revive() noexcept {
        if (!wanted_.load(std::memory_order_acquire) ||
            interrupted_.load(std::memory_order_acquire) ||
            engineUp_.load(std::memory_order_acquire))
            return;
        const std::int64_t now = steadyNanoseconds();
        std::int64_t last = lastAttempt_.load(std::memory_order_relaxed);
        if (now - last < std::chrono::nanoseconds(reviveInterval).count() ||
            !lastAttempt_.compare_exchange_strong(last, now, std::memory_order_relaxed))
            return;
        settleLater();
    }

    /* The microphone's destructor calls this: everything is closed when it returns. It must not be called from the
     * queue. The destructor of Capture closes nothing, because the last reference may be a task's, released on the
     * queue. */
    void shutdown() noexcept {
        wanted_.store(false, std::memory_order_seq_cst);
        (void)gate_->next();
        dispatch_sync(queue_, ^{
          close();
        });
    }

private:
    void settleLater() noexcept {
        const auto self = shared_from_this();
        dispatch_async(queue_, ^{
          self->settle();
        });
    }

    /* The route changed under a running engine (a headset connected or left,
     * the input's format changed): build the engine again. The session stays
     * taken, so its category does not change under the route. Releasing it
     * would return the category to playback, which moves a Bluetooth headset
     * from the hands-free profile to A2DP and back, and every such switch is
     * a route change of its own. Taking it again is idempotent, and activates
     * a session the system has deactivated meanwhile.
     *
     * `from` is the generation of the engine whose observer called. What it
     * saw may be gone by the time this runs: an interruption began (the
     * microphone must stay closed until its end), or another engine replaced
     * the one it speaks for. The relay for the new format is made here, on
     * the queue, never on the real-time thread. */
    void rebuildLater(std::uint64_t from) noexcept {
        const auto self = shared_from_this();
        dispatch_async(queue_, ^{
          if (!self->wanted_.load(std::memory_order_acquire) ||
              self->interrupted_.load(std::memory_order_acquire) || from != self->generation_)
              return;
          self->closeEngine();
          self->settle();
        });
    }

    /* Makes the engine what is wanted now. */
    void settle() noexcept {
        const std::uint64_t version = gate_->version();
        if (!wanted_.load(std::memory_order_seq_cst) ||
            interrupted_.load(std::memory_order_seq_cst)) {
            close();
            return;
        }
        const std::uint8_t channels = channels_.load(std::memory_order_relaxed);
        // A recording that asks for other channels than the open microphone has opens it again; the session stays.
        if (engine_ != nil && builtChannels_ != channels)
            closeEngine();
        if (engine_ == nil)
            (void)open(version, channels);
        else
            (void)gate_->open(version);
    }

    [[nodiscard]] bool open(std::uint64_t version, std::uint8_t channels) noexcept {
        lastAttempt_.store(steadyNanoseconds(), std::memory_order_relaxed);
        const std::uint64_t built = ++generation_;
        CaptureRing* const ring = ring_.load(std::memory_order_acquire);
        if (ring == nullptr)
            return false;
        @try {
            if (session::acquire(session::Client::capture, {}) != session::Acquired::activated) {
                closeSession();
                return false;
            }
            sessionHeld_ = true;
            AVAudioEngine* created = [[AVAudioEngine alloc] init];
            AVAudioInputNode* input = created.inputNode;
            AVAudioFormat* inputFormat = [input outputFormatForBus:0];
            if (inputFormat == nil || inputFormat.sampleRate <= 0 ||
                inputFormat.channelCount == 0) {
                closeSession();
                return false;
            }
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
            if (sinkFormat == nil || outputFormat == nil || converter == nil || converted == nil) {
                closeSession();
                return false;
            }
            const auto relay = std::make_shared<MicrophoneRelay>(
                sinkFormat, converter, converted, *ring, channels, protocol::sampleRate, gate_);
            if (!relay->valid()) {
                closeSession();
                return false;
            }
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
                closeSession();
                return false;
            }
            [created prepare];
            // Converted audio reaches the ring from the first cycle: the gate opens before the engine starts, and
            // not at all if a stop or a start was made meanwhile.
            if (!gate_->open(version)) {
                relay->shutdown();
                return true;
            }
            NSError* startError = nil;
            if (![created startAndReturnError:&startError]) {
                relay->shutdown();
                closeSession();
                return false;
            }
            engine_ = created;
            sink_ = sink;
            relay_ = relay;
            builtChannels_ = channels;
            engineUp_.store(true, std::memory_order_release);
            const std::weak_ptr<Capture> weak = weak_from_this();
            // A route change stops the engine; the observer builds it again.
            routeObserver_ = [NSNotificationCenter.defaultCenter
                addObserverForName:AVAudioEngineConfigurationChangeNotification
                            object:created
                             queue:nil
                        usingBlock:^(NSNotification*) {
                          if (const auto capture = weak.lock())
                              capture->rebuildLater(built);
                        }];
            return true;
        } @catch (NSException*) {
            closeEngine();
            closeSession();
            return false;
        }
    }

    void close() noexcept {
        closeEngine();
        closeSession();
    }

    void closeEngine() noexcept {
        if (routeObserver_ != nil) {
            [NSNotificationCenter.defaultCenter removeObserver:routeObserver_];
            routeObserver_ = nil;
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
        engineUp_.store(false, std::memory_order_release);
        // The engine has stopped, so the real-time thread no longer calls the relay.
        if (relay_ != nullptr) {
            relay_->shutdown();
            relay_.reset();
        }
    }

    void closeSession() noexcept {
        if (sessionHeld_) {
            session::release(session::Client::capture);
            sessionHeld_ = false;
        }
    }

    // What is wanted, from the transport thread and the notifications.
    std::atomic<bool> wanted_{};
    std::atomic<bool> interrupted_{};
    std::atomic<std::uint8_t> channels_{};
    std::atomic<CaptureRing*> ring_{};
    std::atomic<bool> engineUp_{};
    std::atomic<std::int64_t> lastAttempt_{};

    // What is open, which only the queue touches.
    dispatch_queue_t __strong queue_;
    std::shared_ptr<CaptureDeliveryGate> gate_;
    AVAudioEngine* __strong engine_{};
    AVAudioSinkNode* __strong sink_{};
    std::shared_ptr<MicrophoneRelay> relay_;
    id __strong routeObserver_{};
    bool sessionHeld_{};
    std::uint8_t builtChannels_{};
    // Numbers the engines this microphone has built, so that a route change reported for one that has since gone is
    // not taken for the current one's.
    std::uint64_t generation_{};
};

class AppleMicrophoneInput final : public MicrophoneInput {
public:
    AppleMicrophoneInput() : capture_(std::make_shared<Capture>()) {
#if TARGET_OS_IPHONE
        const std::weak_ptr<Capture> weak = capture_;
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

private:
    std::shared_ptr<Capture> capture_;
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
