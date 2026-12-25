// SPDX-License-Identifier: GPL-2.0-or-later
//
// Plays a stream through the Apple playback sink in the iOS Simulator and posts
// the audio-session notifications that iOS posts when another app takes the
// session and gives it back. While the session is interrupted the sink must
// play nothing yet keep the guest's clock running; it must take the session
// back when the system says so, or when no other app plays primary audio even
// though iOS never says so, and never while another app does; and it must
// never wedge. run_ios_interruption.py builds this file with the sink for the
// Simulator and runs it. The notifications are posted rather than produced by
// iOS because the Simulator does not interrupt audio sessions, and the
// session's activation, its hint about other apps' audio and the player's
// scheduling are observed and driven through hooks on AVFAudio's methods.
//
// The sequence of an app that returns from the background is modelled too: the
// guest suspends, the output route goes away, the engine says its
// configuration changed, and the guest resumes. A real engine is bound to the
// route it was made on, so the hooks keep an engine that was made without one
// (or caught by its loss) from ever starting, and only an engine made after
// the route returned works. The Simulator does not take the route from an
// app, so the hooks do.

#include "audio_background.hpp"
#include "audio_session.hpp"
#include "capture_source.hpp"
#include "ios_session_notifications.hpp"
#include "period_clock.hpp"
#include "platform/audio_figures.hpp"
#include "playback_output_recovery.hpp"
#include "playback_sink.hpp"
#include "protocol.hpp"
#include "release_deferral.hpp"
#include "silent_output.hpp"
#include "virtio_sound_device.hpp"

#import <AVFAudio/AVFAudio.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <mach/mach.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace protocol = uml::audio::protocol;

namespace {

using namespace std::chrono_literals;
using uml::audio::PlaybackEnqueueResult;
using uml::audio::PlaybackOutcome;

constexpr std::uint32_t frames = 1024;
constexpr std::uint32_t channels = 2;
constexpr std::uint32_t periodBytes = frames * channels * sizeof(std::int16_t);
// A period lasts about 21 ms, so a stream that plays completes about 47 a
// second. Anything near a tenth of that is playing.
constexpr std::uint64_t playingPerWindow = 10;
constexpr double nominalRate = 48000.0 / frames;
// The sink asks about other apps' audio once a second.
constexpr auto recoveryLimit = 2500ms;
constexpr auto earlyRetryLimit = uml::audio::routeRetryInterval - 200ms;

int failures = 0;

void check(bool passed, const char* name, const std::string& detail = {})
{
    failures += passed ? 0 : 1;
    std::printf("%s %s%s%s\n", passed ? "PASS" : "FAIL", name,
        detail.empty() ? "" : ": ", detail.c_str());
    std::fflush(stdout);
}

// What the tests drive and observe on AVFAudio. The Simulator's session
// answers "no other app is playing" and succeeds every activation, so the
// hooks stand in for the apps and the system that iOS interrupts a device with.
std::atomic<bool> otherAudioPlaying {};
// How often the session was asked whether another app plays: a round trip to
// the system's audio daemon.
std::atomic<std::uint64_t> hintQueries {};
// Another app starts to play right after the device thread's question: the
// hint says so to every thread but the device thread (the main thread here),
// such as the one that takes the session back.
std::atomic<bool> hintYesOffTheDeviceThread {};
std::atomic<std::uint64_t> activations {};
std::atomic<std::uint64_t> deactivations {};
// Of the deactivations, those made while an engine still ran its I/O (the SDK
// requires I/O to stop or pause first), and those the system refused.
std::atomic<std::uint64_t> deactivationsUnderIO {};
std::atomic<std::uint64_t> deactivationsRefused {};
std::atomic<int> activationsToFail {};
// How long the system takes to give the session back, in milliseconds.
std::atomic<int> activationDelay {};
std::atomic<std::uint64_t> scheduledPeriods {};
// The next activation to reach the system stays inside the call, holding the
// session's lock with it, until the test lets it go.
std::atomic<bool> holdNextActivation {};
std::atomic<bool> insideHeldActivation {};
std::atomic<bool> letHeldActivationGo {};
// The next activation posts the beginning of an interruption before it
// returns, as the system does when another app takes the session meanwhile.
std::atomic<bool> beginInsideNextActivation {};
// The next probe buffer the output makes for a recovery (the only buffer of
// 256 frames) posts the beginning of an interruption: the thread that takes
// the session back has been decided on and not yet started.
std::atomic<bool> beginInsideNextProbe {};
// The application leaves the front as the next probe buffer is made (the
// thread that takes the session back is decided on and not started), or inside
// the next request of the IO cycle (between an acquire's first question and
// its activation).
std::atomic<uml::audio::AudioBackground*> leaveInsideNextProbe {};
std::atomic<uml::audio::AudioBackground*> leaveInsideNextPreference {};
// The other app goes quiet at that same moment, and the questions asked about
// it up to then are kept.
std::atomic<bool> quietOnLeaving {};
std::atomic<std::uint64_t> hintQueriesAtLeaving {};

void leaveFront(std::atomic<uml::audio::AudioBackground*>& pending)
{
    if (auto* const background = pending.exchange(nullptr)) {
        if (quietOnLeaving.exchange(false)) {
            otherAudioPlaying = false;
            hintQueriesAtLeaving = hintQueries.load();
        }
        background->setMode(uml::audio::BackgroundMode::media);
    }
}

// The output route of the engines. An engine made while it is down, or alive
// when it goes, reports no format and cannot start for the rest of its life,
// as CoreAudio's does; the route coming back changes nothing for it.
std::atomic<bool> routeDown {};
// How many of the engines made next have no route, as one made late has none,
// while the route is up for the engines after them.
std::atomic<int> enginesToLose {};
// How many reads of its output format miss on the engine made next, as one's
// do before its route is there: the engine has the format after them, and
// nothing about it is lost.
std::atomic<int> formatReadsToMiss {};
std::atomic<std::uint64_t> formatsMissed {};
std::atomic<std::uint64_t> startsWithoutRoute {};
std::atomic<std::uint64_t> enginesMade {};
// How many of the next engine starts fail though the route is there.
std::atomic<int> startsToFail {};
// What the next plays of a player do: the first `playsToPass` reach the player,
// then `playsToRaise` raise (as `play` does on iOS 26 when the engine stopped
// under it), then `playsToFail` return with the player not playing.
std::atomic<int> playsToPass {};
std::atomic<int> playsToRaise {};
std::atomic<int> playsToFail {};
std::atomic<std::uint64_t> playsMade {};
// The most periods any player held, scheduled since its last play or stop,
// at the moment it was played: sound that renders before a pause that
// follows the play at once.
std::atomic<std::uint64_t> mostQueuedAtPlay {};
std::atomic<bool> watchHeldScheduling {};
std::atomic<std::uint64_t> heldPeriodsScheduled {};
std::atomic<std::uint64_t> heldPeriodsScheduledWhilePlaying {};
std::mutex queuedLock;
const char queuedKey = 0;
// How long each engine start takes beyond the system's own, how many were
// made, and how many of them on the thread that runs the tests, which is the
// device thread here.
std::atomic<int> startDelayMilliseconds {};
std::atomic<std::uint64_t> engineStarts {};
std::atomic<std::uint64_t> engineStartsOnDeviceThread {};
std::atomic<std::uint64_t> enginePrepares {};
// How many periods the player held, since it last stopped, when last played.
std::atomic<std::uint64_t> queuedAtLastPlay {};
// The periods each player holds and has not consumed, each with its buffer,
// and the stops each player has made: what a stop flushed is no longer held,
// whenever its completion arrives.
std::map<const void*, std::map<const void*, AVAudioPCMBuffer*>> heldByPlayer;
std::map<const void*, std::uint64_t> stopsOfPlayer;
// How many times a period was given to a player that had it (it would be heard
// twice), and how often a buffer changed while a player held it.
std::atomic<std::uint64_t> periodsScheduledTwice {};
std::atomic<std::uint64_t> periodsRewrittenWhileHeld {};
// Run once, right after an engine started.
std::atomic<void (*)(AVAudioEngine*)> afterStart {};
std::atomic<bool> insideRetryEngineStart {};
std::atomic<bool> letRetryEngineFinish {};
std::mutex enginesLock;
NSHashTable<AVAudioEngine*>* engines =
    [NSHashTable weakObjectsHashTable];
const char lostKey = 0;

void markLost(id engine)
{
    objc_setAssociatedObject(
        engine, &lostKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

bool lost(id engine)
{
    return objc_getAssociatedObject(engine, &lostKey) != nil;
}

// Whether the engine made now is one of those that have no route.
bool madeWithoutRoute()
{
    int left = enginesToLose.load();
    while (left > 0 && !enginesToLose.compare_exchange_weak(left, left - 1)) {
    }
    return left > 0;
}

const char missKey = 0;
std::mutex missLock;

// Whether the read of an output format that returns to `caller` is the sink's
// own, and not one AVAudioEngine makes inside its own calls (its `outputNode`
// reads the format once itself).
bool readBySink(const void* caller)
{
    static const void* const home = [] {
        Dl_info info {};
        return dladdr(reinterpret_cast<const void*>(&check), &info) != 0
            ? info.dli_fbase
            : nullptr;
    }();
    Dl_info info {};
    return home != nullptr && dladdr(caller, &info) != 0 &&
        info.dli_fbase == home;
}

// Whether this read of the engine's output format is one of those that miss.
bool formatMisses(id engine, const void* caller)
{
    const std::lock_guard guard(missLock);
    NSNumber* const left = objc_getAssociatedObject(engine, &missKey);
    if (left == nil || left.intValue <= 0 || !readBySink(caller))
        return false;
    objc_setAssociatedObject(engine, &missKey, @(left.intValue - 1),
        OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    ++formatsMissed;
    return true;
}

// The app goes to the background and loses the route.
void routeGoesDown()
{
    routeDown = true;
    const std::lock_guard guard(enginesLock);
    for (AVAudioEngine* engine in engines)
        markLost(engine);
}

void routeComesBack() { routeDown = false; }

// Every engine says its configuration changed, as they do when the route goes.
void postEngineChanges()
{
    NSArray<AVAudioEngine*>* all;
    {
        const std::lock_guard guard(enginesLock);
        all = engines.allObjects;
    }
    for (AVAudioEngine* engine in all) {
        [[NSNotificationCenter defaultCenter]
            postNotificationName:AVAudioEngineConfigurationChangeNotification
                          object:engine];
    }
}

// Whether any engine of the process runs its I/O.
[[nodiscard]] bool anEngineRuns()
{
    NSArray<AVAudioEngine*>* all;
    {
        const std::lock_guard guard(enginesLock);
        all = engines.allObjects;
    }
    for (AVAudioEngine* engine in all) {
        if (engine.isRunning)
            return true;
    }
    return false;
}

// How many of the process's engines run their I/O.
[[nodiscard]] int runningEngines()
{
    NSArray<AVAudioEngine*>* all;
    {
        const std::lock_guard guard(enginesLock);
        all = engines.allObjects;
    }
    int running = 0;
    for (AVAudioEngine* engine in all)
        running += engine.isRunning ? 1 : 0;
    return running;
}

[[nodiscard]] std::uint64_t queuedOn(id player)
{
    return [(NSNumber*)objc_getAssociatedObject(player, &queuedKey)
        unsignedLongLongValue];
}

void setQueued(id player, std::uint64_t count)
{
    objc_setAssociatedObject(
        player, &queuedKey, @(count), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

enum class PlayFault { none, raise, fail };

// What the next play does, and whether it reaches the player at all.
[[nodiscard]] PlayFault nextPlayFault()
{
    if (playsToPass.load() > 0) {
        --playsToPass;
        return PlayFault::none;
    }
    if (playsToRaise.load() > 0) {
        --playsToRaise;
        return PlayFault::raise;
    }
    if (playsToFail.load() > 0) {
        --playsToFail;
        return PlayFault::fail;
    }
    return PlayFault::none;
}

void notePlay(id player)
{
    ++playsMade;
    const std::lock_guard guard(queuedLock);
    const auto queued = queuedOn(player);
    queuedAtLastPlay = queued;
    if (queued > mostQueuedAtPlay.load())
        mostQueuedAtPlay = queued;
    setQueued(player, 0);
}

// A period is silenced as it is scheduled, so any sound in one a player holds
// was written there since.
void countIfRewritten(AVAudioPCMBuffer* buffer)
{
    const AudioBufferList* const list = buffer.audioBufferList;
    for (UInt32 index = 0; index < list->mNumberBuffers; ++index) {
        const auto* const bytes =
            static_cast<const std::uint8_t*>(list->mBuffers[index].mData);
        if (std::any_of(bytes, bytes + list->mBuffers[index].mDataByteSize,
                [](std::uint8_t byte) { return byte != 0; })) {
            ++periodsRewrittenWhileHeld;
            return;
        }
    }
}

void installPlayerHooks()
{
    Method stop = class_getInstanceMethod([AVAudioPlayerNode class], @selector(stop));
    using Stop = void (*)(id, SEL);
    static const auto stopOriginal =
        reinterpret_cast<Stop>(method_getImplementation(stop));
    method_setImplementation(stop, imp_implementationWithBlock(^(id player) {
        {
            const std::lock_guard guard(queuedLock);
            const void* const owner = (__bridge const void*)player;
            setQueued(player, 0);
            ++stopsOfPlayer[owner];
            for (const auto& held : heldByPlayer[owner])
                countIfRewritten(held.second);
            heldByPlayer.erase(owner);
        }
        stopOriginal(player, @selector(stop));
    }));

    // Both plays: the one that reports its failure (iOS 27) and the one that
    // raises it.
    Method play = class_getInstanceMethod([AVAudioPlayerNode class], @selector(play));
    using Play = void (*)(id, SEL);
    static const auto playOriginal =
        reinterpret_cast<Play>(method_getImplementation(play));
    method_setImplementation(play, imp_implementationWithBlock(^(id player) {
        switch (nextPlayFault()) {
        case PlayFault::raise:
            [NSException raise:NSInternalInconsistencyException
                        format:@"the player could not play"];
            return;
        case PlayFault::fail:
            // The call that reports nothing leaves the player not playing
            // (`isPlaying` is what it answers with).
            [static_cast<AVAudioPlayerNode*>(player) pause];
            return;
        case PlayFault::none:
            break;
        }
        notePlay(player);
        playOriginal(player, @selector(play));
    }));
    Method reporting = class_getInstanceMethod(
        [AVAudioPlayerNode class], @selector(playAndReturnError:));
    if (reporting != nullptr) {
        using Reporting = BOOL (*)(id, SEL, NSError* __autoreleasing*);
        static const auto reportingOriginal =
            reinterpret_cast<Reporting>(method_getImplementation(reporting));
        method_setImplementation(reporting, imp_implementationWithBlock(
            ^BOOL(id player, NSError* __autoreleasing* error) {
              switch (nextPlayFault()) {
              case PlayFault::raise:
                  [NSException raise:NSInternalInconsistencyException
                              format:@"the player could not play"];
                  return NO;
              case PlayFault::fail:
                  [static_cast<AVAudioPlayerNode*>(player) pause];
                  if (error != nullptr) {
                      *error = [NSError errorWithDomain:NSOSStatusErrorDomain
                                                   code:-10851
                                               userInfo:nil];
                  }
                  return NO;
              case PlayFault::none:
                  break;
              }
              notePlay(player);
              return reportingOriginal(
                  player, @selector(playAndReturnError:), error);
            }));
    }
}

void installRouteHooks()
{
    Method make = class_getInstanceMethod([AVAudioEngine class], @selector(init));
    using Make = id (*)(id, SEL);
    static const auto makeOriginal =
        reinterpret_cast<Make>(method_getImplementation(make));
    method_setImplementation(make, imp_implementationWithBlock(^id(id engine) {
        id made = makeOriginal(engine, @selector(init));
        ++enginesMade;
        {
            const std::lock_guard guard(enginesLock);
            [engines addObject:made];
        }
        if (routeDown.load() || madeWithoutRoute())
            markLost(made);
        if (const int misses = formatReadsToMiss.exchange(0); misses > 0) {
            objc_setAssociatedObject(made, &missKey, @(misses),
                OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        return made;
    }));

    Method start = class_getInstanceMethod(
        [AVAudioEngine class], @selector(startAndReturnError:));
    using Start = BOOL (*)(id, SEL, NSError* __autoreleasing*);
    static const auto startOriginal =
        reinterpret_cast<Start>(method_getImplementation(start));
    method_setImplementation(start, imp_implementationWithBlock(
        ^BOOL(id engine, NSError* __autoreleasing* error) {
          ++engineStarts;
          if (NSThread.isMainThread)
              ++engineStartsOnDeviceThread;
          if (const int delay = startDelayMilliseconds.load(); delay > 0)
              std::this_thread::sleep_for(std::chrono::milliseconds(delay));
          if (lost(engine)) {
              ++startsWithoutRoute;
              if (error != nullptr) {
                  // kAudioUnitErr_InvalidPropertyValue, as CoreAudio fails it.
                  *error = [NSError errorWithDomain:NSOSStatusErrorDomain
                                               code:-10851
                                           userInfo:nil];
              }
              return NO;
          }
          if (startsToFail.load() > 0) {
              --startsToFail;
              if (error != nullptr) {
                  *error = [NSError errorWithDomain:NSOSStatusErrorDomain
                                               code:-10851
                                           userInfo:nil];
              }
              return NO;
          }
          const BOOL started = startOriginal(
              engine, @selector(startAndReturnError:), error);
          if (started) {
              if (const auto after = afterStart.exchange(nullptr))
                  after(engine);
          }
          return started;
        }));

    // The output node is AVAudioNode's method; the override is the output
    // node's own.
    Method prepare =
        class_getInstanceMethod([AVAudioEngine class], @selector(prepare));
    using Prepare = void (*)(id, SEL);
    static const auto prepareOriginal =
        reinterpret_cast<Prepare>(method_getImplementation(prepare));
    method_setImplementation(prepare, imp_implementationWithBlock(^(id engine) {
        ++enginePrepares;
        prepareOriginal(engine, @selector(prepare));
    }));

    Method format = class_getInstanceMethod(
        [AVAudioNode class], @selector(outputFormatForBus:));
    using Format = AVAudioFormat* (*)(id, SEL, AVAudioNodeBus);
    static const auto formatOriginal =
        reinterpret_cast<Format>(method_getImplementation(format));
    class_replaceMethod([AVAudioOutputNode class], @selector(outputFormatForBus:),
        imp_implementationWithBlock(
            ^AVAudioFormat*(AVAudioOutputNode* node, AVAudioNodeBus bus) {
              if (lost(node.engine) ||
                  formatMisses(node.engine, __builtin_return_address(0)))
                  return nil;
              return formatOriginal(
                  node, @selector(outputFormatForBus:), bus);
            }),
        method_getTypeEncoding(format));
}

// The observers of an engine's configuration changes that are registered, by
// token, so that a test sees one that no owner removed. A token the sink kept
// leaves the table when it is removed from the center; one it dropped stays,
// registered for good.
std::mutex observersLock;
NSHashTable* engineObservers = [NSHashTable weakObjectsHashTable];

[[nodiscard]] std::size_t registeredEngineObservers()
{
    const std::lock_guard guard(observersLock);
    return engineObservers.count;
}

// How many of the next connections of a player to its engine raise, as one
// does before iOS 27 when the engine's format has changed.
std::atomic<int> connectsToRaise {};

void raiseTheConnection()
{
    if (connectsToRaise.load() > 0) {
        --connectsToRaise;
        [NSException raise:NSInternalInconsistencyException
                    format:@"the player could not be connected"];
    }
}

void installObserverHooks()
{
    Method add = class_getInstanceMethod([NSNotificationCenter class],
        @selector(addObserverForName:object:queue:usingBlock:));
    using Add = id (*)(id, SEL, NSNotificationName, id, NSOperationQueue*,
        void (^)(NSNotification*));
    static const auto addOriginal =
        reinterpret_cast<Add>(method_getImplementation(add));
    method_setImplementation(add, imp_implementationWithBlock(
        ^id(id center, NSNotificationName name, id object,
            NSOperationQueue* queue, void (^block)(NSNotification*)) {
          id token = addOriginal(center,
              @selector(addObserverForName:object:queue:usingBlock:), name,
              object, queue, block);
          if (token != nil &&
              [name isEqualToString:AVAudioEngineConfigurationChangeNotification]) {
              const std::lock_guard guard(observersLock);
              [engineObservers addObject:token];
          }
          return token;
        }));

    Method remove = class_getInstanceMethod(
        [NSNotificationCenter class], @selector(removeObserver:));
    using Remove = void (*)(id, SEL, id);
    static const auto removeOriginal =
        reinterpret_cast<Remove>(method_getImplementation(remove));
    method_setImplementation(remove,
        imp_implementationWithBlock(^(id center, id observer) {
          if (observer != nil) {
              const std::lock_guard guard(observersLock);
              [engineObservers removeObject:observer];
          }
          removeOriginal(center, @selector(removeObserver:), observer);
        }));

    // Both connections: the one that reports its failure (iOS 27) and the one
    // that raises it.
    Method connect = class_getInstanceMethod(
        [AVAudioEngine class], @selector(connect:to:format:));
    using Connect = void (*)(id, SEL, AVAudioNode*, AVAudioNode*, AVAudioFormat*);
    static const auto connectOriginal =
        reinterpret_cast<Connect>(method_getImplementation(connect));
    method_setImplementation(connect, imp_implementationWithBlock(
        ^(id engine, AVAudioNode* from, AVAudioNode* to, AVAudioFormat* format) {
          raiseTheConnection();
          connectOriginal(
              engine, @selector(connect:to:format:), from, to, format);
        }));
    Method reporting = class_getInstanceMethod(
        [AVAudioEngine class], @selector(connect:to:format:error:));
    if (reporting != nullptr) {
        using Reporting = BOOL (*)(id, SEL, AVAudioNode*, AVAudioNode*,
            AVAudioFormat*, NSError* __autoreleasing*);
        static const auto reportingOriginal =
            reinterpret_cast<Reporting>(method_getImplementation(reporting));
        method_setImplementation(reporting, imp_implementationWithBlock(
            ^BOOL(id engine, AVAudioNode* from, AVAudioNode* to,
                AVAudioFormat* format, NSError* __autoreleasing* error) {
              raiseTheConnection();
              return reportingOriginal(engine,
                  @selector(connect:to:format:error:), from, to, format, error);
            }));
    }
}

void installHooks()
{
    silenceAudioOutput();
    installRouteHooks();
    installObserverHooks();
    installPlayerHooks();
    Method preference = class_getInstanceMethod([AVAudioSession class],
        @selector(setPreferredIOBufferDuration:error:));
    using Preference =
        BOOL (*)(id, SEL, NSTimeInterval, NSError* __autoreleasing*);
    static const auto preferenceOriginal =
        reinterpret_cast<Preference>(method_getImplementation(preference));
    method_setImplementation(preference,
        imp_implementationWithBlock(^BOOL(id session, NSTimeInterval duration,
            NSError* __autoreleasing* error) {
          leaveFront(leaveInsideNextPreference);
          return preferenceOriginal(session,
              @selector(setPreferredIOBufferDuration:error:), duration, error);
        }));
    Method hint = class_getInstanceMethod([AVAudioSession class],
        @selector(secondaryAudioShouldBeSilencedHint));
    method_setImplementation(hint, imp_implementationWithBlock(^BOOL(id) {
        ++hintQueries;
        if (hintYesOffTheDeviceThread.load() && !NSThread.isMainThread)
            return YES;
        return otherAudioPlaying.load();
    }));

    Method activate = class_getInstanceMethod(
        [AVAudioSession class], @selector(setActive:error:));
    using Activate = BOOL (*)(id, SEL, BOOL, NSError* __autoreleasing*);
    static const auto activateOriginal =
        reinterpret_cast<Activate>(method_getImplementation(activate));
    method_setImplementation(activate,
        imp_implementationWithBlock(^BOOL(
            id session, BOOL active, NSError* __autoreleasing* error) {
          if (active) {
              ++activations;
              if (holdNextActivation.exchange(false)) {
                  insideHeldActivation = true;
                  const auto limit =
                      std::chrono::steady_clock::now() + 10s;
                  while (!letHeldActivationGo.load() &&
                      std::chrono::steady_clock::now() < limit)
                      std::this_thread::sleep_for(1ms);
              }
              if (beginInsideNextActivation.exchange(false))
                  postInterruptionBegan();
              if (const auto delay = activationDelay.load(); delay > 0)
                  std::this_thread::sleep_for(std::chrono::milliseconds(delay));
              if (activationsToFail.load() > 0) {
                  --activationsToFail;
                  if (error != nullptr) {
                      *error = [NSError errorWithDomain:NSOSStatusErrorDomain
                                                   code:560557684
                                               userInfo:nil];
                  }
                  return NO;
              }
          }
          return activateOriginal(
              session, @selector(setActive:error:), active, error);
        }));

    // The sink gives the session back through the notifying variant.
    Method deactivate = class_getInstanceMethod(
        [AVAudioSession class], @selector(setActive:withOptions:error:));
    using Deactivate = BOOL (*)(
        id, SEL, BOOL, NSUInteger, NSError* __autoreleasing*);
    static const auto deactivateOriginal =
        reinterpret_cast<Deactivate>(method_getImplementation(deactivate));
    method_setImplementation(deactivate,
        imp_implementationWithBlock(^BOOL(id session, BOOL active,
            NSUInteger options, NSError* __autoreleasing* error) {
          if (!active) {
              ++deactivations;
              NSArray<AVAudioEngine*>* all;
              {
                  const std::lock_guard guard(enginesLock);
                  all = engines.allObjects;
              }
              bool running = false;
              for (AVAudioEngine* engine in all)
                  running = running || engine.isRunning;
              if (running)
                  ++deactivationsUnderIO;
          }
          const BOOL done = deactivateOriginal(session,
              @selector(setActive:withOptions:error:), active, options, error);
          if (!active && !done)
              ++deactivationsRefused;
          return done;
        }));

    Method probe = class_getInstanceMethod([AVAudioPCMBuffer class],
        @selector(initWithPCMFormat:frameCapacity:));
    using Probe = id (*)(id, SEL, AVAudioFormat*, AVAudioFrameCount);
    static const auto probeOriginal =
        reinterpret_cast<Probe>(method_getImplementation(probe));
    method_setImplementation(probe, imp_implementationWithBlock(
        ^id(id buffer, AVAudioFormat* format, AVAudioFrameCount capacity) {
          if (capacity == 256 && beginInsideNextProbe.exchange(false))
              postInterruptionBegan();
          if (capacity == 256)
              leaveFront(leaveInsideNextProbe);
          return probeOriginal(buffer,
              @selector(initWithPCMFormat:frameCapacity:), format, capacity);
        }));

    Method schedule = class_getInstanceMethod([AVAudioPlayerNode class],
        @selector(scheduleBuffer:completionCallbackType:completionHandler:));
    using Schedule = void (*)(id, SEL, AVAudioPCMBuffer*,
        AVAudioPlayerNodeCompletionCallbackType,
        AVAudioPlayerNodeCompletionHandler);
    static const auto scheduleOriginal =
        reinterpret_cast<Schedule>(method_getImplementation(schedule));
    method_setImplementation(schedule,
        imp_implementationWithBlock(^(id player, AVAudioPCMBuffer* buffer,
            AVAudioPlayerNodeCompletionCallbackType type,
            AVAudioPlayerNodeCompletionHandler handler) {
          ++scheduledPeriods;
          // The Simulator plays on the Mac's own output: what reaches it is
          // silence. The sink has read the guest's periods by now.
          const AudioBufferList* const list = buffer.mutableAudioBufferList;
          for (UInt32 index = 0; index < list->mNumberBuffers; ++index)
              std::memset(list->mBuffers[index].mData, 0,
                  list->mBuffers[index].mDataByteSize);
          // The retry's short silence probe is never part of the guest tail.
          AVAudioPlayerNodeCompletionHandler done = handler;
          if (buffer.frameLength != 256) {
              const void* const owner = (__bridge const void*)player;
              const void* const period = (__bridge const void*)buffer;
              std::uint64_t stops = 0;
              {
                  const std::lock_guard guard(queuedLock);
                  stops = stopsOfPlayer[owner];
              }
              done = ^(AVAudioPlayerNodeCompletionCallbackType consumed) {
                {
                    const std::lock_guard guard(queuedLock);
                    auto& held = heldByPlayer[owner];
                    const auto found = held.find(period);
                    if (stopsOfPlayer[owner] == stops && found != held.end()) {
                        countIfRewritten(found->second);
                        held.erase(found);
                    }
                }
                handler(consumed);
              };
              if (watchHeldScheduling) {
                  ++heldPeriodsScheduled;
                  if ([static_cast<AVAudioPlayerNode*>(player) isPlaying])
                      ++heldPeriodsScheduledWhilePlaying;
              }
              const std::lock_guard guard(queuedLock);
              setQueued(player, queuedOn(player) + 1);
              if (!heldByPlayer[owner].emplace(period, buffer).second)
                  ++periodsScheduledTwice;
          }
          scheduleOriginal(player,
              @selector(scheduleBuffer:completionCallbackType:completionHandler:),
              buffer, type, done);
        }));
}

// Whether a thread of the process other than the caller waits on a mutex,
// which here is only the session's lock: it is blocked in the kernel, in the
// system call that parks a thread on a mutex (the thread's state says waiting,
// and where it waits says on what). A thread that another thread's work
// dispatched cannot be named, so it is found by where it is blocked.
[[nodiscard]] bool aThreadWaitsOnAMutex()
{
    thread_act_array_t threads {};
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
        return false;
    const thread_act_t self = mach_thread_self();
    bool found = false;
    for (mach_msg_type_number_t index = 0; index < count; ++index) {
        const thread_act_t thread = threads[index];
        if (!found && thread != self) {
            thread_basic_info_data_t info;
            mach_msg_type_number_t infoCount = THREAD_BASIC_INFO_COUNT;
            if (thread_info(thread, THREAD_BASIC_INFO,
                    reinterpret_cast<thread_info_t>(&info), &infoCount) ==
                    KERN_SUCCESS &&
                info.run_state == TH_STATE_WAITING &&
                thread_suspend(thread) == KERN_SUCCESS) {
                arm_thread_state64_t state;
                mach_msg_type_number_t stateCount = ARM_THREAD_STATE64_COUNT;
                const auto got = thread_get_state(thread, ARM_THREAD_STATE64,
                    reinterpret_cast<thread_state_t>(&state), &stateCount);
                (void)thread_resume(thread);
                Dl_info where {};
                if (got == KERN_SUCCESS &&
                    dladdr(reinterpret_cast<const void*>(
                               arm_thread_state64_get_pc(state)), &where) != 0 &&
                    where.dli_sname != nullptr &&
                    std::strstr(where.dli_sname, "psynch_mutexwait") != nullptr)
                    found = true;
            }
        }
        (void)mach_port_deallocate(mach_task_self(), thread);
    }
    (void)mach_port_deallocate(mach_task_self(), self);
    (void)vm_deallocate(mach_task_self(),
        reinterpret_cast<vm_address_t>(threads), count * sizeof(thread_act_t));
    return found;
}

[[nodiscard]] bool untilAThreadWaitsOnAMutex(std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (aThreadWaitsOnAMutex())
            return true;
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

// The output's own claim, activated again from another thread and held inside
// the system call with the session's lock: whatever asks for the session
// meanwhile queues behind it. It is the playback client's, so the category
// does not change, and its need is the one the output already has.
class HeldActivation final {
public:
    // `releaseAfter` gives the playback client's need back when it lets go,
    // for a test in which the output holds no claim of its own.
    explicit HeldActivation(bool releaseAfter = false)
        : releaseAfter_(releaseAfter)
    {
        insideHeldActivation = false;
        letHeldActivationGo = false;
        holdNextActivation = true;
        thread_ = std::thread([] {
            (void)uml::audio::session::acquire(
                uml::audio::session::Client::playback, {});
        });
        const auto limit = std::chrono::steady_clock::now() + 5s;
        while (!insideHeldActivation.load() &&
            std::chrono::steady_clock::now() < limit)
            std::this_thread::sleep_for(1ms);
    }

    ~HeldActivation() { let(); }

    HeldActivation(const HeldActivation&) = delete;
    HeldActivation& operator=(const HeldActivation&) = delete;

    [[nodiscard]] bool inside() const { return insideHeldActivation.load(); }

    void let()
    {
        letHeldActivationGo = true;
        if (thread_.joinable()) {
            thread_.join();
            if (releaseAfter_)
                uml::audio::session::release(
                    uml::audio::session::Client::playback);
        }
    }

private:
    bool releaseAfter_ {};
    std::thread thread_;
};

// The lines the sink writes to stderr over a span.
class StderrCapture final {
public:
    StderrCapture()
        : file_(std::tmpfile())
    {
        std::fflush(stderr);
        saved_ = dup(STDERR_FILENO);
        dup2(fileno(file_), STDERR_FILENO);
    }

    ~StderrCapture()
    {
        if (file_ != nullptr)
            (void)finish();
    }

    [[nodiscard]] std::string finish()
    {
        std::fflush(stderr);
        dup2(saved_, STDERR_FILENO);
        close(saved_);
        std::string text;
        std::rewind(file_);
        char buffer[512];
        while (const auto count = std::fread(buffer, 1, sizeof buffer, file_))
            text.append(buffer, count);
        std::fclose(file_);
        file_ = nullptr;
        return text;
    }

    // What was written so far, without ending the capture. The file's offset
    // is shared with stderr, so it is read at offsets of its own.
    [[nodiscard]] std::string peek()
    {
        std::fflush(stderr);
        std::string text;
        char buffer[512];
        off_t at = 0;
        for (;;) {
            const auto count = pread(fileno(file_), buffer, sizeof buffer, at);
            if (count <= 0)
                break;
            text.append(buffer, static_cast<std::size_t>(count));
            at += count;
        }
        return text;
    }

    [[nodiscard]] static std::size_t count(
        const std::string& text, const std::string& line)
    {
        std::size_t found = 0;
        for (auto at = text.find(line); at != std::string::npos;
             at = text.find(line, at + line.size()))
            ++found;
        return found;
    }

private:
    FILE* file_;
    int saved_ {-1};
};

// What the guest saw, and what reached the player and the session, over a span.
struct Observed final {
    std::uint64_t completed {};
    std::uint64_t scheduled {};
    double seconds {};
    // Periods a second at the rate of real audio.
    double expected {nominalRate};
    // The lowest and highest latency the completions reported, in bytes.
    std::uint32_t latencyLow {UINT32_MAX};
    std::uint32_t latencyHigh {};

    [[nodiscard]] double rate() const { return completed / seconds; }
    // The guest's frame position advances at the rate of real audio. Periods
    // complete one at a time and a window starts and ends between them, so
    // the count may be a period or two off however long the window is: a
    // second holds 46 or 47 of them, a difference of more than two percent.
    [[nodiscard]] bool nominal(double tolerance = 0.02) const
    {
        const double ideal = expected * seconds;
        return std::abs(completed - ideal) <= std::max(tolerance * ideal, 2.0);
    }
    [[nodiscard]] bool playing() const
    {
        return completed >= playingPerWindow && scheduled >= playingPerWindow;
    }
    // The guest's clock runs but nothing reaches the player.
    [[nodiscard]] bool muted(double tolerance = 0.02) const
    {
        return scheduled == 0 && nominal(tolerance);
    }
    // A period the output played is heard after the output's own latency,
    // the same for every period however many are queued; one the mute clock
    // completed is never heard.
    [[nodiscard]] bool outputLatency() const
    {
        return latencyLow == latencyHigh && latencyHigh > 0;
    }
    [[nodiscard]] bool noLatency() const { return latencyHigh == 0; }
    [[nodiscard]] std::string text() const
    {
        // Stereo 16-bit frames at 48 kHz.
        constexpr double bytesPerMillisecond = 48.0 * 4.0;
        char buffer[224];
        std::snprintf(buffer, sizeof buffer,
            "%llu periods completed in %.2f s (%.2f/s, nominal %.2f/s), "
            "%llu scheduled, latency %.1f to %.1f ms",
            static_cast<unsigned long long>(completed), seconds, rate(),
            expected, static_cast<unsigned long long>(scheduled),
            latencyLow == UINT32_MAX ? 0.0 : latencyLow / bytesPerMillisecond,
            latencyHigh / bytesPerMillisecond);
        return buffer;
    }
};

// The device thread of a Virtio sound stream: it keeps the sink's period
// queue full, sleeps on the descriptor of the device's clock, which the sink
// signals, and collects completions.
class Stream final {
public:
    explicit Stream(
        std::shared_ptr<uml::audio::AudioBackground> background = {},
        uml::audio::PlaybackOutput output = uml::audio::PlaybackOutput::first)
        : clock_(uml::audio::makePeriodClock())
        , background_(std::move(background))
        , sinkOwner_(uml::audio::makeApplePlaybackSink(
              clock_, background_, output))
        , sink_(*sinkOwner_)
    {
        // The device does this in production: a mode the host sets wakes the
        // thread that owns the sink.
        if (background_)
            background_->setWaker(clock_);
        for (std::uint32_t frame = 0; frame < frames; ++frame) {
            // Eight cycles per period, so periods join without a click.
            const auto sample = static_cast<std::int16_t>(
                600.0 * std::sin(2.0 * M_PI * 8.0 * frame / frames));
            for (std::uint32_t channel = 0; channel < channels; ++channel) {
                std::memcpy(period_.data() +
                        (frame * channels + channel) * sizeof(sample),
                    &sample, sizeof(sample));
            }
        }
    }

    ~Stream()
    {
        if (background_)
            background_->clearWaker(clock_.get());
    }

    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    // `cushion` more periods than the guest's buffer holds are reserved, as
    // the device does for a stream of the media cushion.
    [[nodiscard]] bool open(std::size_t cushion = 0)
    {
        return openUnstarted(cushion) && sink_.start();
    }

    // The stream is set up and holds its first periods; the guest has not
    // started it.
    [[nodiscard]] bool openUnstarted(std::size_t cushion = 0)
    {
        if (!sink_.configure({.bufferBytes = periodBytes * 4,
                .periodBytes = periodBytes, .sampleRate = 48000,
                .channels = channels, .bytesPerSample = 2}) ||
            (cushion != 0 && !sink_.reserve(cushion)) || !sink_.prepare())
            return false;
        fill();
        return true;
    }

    // The host holds the guest's media, or lets it go.
    void hold(bool held) { sink_.hold(held); }

    // The host drops the cushion (a seek, or another track): what the sink
    // holds comes back unplayed.
    void flush()
    {
        sink_.flushQueued();
        collect(true);
    }

    // The device completed early every period the sink holds: its sound is the
    // cushion's.
    void markAhead()
    {
        for (std::uint64_t request = 1; request < nextRequest_; ++request)
            sink_.markAhead(request);
    }

    // Every period that came back, in the order it did.
    struct Returned final {
        std::uint64_t request {};
        PlaybackOutcome outcome {};
        // What the output's latency was when it came back (0 for a period the
        // mute clock completed) and when the device thread took it.
        std::uint32_t latencyBytes {};
        std::chrono::steady_clock::time_point at {};
    };
    [[nodiscard]] const std::vector<Returned>& returned() const
    {
        return returned_;
    }

    // The periods from `first` on, `count` of them, came back played with the
    // output's latency, each within `limit` of `from`: the guest's opening
    // sound was heard, not completed by the mute clock. Empty when so, and
    // what was seen when not.
    [[nodiscard]] std::string heardFrom(std::uint64_t first, std::uint64_t count,
        std::chrono::steady_clock::time_point from,
        std::chrono::milliseconds limit) const
    {
        for (auto request = first; request < first + count; ++request) {
            const auto period = std::find_if(returned_.begin(), returned_.end(),
                [&](const Returned& each) { return each.request == request; });
            const auto name = "period " + std::to_string(request);
            if (period == returned_.end())
                return name + " did not come back";
            if (period->outcome != PlaybackOutcome::played)
                return name + " was not played";
            if (period->latencyBytes == 0)
                return name + " was completed with no latency (not heard)";
            const auto late = std::chrono::duration_cast<
                std::chrono::milliseconds>(period->at - from);
            if (late > limit)
                return name + " came back after " +
                    std::to_string(late.count()) + " ms";
        }
        return {};
    }

    // Until the period `request` came back, or `limit`.
    void untilReturned(std::uint64_t request, std::chrono::milliseconds limit)
    {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        const auto back = [&] {
            return std::any_of(returned_.begin(), returned_.end(),
                [&](const Returned& each) { return each.request == request; });
        };
        while (!back() && std::chrono::steady_clock::now() < deadline)
            pump(20ms);
    }
    [[nodiscard]] std::uint64_t completed() const { return completed_; }

    // The periods from `first` on came back once each, in the guest's order,
    // and were played; none before them came back again.
    [[nodiscard]] std::string playedOnceInOrder(std::uint64_t first = 1) const
    {
        std::uint64_t next = first;
        for (const auto& period : returned_) {
            if (period.request < first)
                continue;
            if (period.request != next)
                return "period " + std::to_string(period.request) +
                    " where " + std::to_string(next) + " was due";
            if (period.outcome != PlaybackOutcome::played)
                return "period " + std::to_string(next) + " was not played";
            ++next;
        }
        return {};
    }

    // Each period that came back did so once.
    [[nodiscard]] bool returnedOnce() const
    {
        std::vector<std::uint64_t> requests;
        for (const auto& period : returned_)
            requests.push_back(period.request);
        std::sort(requests.begin(), requests.end());
        return std::adjacent_find(requests.begin(), requests.end()) ==
            requests.end();
    }

    // The guest writes digital silence from here on, or sound again.
    void silence(bool silent) { silent_ = silent; }

    // How many periods the guest handed in.
    [[nodiscard]] std::uint64_t handedIn() const { return nextRequest_ - 1; }

    // The highest period that came back.
    [[nodiscard]] std::uint64_t latest() const
    {
        std::uint64_t latest = 0;
        for (const auto& period : returned_)
            latest = std::max(latest, period.request);
        return latest;
    }

    [[nodiscard]] bool startOpened() { return sink_.start(); }

    // The stream is prepared and holds no period.
    [[nodiscard]] bool openPrepared()
    {
        return sink_.configure({.bufferBytes = periodBytes * 4,
                   .periodBytes = periodBytes, .sampleRate = 48000,
                   .channels = channels, .bytesPerSample = 2}) &&
            sink_.prepare();
    }

    // What the guest does when it releases a stream that never started.
    void releaseOnly()
    {
        sink_.release();
        collect(true);
    }

    // What the guest does when it closes the stream.
    void close()
    {
        sink_.stop();
        sink_.release();
        service();
        // A release hands every queued period back unplayed.
        collect(true);
    }

    // What the guest does after a stop and a release to recover from an
    // underrun: prepare and start the stream as it stands, with no new
    // parameters.
    [[nodiscard]] bool recover()
    {
        if (!sink_.prepare())
            return false;
        fill();
        return sink_.start();
    }

    // The release has waited for the start that did not follow: the engine's
    // pause and the session's return are made (ReleaseDeferral).
    void settleRelease()
    {
        idle(std::chrono::duration_cast<std::chrono::milliseconds>(
                 uml::audio::ReleaseDeferral::bound) +
            200ms);
    }

    // What the device does when the guest's virtio device is reset, as when
    // the guest suspends: the transport tears the stream down at once.
    void reset()
    {
        sink_.reset();
        service();
        collect(true);
    }

    // What the guest does when it suspends and resumes the stream.
    void pause() { sink_.stop(); }
    [[nodiscard]] bool resume() { return sink_.start(); }

    void pump(std::chrono::milliseconds span)
    {
        const auto deadline = std::chrono::steady_clock::now() + span;
        do {
            fill();
            pollfd descriptor {clock_->descriptor(), POLLIN, 0};
            (void)poll(&descriptor, 1, 10);
            service();
            collect();
        } while (std::chrono::steady_clock::now() < deadline);
    }

    // What happened over `span`, after `settle` for the state change under
    // test. `eventFirst` has the device thread look at what iOS just posted
    // inside the window, before it writes again, as a real one does.
    [[nodiscard]] Observed window(std::chrono::milliseconds settle,
        std::chrono::milliseconds span, bool eventFirst = false)
    {
        if (settle > 0ms)
            pump(settle);
        const auto begun = std::chrono::steady_clock::now();
        const auto completed = completed_;
        const auto scheduled = scheduledPeriods.load();
        latencyLow_ = UINT32_MAX;
        latencyHigh_ = 0;
        if (eventFirst) {
            service();
            collect();
        }
        pump(span);
        return {.completed = completed_ - completed,
            .scheduled = scheduledPeriods.load() - scheduled,
            .seconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - begun).count(),
            .latencyLow = latencyLow_,
            .latencyHigh = latencyHigh_};
    }

    // The guest writes nothing for `span`: the sink only keeps time.
    void idle(std::chrono::milliseconds span)
    {
        const auto deadline = std::chrono::steady_clock::now() + span;
        do {
            pollfd descriptor {clock_->descriptor(), POLLIN, 0};
            (void)poll(&descriptor, 1, 10);
            service();
            collect();
        } while (std::chrono::steady_clock::now() < deadline);
    }

    // How long until a period reaches the player again, or `limit`.
    [[nodiscard]] std::chrono::milliseconds untilPlayed(
        std::chrono::milliseconds limit)
    {
        const auto begun = std::chrono::steady_clock::now();
        const auto scheduled = scheduledPeriods.load();
        while (scheduledPeriods.load() == scheduled &&
            std::chrono::steady_clock::now() - begun < limit)
            pump(20ms);
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begun);
    }

    // How long until the output has consumed a period the guest wrote, or
    // `limit`. Scheduling does not count: a period the mute clock completes
    // reports no latency, and the silence the sink plays to wait for the
    // engine's first cycle is not the guest's.
    [[nodiscard]] std::chrono::milliseconds untilOutputPlayed(
        std::chrono::milliseconds limit)
    {
        const auto begun = std::chrono::steady_clock::now();
        const auto played = playedByOutput_;
        while (playedByOutput_ == played &&
            std::chrono::steady_clock::now() - begun < limit)
            pump(20ms);
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begun);
    }

    // Whether the sink wakes the device thread within `span`: a muted sink
    // does, on its timer, until the stream stops.
    [[nodiscard]] bool wakes(std::chrono::milliseconds span)
    {
        service();
        collect();
        std::this_thread::sleep_for(100ms);
        service();
        collect();
        pollfd descriptor {clock_->descriptor(), POLLIN, 0};
        return poll(&descriptor, 1, static_cast<int>(span.count())) > 0;
    }

    [[nodiscard]] bool healthy() const { return !failed_ && rejected_ == 0; }

    // What the stream counted as failed so far is forgotten, so that a check
    // sees only what follows.
    void forgetFailures()
    {
        failed_ = false;
        rejected_ = 0;
    }

    // The longest the guest waited for a period to complete since the last
    // call, as the device thread saw it.
    [[nodiscard]] std::chrono::milliseconds longestWait()
    {
        const auto longest = longestWait_;
        longestWait_ = {};
        return std::chrono::duration_cast<std::chrono::milliseconds>(longest);
    }

private:
    // What the device does when its clock's descriptor is readable.
    void service()
    {
        clock_->drain();
        sink_.handleEvents();
    }

    void fill()
    {
        for (;;) {
            const auto result = sink_.enqueue(
                nextRequest_, silent_ ? silentPeriod_ : period_);
            // A sink that cannot play reports `discarded`, and the device then
            // paces the guest itself: no scenario here expects that.
            if (result == PlaybackEnqueueResult::failed ||
                result == PlaybackEnqueueResult::discarded)
                failed_ = true;
            if (result != PlaybackEnqueueResult::accepted)
                return;
            ++nextRequest_;
        }
    }

    // `released` is true for the completions a release returns: a period the
    // output dropped is a failure of the sink at any other time.
    void collect(bool released = false)
    {
        uml::audio::PlaybackCompletion completion;
        while (sink_.takeCompletion(completion)) {
            const auto now = std::chrono::steady_clock::now();
            if (lastCompletion_ != std::chrono::steady_clock::time_point {})
                longestWait_ = std::max(longestWait_, now - lastCompletion_);
            lastCompletion_ = now;
            ++completed_;
            returned_.push_back({completion.requestId, completion.outcome,
                completion.latencyBytes, now});
            const bool dropped = completion.outcome == PlaybackOutcome::failed ||
                (completion.outcome == PlaybackOutcome::discarded && !released);
            rejected_ += dropped ? 1 : 0;
            if (completion.outcome == PlaybackOutcome::played &&
                completion.latencyBytes > 0)
                ++playedByOutput_;
            latencyLow_ = std::min(latencyLow_, completion.latencyBytes);
            latencyHigh_ = std::max(latencyHigh_, completion.latencyBytes);
        }
    }

    std::shared_ptr<uml::audio::PeriodClock> clock_;
    std::shared_ptr<uml::audio::AudioBackground> background_;
    std::unique_ptr<uml::audio::PlaybackSink> sinkOwner_;
    uml::audio::PlaybackSink& sink_;
    std::array<std::uint8_t, periodBytes> period_ {};
    std::array<std::uint8_t, periodBytes> silentPeriod_ {};
    bool silent_ {};
    std::uint64_t nextRequest_ {1};
    std::uint64_t completed_ {};
    std::vector<Returned> returned_;
    std::uint64_t rejected_ {};
    // Periods the output consumed, which report the output's latency.
    std::uint64_t playedByOutput_ {};
    bool failed_ {};
    std::chrono::steady_clock::time_point lastCompletion_ {};
    std::chrono::steady_clock::duration longestWait_ {};
    std::uint32_t latencyLow_ {UINT32_MAX};
    std::uint32_t latencyHigh_ {};
};

// A guest's sound driver on the Virtio Sound device with the real sink under
// it, as the Linux driver drives it: it keeps the device's transmit queue
// full while the stream runs, resubmitting a period as each one completes, so
// the rate at which periods complete is the rate at which the guest's audio
// advances. The device thread sleeps on the device's clock like the transport
// worker does.
class DeviceGuest final {
public:
    // `periodFrames` is the period the guest's ALSA picks: 3600 frames for a
    // buffer of 300 ms in four periods.
    explicit DeviceGuest(std::uint32_t periodFrames = 3600,
        std::shared_ptr<uml::audio::AudioBackground> background = {})
        : clock_(uml::audio::makePeriodClock())
        , device_(uml::audio::makeApplePlaybackSink(clock_, background),
              [] { return uml::audio::makeNullPlaybackSink(); },
              uml::audio::makeSilentCaptureSource(), clock_, background)
        , periodFrames_(periodFrames)
        , periodBytes_(periodFrames * channels * sizeof(std::int16_t))
        , period_(sizeof(protocol::PcmTransfer) + periodBytes_)
    {
        for (std::uint32_t frame = 0; frame < periodFrames_; ++frame) {
            const auto sample = static_cast<std::int16_t>(
                600.0 * std::sin(2.0 * M_PI * frame / 48.0));
            for (std::uint32_t channel = 0; channel < channels; ++channel) {
                std::memcpy(period_.data() + sizeof(protocol::PcmTransfer) +
                        (frame * channels + channel) * sizeof(sample),
                    &sample, sizeof(sample));
            }
        }
        const protocol::PcmTransfer header {.streamId = protocol::streamId};
        std::memcpy(period_.data(), &header, sizeof(header));
    }

    // The driver opens the stream and starts it.
    [[nodiscard]] bool open()
    {
        const protocol::PcmSetParameters parameters {
            .header = {{static_cast<std::uint32_t>(
                            protocol::Request::pcmSetParameters)},
                protocol::streamId},
            .bufferBytes = periodBytes_ * periods,
            .periodBytes = periodBytes_,
            .features = 0,
            .channels = protocol::channelCount,
            .format = protocol::PcmFormat::signed16,
            .rate = protocol::PcmRate::rate48000,
            .padding = 0,
        };
        if (!control(uml::virtio::toBytes(parameters)) ||
            !control(header(protocol::Request::pcmPrepare)) ||
            !control(header(protocol::Request::pcmStart)))
            return false;
        running_ = true;
        submit();
        return true;
    }

    // The driver stops the stream and releases it.
    void close()
    {
        running_ = false;
        (void)control(header(protocol::Request::pcmStop));
        (void)control(header(protocol::Request::pcmRelease));
        // A release hands every queued period back; the driver waits for them.
        pump(50ms);
        outstanding_ = 0;
    }

    // The driver stops the stream and leaves it prepared.
    [[nodiscard]] bool stopOnly()
    {
        running_ = false;
        return control(header(protocol::Request::pcmStop));
    }

    // The guest suspends: its device is reset under the stream and what was
    // queued is forgotten.
    void suspend()
    {
        running_ = false;
        device_.reset();
        outstanding_ = 0;
    }

    void pump(std::chrono::milliseconds span)
    {
        const auto deadline = std::chrono::steady_clock::now() + span;
        do {
            submit();
            pollfd descriptor {device_.eventDescriptor(), POLLIN, 0};
            if (poll(&descriptor, 1, 10) > 0)
                device_.drainEventSource();
            collect();
        } while (std::chrono::steady_clock::now() < deadline);
    }

    // The periods the guest saw complete over `span`, after `settle`.
    [[nodiscard]] Observed window(std::chrono::milliseconds settle,
        std::chrono::milliseconds span)
    {
        if (settle > 0ms)
            pump(settle);
        const auto begun = std::chrono::steady_clock::now();
        const auto completed = completed_;
        const auto scheduled = scheduledPeriods.load();
        pump(span);
        return {.completed = completed_ - completed,
            .scheduled = scheduledPeriods.load() - scheduled,
            .seconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - begun).count(),
            .expected = 48000.0 / periodFrames_};
    }

    [[nodiscard]] std::uint64_t errors() const { return errors_; }

private:
    [[nodiscard]] static std::vector<std::uint8_t> header(
        protocol::Request request)
    {
        return uml::virtio::toBytes(protocol::PcmHeader {
            .header = {static_cast<std::uint32_t>(request)},
            .streamId = protocol::streamId});
    }

    [[nodiscard]] bool control(std::vector<std::uint8_t> request)
    {
        const auto result = device_.processQueue(
            protocol::controlQueue, ++requestId_, request, 64);
        if (result.action != uml::virtio::VhostUserQueueAction::complete ||
            result.response.size() < sizeof(protocol::Header))
            return false;
        return uml::virtio::fromBytes<protocol::Header>(result.response).code ==
            static_cast<std::uint32_t>(protocol::Status::ok);
    }

    void submit()
    {
        while (running_ && outstanding_ < periods) {
            const auto result = device_.processQueue(protocol::transmitQueue,
                requestId_ + 1, period_, sizeof(protocol::PcmStatus));
            if (result.action == uml::virtio::VhostUserQueueAction::retry)
                return;
            ++requestId_;
            if (result.action == uml::virtio::VhostUserQueueAction::complete) {
                ++errors_;
                return;
            }
            ++outstanding_;
        }
    }

    void collect()
    {
        uml::virtio::VhostUserQueueCompletion completion;
        while (device_.takeQueueCompletion(completion)) {
            if (outstanding_ != 0)
                --outstanding_;
            ++completed_;
            if (completion.response.size() < sizeof(protocol::PcmStatus) ||
                uml::virtio::fromBytes<protocol::PcmStatus>(completion.response)
                        .status != protocol::Status::ok)
                ++errors_;
        }
    }

    static constexpr std::uint32_t periods = 4;

    std::shared_ptr<uml::audio::PeriodClock> clock_;
    uml::audio::VirtioSoundDevice device_;
    std::uint32_t periodFrames_;
    std::uint32_t periodBytes_;
    std::vector<std::uint8_t> period_;
    std::uint64_t requestId_ {};
    std::uint32_t outstanding_ {};
    std::uint64_t completed_ {};
    std::uint64_t errors_ {};
    bool running_ {};
};

// The first output a process starts can find the Simulator's route not there
// yet and gets it a moment later (the sink plays muted until then, then
// plays), and a window that opens in that moment sees both. The checks that
// follow measure steady playback, so the first output of the run comes up
// before they begin.
void firstOutputOfTheProcessComesUp()
{
    Stream stream;
    check(stream.open(), "the first stream opens");
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    Observed seen;
    do {
        seen = stream.window(0ms, 250ms);
    } while (!(seen.playing() && seen.outputLatency()) &&
        std::chrono::steady_clock::now() < deadline);
    check(seen.playing() && seen.outputLatency(),
        "the first output of the process plays, however late its route is "
        "there",
        seen.text());
}

void interruptionMutesAndResumes()
{
    Stream stream;
    check(stream.open(), "the stream opens");
    auto seen = stream.window(500ms, 1500ms);
    check(seen.playing(), "the stream plays", seen.text());
    check(seen.outputLatency(),
        "every played period reports the output's latency, and only that",
        seen.text());

    postDeactivation(DeactivationSource::app, false);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing(), "the app's own deactivation leaves playback running",
        seen.text());
    postDeactivation(DeactivationSource::system, false);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing(),
        "a system deactivation that interrupts nothing leaves playback running",
        seen.text());

    // The interrupter plays on, so the sink must not take the session back.
    otherAudioPlaying = true;
    auto mark = activations.load();
    postInterruptionBegan();
    seen = stream.window(400ms, 4000ms);
    check(seen.scheduled == 0, "an interruption stops playback",
        seen.text());
    check(seen.nominal(),
        "the guest's frame position keeps its rate across the mute",
        seen.text());
    check(seen.noLatency(), "a period the mute clock completes reports no latency",
        seen.text());
    check(activations.load() == mark,
        "a muted sink leaves the session to the app that plays", seen.text());
    check(stream.healthy(), "a muted sink refuses nothing");

    // The end advises resuming; the hint has not caught up with it yet.
    postInterruptionEnded(true);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing(), "an end that advises resuming resumes playback",
        seen.text());
    check(activations.load() == mark + 1,
        "the sink takes the session back once", seen.text());
    check(stream.healthy(), "the resume failed no period");

    postInterruptionBegan();
    seen = stream.window(400ms, 1000ms);
    check(seen.scheduled == 0, "a second interruption stops playback",
        seen.text());

    // The end does not advise resuming and the interrupter still plays.
    // Activating a playback session interrupts such an app, so the sink
    // stays muted, keeps the guest's clock, and takes no session.
    mark = activations.load();
    postInterruptionEnded(false);
    seen = stream.window(400ms, 4000ms);
    check(seen.muted(),
        "an end that does not advise resuming leaves the sink muted while "
        "another app plays",
        seen.text());
    check(activations.load() == mark,
        "and the sink takes no session from the app that plays", seen.text());
    check(stream.healthy(), "the muted sink refuses nothing");
    // The app stops: the hint poll takes the session back.
    otherAudioPlaying = false;
    const auto polled = stream.untilPlayed(recoveryLimit);
    check(polled < recoveryLimit && activations.load() == mark + 1,
        "the sink resumes by one activation once that app has stopped",
        std::to_string(polled.count()) + " ms");
    seen = stream.window(300ms, 1500ms);
    check(seen.playing() && stream.healthy(),
        "and plays on without failing a period", seen.text());

    // With no other app playing, an end that does not advise resuming
    // resumes at once, well before the hint poll could.
    postInterruptionBegan();
    postInterruptionEnded(false);
    const auto prompt = stream.untilPlayed(600ms);
    check(prompt < 600ms,
        "an end that does not advise resuming resumes at once when no other "
        "app plays",
        std::to_string(prompt.count()) + " ms");
    seen = stream.window(300ms, 1500ms);
    check(seen.playing(), "the stream plays after it", seen.text());

    mark = activations.load();
    postInterruptionEnded(true);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing() && activations.load() == mark,
        "an end without an interruption leaves playback running",
        seen.text());

    postInterruptionBegan();
    postInterruptionEnded(true);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing(),
        "an interruption that ends before the sink looks leaves playback "
        "running",
        seen.text());
    check(stream.healthy(), "the sink never failed a period");
    stream.close();
}

/* The device thread looks at what the system posted only now and then, so an
 * end and the beginning of the next interruption can be waiting together. They
 * are acted on in the order they came: an end that a later beginning overtook
 * resumes nothing, because the session is another app's again, and the advice
 * of an end is that end's alone. */
void endsAndBeginningsThatWaitTogetherAreActedOnInOrder()
{
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens before the queued events");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays before the queued events",
        seen.text());

    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(300ms, 600ms);
    check(seen.muted(), "an interruption mutes the stream", seen.text());

    // The system gives the session back with the advice to resume, and
    // another app takes it again, before the device thread looks.
    auto mark = activations.load();
    postInterruptionEnded(true);
    postInterruptionBegan();
    seen = stream.window(700ms, 1000ms, true);
    check(seen.muted(),
        "an end that a new interruption overtook leaves the sink muted while "
        "another app plays",
        seen.text());
    check(activations.load() == mark,
        "and takes no session from the app that has it again",
        std::to_string(activations.load() - mark) + " activations");

    // The advice of the first end does not carry over to the last.
    postInterruptionEnded(true);
    postInterruptionBegan();
    postInterruptionEnded(false);
    seen = stream.window(700ms, 1000ms, true);
    check(seen.muted() && activations.load() == mark,
        "the advice to resume is that of its own end, not of an earlier one",
        seen.text());
    check(stream.healthy(), "the sink refused nothing");

    // The other app stops: the sink takes the session back once.
    otherAudioPlaying = false;
    const auto polled = stream.untilPlayed(recoveryLimit);
    check(polled < recoveryLimit && activations.load() == mark + 1,
        "the sink resumes by one activation once that app has stopped",
        std::to_string(polled.count()) + " ms, " +
            std::to_string(activations.load() - mark) + " activations");
    stream.close();
}

// iOS posts no end when the interrupter stops or is killed, and the sink has
// to notice by itself.
void beganWithNoEnd()
{
    Stream stream;
    otherAudioPlaying = false;
    check(stream.open(), "the stream opens for the interruption without an end");
    auto seen = stream.window(500ms, 1000ms);
    check(seen.playing(), "the stream plays before the interrupter", seen.text());

    otherAudioPlaying = true;
    const auto mark = activations.load();
    postInterruptionBegan();
    // The periods the player held when it was cut off complete on the clock
    // too, not all at once: 60 ms hold two or three periods, and a burst of
    // the four the player held would make six or seven.
    seen = stream.window(0ms, 60ms, true);
    check(seen.completed <= nominalRate * seen.seconds + 2 &&
            seen.scheduled == 0,
        "the periods the player held complete on the mute clock, not at once",
        seen.text());
    seen = stream.window(0ms, 4000ms);
    check(seen.muted(),
        "an interruption that has no end mutes playback at the guest's rate",
        seen.text());
    check(activations.load() == mark,
        "the sink does not take the session back while the interrupter plays",
        seen.text());

    // The interrupter stops without a word.
    otherAudioPlaying = false;
    const auto taken = stream.untilPlayed(recoveryLimit);
    check(taken < recoveryLimit && activations.load() == mark + 1,
        "playback returns once no other app plays, by one activation",
        std::to_string(taken.count()) + " ms");
    seen = stream.window(300ms, 1500ms);
    check(seen.playing(),
        "the stream plays on after it takes the session back", seen.text());
    check(stream.healthy(), "the mute and the recovery failed no period");

    // The session is still held elsewhere when the hint clears: every
    // attempt that fails leaves the sink muted and tries again.
    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(400ms, 1000ms);
    check(seen.muted(), "a second interruption without an end mutes again",
        seen.text());
    activationsToFail = 2;
    const auto before = activations.load();
    otherAudioPlaying = false;
    const auto retaken = stream.untilPlayed(5000ms);
    check(retaken < 5000ms && activations.load() - before == 3,
        "a failed activation leaves the sink muted and tried again",
        std::to_string(retaken.count()) + " ms, " +
            std::to_string(activations.load() - before) + " attempts");
    seen = stream.window(300ms, 1000ms);
    check(seen.playing() && stream.healthy(),
        "the stream plays after the retries", seen.text());
    stream.close();
}

// The app that interrupted was closed, and the system says that the
// interruption is over without advising to resume. Another app plays on, which
// may be silence that keeps it alive, so the hint never turns. The person comes
// back and presses Play in Android: that start plays. Before the system's word,
// behind the screen, and with no word from the host the start stays muted.
void aStartInFrontPlaysOnceTheInterruptionIsOver()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Stream stream(background);
    check(stream.open(), "the stream opens before the other app");
    auto seen = stream.window(300ms, 1000ms);
    check(seen.playing(), "the stream plays", seen.text());

    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(400ms, 1000ms);
    check(seen.muted(), "the other app mutes the stream", seen.text());
    stream.close();
    const auto staysMuted = [&](const char* what) {
        const auto mark = activations.load();
        check(stream.open(), "the guest starts", what);
        seen = stream.window(500ms, 1500ms);
        check(seen.muted() && activations.load() == mark, what, seen.text());
        stream.close();
    };
    background->setMode(uml::audio::BackgroundMode::media);
    background->setMode(uml::audio::BackgroundMode::front);
    staysMuted("a start in front leaves the session to the app that interrupted");

    background->setMode(uml::audio::BackgroundMode::media);
    postInterruptionEnded(false);
    staysMuted("a start behind the screen takes nothing from an app that plays");

    background->setMode(uml::audio::BackgroundMode::front);
    auto mark = activations.load();
    check(stream.open(), "the person presses Play in front");
    const auto taken = stream.untilOutputPlayed(recoveryLimit);
    check(taken < recoveryLimit && activations.load() == mark + 1,
        "a start in front plays once the interruption is over, by one activation",
        std::to_string(taken.count()) + " ms, " +
            std::to_string(activations.load() - mark) + " activation(s)");
    seen = stream.window(300ms, 1500ms);
    check(seen.playing() && seen.nominal(), "and plays on", seen.text());

    // The next interruption is a new one: its app keeps the session.
    postInterruptionBegan();
    seen = stream.window(400ms, 1000ms);
    check(seen.muted(), "a new interruption mutes the stream", seen.text());
    stream.close();
    staysMuted("and a start leaves the session to that app again");
    check(stream.healthy(), "no period failed");
    otherAudioPlaying = false;
}

// The guest's second stream gets its output when the guest first sets it up,
// which may be after the end of an interruption that the first output has not
// even looked at. It knows of the interruption and of its end: in front its
// start plays, and behind the screen it waits for the front.
void aSecondOutputMadeAfterTheEndPlaysInFront()
{
    using uml::audio::BackgroundMode;
    for (const bool behind : {false, true}) {
        const std::string name = behind ? "behind the screen" : "in front";
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        background->setMode(BackgroundMode::front);
        Stream first(background);
        check(first.open(), (name + ": the first output opens").c_str());
        (void)first.window(300ms, 300ms);
        otherAudioPlaying = true;
        postInterruptionBegan();
        auto seen = first.window(400ms, 1000ms);
        check(seen.muted(), (name + ": the other app mutes it").c_str(),
            seen.text());
        first.close();
        if (behind)
            background->setMode(BackgroundMode::media);
        // The first output is not run again: it never reads this end.
        postInterruptionEnded(false);

        auto mark = activations.load();
        Stream second(background, uml::audio::PlaybackOutput::second);
        check(second.open(), (name + ": the second output opens").c_str());
        if (behind) {
            seen = second.window(400ms, 1500ms);
            check(seen.muted() && activations.load() == mark,
                (name + ": it takes nothing there").c_str(), seen.text());
            background->setMode(BackgroundMode::front);
        }
        const auto taken = second.untilOutputPlayed(recoveryLimit);
        check(taken < recoveryLimit && activations.load() == mark + 1,
            (name + ": it plays in front, by one activation").c_str(),
            std::to_string(taken.count()) + " ms, " +
                std::to_string(activations.load() - mark) + " activation(s)");
        seen = second.window(300ms, 1500ms);
        check(seen.playing() && seen.nominal() && second.healthy(),
            (name + ": and plays on").c_str(), seen.text());
        second.close();
        otherAudioPlaying = false;
    }
}

// What the session record says of the sound: the interruption, the mute and the
// system's answer that keeps it, the end, a refused activation and the sound
// that plays again, in numbers and the host's words.
void theSoundFiguresSayWhatHappened()
{
    namespace platform = uml::platform;
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    background->setMode(uml::audio::BackgroundMode::front);
    Stream stream(background);
    check(stream.open(), "the output opens");
    (void)stream.window(300ms, 300ms);
    auto figures = platform::soundFigures();
    check(figures.outputs[0].state == platform::SoundOutput::playing,
        "the figures say that the stream plays");

    otherAudioPlaying = true;
    postInterruptionBegan();
    auto seen = stream.window(1500ms, 500ms);
    check(seen.muted(), "the other app mutes the output", seen.text());
    figures = platform::soundFigures();
    check(figures.outputs[0].state == platform::SoundOutput::interrupted &&
            figures.beganSeconds >= 0 && figures.endedSeconds == -1 &&
            figures.askedSeconds >= 0 && figures.askedSeconds <= 2 &&
            figures.otherHolds,
        "the figures say the stream is interrupted, since when and the answer",
        std::to_string(static_cast<int>(figures.outputs[0].state)));

    activationsToFail = 1;
    otherAudioPlaying = false;
    postInterruptionEnded(false);
    check(stream.untilOutputPlayed(recoveryLimit) < recoveryLimit,
        "the output plays again");
    figures = platform::soundFigures();
    check(figures.endedSeconds >= 0 && !figures.resumeAdvised &&
            !figures.otherHolds,
        "the figures say the end that gave no advice");
    check(figures.call == platform::SoundCall::activate &&
            figures.code == 560557684 &&
            figures.category == platform::SoundCategory::playback &&
            figures.mode == platform::SoundMode::standard &&
            figures.refusedSeconds >= 0,
        "and the refused activation with its code, category and mode",
        std::to_string(static_cast<int>(figures.call)) + " " +
            std::to_string(figures.code));
    (void)stream.window(300ms, 300ms);
    figures = platform::soundFigures();
    check(figures.outputs[0].state == platform::SoundOutput::playing,
        "and that it plays");

    routeGoesDown();
    postEngineChanges();
    (void)stream.window(300ms, 600ms);
    figures = platform::soundFigures();
    check(figures.outputs[0].state == platform::SoundOutput::waiting,
        "a stream that waits for its route says that it waits",
        std::to_string(static_cast<int>(figures.outputs[0].state)));
    routeComesBack();
    [[NSNotificationCenter defaultCenter]
        postNotificationName:AVAudioSessionRouteChangeNotification
                      object:[AVAudioSession sharedInstance]];
    check(stream.untilOutputPlayed(recoveryLimit) < recoveryLimit,
        "the route comes back and the output plays");
    stream.close();
    check(platform::soundFigures().outputs[0].state ==
            platform::SoundOutput::stopped,
        "a released stream is stopped");
    activationsToFail = 0;
}

// The stream goes on running while the interruption ends with no advice and an
// app plays on. Coming to front takes the session, whether the end or the front
// came first. An application that stayed in front, and media the host holds,
// are left muted.
void aMutedRunningStreamPlaysWhenItsAppComesToFront()
{
    using uml::audio::BackgroundMode;
    enum class Order { endThenFront, frontThenEnd, stayedInFront, held };
    struct Case {
        Order order;
        const char* name;
    };
    for (const auto& test :
        {Case {Order::endThenFront, "end, then front"},
            Case {Order::frontThenEnd, "front, then end"},
            Case {Order::stayedInFront, "the app stayed in front"},
            Case {Order::held, "held media"}}) {
        const std::string name = test.name;
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        background->setMode(BackgroundMode::front);
        Stream stream(background);
        check(stream.open(), (name + ": the stream opens").c_str());
        auto seen = stream.window(300ms, 1000ms);
        check(seen.playing(), (name + ": the stream plays").c_str(), seen.text());
        otherAudioPlaying = true;
        postInterruptionBegan();
        seen = stream.window(400ms, 1000ms);
        check(seen.muted(), (name + ": the other app mutes it").c_str(),
            seen.text());
        auto mark = activations.load();
        const auto muted = [&](const char* what) {
            seen = stream.window(400ms, 1500ms);
            check(seen.muted() && activations.load() == mark,
                (name + ": " + what).c_str(), seen.text());
        };
        if (test.order == Order::stayedInFront) {
            postInterruptionEnded(false);
            muted("the end alone takes nothing from the app that plays");
            background->setMode(BackgroundMode::media);
            muted("and nothing behind the screen");
            background->setMode(BackgroundMode::front);
        } else if (test.order == Order::frontThenEnd) {
            background->setMode(BackgroundMode::media);
            background->setMode(BackgroundMode::front);
            muted("in front with no end, the interrupter keeps the session");
            postInterruptionEnded(false);
        } else if (test.order == Order::endThenFront) {
            background->setMode(BackgroundMode::media);
            postInterruptionEnded(false);
            muted("behind the screen the stream stays muted");
            background->setMode(BackgroundMode::front);
        } else {
            background->setMode(BackgroundMode::media);
            postInterruptionEnded(false);
            stream.hold(true);
            background->setMode(BackgroundMode::front);
            // A held mute completes no period either: the host holds the
            // media.
            seen = stream.window(400ms, 1500ms);
            check(seen.scheduled == 0 && activations.load() == mark,
                (name + ": held media takes nothing").c_str(), seen.text());
            stream.hold(false);
        }
        const auto taken = stream.untilOutputPlayed(recoveryLimit);
        check(taken < recoveryLimit && activations.load() == mark + 1,
            (name + ": it plays in front, by one activation").c_str(),
            std::to_string(taken.count()) + " ms, " +
                std::to_string(activations.load() - mark) + " activation(s)");
        seen = stream.window(300ms, 1500ms);
        check(seen.playing() && seen.nominal() && stream.healthy(),
            (name + ": and plays on").c_str(), seen.text());
        stream.close();
        otherAudioPlaying = false;
    }
}

// The stream runs in front, another app takes the session, the application
// leaves, and the end comes with no advice while an app plays on: the stream is
// muted behind the screen, and the hint stays high.
void leaveMutedBehindAnEnd(Stream& stream,
    uml::audio::AudioBackground& background, const std::string& name)
{
    routeComesBack();
    otherAudioPlaying = false;
    background.setMode(uml::audio::BackgroundMode::front);
    check(stream.open(), (name + ": the stream opens").c_str());
    auto seen = stream.window(300ms, 1000ms);
    check(seen.playing(), (name + ": the stream plays").c_str(), seen.text());
    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(400ms, 1000ms);
    check(seen.muted(), (name + ": the other app mutes it").c_str(), seen.text());
    background.setMode(uml::audio::BackgroundMode::media);
    postInterruptionEnded(false);
    seen = stream.window(400ms, 1000ms);
    check(seen.muted(), (name + ": and it stays muted").c_str(), seen.text());
}

// In front, what stops the first try to take the session does not stop the
// next: an activation the system refuses, and a route that goes while the
// engine starts.
void aTakeThatFailsInFrontIsMadeAgain()
{
    for (const bool routeLost : {false, true}) {
        const std::string name = routeLost ? "a route lost" : "a refusal";
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Stream stream(background);
        leaveMutedBehindAnEnd(stream, *background, name);
        const auto mark = activations.load();
        const auto made = enginesMade.load();
        if (routeLost) {
            afterStart = [](AVAudioEngine* engine) {
                markLost(engine);
                [engine stop];
                [[NSNotificationCenter defaultCenter]
                    postNotificationName:
                        AVAudioEngineConfigurationChangeNotification
                                  object:engine];
            };
        } else {
            activationsToFail = 1;
        }
        background->setMode(uml::audio::BackgroundMode::front);
        const auto taken = stream.untilOutputPlayed(recoveryLimit + 2500ms);
        check(taken < recoveryLimit + 2500ms && activations.load() == mark + 2 &&
                (!routeLost || enginesMade.load() > made),
            (name + ": it plays in front, by a second activation").c_str(),
            std::to_string(taken.count()) + " ms, " +
                std::to_string(activations.load() - mark) + " activation(s)");
        const auto seen = stream.window(300ms, 1500ms);
        check(seen.playing() && seen.nominal() && stream.healthy(),
            (name + ": and plays on").c_str(), seen.text());
        stream.close();
        afterStart = nullptr;
        activationsToFail = 0;
        otherAudioPlaying = false;
    }
}

// A session that keeps refusing in front is asked once a second, a bounded
// number of times; the next return to front asks again.
void aSessionThatKeepsRefusingInFrontIsAskedOnlySoOften()
{
    using uml::audio::BackgroundMode;
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Stream stream(background);
    leaveMutedBehindAnEnd(stream, *background, "refusals");
    activationsToFail = 1000000;
    const auto mark = activations.load();
    background->setMode(BackgroundMode::front);
    stream.pump(3000ms);
    check(activations.load() - mark >= 2 && activations.load() - mark <= 4,
        "it is asked at the poll's pace",
        std::to_string(activations.load() - mark) + " activation(s)");
    stream.pump(15000ms);
    const auto tried = activations.load() - mark;
    stream.pump(2500ms);
    check(tried >= 10 && tried <= 15 && activations.load() - mark == tried,
        "and then no more",
        std::to_string(tried) + " then " +
            std::to_string(activations.load() - mark) + " activation(s)");
    activationsToFail = 0;
    background->setMode(BackgroundMode::media);
    background->setMode(BackgroundMode::front);
    check(stream.untilOutputPlayed(recoveryLimit) < recoveryLimit,
        "the next return to front takes it");
    stream.close();
    otherAudioPlaying = false;
}

// The application leaves after the take was decided on and before the session
// is activated: an app that plays keeps it. Both ways of taking: the thread
// that takes it back, and the guest's own start.
void anAppThatLeftBeforeTheActivationTakesNothing()
{
    using uml::audio::BackgroundMode;
    for (const bool byStart : {false, true}) {
        const std::string name = byStart ? "a start" : "a running stream";
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Stream stream(background);
        leaveMutedBehindAnEnd(stream, *background, name);
        if (byStart)
            stream.close();
        auto mark = activations.load();
        auto& leave = byStart ? leaveInsideNextPreference : leaveInsideNextProbe;
        leave = background.get();
        background->setMode(BackgroundMode::front);
        if (byStart)
            check(stream.open(), (name + ": the guest starts in front").c_str());
        auto seen = stream.window(500ms, 2000ms);
        check(leave.load() == nullptr &&
                background->mode() == BackgroundMode::media,
            (name + ": the application left before the activation").c_str());
        check(seen.muted() && activations.load() == mark,
            (name + ": and takes nothing").c_str(),
            seen.text() + ", " +
                std::to_string(activations.load() - mark) + " activation(s)");
        leave = nullptr;
        background->setMode(BackgroundMode::front);
        check(stream.untilOutputPlayed(recoveryLimit) < recoveryLimit,
            (name + ": back in front it plays").c_str());
        stream.close();
        otherAudioPlaying = false;
    }
}

// The question asked right before such an activation is answered by the front
// alone: an app that has left is refused with nothing asked about other audio,
// and the muted stream's poll, which does ask, takes a session nobody uses.
void anAppThatLeftIsAskedNothingBeforeTheActivation()
{
    using uml::audio::BackgroundMode;
    for (const bool byStart : {false, true}) {
        const std::string name = byStart ? "a start" : "a running stream";
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Stream stream(background);
        leaveMutedBehindAnEnd(stream, *background, name);
        if (byStart)
            stream.close();
        const auto mark = activations.load();
        auto& leave = byStart ? leaveInsideNextPreference : leaveInsideNextProbe;
        quietOnLeaving = true;
        leave = background.get();
        background->setMode(BackgroundMode::front);
        if (byStart)
            check(stream.open(), (name + ": the guest starts in front").c_str());
        stream.pump(300ms);
        check(leave.load() == nullptr && !quietOnLeaving.load(),
            (name + ": the application left before the activation").c_str());
        check(activations.load() == mark &&
                hintQueries.load() == hintQueriesAtLeaving.load(),
            (name + ": nothing is asked and nothing activated").c_str(),
            std::to_string(hintQueries.load() - hintQueriesAtLeaving.load()) +
                " question(s), " +
                std::to_string(activations.load() - mark) + " activation(s)");
        check(stream.untilOutputPlayed(recoveryLimit) < recoveryLimit &&
                background->mode() == BackgroundMode::media,
            (name + ": the poll takes it behind").c_str());
        leave = nullptr;
        quietOnLeaving = false;
        stream.close();
        otherAudioPlaying = false;
    }
}

// A host that never says where its app is (Kernarium) may be behind the
// screen: its start takes nothing from an app that plays.
void aStartWithNoWordFromTheHostTakesNothing()
{
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream(std::make_shared<uml::audio::AudioBackground>());
    check(stream.open(), "the stream opens before the other app");
    auto seen = stream.window(300ms, 1000ms);
    check(seen.playing(), "the stream plays", seen.text());
    otherAudioPlaying = true;
    postInterruptionBegan();
    postInterruptionEnded(false);
    seen = stream.window(400ms, 1000ms);
    stream.close();
    const auto mark = activations.load();
    check(stream.open(), "the guest starts again");
    seen = stream.window(500ms, 1500ms);
    check(seen.muted() && activations.load() == mark,
        "a start with no word from the host takes nothing", seen.text());
    stream.close();
    otherAudioPlaying = false;
}

// Taking the session from an app that has stopped can take the system a
// while, and the engine more on the route that follows. The guest's periods
// must go on completing at the rate of real audio meanwhile: a guest whose
// write waits longer than its stream's buffer lasts (100 ms with the usual
// four periods) gets an I/O error, and the stream restarts with a gap.
void slowActivationKeepsTheClock()
{
    Stream stream;
    otherAudioPlaying = false;
    check(stream.open(), "the stream opens for the slow activation");
    auto seen = stream.window(500ms, 1000ms);
    check(seen.playing(), "the stream plays before the slow activation",
        seen.text());

    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(400ms, 1000ms);
    check(seen.muted(), "an interruption mutes before the slow activation",
        seen.text());

    // The interrupter stops, and the system then takes half a second to give
    // the session back.
    constexpr int slowMilliseconds = 500;
    activationDelay = slowMilliseconds;
    const auto mark = activations.load();
    (void)stream.longestWait();
    otherAudioPlaying = false;
    const auto taken = stream.untilPlayed(recoveryLimit + 1500ms);
    check(taken < recoveryLimit + 1500ms && activations.load() == mark + 1,
        "playback returns after a slow activation, by one activation",
        std::to_string(taken.count()) + " ms");
    seen = stream.window(300ms, 1500ms);
    check(seen.playing() && stream.healthy(),
        "the stream plays on after the slow activation", seen.text());
    // From the poll that found nobody playing, through the activation and
    // the hand-over, the guest never waited anywhere near the activation.
    const auto longest = stream.longestWait();
    check(longest < 150ms,
        "the periods kept completing through the slow activation",
        "longest wait " + std::to_string(longest.count()) + " ms, activation " +
            std::to_string(slowMilliseconds) + " ms");
    activationDelay = 0;
    stream.close();
}

// A muted stream whose guest wrote nothing for a while owes nothing: the
// periods it writes next complete at the rate of real audio, not in a burst
// that makes up the time that passed.
void idleMuteBuildsNoCredit()
{
    Stream stream;
    otherAudioPlaying = false;
    check(stream.open(), "the stream opens for the idle mute");
    (void)stream.window(300ms, 300ms);
    otherAudioPlaying = true;
    postInterruptionBegan();
    auto seen = stream.window(400ms, 500ms);
    check(seen.scheduled == 0, "an interruption stops the stream that goes idle",
        seen.text());

    stream.idle(2000ms);
    seen = stream.window(0ms, 300ms);
    // About 14 periods fit in 300 ms, and the queue refills as they complete;
    // making up two seconds would complete more than a hundred.
    check(seen.scheduled == 0 &&
            seen.completed <= nominalRate * seen.seconds + 4,
        "periods written after an idle mute complete at the rate of real audio",
        seen.text());
    seen = stream.window(0ms, 2000ms);
    check(seen.muted(), "and the mute keeps the guest's rate", seen.text());
    check(stream.healthy(), "the idle mute failed no period");
    stream.close();
}

// Neither a stream the guest restarts nor a route change may take the session
// from the app that holds it.
void noActivationWhileInterrupted()
{
    Stream stream;
    otherAudioPlaying = false;
    check(stream.open(), "the stream opens for the interrupted restarts");
    (void)stream.window(300ms, 300ms);
    otherAudioPlaying = true;
    postInterruptionBegan();
    (void)stream.window(400ms, 500ms);
    const auto mark = activations.load();

    // The guest suspends and resumes the stream, as when the app returns to
    // the foreground.
    stream.pause();
    check(stream.resume(), "the guest resumes the stream while interrupted");
    auto seen = stream.window(400ms, 3000ms);
    check(seen.muted() && activations.load() == mark,
        "a resumed stream joins the mute instead of taking the session",
        seen.text());

    // The audio route changes.
    [[NSNotificationCenter defaultCenter]
        postNotificationName:AVAudioSessionRouteChangeNotification
                      object:[AVAudioSession sharedInstance]];
    seen = stream.window(400ms, 3000ms);
    check(seen.muted() && activations.load() == mark,
        "a route change does not take the session from the app that plays",
        seen.text());
    check(stream.healthy(), "the muted restarts failed no period");

    // The guest suspends the stream, and no timer outlives it.
    stream.pause();
    check(!stream.wakes(2500ms), "a stopped stream leaves no timer running");

    // Resumed when nobody plays: the stale interruption gives way at once.
    otherAudioPlaying = false;
    check(stream.resume(), "the guest resumes the stream once nobody plays");
    check(activations.load() == mark + 1,
        "a resumed stream takes the session at once when no other app plays");
    seen = stream.window(100ms, 1500ms);
    check(seen.playing(), "and plays", seen.text());
    stream.close();
}

// The guest opens its second stream while another app holds the session: the
// output made for it knows the interruption, as one that was there when it
// began would. It asks for no session during it and plays when it ends.
void aSecondOutputMadeDuringAnInterruptionJoinsIt()
{
    otherAudioPlaying = false;
    Stream first;
    check(first.open(), "the first output opens");
    (void)first.window(300ms, 300ms);
    otherAudioPlaying = true;
    postInterruptionBegan();
    auto seen = first.window(400ms, 1000ms);
    check(seen.muted(), "an interruption mutes the first output", seen.text());

    const auto mark = activations.load();
    const auto prepared = enginePrepares.load();
    Stream second({}, uml::audio::PlaybackOutput::second);
    check(second.open(), "the second output opens during the interruption");
    seen = second.window(500ms, 3000ms);
    check(seen.muted() && activations.load() == mark,
        "an output made during an interruption asks for no session",
        seen.text() + ", " + std::to_string(activations.load() - mark) +
            " activation(s)");
    check(enginePrepares.load() == prepared,
        "and prepares no engine, which may activate the session",
        std::to_string(enginePrepares.load() - prepared) + " prepares");
    check(second.healthy(), "the second output failed no period");

    // The interrupter lets go, and the system advises resuming: both play.
    otherAudioPlaying = false;
    postInterruptionEnded(true);
    const auto taken = second.untilPlayed(recoveryLimit);
    check(taken < recoveryLimit,
        "the second output plays once the interruption ends",
        std::to_string(taken.count()) + " ms");
    seen = second.window(500ms, 1500ms);
    check(seen.playing() && seen.nominal(),
        "and plays at the rate of audio", seen.text());
    check(second.healthy(), "the second output failed no period after it");
    second.close();
    first.close();
}

// The interruption arrives while the stream is stopped, and the stream opens
// into it.
void interruptionBeforeStart()
{
    Stream stream;
    postInterruptionBegan();
    postInterruptionEnded(true);
    check(stream.open(), "a stream opens after an interruption");
    auto seen = stream.window(500ms, 1500ms);
    check(seen.playing(), "a stream that opens after an interruption plays",
        seen.text());
    stream.close();

    otherAudioPlaying = true;
    postInterruptionBegan();
    const auto mark = activations.load();
    check(stream.open(), "a stream opens while another app plays");
    seen = stream.window(500ms, 3000ms);
    check(seen.muted() && activations.load() == mark,
        "a stream that opens during an interruption is muted", seen.text());
    otherAudioPlaying = false;
    const auto taken = stream.untilPlayed(recoveryLimit);
    check(taken < recoveryLimit, "the muted stream plays once nobody plays",
        std::to_string(taken.count()) + " ms");
    stream.close();
}

// What the guest does when the system suspends and resumes it while another
// app plays: it stops the stream, releases it, sets the parameters again,
// prepares it and starts it. Closing the stream tears it down; the session
// belongs to the app that took it, so the new stream joins the mute, at the
// rate of real audio, until that app lets go, and then plays at the same
// rate. Only an interruption that has ended, or no other app playing, makes
// the sink take the session.
void restartDuringInterruption()
{
    Stream stream;
    otherAudioPlaying = false;
    check(stream.open(), "the stream opens again");
    auto seen = stream.window(300ms, 1500ms);
    check(seen.playing() && seen.nominal(), "the stream plays at the rate of audio",
        seen.text());

    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(400ms, 1000ms);
    check(seen.muted(), "an interruption mutes the new stream", seen.text());

    const auto mark = activations.load();
    for (int round = 0; round < 2; ++round) {
        // The guest closes the stream, or its device is reset.
        if (round == 0)
            stream.close();
        else
            stream.reset();
        check(stream.open(), "the guest reopens the stream while interrupted");
        seen = stream.window(500ms, 1500ms);
        check(seen.muted() && activations.load() == mark,
            "a stream the guest reopens while another app plays joins the mute",
            seen.text() + ", " +
                std::to_string(activations.load() - mark) + " activation(s)");
        check(stream.healthy(), "the reopened stream failed no period");
    }

    // The app lets go without a word: the reopened stream plays at once, and
    // at the rate of audio, not faster.
    otherAudioPlaying = false;
    const auto taken = stream.untilPlayed(recoveryLimit);
    check(taken < recoveryLimit, "the reopened stream plays once nobody plays",
        std::to_string(taken.count()) + " ms");
    seen = stream.window(500ms, 1500ms);
    check(seen.playing() && seen.nominal(),
        "and plays at the rate of audio", seen.text());

    // Closed while the interruption stands, then reopened once it has ended.
    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(400ms, 1000ms);
    check(seen.muted(), "a second interruption mutes the stream", seen.text());
    stream.close();
    postInterruptionEnded(true);
    check(stream.open(), "the guest reopens the stream after the interruption");
    otherAudioPlaying = false;
    seen = stream.window(500ms, 1500ms);
    check(seen.playing() && seen.nominal(),
        "a stream reopened after the interruption plays at the rate of audio",
        seen.text());
    check(stream.healthy(), "the restarts failed no period");
    stream.close();
}

void destroyWhileInterrupted()
{
    otherAudioPlaying = true;
    {
        Stream stream;
        check(stream.open(), "a stream opens before the sink is destroyed");
        (void)stream.window(300ms, 300ms);
        postInterruptionBegan();
        (void)stream.window(300ms, 300ms);
    }
    // The observers and the timer went with the sink.
    postInterruptionEnded(true);
    postInterruptionBegan();
    postInterruptionEnded(false);
    otherAudioPlaying = false;
    std::this_thread::sleep_for(1500ms);

    Stream stream;
    check(stream.open(), "a new sink opens after a destroyed one");
    const auto seen = stream.window(500ms, 1500ms);
    check(seen.playing(),
        "a new sink plays after notifications for a destroyed one",
        seen.text());
    stream.close();
}

// The guest's driver on the real device, across a suspend: the rate at which
// its periods complete, in each state the sink can be in.
void devicePaceAcrossSuspend()
{
    StderrCapture lines;
    DeviceGuest guest;
    otherAudioPlaying = false;
    check(guest.open(), "the device stream opens");
    auto seen = guest.window(300ms, 1500ms);
    check(seen.nominal(), "the device stream plays at the rate of audio", seen.text());

    for (const bool interrupted : {false, true}) {
        otherAudioPlaying = interrupted;
        if (interrupted)
            postInterruptionBegan();
        seen = guest.window(300ms, 1500ms);
        guest.suspend();
        check(guest.open(), "the device stream opens after a suspend");
        seen = guest.window(300ms, 2500ms);
        check(seen.nominal(), "the device stream keeps the rate of audio after a suspend",
            seen.text());
    }
    otherAudioPlaying = false;
    seen = guest.window(2500ms, 2000ms);
    check(seen.nominal(), "and after the other app lets go", seen.text());
    check(guest.errors() == 0, "the guest saw no error", std::to_string(guest.errors()));
    guest.close();

    // The session will not activate: the sink plays muted and asks again, and
    // the guest keeps the rate of audio.
    activationsToFail = 1000000;
    check(guest.open(), "the device stream opens with no session");
    seen = guest.window(300ms, 2500ms);
    check(seen.nominal(), "a stream with no session keeps the rate of audio", seen.text());
    guest.suspend();
    check(guest.open(), "the device stream reopens with no session");
    seen = guest.window(300ms, 2500ms);
    check(seen.nominal(), "and after a suspend", seen.text());
    activationsToFail = 0;
    guest.close();
    const auto text = lines.finish();
    check(StderrCapture::count(text, "Audio pace:") == 0,
        "a guest that keeps the rate of audio draws no pace report");
    // (A mute that follows a recovery within ten seconds is not logged.)
    check(StderrCapture::count(text, "Audio output unavailable (") == 0,
        "a session that will not activate is waited for, not yet reported");
}

// A guest whose periods arrive far faster than audio is reported, once, with
// the sink saying who completed them: here nothing plays and the guest does
// not wait, as a device that fails to pace would let it. The engine will not
// start though its route is there, which no wait helps.
void reportsAGuestThatRunsAhead()
{
    StderrCapture lines;
    routeComesBack();
    startsToFail = 1000000;
    {
        Stream stream;
        check(stream.open(), "a stream opens with an engine that will not start");
        // The guest writes every few milliseconds and the sink discards.
        for (int round = 0; round < 300; ++round)
            stream.pump(10ms);
    }
    startsToFail = 0;
    const auto text = lines.finish();
    check(StderrCapture::count(text, "Audio pace:") == 1,
        "a guest that runs ahead of audio is reported once");
    check(StderrCapture::count(text, "Audio output unavailable (") == 1,
        "and so is the output that will not start");
}

// The app goes to the background while the guest plays: the guest suspends,
// which stops and releases its stream and, once the sink gives the session
// back, leaves the app with none; the output route goes away and the engine
// says its configuration changed. Then the app returns and the guest resumes
// at once, before the route is back, as iOS orders it. The sink must not start
// the engine that lost the route (starting it fails for good), must play
// muted at the guest's rate meanwhile instead of giving up, and must play with
// an engine of the new route as soon as there is one.
void backgroundReturnWaitsForTheRoute()
{
    StderrCapture lines;
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens before the app goes to the background");
    auto seen = stream.window(500ms, 1500ms);
    check(seen.playing(), "the stream plays before the background", seen.text());

    stream.close();
    routeGoesDown();
    postEngineChanges();
    stream.idle(300ms);

    const auto withoutRoute = startsWithoutRoute.load();
    const auto made = enginesMade.load();
    check(stream.open(), "the guest restarts the stream before the route is back");
    check(enginesMade.load() == made + 1,
        "the start makes one engine for a route that is not there, not a second "
        "at once",
        std::to_string(enginesMade.load() - made) + " made");
    seen = stream.window(300ms, 1500ms);
    check(seen.muted(),
        "a stream that starts with no route plays muted at the guest's rate",
        seen.text());
    check(stream.healthy(), "and fails no period");

    routeComesBack();
    const auto taken = stream.untilPlayed(recoveryLimit + 500ms);
    check(taken < recoveryLimit + 500ms,
        "playback returns once the route is back, within the retry cadence",
        std::to_string(taken.count()) + " ms");
    seen = stream.window(300ms, 1500ms);
    check(seen.playing() && stream.healthy(),
        "and plays on without failing a period", seen.text());
    check(startsWithoutRoute.load() == withoutRoute,
        "no engine without a route was started");
    check(enginesMade.load() > made,
        "the sink played with an engine made after the route returned",
        std::to_string(enginesMade.load() - made) + " made");
    stream.close();
    const auto text = lines.finish();
    check(StderrCapture::count(text, "Audio output unavailable (") == 0,
        "a route that returns is not reported as a failure of the output");
    const auto saidRoute = StderrCapture::count(
        text, "Audio muted: the output route is not available");
    check(saidRoute == 1, "the wait for the route is said once",
        std::to_string(saidRoute) + " times in: " + text);
}

// The same, with the route back before the app returns: the engine that
// lost it has none still, and must not be started either.
void backgroundReturnAfterTheRoute()
{
    StderrCapture lines;
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens before the second background");
    auto seen = stream.window(500ms, 1000ms);
    check(seen.playing(), "the stream plays before the second background",
        seen.text());

    // The guest's device is reset when it suspends.
    stream.reset();
    routeGoesDown();
    postEngineChanges();
    stream.idle(300ms);
    routeComesBack();

    const auto withoutRoute = startsWithoutRoute.load();
    check(stream.open(), "the guest restarts the stream once the route is back");
    seen = stream.window(300ms, 1500ms);
    check(seen.playing() && stream.healthy(),
        "a stream that starts with the route back plays at once", seen.text());
    check(startsWithoutRoute.load() == withoutRoute,
        "the engine that lost the route was not started");
    stream.close();
    const auto text = lines.finish();
    check(StderrCapture::count(text, "Audio output unavailable (") == 0 &&
            StderrCapture::count(text, "Audio muted: the output route") == 0,
        "and nothing is reported");
}

// The guest's suspend failed, so its stream goes on through the background:
// the route goes and the engine says so while the stream runs, and the sink
// starts the output again by itself, muted until the route is back.
void streamThroughTheBackground()
{
    StderrCapture lines;
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens before the third background");
    auto seen = stream.window(500ms, 1000ms);
    check(seen.playing(), "the stream plays before the third background",
        seen.text());

    const auto withoutRoute = startsWithoutRoute.load();
    routeGoesDown();
    postEngineChanges();
    // The periods the engine held when it stopped complete unplayed; the
    // device completes them on its own clock for a real guest.
    stream.idle(200ms);
    seen = stream.window(300ms, 2000ms);
    check(seen.muted(),
        "a stream that loses its route plays muted at the guest's rate",
        seen.text());

    routeComesBack();
    const auto taken = stream.untilPlayed(recoveryLimit + 500ms);
    check(taken < recoveryLimit + 500ms,
        "and plays again once the route is back",
        std::to_string(taken.count()) + " ms");
    seen = stream.window(300ms, 1500ms);
    check(seen.playing(), "and plays on", seen.text());
    check(startsWithoutRoute.load() == withoutRoute,
        "the engine that lost the route was not started");
    stream.close();
    const auto text = lines.finish();
    check(StderrCapture::count(text, "Audio output unavailable (") == 0,
        "a route that returns is not reported as a failure");
}

// A route that does not return is a failure of the output like any other,
// reported once after the wait's limit; the next change of the route asks again.
void aRouteThatDoesNotReturnIsReported()
{
    StderrCapture lines;
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens before the route is lost for good");
    (void)stream.window(300ms, 500ms);
    stream.close();
    routeGoesDown();
    postEngineChanges();
    stream.idle(200ms);

    check(stream.open(), "the guest restarts the stream with no route");
    auto seen = stream.window(300ms, 2000ms);
    check(seen.muted(), "it plays muted while the route is awaited",
        seen.text());
    const auto limit = std::chrono::duration_cast<std::chrono::milliseconds>(
        uml::audio::RouteWait::limit);
    stream.idle(limit);
    auto text = lines.finish();
    check(StderrCapture::count(
              text, "Audio output unavailable (the output route did not come "
                    "back)") == 1,
        "a route that does not return in time is reported once");

    // The route comes back and says so: the output starts again, with an
    // engine made after it.
    StderrCapture second;
    routeComesBack();
    [[NSNotificationCenter defaultCenter]
        postNotificationName:AVAudioSessionRouteChangeNotification
                      object:[AVAudioSession sharedInstance]];
    const auto taken = stream.untilPlayed(1500ms);
    check(taken < 1500ms, "a change of the route starts the output again",
        std::to_string(taken.count()) + " ms");
    seen = stream.window(300ms, 1000ms);
    check(seen.playing(), "and the stream plays", seen.text());
    stream.close();
    text = second.finish();
    check(StderrCapture::count(text, "Audio output unavailable (") == 0,
        "and reports nothing more");
}

/* The wait for the route that ran out behind the screen has failed the output,
 * and the stream goes on to no sound. The person returns and presses nothing:
 * the output is asked for once more (FrontRetry), through the poll that
 * declines while another app plays and with the guards of an attempt that no
 * advice made, so that the sound of an app that starts to play right after the
 * poll's question is not taken. The stream has no cushion, which every other
 * guard of the kind spares. A wait that ran out in front throughout is not asked
 * again, and a wait that is asked again is never asked a second time. */
void aWaitThatRanOutBehindTheScreenIsAskedOnceInFront()
{
    using uml::audio::AudioBackground;
    using uml::audio::BackgroundMode;
    const char* const failure =
        "Audio output unavailable (the output route did not come back)";
    const char* const retry =
        "Audio output: the app is in front again, asking for the output once "
        "more";
    const auto limit = std::chrono::duration_cast<std::chrono::milliseconds>(
        uml::audio::RouteWait::limit);
    for (const bool behind : {true, false}) {
        routeComesBack();
        otherAudioPlaying = false;
        hintYesOffTheDeviceThread = false;
        const auto background = std::make_shared<AudioBackground>();
        Stream stream(background);
        StderrCapture lines;
        check(stream.open(), behind ? "the stream opens before the wait behind the screen"
                                    : "the stream opens before the wait in front");
        auto seen = stream.window(300ms, 600ms);
        check(seen.playing(), "the stream plays in front", seen.text());

        // The route goes with the app in front, and the wait for it begins there.
        routeGoesDown();
        postEngineChanges();
        stream.idle(200ms);
        seen = stream.window(300ms, 1000ms);
        check(seen.muted(), "a stream that loses its route plays muted while it is awaited",
            seen.text());
        if (behind)
            background->setMode(BackgroundMode::media);
        stream.idle(limit + 500ms);
        auto text = lines.finish();
        check(StderrCapture::count(text, failure) == 1,
            "the wait ran out and the output failed, once");

        // The route is back, and nothing says so.
        routeComesBack();
        StderrCapture after;
        stream.forgetFailures();
        seen = stream.window(0ms, 2500ms);
        check(seen.scheduled == 0, "the stream goes on to no output", seen.text());
        text = after.peek();
        if (!behind) {
            check(StderrCapture::count(text, retry) == 0,
                "a wait that ran out in front is not asked again");
            stream.close();
            (void)after.finish();
            continue;
        }
        check(StderrCapture::count(text, retry) == 0,
            "behind the screen nothing asks again");

        // The person returns: another app starts to play right after the poll
        // asks, and the output keeps what it did not take.
        hintYesOffTheDeviceThread = true;
        const auto taken = activations.load();
        background->setMode(BackgroundMode::front);
        seen = stream.window(0ms, 2500ms);
        text = after.peek();
        check(StderrCapture::count(text, retry) == 1,
            "back in front the output is asked for once more, with no start");
        check(activations.load() == taken && seen.scheduled == 0,
            "and an app that starts to play after the poll keeps the session",
            seen.text() + "; " + std::to_string(activations.load() - taken) + " activations");

        // That app is quiet: the poll takes the output.
        hintYesOffTheDeviceThread = false;
        const auto played = stream.untilPlayed(recoveryLimit + 1500ms);
        check(played < recoveryLimit + 1500ms, "the output plays once no app is playing",
            std::to_string(played.count()) + " ms");
        seen = stream.window(300ms, 1000ms);
        check(seen.playing(), "and the stream plays on", seen.text());
        stream.close();
        text = after.finish();
        check(StderrCapture::count(text, retry) == 1 && StderrCapture::count(text, "Audio output unavailable (") == 0,
            "the output was asked for once, and nothing failed again");
    }
    hintYesOffTheDeviceThread = false;
}

/* The guest starts its sound while the app is behind the screen, and the engine
 * will not start there. That start is asked once more when the app is in front
 * again (FrontRetry), with no new start of the guest's; one that failed in
 * front is not asked again. */
void aStartThatFailsBehindTheScreenIsAskedAgainInFront() {
    using uml::audio::AudioBackground;
    using uml::audio::BackgroundMode;
    const char* const failure = "Audio output unavailable (the output would not start)";
    const char* const retry = "Audio output: the app is in front again, asking for the output once "
                              "more";
    for (const bool behind : {true, false}) {
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        Stream stream(background);
        StderrCapture lines;
        if (behind)
            background->setMode(BackgroundMode::media);
        startsToFail = 1000000;
        check(stream.open(),
            behind ? "the guest starts its sound behind the screen"
                   : "the guest starts its sound in front");
        auto seen = stream.window(300ms, 500ms);
        startsToFail = 0;
        check(seen.scheduled == 0 && StderrCapture::count(lines.peek(), failure) == 1,
            "the start failed", seen.text());

        background->setMode(BackgroundMode::front);
        seen = stream.window(0ms, 2500ms);
        if (behind) {
            check(StderrCapture::count(lines.peek(), retry) == 1,
                "back in front the output is asked for once more, with no start");
            stream.forgetFailures();
            seen = stream.window(300ms, 1000ms);
            check(seen.playing(), "and the stream plays", seen.text());
        } else {
            check(StderrCapture::count(lines.peek(), retry) == 0 && seen.scheduled == 0,
                "a start that failed in front is not asked again", seen.text());
        }
        stream.close();
        const auto text = lines.finish();
        check(StderrCapture::count(text, "Audio output unavailable (") == 1,
            "and nothing failed again");
    }
}

// The route goes while another app has the session, and is still gone when
// that app lets go: the sink takes the session back, finds no route, and waits
// for it with the same limit as a start into a missing route, then reports the
// failure and stops asking.
void interruptionThatEndsIntoNoRoute()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens before the interruption");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays before the interruption",
        seen.text());

    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(300ms, 1000ms);
    check(seen.muted(), "the interruption mutes the stream", seen.text());
    routeGoesDown();
    postEngineChanges();
    otherAudioPlaying = false;
    postInterruptionEnded(true);

    const auto begun = std::chrono::steady_clock::now();
    const auto limit = std::chrono::duration_cast<std::chrono::milliseconds>(
        uml::audio::routeWaitLimit);
    stream.idle(limit - 3000ms);
    check(StderrCapture::count(lines.peek(), "Audio output unavailable (") == 0,
        "the failure is not reported before the limit");
    stream.idle(5000ms);
    const auto text = lines.finish();
    check(StderrCapture::count(text,
              "Audio output unavailable (the output route did not come "
              "back)") == 1,
        "an interruption that ends with no route is reported once, after the "
        "limit",
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begun).count()) + " ms");
    const auto after = activations.load();
    stream.idle(2500ms);
    check(activations.load() == after,
        "and the sink stops asking for the session",
        std::to_string(activations.load() - after) + " more");
    stream.close();
    routeComesBack();
}

// Another app takes the session while the sink waits for the route, and keeps
// it past the wait's limit: the wait does not report that as a failure, and
// when the app lets go and advises resuming the sink takes the session back.
void interruptionDuringTheWaitForTheRoute()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens before the route is lost");
    (void)stream.window(300ms, 500ms);
    stream.close();
    routeGoesDown();
    postEngineChanges();
    stream.idle(200ms);

    check(stream.open(), "the guest starts the stream with no route");
    auto seen = stream.window(300ms, 1000ms);
    check(seen.muted(), "it plays muted while the route is awaited",
        seen.text());

    otherAudioPlaying = true;
    postInterruptionBegan();
    const auto limit = std::chrono::duration_cast<std::chrono::milliseconds>(
        uml::audio::routeWaitLimit);
    stream.idle(limit + 2000ms);
    check(StderrCapture::count(lines.peek(), "Audio output unavailable (") == 0,
        "an interruption that outlasts the wait is not reported as a failure "
        "of the output");

    routeComesBack();
    otherAudioPlaying = false;
    const auto before = activations.load();
    postInterruptionEnded(true);
    const auto taken = stream.untilPlayed(3000ms);
    check(taken < 3000ms, "the system's advice to resume takes the session "
                          "back and plays",
        std::to_string(taken.count()) + " ms");
    check(activations.load() > before, "the session was taken again");
    seen = stream.window(300ms, 1000ms);
    check(seen.playing(), "and the stream plays", seen.text());
    stream.close();
    const auto text = lines.finish();
    check(StderrCapture::count(text, "Audio output unavailable (") == 0,
        "and nothing was reported as a failure");
}

// The route goes while the thread that takes the session back starts the
// engine: the engine it reports as running is gone already, and the sink asks
// again with a fresh one instead of playing on it.
void routeLostDuringTheHandback()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens before the interruption");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays before the interruption",
        seen.text());

    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(300ms, 600ms);
    check(seen.muted(), "the interruption mutes the stream", seen.text());
    otherAudioPlaying = false;
    afterStart = [](AVAudioEngine* engine) {
        markLost(engine);
        [engine stop];
        [[NSNotificationCenter defaultCenter]
            postNotificationName:AVAudioEngineConfigurationChangeNotification
                          object:engine];
    };
    const auto made = enginesMade.load();
    postInterruptionEnded(true);
    const auto taken = stream.untilOutputPlayed(5000ms);
    check(taken < 5000ms && enginesMade.load() > made,
        "a period the guest wrote is consumed by an engine made after the loss",
        std::to_string(taken.count()) + " ms, " +
            std::to_string(enginesMade.load() - made) + " engine(s) made");
    seen = stream.window(300ms, 1000ms);
    check(seen.playing(), "and plays on", seen.text());
    stream.close();
    afterStart = nullptr;
    const auto text = lines.finish();
    check(StderrCapture::count(text, "Audio output unavailable (") == 0,
        "and the loss is not reported as a failure");
}

// An engine that will not start, though its route is there, ends the stream
// for good. A later change of the engine does not make the sink accept periods
// for a player that does not run.
void aStreamThatFailedForGoodStaysFailed()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens before the failure");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays before the failure", seen.text());

    otherAudioPlaying = true;
    postInterruptionBegan();
    (void)stream.window(300ms, 500ms);
    otherAudioPlaying = false;
    startsToFail = 2;
    postInterruptionEnded(true);
    stream.idle(1500ms);
    stream.forgetFailures();
    seen = stream.window(100ms, 500ms);
    check(!stream.healthy(),
        "after the failure the sink discards what it is given");
    postEngineChanges();
    stream.idle(200ms);
    stream.forgetFailures();
    seen = stream.window(100ms, 800ms);
    check(!stream.healthy(),
        "and a later change of the engine does not make it accept periods "
        "for a player that does not run");
    stream.close();
    startsToFail = 0;
    const auto text = lines.finish();
    check(StderrCapture::count(text, "Audio output unavailable (") >= 1,
        "the failure is reported");
}

// An engine that stopped between its start and the player's: before iOS 27 the
// player's start reports nothing and returns with the player stopped, and the
// sink must not take that for a playing stream and hand it periods.
void aPlayerThatDidNotStartIsNotTakenForPlaying()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    afterStart = [](AVAudioEngine* engine) { [engine stop]; };
    (void)stream.open();
    stream.idle(1000ms);
    stream.forgetFailures();
    // What the sink scheduled while it opened is not what a failed stream is handed afterwards.
    const auto queued = scheduledPeriods.load();
    const auto seen = stream.window(100ms, 800ms);
    check(scheduledPeriods.load() == queued,
        "a player that is not playing is handed no periods", seen.text());
    check(!stream.healthy(),
        "and the stream is failed, not running", seen.text());
    stream.close();
    afterStart = nullptr;
    const auto text = lines.finish();
    check(StderrCapture::count(text, "Audio output unavailable (") >= 1,
        "the failure is reported");
}

// A connection that raises while the sink makes the engine that replaces one
// that lost its route. The engine's observer is registered before the
// connection, and it must still end with the sink.
void aConnectionThatRaisesLeavesNoObserverBehind()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    const auto registered = registeredEngineObservers();
    {
        Stream stream;
        check(stream.open(), "the stream opens before the connection raises");
        const auto seen = stream.window(300ms, 600ms);
        check(seen.playing(), "the stream plays before the connection raises",
            seen.text());
        stream.reset();
        routeGoesDown();
        postEngineChanges();
        stream.idle(300ms);
        routeComesBack();
        connectsToRaise = 1;
        (void)stream.open();
        stream.idle(500ms);
        check(connectsToRaise.load() == 0,
            "the connection of the engine that replaced the lost one raised");
        stream.close();
    }
    connectsToRaise = 0;
    const auto left = registeredEngineObservers();
    check(left == registered,
        "no observer of an engine outlives the sink",
        std::to_string(left) + " registered, " + std::to_string(registered) +
            " before");
    (void)lines.finish();
}

// The guest resumes before the app is active, and the system would not
// activate the session yet: the stream plays muted and the sink asks again
// every second, then plays.
void refusedActivationAtStartIsTriedAgain()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    activationsToFail = 2;
    check(stream.open(), "the guest starts the stream");
    auto seen = stream.window(200ms, 800ms);
    check(seen.muted(), "a refused activation plays muted", seen.text());
    check(stream.healthy(), "and fails no period");
    const auto taken = stream.untilPlayed(5000ms);
    check(taken < 5000ms, "the sink asks again and the stream plays",
        std::to_string(taken.count()) + " ms");
    seen = stream.window(300ms, 1000ms);
    check(seen.playing() && stream.healthy(), "and plays on", seen.text());
    stream.close();
    const auto text = lines.finish();
    check(StderrCapture::count(text,
              "Audio muted: the audio session would not activate") == 1,
        "the wait for the session is said once");
    check(StderrCapture::count(text, "Audio resumed after") == 1,
        "and so is the recovery");
    check(StderrCapture::count(text, "Audio output unavailable (") == 0,
        "a session that activates is not reported as a failure");
}

// A session the system never activates is a failure of the output like any
// other, reported once after the wait's limit with its own cause; the next
// change of the route asks again.
void aSessionThatNeverActivatesIsReported()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    activationsToFail = 1000;
    check(stream.open(), "the guest starts the stream with no session");
    const auto limit = std::chrono::duration_cast<std::chrono::milliseconds>(
        uml::audio::routeWaitLimit);
    stream.idle(limit + 1500ms);
    const auto text = lines.finish();
    check(StderrCapture::count(text,
              "Audio output unavailable (the audio session would not "
              "activate)") == 1,
        "it is reported once, after the limit, naming the session");
    activationsToFail = 0;
    StderrCapture second;
    [[NSNotificationCenter defaultCenter]
        postNotificationName:AVAudioSessionRouteChangeNotification
                      object:[AVAudioSession sharedInstance]];
    const auto taken = stream.untilPlayed(2500ms);
    check(taken < 2500ms, "a change of the route starts the output again",
        std::to_string(taken.count()) + " ms");
    stream.close();
}

} // namespace

using uml::audio::AudioBackground;
using uml::audio::BackgroundMode;

/* The media mode keeps the audio session when the guest releases its stream,
 * as Android's output does after a few seconds without sound, so that the
 * guest's next stream needs no new activation from the background. The
 * session goes back when the host holds the guest, when the device is reset,
 * and when the mode leaves with no stream. */
void theMediaModeKeepsTheSessionAcrossAStreamRelease()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    Stream stream(background);

    check(stream.open(), "the stream opens in front");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays in front", seen.text());
    auto gone = deactivations.load();
    stream.close();
    stream.settleRelease();
    check(deactivations.load() > gone,
        "in front, releasing the stream gives the audio session back once no "
        "start follows");

    gone = deactivations.load();
    auto taken = activations.load();
    background->setMode(BackgroundMode::media);
    stream.idle(200ms);
    check(activations.load() == taken + 1,
        "the media mode claims the audio session at once",
        std::to_string(activations.load() - taken) + " activations");
    check(deactivations.load() == gone, "and gives nothing back");

    taken = activations.load();
    check(stream.open(), "the stream opens in the media mode");
    seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays in the media mode", seen.text());
    check(activations.load() == taken,
        "a stream that starts in the media mode reuses the claim it holds",
        std::to_string(activations.load() - taken) + " activations");
    stream.close();
    stream.settleRelease();
    check(deactivations.load() == gone,
        "in the media mode, releasing the stream keeps the audio session");
    check(stream.open(), "the guest's next stream opens after the gap");
    seen = stream.window(300ms, 600ms);
    check(seen.playing(), "and plays", seen.text());
    check(activations.load() == taken,
        "and asks the system for nothing again",
        std::to_string(activations.load() - taken) + " activations");
    stream.close();
    stream.settleRelease();
    check(deactivations.load() == gone,
        "the session is kept across the second release too");

    // The host holds the guest (the process's runtime does at a confirmed
    // suspension). The guest released its stream before it suspended and its
    // empty rings are disabled, so no reset of the device follows: the hold is
    // what tells the output, and nothing is kept for the guest.
    check(background->beginHold(), "the host's hold begins");
    stream.idle(300ms);
    check(deactivations.load() > gone,
        "a hold with no stream left gives the audio session back");
    gone = deactivations.load();
    taken = activations.load();
    background->endHold();
    stream.idle(300ms);
    check(activations.load() == taken + 1 && deactivations.load() == gone,
        "the end of the hold takes the media mode's session again",
        std::to_string(activations.load() - taken) + " activations");
    taken = activations.load();
    check(stream.open(), "the guest's stream opens after the hold");
    seen = stream.window(300ms, 600ms);
    check(seen.playing() && activations.load() == taken,
        "and plays on the session the end of the hold took", seen.text());
    stream.close();
    stream.reset();
    check(deactivations.load() > gone,
        "the device's reset gives the session back");

    // A remote Play asks for the mode again before the guest wakes: the
    // session lost with the quiesce is claimed first.
    taken = activations.load();
    background->setMode(BackgroundMode::media);
    stream.idle(200ms);
    check(activations.load() == taken + 1,
        "asking for the media mode again claims a session the quiesce took",
        std::to_string(activations.load() - taken) + " activations");
    taken = activations.load();
    background->setMode(BackgroundMode::media);
    stream.idle(200ms);
    check(activations.load() == taken,
        "and asking again while it is held claims nothing more");

    // The mode leaves with no stream: nothing is kept.
    gone = deactivations.load();
    background->setMode(BackgroundMode::front);
    stream.idle(200ms);
    check(deactivations.load() > gone,
        "leaving the media mode with no stream gives the session back");
}

/* A guest that recovers from an underrun stops, releases, prepares and starts
 * its stream again at once, and finds the engine running and the session as it
 * left them: nothing is asked of the system. A release that no start follows
 * gives the session back after the bound. The return from the media mode with
 * a release waiting keeps the session for the start that follows. */
void aReleaseThatAStartFollowsKeepsTheEngineAndTheSession()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    Stream stream(background);
    check(stream.open(), "the stream opens in front");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays in front", seen.text());
    auto taken = activations.load();
    auto gone = deactivations.load();
    for (int cycle = 0; cycle < 3; ++cycle) {
        stream.close();
        stream.idle(20ms);
        check(stream.recover(), "the guest starts its stream again");
        seen = stream.window(200ms, 600ms);
        check(seen.playing(), "and it plays", seen.text());
    }
    check(activations.load() == taken && deactivations.load() == gone,
        "a restart inside the bound asked the session for nothing",
        std::to_string(activations.load() - taken) + " activations, " +
            std::to_string(deactivations.load() - gone) + " deactivations");

    // A release that nothing follows ends the stream after the bound.
    stream.close();
    stream.idle(100ms);
    check(deactivations.load() == gone,
        "the session is not given back at the release");
    stream.settleRelease();
    check(deactivations.load() == gone + 1,
        "and goes back once, after the bound",
        std::to_string(deactivations.load() - gone) + " deactivations");

    // The media mode gives way to the front mode with a release waiting (the
    // return from Picture in Picture): the claim stays for the start.
    background->setMode(BackgroundMode::media);
    stream.idle(200ms);
    check(stream.open(), "the stream opens in the media mode");
    seen = stream.window(300ms, 600ms);
    check(seen.playing(), "and plays", seen.text());
    taken = activations.load();
    gone = deactivations.load();
    const auto under = deactivationsUnderIO.load();
    stream.close();
    background->setMode(BackgroundMode::front);
    stream.idle(100ms);
    check(deactivations.load() == gone,
        "the return to the front mode did not give the session back with the "
        "release waiting",
        std::to_string(deactivations.load() - gone) + " deactivations");
    check(stream.recover(), "the guest starts its stream again in front");
    seen = stream.window(200ms, 600ms);
    check(seen.playing() && activations.load() == taken &&
            deactivations.load() == gone,
        "and it plays on the session it left", seen.text());
    stream.close();
    stream.settleRelease();
    check(deactivations.load() == gone + 1 &&
            deactivationsUnderIO.load() == under,
        "the end gives it back once, with the engine paused first",
        std::to_string(deactivations.load() - gone) + " deactivations");
}

/* A stream the guest sets up again while the app is in front plays on an engine
 * made at the start that follows, with the session that start takes: the set up
 * itself makes nothing, a refused start makes none and the retry makes one. A
 * first set up, a restart with no new set up (underrun recovery) and a set up in
 * the media mode keep the engine they find. */
void aStreamSetUpAgainInFrontPlaysOnAFreshEngine()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    Stream stream(background);
    auto counted = enginesMade.load();
    // The engines made since the last look. The route of a fresh engine can
    // come late, and the wait for it makes one engine at each of its polls: a
    // step that replaces the engine asks for one at least, once the output
    // plays, and a step that keeps it for none.
    const auto made = [&] {
        const auto now = enginesMade.load();
        const auto fresh = now - counted;
        counted = now;
        return fresh;
    };
    const auto text = [](std::uint64_t fresh) {
        return std::to_string(fresh) + " made";
    };
    // The output plays, a period reaches the player, whatever its route took.
    const auto plays = [&](const char* what) {
        check(stream.untilPlayed(5000ms) < 5000ms, what);
        const auto seen = stream.window(200ms, 600ms);
        check(seen.playing(), "and plays", seen.text());
    };

    check(stream.open(), "the first stream opens in front");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "and plays", seen.text());
    auto fresh = made();
    check(fresh == 0, "the first set up plays on the engine the sink made",
        text(fresh));

    stream.close();
    check(stream.recover(), "the guest recovers from an underrun");
    seen = stream.window(200ms, 600ms);
    fresh = made();
    check(seen.playing() && fresh == 0,
        "a restart with no new set up keeps the engine", text(fresh));

    // The engine made for the start has no route, as a fresh engine's can be
    // late: the start makes another at once, with no wait for the route, and
    // the guest's first periods are heard. The same when the route of that
    // engine is there at the next look, but it was made without one and is not
    // connected: it is replaced too, not started as it is. The Simulator's own
    // route can be late for that other engine as well, which is the case
    // again, so a round that waited is taken back, up to three times.
    constexpr auto routeNotice = "Audio muted: the output route is not available";
    constexpr std::uint64_t cue = 8;
    const auto lateRoute = [&](std::atomic<int>& hook, int arm,
                               std::uint64_t misses, const char* what) {
        std::string why = "no round ran";
        bool clean = false;
        for (int round = 0; round < 3 && !clean; ++round) {
            stream.close();
            const auto first = stream.handedIn() + 1;
            check(stream.openUnstarted(), "the guest sets the stream up again");
            stream.idle(200ms);
            fresh = made();
            check(fresh == 0, "the set up makes no engine of its own", text(fresh));
            const auto waited = StderrCapture::count(lines.peek(), routeNotice);
            const auto missed = formatsMissed.load();
            hook = arm;
            const auto from = std::chrono::steady_clock::now();
            check(stream.startOpened(), "and starts it");
            stream.untilReturned(first + cue - 1, 3000ms);
            const auto unused = hook.load();
            hook = 0;
            fresh = made();
            const auto heard = stream.heardFrom(first, cue, from, 1500ms);
            const auto looked = formatsMissed.load() - missed;
            clean = unused == 0 && looked == misses && fresh >= 2 &&
                heard.empty() &&
                StderrCapture::count(lines.peek(), routeNotice) == waited;
            why = std::string("the engine with ") + what +
                (unused == 0 ? " was made, " : " was not made, ") +
                std::to_string(looked) + " read(s) missed, " + text(fresh) + ", " +
                (heard.empty() ? "the first periods were heard" : heard) + ", " +
                std::to_string(StderrCapture::count(lines.peek(), routeNotice) - waited) +
                " wait(s) for the route";
        }
        return std::make_pair(clean, why);
    };
    auto late = lateRoute(enginesToLose, 1, 0, "no route");
    check(late.first, "a fresh engine with no route is followed by another at once",
        late.second);
    plays("it plays");
    stream.close();
    late = lateRoute(formatReadsToMiss, 2, 2, "a late route");
    check(late.first,
        "a fresh engine that was made with no route and finds one is replaced",
        late.second);
    plays("it plays");

    stream.close();
    check(stream.open(), "the guest sets it up a third time");
    plays("it plays");
    fresh = made();
    check(fresh >= 1, "and every set up that follows one has a fresh engine",
        text(fresh));

    // A start the session refuses makes no engine, and the retry makes one.
    stream.close();
    check(stream.openUnstarted(), "the guest sets the stream up once more");
    activationsToFail = 1;
    check(stream.startOpened(), "and starts it with the session refused");
    seen = stream.window(200ms, 600ms);
    fresh = made();
    check(seen.muted() && fresh == 0,
        "a refused start plays muted on the engine it has", text(fresh));
    const auto taken = stream.untilPlayed(5000ms);
    fresh = made();
    check(taken < 5000ms && fresh >= 1,
        "the retry plays on an engine made for it", text(fresh));

    // The media mode and a reset keep the engine; the front mode after them
    // does not.
    stream.close();
    stream.reset();
    check(stream.open(), "the guest sets the stream up after a reset");
    seen = stream.window(300ms, 600ms);
    fresh = made();
    check(seen.playing() && fresh == 0,
        "a set up that follows a reset is a first one", text(fresh));
    stream.close();
    background->setMode(BackgroundMode::media);
    stream.idle(200ms);
    check(stream.open(), "the guest sets it up again in the media mode");
    seen = stream.window(300ms, 600ms);
    fresh = made();
    check(seen.playing() && fresh == 0, "which keeps the engine", text(fresh));
    stream.close();
    background->setMode(BackgroundMode::front);
    stream.idle(200ms);
    check(stream.open(), "and back in front the next set up replaces it");
    plays("it plays");
    fresh = made();
    check(fresh >= 1, "on a fresh engine", text(fresh));
    stream.close();
    stream.settleRelease();
}

/* A start the engine refuses though its route is there is tried once more, on
 * an engine made for the retry: whether the one it began on was kept (a first
 * set up) or was made for that very start (a stream set up again), a refusal
 * still plays and two end the output, with two attempts and no third. */
void aStartTheEngineRefusesIsTriedOnceMore()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    startsToFail = 0;
    Stream stream;
    // The guest starts the stream that was set up; the next `refusals` starts
    // of an engine fail, and the starts are counted from here.
    const auto start = [&](const char* when, int refusals) {
        engineStarts = 0;
        startsToFail = refusals;
        check(stream.startOpened(), when);
    };

    // The first set up: the engine is the one the sink made when it prepared.
    check(stream.openUnstarted(), "the first stream is set up");
    start("the first stream starts with one refusal", 1);
    auto taken = stream.untilOutputPlayed(5000ms);
    auto seen = stream.window(200ms, 600ms);
    check(taken < 5000ms && seen.playing() && seen.outputLatency() &&
            engineStarts == 2 && startsToFail == 0,
        "a refusal on the engine it kept is tried again, and plays",
        std::to_string(engineStarts.load()) + " starts, " + seen.text());

    // The same stream set up again: the engine is made for the start, and its
    // refusal is the retry's to answer too.
    stream.close();
    check(stream.openUnstarted(), "the stream is set up again");
    stream.idle(200ms);
    start("and starts with one refusal", 1);
    taken = stream.untilOutputPlayed(5000ms);
    seen = stream.window(200ms, 600ms);
    check(taken < 5000ms && seen.playing() && seen.outputLatency() &&
            engineStarts == 2 && startsToFail == 0,
        "a refusal on the engine made for the start is tried again, and plays",
        std::to_string(engineStarts.load()) + " starts, " + seen.text());
    check(stream.healthy(), "and fails no period");

    // Two refusals end the output, whichever engine they began on.
    stream.close();
    check(stream.openUnstarted(), "the stream is set up a third time");
    stream.idle(200ms);
    const auto reported =
        StderrCapture::count(lines.peek(), "Audio output unavailable (");
    start("and starts with two refusals and one to spare", 3);
    stream.idle(1500ms);
    check(engineStarts == 2 && startsToFail == 1,
        "two refusals are two attempts and no third",
        std::to_string(engineStarts.load()) + " starts, " +
            std::to_string(startsToFail.load()) + " refusals left");
    stream.forgetFailures();
    seen = stream.window(100ms, 500ms);
    check(!stream.healthy(), "and the sink discards what it is given");
    check(StderrCapture::count(lines.peek(), "Audio output unavailable (") ==
            reported + 1,
        "and reports the failure once");
    startsToFail = 0;
    stream.close();
    stream.settleRelease();
}

/* A paused output plays nothing and holds no session, and the device paces
 * the guest, which never sees an error, so that the system can suspend the
 * application even if the guest went on sounding. */
void thePausedModePlaysNothingAndHoldsNoSession()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    DeviceGuest guest(3600, background);
    check(guest.open(), "the guest's stream opens before the pause");
    auto seen = guest.window(500ms, 1500ms);
    check(seen.playing(), "the guest plays before the pause", seen.text());

    auto gone = deactivations.load();
    background->setMode(BackgroundMode::paused);
    seen = guest.window(400ms, 1500ms);
    check(seen.scheduled == 0, "a paused output plays nothing", seen.text());
    check(seen.nominal(),
        "the guest's frame position keeps its rate while it is paused",
        seen.text());
    check(guest.errors() == 0, "the paused output fails no period");
    check(deactivations.load() > gone,
        "a paused output gives the audio session back");

    // A stream the guest starts while paused takes no session either.
    guest.close();
    auto taken = activations.load();
    const auto prepared = enginePrepares.load();
    check(guest.open(), "the guest's stream opens while paused");
    seen = guest.window(300ms, 1500ms);
    check(seen.scheduled == 0 && seen.nominal(),
        "a stream that starts while paused plays nothing at the guest's rate",
        seen.text());
    check(activations.load() == taken, "and takes no audio session");
    check(enginePrepares.load() == prepared,
        "and prepares no engine, which may activate the session",
        std::to_string(enginePrepares.load() - prepared) + " prepares");
    check(guest.errors() == 0, "and fails no period");

    // The pause ends under a running stream: it plays again, from the session
    // the output takes for it.
    background->setMode(BackgroundMode::front);
    // A second later the output runs steadily: a rate that is not the real
    // one (a burst of the queue, or a stream that races) fails here.
    seen = guest.window(1000ms, 1500ms);
    check(seen.playing() && seen.nominal(),
        "the stream plays again, at the rate of real audio, once the pause "
        "ends",
        seen.text());
    check(activations.load() > taken, "with a session taken for it");
    check(guest.errors() == 0, "and no period failed");
    guest.close();
}

/* An interruption that begins while the output is paused mutes nothing and
 * takes nothing; the pause ends into the interruption as a start would, muted
 * while the other app plays. */
void aPauseThatEndsDuringAnInterruptionStaysMuted()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    DeviceGuest guest(3600, background);
    check(guest.open(), "the guest's stream opens before the pause");
    auto seen = guest.window(500ms, 1000ms);
    check(seen.playing(), "the guest plays before the pause", seen.text());
    background->setMode(BackgroundMode::paused);
    seen = guest.window(400ms, 1000ms);
    check(seen.scheduled == 0 && seen.nominal(), "the output is paused",
        seen.text());

    otherAudioPlaying = true;
    auto taken = activations.load();
    postInterruptionBegan();
    seen = guest.window(300ms, 1000ms);
    check(activations.load() == taken && seen.scheduled == 0 &&
            seen.nominal(),
        "an interruption during the pause takes no session and plays nothing",
        seen.text());

    background->setMode(BackgroundMode::front);
    seen = guest.window(400ms, 1500ms);
    check(seen.muted() && activations.load() == taken,
        "the pause ends into the interruption muted, taking no session from "
        "the app that plays",
        seen.text());
    check(guest.errors() == 0, "and failing no period");

    otherAudioPlaying = false;
    seen = guest.window(recoveryLimit + 1000ms, 1500ms);
    check(seen.playing() && seen.nominal() && activations.load() > taken,
        "it plays at the rate of real audio once that app has stopped",
        seen.text());
    guest.close();
}

/* Entering paused stops the output's I/O before the session goes back: the
 * SDK requires I/O to stop or pause first, and modern iOS deactivates anyway,
 * so the order is what the hook records, not the outcome. */
void enteringPausedStopsTheOutputBeforeTheSessionGoesBack()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    DeviceGuest guest(3600, background);
    check(guest.open(), "the guest's stream opens before the pause");
    auto seen = guest.window(500ms, 1000ms);
    check(seen.playing(), "the guest plays before the pause", seen.text());

    const auto gone = deactivations.load();
    const auto under = deactivationsUnderIO.load();
    const auto refused = deactivationsRefused.load();
    background->setMode(BackgroundMode::paused);
    seen = guest.window(400ms, 1000ms);
    check(deactivations.load() > gone, "a paused output gives the session back");
    check(deactivationsUnderIO.load() == under,
        "and no engine ran its I/O when it did",
        std::to_string(deactivationsUnderIO.load() - under) + " deactivations");
    check(deactivationsRefused.load() == refused,
        "and the system accepted the deactivation");
    check(seen.scheduled == 0 && seen.nominal() && guest.errors() == 0,
        "the periods the player held went back to the device's clock",
        seen.text());
    guest.close();
}

/* A claim does not outlive an output that failed for good, in the media mode
 * either: the restart after a change that cannot start gives the session
 * back at once, and the claim that is asked for again is a new one. */
void aMediaClaimDoesNotOutliveAnOutputThatFailed()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    Stream stream(background);
    background->setMode(BackgroundMode::media);
    check(stream.open(), "the stream opens in the media mode");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays in the media mode", seen.text());

    const auto gone = deactivations.load();
    startsToFail = 2;
    postEngineChanges();
    stream.idle(1000ms);
    startsToFail = 0;
    stream.forgetFailures();
    seen = stream.window(100ms, 500ms);
    check(!stream.healthy(), "the stream failed for good");
    check(deactivations.load() > gone,
        "the session went back when the output failed, though the mode keeps "
        "it across a release");
    stream.close();

    // The claim that is asked for again is a new one.
    const auto taken = activations.load();
    background->setMode(BackgroundMode::media);
    stream.idle(200ms);
    check(activations.load() == taken + 1,
        "asking for the media mode again claims a session the failure took",
        std::to_string(activations.load() - taken) + " activations");
    background->setMode(BackgroundMode::front);
    stream.idle(200ms);
    (void)lines.finish();
}

/* The thread that takes the session back after an interruption is not waited
 * for by the clock: a mode change that comes meanwhile, even the same mode
 * again, applies when it has handed the engine back, and the guest's periods
 * keep completing. */
void aModeChangeDuringASlowResumptionDoesNotStallTheClock()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    Stream stream(background);
    check(stream.open(), "the stream opens before the interruption");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays before the interruption", seen.text());

    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(400ms, 800ms);
    check(seen.muted(), "an interruption mutes the stream", seen.text());

    constexpr int slowMilliseconds = 600;
    activationDelay = slowMilliseconds;
    const auto mark = activations.load();
    (void)stream.longestWait();
    otherAudioPlaying = false;
    // The worker is inside the system's activation: ask for modes meanwhile.
    const auto begun = std::chrono::steady_clock::now();
    while (activations.load() == mark &&
        std::chrono::steady_clock::now() - begun < recoveryLimit + 1500ms)
        stream.pump(20ms);
    check(activations.load() == mark + 1, "the worker began its activation");
    background->setMode(BackgroundMode::front);
    stream.pump(100ms);
    background->setMode(BackgroundMode::media);
    background->setMode(BackgroundMode::media);
    const auto taken = stream.untilPlayed(recoveryLimit + 1500ms);
    check(taken < recoveryLimit + 1500ms, "playback returns after the slow activation",
        std::to_string(taken.count()) + " ms");
    seen = stream.window(300ms, 1000ms);
    check(seen.playing() && stream.healthy(),
        "the stream plays on after the changes", seen.text());
    const auto longest = stream.longestWait();
    check(longest < 150ms,
        "the periods kept completing through the changes and the activation",
        "longest wait " + std::to_string(longest.count()) + " ms, activation " +
            std::to_string(slowMilliseconds) + " ms");
    // The last change took effect: the media mode keeps the session.
    activationDelay = 0;
    const auto gone = deactivations.load();
    stream.close();
    stream.settleRelease();
    check(deactivations.load() == gone,
        "the media mode that came during the activation was applied");
    background->setMode(BackgroundMode::front);
    stream.idle(200ms);
}

/* A mode the host set before the output exists is the mode in force from its
 * first use, for the first guest and for the next guest's output. */
void aModeSetBeforeTheOutputExistsIsInForceFromItsFirstUse()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    background->setMode(BackgroundMode::paused);
    {
        DeviceGuest guest(3600, background);
        const auto taken = activations.load();
        check(guest.open(), "the first guest's stream opens while paused");
        const auto seen = guest.window(300ms, 1000ms);
        check(seen.scheduled == 0 && seen.nominal() && guest.errors() == 0,
            "it plays nothing at the guest's rate", seen.text());
        check(activations.load() == taken, "and takes no session");
        guest.close();
    }
    // The host asks for the media mode while no guest has an output.
    background->setMode(BackgroundMode::media);
    const auto taken = activations.load();
    {
        Stream stream(background);
        // The output wakes its thread as it attaches, and the saved request
        // is applied with no stream and no command from the guest.
        stream.idle(300ms);
        check(activations.load() == taken + 1,
            "a saved media request is applied when the output attaches, with "
            "no stream",
            std::to_string(activations.load() - taken) + " activations");
        check(stream.open(), "the next guest's stream opens in the media mode");
        auto seen = stream.window(300ms, 600ms);
        check(seen.playing(), "and plays", seen.text());
        check(activations.load() == taken + 1,
            "the session is taken once, and the stream reuses it",
            std::to_string(activations.load() - taken) + " activations");
        const auto gone = deactivations.load();
        stream.close();
        stream.settleRelease();
        check(deactivations.load() == gone,
            "and the release keeps it");
    }
    background->setMode(BackgroundMode::front);
}

/* A media request that has not been applied when the guest's device is reset
 * belongs to the guest that ended: the mode stays, the claim is not made
 * behind the reset. */
void aMediaRequestAheadOfAResetClaimsNothingBehindIt()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    Stream stream(background);
    check(stream.open(), "the stream opens in front");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays in front", seen.text());
    const auto taken = activations.load();
    background->setMode(BackgroundMode::media);
    stream.reset();
    stream.idle(300ms);
    check(activations.load() == taken,
        "a media request ahead of the reset claimed the session behind it",
        std::to_string(activations.load() - taken) + " activations");
    // The mode itself is in force for the next stream.
    check(stream.open(), "the next stream opens");
    seen = stream.window(300ms, 600ms);
    const auto gone = deactivations.load();
    stream.close();
    stream.settleRelease();
    check(seen.playing() && deactivations.load() == gone,
        "and the mode is the media mode: its release keeps the session",
        seen.text());
    background->setMode(BackgroundMode::front);
    stream.idle(200ms);
}

/* Paused to media during an interruption claims nothing from the app that
 * has the session: the output goes through the checks of a start, muted while
 * that app plays, and takes the session when it lets go. */
void pausedToMediaDuringAnInterruptionClaimsNothingFromTheOtherApp()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    DeviceGuest guest(3600, background);
    check(guest.open(), "the guest's stream opens before the pause");
    auto seen = guest.window(500ms, 1000ms);
    check(seen.playing(), "the guest plays", seen.text());
    background->setMode(BackgroundMode::paused);
    seen = guest.window(400ms, 800ms);
    check(seen.scheduled == 0 && seen.nominal(), "the output is paused",
        seen.text());

    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = guest.window(300ms, 800ms);
    const auto taken = activations.load();
    background->setMode(BackgroundMode::media);
    seen = guest.window(400ms, 1000ms);
    check(activations.load() == taken && seen.muted(),
        "the media mode claims no session from the app that plays",
        seen.text() + "; " + std::to_string(activations.load() - taken) +
            " activations");
    check(guest.errors() == 0, "and no period failed");

    otherAudioPlaying = false;
    seen = guest.window(recoveryLimit + 1000ms, 1500ms);
    check(seen.playing() && seen.nominal() && activations.load() > taken,
        "it plays once that app has stopped", seen.text());
    guest.close();
    background->setMode(BackgroundMode::front);
    guest.pump(200ms);
}

/* Whether another app plays is a question to the system's audio daemon, a
 * round trip on the device thread. Ordinary periods decide nothing by it, so
 * they ask it nothing, in front and in the media mode, however many turns
 * the device thread takes. A stream whose route is late to come is muted for a
 * while and asks at the mute's poll (aMuteAsksTheSessionOnlyAtItsPoll): such a
 * window is not an ordinary one, and is taken again with a new stream. */
void ordinaryPeriodsAskTheSessionNothing()
{
    for (const auto mode : {BackgroundMode::front, BackgroundMode::media}) {
        const std::string name =
            mode == BackgroundMode::media ? "media mode" : "front";
        bool measured = false;
        for (int attempt = 0; attempt < 3 && !measured; ++attempt) {
            routeComesBack();
            otherAudioPlaying = false;
            StderrCapture lines;
            const auto background = std::make_shared<AudioBackground>();
            background->setMode(mode);
            Stream stream(background);
            check(stream.open(), (name + ": the stream opens").c_str());
            (void)stream.window(500ms, 500ms);
            const auto mark = hintQueries.load();
            const auto begun = std::chrono::steady_clock::now();
            const auto seen = stream.window(0ms, 3000ms);
            const auto queries = hintQueries.load() - mark;
            const auto seconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - begun).count();
            const bool muted =
                StderrCapture::count(lines.peek(), "Audio muted") != 0;
            stream.close();
            stream.settleRelease();
            background->setMode(BackgroundMode::front);
            stream.idle(200ms);
            if (muted)
                continue;
            measured = true;
            char rate[32];
            std::snprintf(rate, sizeof(rate), "%.1f", queries / seconds);
            check(seen.playing() && queries == 0,
                (name + ": ordinary periods ask the session nothing").c_str(),
                std::to_string(queries) + " queries (" + rate +
                    " a second) over " + std::to_string(seen.completed) +
                    " periods");
        }
        if (!measured)
            check(false, (name + ": a window with no mute was measured").c_str());
    }
}

/* The question is asked where the plan decides on it: the media mode's edge
 * with no good claim, once, and not while the mode stands, whether the claim
 * was taken or refused. */
void theSessionIsAskedAtTheEdgesThatDecideOnIt()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    Stream stream(background);
    stream.idle(300ms);
    auto mark = hintQueries.load();
    stream.idle(500ms);
    check(hintQueries.load() == mark, "an output with no stream asks nothing",
        std::to_string(hintQueries.load() - mark) + " queries");

    // Front to media: the output takes the session, having asked once.
    mark = hintQueries.load();
    auto taken = activations.load();
    background->setMode(BackgroundMode::media);
    stream.idle(400ms);
    check(activations.load() == taken + 1 && hintQueries.load() == mark + 1,
        "the media mode's edge asks once and takes the session",
        std::to_string(hintQueries.load() - mark) + " queries, " +
            std::to_string(activations.load() - taken) + " activations");
    mark = hintQueries.load();
    stream.idle(1500ms);
    check(hintQueries.load() == mark,
        "and nothing is asked while the mode stands",
        std::to_string(hintQueries.load() - mark) + " queries");

    // Media to front gives the session back and asks nothing.
    mark = hintQueries.load();
    auto gone = deactivations.load();
    background->setMode(BackgroundMode::front);
    stream.idle(400ms);
    check(deactivations.load() == gone + 1 && hintQueries.load() == mark,
        "leaving the media mode gives the session back and asks nothing",
        std::to_string(hintQueries.load() - mark) + " queries");

    // Another app plays: the edge asks once and takes nothing from it.
    otherAudioPlaying = true;
    mark = hintQueries.load();
    taken = activations.load();
    background->setMode(BackgroundMode::media);
    stream.idle(400ms);
    check(activations.load() == taken && hintQueries.load() == mark + 1,
        "the edge asks once and takes no session from the app that plays",
        std::to_string(hintQueries.load() - mark) + " queries, " +
            std::to_string(activations.load() - taken) + " activations");
    // The refusal stands until the next edge: no turn asks again.
    mark = hintQueries.load();
    stream.idle(1500ms);
    check(hintQueries.load() == mark && activations.load() == taken,
        "and no turn asks again until the next edge",
        std::to_string(hintQueries.load() - mark) + " queries");

    // That app stops; the next edge takes the session, having asked once.
    otherAudioPlaying = false;
    background->setMode(BackgroundMode::front);
    stream.idle(300ms);
    mark = hintQueries.load();
    taken = activations.load();
    background->setMode(BackgroundMode::media);
    stream.idle(400ms);
    check(activations.load() == taken + 1 && hintQueries.load() == mark + 1,
        "the next edge takes the session, having asked once",
        std::to_string(hintQueries.load() - mark) + " queries, " +
            std::to_string(activations.load() - taken) + " activations");

    // Paused gives the session back; leaving it for media asks once.
    background->setMode(BackgroundMode::paused);
    stream.idle(400ms);
    mark = hintQueries.load();
    taken = activations.load();
    background->setMode(BackgroundMode::media);
    stream.idle(400ms);
    check(activations.load() == taken + 1 && hintQueries.load() == mark + 1,
        "paused to media asks once and takes the session",
        std::to_string(hintQueries.load() - mark) + " queries, " +
            std::to_string(activations.load() - taken) + " activations");
    background->setMode(BackgroundMode::front);
    stream.idle(300ms);
}

/* A mute's own poll, once a second, is the only asker while another app
 * holds the session; the periods the mute completes ask nothing. */
void aMuteAsksTheSessionOnlyAtItsPoll()
{
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays", seen.text());
    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(400ms, 400ms);
    check(seen.muted(), "an interruption mutes the stream", seen.text());
    const auto mark = hintQueries.load();
    seen = stream.window(0ms, 3200ms);
    const auto queries = hintQueries.load() - mark;
    check(seen.muted() && queries >= 2 && queries <= 5,
        "a mute that another app holds is asked about at its poll, once a "
        "second",
        std::to_string(queries) + " queries over " +
            std::to_string(seen.completed) + " muted periods");
    otherAudioPlaying = false;
    postInterruptionEnded(true);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing() && stream.healthy(),
        "and the stream plays when that app has let go", seen.text());
    stream.close();
}

/* T5.1 An end of an interruption that waits in the output's queue when the
 * host pauses it is not acted on: the output takes nothing back, so no thread
 * starts for it. The same end without the pause starts one. */
void anEndQueuedBeforeAPauseStartsNoWorker()
{
    for (const bool pause : {true, false}) {
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        Stream stream(background);
        check(stream.open(), "the stream opens before the interruption");
        auto seen = stream.window(300ms, 600ms);
        check(seen.playing(), "the stream plays before the interruption",
            seen.text());
        otherAudioPlaying = true;
        postInterruptionBegan();
        seen = stream.window(400ms, 800ms);
        check(seen.muted(), "an interruption mutes the stream", seen.text());

        otherAudioPlaying = false;
        const auto taken = activations.load();
        // The end is queued, and the device thread has not looked at it.
        postInterruptionEnded(true);
        if (pause)
            background->setMode(BackgroundMode::paused);
        stream.idle(1500ms);
        if (pause) {
            check(activations.load() == taken,
                "an end that waited for a pause starts no worker and takes no "
                "session",
                std::to_string(activations.load() - taken) + " activations");
        } else {
            check(activations.load() == taken + 1,
                "control: the same end with no pause takes the session back "
                "once",
                std::to_string(activations.load() - taken) + " activations");
        }
        background->setMode(BackgroundMode::front);
        stream.close();
        stream.idle(200ms);
    }

    // The same end, with the output holding no claim of its own and the
    // session's lock held by another activation: a thread started for the end
    // would queue on it, and none does.
    routeComesBack();
    otherAudioPlaying = true;
    const auto background = std::make_shared<AudioBackground>();
    Stream stream(background);
    postInterruptionBegan();
    stream.idle(100ms);
    check(stream.open(), "a stream opens during an interruption");
    auto seen = stream.window(300ms, 600ms);
    check(seen.muted(), "it is muted and holds no session", seen.text());
    otherAudioPlaying = false;
    {
        HeldActivation held(true);
        check(held.inside(), "an activation is held inside the system call");
        postInterruptionEnded(true);
        background->setMode(BackgroundMode::paused);
        const auto begun = std::chrono::steady_clock::now();
        stream.pause();
        stream.idle(300ms);
        check(std::chrono::steady_clock::now() - begun < 3s &&
                !aThreadWaitsOnAMutex(),
            "no thread was started for an end that waited for a pause");
        held.let();
    }
    background->setMode(BackgroundMode::front);
    stream.close();
    stream.idle(200ms);
}

/* T5.2 The thread that takes the session back is queued on the session's lock
 * behind another activation when the world moves: an interruption begins, or
 * the host pauses the output. Its guard is asked after the lock is taken, so
 * it makes no activation, and the output hands back muted or paused. With no
 * move it activates. The move comes only once a thread is shown blocked on
 * the mutex. */
void aWorkerQueuedOnTheSessionIsSupersededWhenTheWorldMoves()
{
    enum class Move { interruption, pause, none };
    for (const Move move : {Move::interruption, Move::pause, Move::none}) {
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        DeviceGuest guest(3600, background);
        check(guest.open(), "the stream opens before the interruption");
        auto seen = guest.window(500ms, 1000ms);
        check(seen.playing(), "the stream plays before the interruption",
            seen.text());
        otherAudioPlaying = true;
        postInterruptionBegan();
        seen = guest.window(400ms, 800ms);
        check(seen.muted(), "an interruption mutes the stream", seen.text());

        otherAudioPlaying = false;
        std::uint64_t taken = 0;
        {
            HeldActivation held;
            check(held.inside(), "an activation is held inside the system call");
            taken = activations.load();
            postInterruptionEnded(true);
            guest.pump(150ms);
            check(untilAThreadWaitsOnAMutex(5s),
                "the thread that takes the session back waits on the lock");
            if (move == Move::interruption) {
                otherAudioPlaying = true;
                postInterruptionBegan();
            } else if (move == Move::pause) {
                background->setMode(BackgroundMode::paused);
            }
            held.let();
        }
        guest.pump(1000ms);
        switch (move) {
        case Move::interruption:
            seen = guest.window(100ms, 800ms);
            check(activations.load() == taken && seen.muted(),
                "an interruption that began while the thread waited leaves "
                "the output muted, with no activation",
                seen.text() + "; " + std::to_string(activations.load() - taken) +
                    " activations");
            otherAudioPlaying = false;
            postInterruptionEnded(true);
            seen = guest.window(recoveryLimit + 1500ms, 1000ms);
            check(seen.playing() && activations.load() > taken,
                "the output plays once that interruption ends", seen.text());
            break;
        case Move::pause:
            seen = guest.window(100ms, 800ms);
            check(activations.load() == taken && seen.scheduled == 0 &&
                    seen.nominal(),
                "a pause that came while the thread waited plays nothing and "
                "makes no activation",
                seen.text() + "; " + std::to_string(activations.load() - taken) +
                    " activations");
            background->setMode(BackgroundMode::front);
            seen = guest.window(1000ms, 1000ms);
            check(seen.playing(), "the output plays when the pause ends",
                seen.text());
            break;
        case Move::none:
            seen = guest.window(1500ms, 1000ms);
            check(seen.playing() && activations.load() > taken,
                "control: with nothing moved the thread activates and the "
                "output plays",
                seen.text() + "; " + std::to_string(activations.load() - taken) +
                    " activations");
            break;
        }
        guest.close();
        background->setMode(BackgroundMode::front);
        guest.pump(200ms);
    }
}

/* An interruption that begins between the decision to take the session back
 * and the start of the thread that does it leaves the output muted with no
 * activation: the thread asks under the epoch the decision was taken at, never
 * a fresher one. */
void anInterruptionBetweenTheDecisionAndTheThreadsStartSupersedesIt()
{
    for (const bool begin : {true, false}) {
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        DeviceGuest guest(3600, background);
        check(guest.open(), "the stream opens before the interruption");
        auto seen = guest.window(500ms, 1000ms);
        check(seen.playing(), "the stream plays before the interruption",
            seen.text());
        otherAudioPlaying = true;
        postInterruptionBegan();
        seen = guest.window(400ms, 1000ms);
        check(seen.muted(), "an interruption mutes the stream", seen.text());

        otherAudioPlaying = false;
        const auto taken = activations.load();
        beginInsideNextProbe = begin;
        if (begin)
            otherAudioPlaying = true;
        postInterruptionEnded(true);
        guest.pump(1000ms);
        beginInsideNextProbe = false;
        if (begin) {
            seen = guest.window(100ms, 1000ms);
            check(activations.load() == taken && seen.muted(),
                "the interruption that began before the thread started "
                "leaves the output muted, with no activation",
                seen.text() + "; " + std::to_string(activations.load() - taken) +
                    " activations");
            otherAudioPlaying = false;
            postInterruptionEnded(true);
            seen = guest.window(recoveryLimit + 1500ms, 1000ms);
            check(seen.playing() && activations.load() > taken,
                "the output plays once that interruption ends", seen.text());
        } else {
            seen = guest.window(1500ms, 1000ms);
            check(seen.playing() && activations.load() > taken,
                "control: with nothing begun the thread activates and the "
                "output plays",
                seen.text());
        }
        guest.close();
        guest.pump(200ms);
    }
}

/* The host's hold that begins while the thread that takes the session back is
 * at work is not settled until that thread has given up: it takes no session
 * after the hold, and the guest is paced. The output holds no claim of its
 * own here, so that the thread is the only thing that could take one. */
void aHoldIsNotSettledWhileAThreadTakesTheSessionBack()
{
    routeComesBack();
    otherAudioPlaying = true;
    const auto background = std::make_shared<AudioBackground>();
    DeviceGuest guest(3600, background);
    postInterruptionBegan();
    guest.pump(100ms);
    check(guest.open(), "the stream opens during an interruption");
    auto seen = guest.window(300ms, 1000ms);
    check(seen.muted(), "it is muted and holds no session", seen.text());

    otherAudioPlaying = false;
    std::uint64_t taken = 0;
    {
        HeldActivation held(true);
        check(held.inside(), "an activation is held inside the system call");
        taken = activations.load();
        postInterruptionEnded(true);
        guest.pump(150ms);
        check(untilAThreadWaitsOnAMutex(5s),
            "the thread that takes the session back waits on the lock");
        check(background->beginHold(), "the host's hold begins");
        guest.pump(100ms);
        check(!background->holdSettled(),
            "the hold is not settled while that thread still waits for the "
            "session");
        held.let();
    }
    bool settled = false;
    const auto limit = std::chrono::steady_clock::now() + 3s;
    while (!settled && std::chrono::steady_clock::now() < limit) {
        settled = background->holdSettled();
        if (!settled)
            guest.pump(10ms);
    }
    check(settled, "the hold settles once the thread has given up");
    seen = guest.window(100ms, 1000ms);
    check(activations.load() == taken && seen.scheduled == 0 && seen.nominal(),
        "the thread took no session after the hold, and the guest keeps its "
        "rate",
        seen.text() + "; " + std::to_string(activations.load() - taken) +
            " activations");
    background->endHold();
    seen = guest.window(1500ms, 1000ms);
    check(seen.playing(), "the output plays when the hold ends", seen.text());
    guest.close();
    guest.pump(200ms);
}

/* T5.3 A recovery whose engine does not start gives the session back when the
 * output is handed back, in the media mode too, and a media request repeated
 * while it ran claims nothing after it. A recovery whose engine starts keeps
 * the claim and plays. */
void aRecoveryWhoseEngineFailsEndsTheClaimAndNothingClaimsAfterIt()
{
    for (const bool fails : {true, false}) {
        StderrCapture lines;
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        background->setMode(BackgroundMode::media);
        Stream stream(background);
        check(stream.open(), "the stream opens in the media mode");
        auto seen = stream.window(300ms, 600ms);
        check(seen.playing(), "the stream plays in the media mode", seen.text());
        otherAudioPlaying = true;
        postInterruptionBegan();
        seen = stream.window(400ms, 800ms);
        check(seen.muted(), "an interruption mutes the stream", seen.text());

        otherAudioPlaying = false;
        startsToFail = fails ? 2 : 0;
        const auto taken = activations.load();
        const auto gone = deactivations.load();
        // The recovery's own activation is held inside the system call, so
        // that the host's request comes while the thread is still at work.
        insideHeldActivation = false;
        letHeldActivationGo = false;
        holdNextActivation = true;
        postInterruptionEnded(true);
        const auto begun = std::chrono::steady_clock::now();
        while (!insideHeldActivation.load() &&
            std::chrono::steady_clock::now() - begun < recoveryLimit + 1500ms)
            stream.pump(20ms);
        check(insideHeldActivation.load() && activations.load() == taken + 1,
            "the recovery's activation is under way",
            std::to_string(activations.load() - taken) + " activations");
        // The host asks for the media mode again while the recovery runs.
        background->setMode(BackgroundMode::media);
        stream.pump(100ms);
        letHeldActivationGo = true;
        stream.idle(1500ms);
        startsToFail = 0;
        if (fails) {
            check(deactivations.load() == gone + 1,
                "the session went back once, when the failed output was "
                "handed back",
                std::to_string(deactivations.load() - gone) + " deactivations");
            check(activations.load() == taken + 1,
                "and the repeated media request claimed nothing after it",
                std::to_string(activations.load() - taken) + " activations");
            check(!stream.healthy(), "the stream failed");
            const auto text = lines.finish();
            check(text.find("Audio output unavailable") != std::string::npos,
                "and the fault is reported", text);
        } else {
            check(deactivations.load() == gone &&
                    activations.load() == taken + 1,
                "control: an engine that starts keeps the claim",
                std::to_string(activations.load() - taken) + " activations, " +
                    std::to_string(deactivations.load() - gone) +
                    " deactivations");
            seen = stream.window(300ms, 800ms);
            check(seen.playing(), "and plays", seen.text());
            (void)lines.finish();
        }
        stream.close();
        background->setMode(BackgroundMode::front);
        stream.idle(200ms);
    }
}

/* T5.4 An idle media pre-claim during whose activation an interruption
 * begins is given back in the same pass, with no further input: the claim it
 * made is not good. The pre-claim without the interruption keeps it. */
void anIdlePreClaimThatTheWorldMovedDuringIsGivenBackAtOnce()
{
    for (const bool begin : {true, false}) {
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        Stream stream(background);
        const auto taken = activations.load();
        const auto gone = deactivations.load();
        beginInsideNextActivation = begin;
        background->setMode(BackgroundMode::media);
        stream.idle(500ms);
        check(activations.load() == taken + 1, "the pre-claim activated once",
            std::to_string(activations.load() - taken) + " activations");
        if (begin) {
            check(deactivations.load() == gone + 1,
                "the claim it made was given back at once, with the session "
                "no longer deactivated by anyone else",
                std::to_string(deactivations.load() - gone) + " deactivations");
            stream.idle(500ms);
            check(activations.load() == taken + 1,
                "and nothing was claimed again behind the interruption");
            postInterruptionEnded(true);
            stream.idle(200ms);
        } else {
            check(deactivations.load() == gone,
                "control: with no interruption the claim is kept");
        }
        background->setMode(BackgroundMode::front);
        stream.idle(200ms);
    }
}

/* T5.5 A media start whose thread queues on the session's lock behind another
 * activation takes no session when an interruption begins meanwhile: it is
 * the epoch the start decided at that the guard checks. The stream is muted
 * and plays when that interruption ends. */
void aStartQueuedOnTheSessionIsSupersededByAnInterruption()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    background->setMode(BackgroundMode::media);
    Stream stream(background);
    stream.idle(300ms);
    // The guest's device was reset: the claim the pre-claim made is gone, so
    // the start has to ask for the session.
    stream.reset();
    stream.idle(100ms);

    check(stream.openUnstarted(), "the stream is set up");
    bool opened = false;
    std::uint64_t taken = 0;
    {
        HeldActivation held;
        check(held.inside(), "an activation is held inside the system call");
        taken = activations.load();
        std::thread device([&] { opened = stream.startOpened(); });
        check(untilAThreadWaitsOnAMutex(5s),
            "the thread that starts the stream waits on the lock");
        otherAudioPlaying = true;
        postInterruptionBegan();
        held.let();
        device.join();
    }
    check(opened, "the start returns");
    auto seen = stream.window(300ms, 800ms);
    check(activations.load() == taken && seen.muted(),
        "the interruption that began while the start waited leaves it muted, "
        "with no activation",
        seen.text() + "; " + std::to_string(activations.load() - taken) +
            " activations");
    otherAudioPlaying = false;
    postInterruptionEnded(true);
    seen = stream.window(recoveryLimit, 1000ms);
    check(seen.playing(), "the stream plays once that interruption ends",
        seen.text());
    stream.close();
    background->setMode(BackgroundMode::front);
    stream.idle(200ms);
}

/* T6.2 The host's hold, with a media claim retained: a START with no hold
 * leaves the claim in place and plays at the rate of audio with no activation.
 * Under the hold a START plays nothing, the session has gone back before the
 * hold is settled, and the end of the hold takes it once and plays. */
void aHoldPausesAMediaStreamAndItsEndTakesTheSessionOnce()
{
    for (const bool hold : {false, true}) {
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        background->setMode(BackgroundMode::media);
        DeviceGuest guest(3600, background);
        check(guest.open(), "the guest's stream opens in the media mode");
        auto seen = guest.window(500ms, 1000ms);
        check(seen.playing(), "the guest plays", seen.text());
        guest.close();
        const auto taken = activations.load();
        const auto gone = deactivations.load();
        if (!hold) {
            check(guest.open(), "control: the guest starts again");
            seen = guest.window(300ms, 1500ms);
            check(seen.playing() && seen.nominal() && guest.errors() == 0,
                "the periods completed played at the rate of audio",
                seen.text());
            check(activations.load() == taken && deactivations.load() == gone,
                "and nothing was asked of the session",
                std::to_string(activations.load() - taken) + " activations");
        } else {
            check(background->beginHold(), "the host's hold begins");
            check(guest.open(), "the guest starts under the hold");
            bool settled = false;
            std::uint64_t goneWhenSettled = 0;
            const auto limit = std::chrono::steady_clock::now() + 3s;
            while (!settled && std::chrono::steady_clock::now() < limit) {
                if (background->holdSettled()) {
                    settled = true;
                    goneWhenSettled = deactivations.load();
                } else {
                    guest.pump(10ms);
                }
            }
            check(settled, "the hold settles");
            check(goneWhenSettled > gone,
                "the session had gone back before the hold was settled",
                std::to_string(goneWhenSettled - gone) + " deactivations");
            seen = guest.window(300ms, 1500ms);
            check(seen.scheduled == 0 && seen.nominal() && guest.errors() == 0,
                "nothing plays under the hold and the guest keeps its rate",
                seen.text());
            check(activations.load() == taken, "and nothing took the session");
            background->endHold();
            seen = guest.window(500ms, 1500ms);
            check(activations.load() == taken + 1,
                "the end of the hold takes the session once",
                std::to_string(activations.load() - taken) + " activations");
            check(seen.playing() && seen.nominal() && guest.errors() == 0,
                "and the stream plays at the rate of audio", seen.text());
        }
        guest.close();
        background->setMode(BackgroundMode::front);
        guest.pump(200ms);
    }
}

/* M1 An end of an interruption that waits in the output's queue when the guest
 * stops the stream is not acted on by a recovery nobody collects: the stream
 * is stopped, so no thread takes the session back for it, and the host's hold
 * settles without another command of the guest's. The same stop with no end
 * waiting is the control. */
void aStopThatFollowsAnEndLeavesNoRecoveryForTheHoldToWaitFor()
{
    for (const bool withEnd : {true, false}) {
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        DeviceGuest guest(3600, background);
        check(guest.open(), "the stream opens before the interruption");
        auto seen = guest.window(500ms, 1000ms);
        check(seen.playing(), "the stream plays before the interruption",
            seen.text());
        otherAudioPlaying = true;
        postInterruptionBegan();
        seen = guest.window(400ms, 800ms);
        check(seen.muted(), "an interruption mutes the stream", seen.text());

        otherAudioPlaying = false;
        const auto taken = activations.load();
        // The end is queued, and the device has not looked at it.
        if (withEnd)
            postInterruptionEnded(true);
        check(guest.stopOnly(), "the guest stops the stream");
        check(background->beginHold(), "the host's hold begins");
        bool settled = false;
        const auto limit = std::chrono::steady_clock::now() + 4s;
        while (!settled && std::chrono::steady_clock::now() < limit) {
            settled = background->holdSettled();
            if (!settled)
                guest.pump(10ms);
        }
        check(settled,
            withEnd ? "the hold settles though an end waited when the stream "
                      "stopped"
                    : "control: the hold settles on a stopped stream");
        if (withEnd) {
            check(activations.load() == taken,
                "the stopped stream took no session for that end",
                std::to_string(activations.load() - taken) + " activations");
        }
        background->endHold();
        guest.pump(200ms);
        guest.close();
        background->setMode(BackgroundMode::front);
        guest.pump(200ms);
    }
}

/* M2 A start that waits on the session's lock while an interruption that was
 * already absorbed ends in its hint and a second one begins takes no session:
 * the second beginning owns the stream, whatever the first one's hint said
 * when the start looked. The stream is muted and plays when that interruption
 * ends. */
void aStartThatWaitsOnTheSessionIsRefusedByASecondInterruption()
{
    routeComesBack();
    otherAudioPlaying = true;
    const auto background = std::make_shared<AudioBackground>();
    Stream stream(background);
    postInterruptionBegan();
    stream.idle(100ms);
    // The first interruption has not ended, but its hint is clear: the start
    // asks for the session at once.
    otherAudioPlaying = false;
    check(stream.openUnstarted(), "the stream is set up");
    bool opened = false;
    std::uint64_t taken = 0;
    {
        HeldActivation held;
        check(held.inside(), "an activation is held inside the system call");
        taken = activations.load();
        std::thread device([&] { opened = stream.startOpened(); });
        check(untilAThreadWaitsOnAMutex(5s),
            "the thread that starts the stream waits on the lock");
        otherAudioPlaying = true;
        postInterruptionBegan();
        held.let();
        device.join();
    }
    check(opened, "the start returns");
    auto seen = stream.window(300ms, 800ms);
    check(activations.load() == taken && seen.muted(),
        "the second interruption leaves the start muted, with no activation",
        seen.text() + "; " + std::to_string(activations.load() - taken) +
            " activations");
    otherAudioPlaying = false;
    postInterruptionEnded(true);
    seen = stream.window(recoveryLimit, 1000ms);
    check(seen.playing(), "the stream plays once that interruption ends",
        seen.text());
    stream.close();
    stream.idle(200ms);
}

/* N1 The start of M2, with the host pausing the output while it waits for the
 * session: the pause is applied by the start's own second look, so the output
 * is paused when the start returns, and it enters no mute whatever the second
 * interruption says. A paused output has no mute to take the session back
 * from, so the end of that interruption starts no recovery, not even one that
 * the pause rejects: with the session's lock held by another activation, no
 * thread queues behind it for as long as the output is paused. */
void aPauseDuringAStartThatASecondInterruptionRefusesLeavesNoRecoveryRunning()
{
    routeComesBack();
    otherAudioPlaying = true;
    const auto background = std::make_shared<AudioBackground>();
    Stream stream(background);
    postInterruptionBegan();
    stream.idle(100ms);
    otherAudioPlaying = false;
    check(stream.openUnstarted(), "the stream is set up");
    bool opened = false;
    std::uint64_t taken = 0;
    StderrCapture lines;
    {
        HeldActivation held;
        check(held.inside(), "an activation is held inside the system call");
        taken = activations.load();
        std::thread device([&] { opened = stream.startOpened(); });
        check(untilAThreadWaitsOnAMutex(5s),
            "the thread that starts the stream waits on the lock");
        otherAudioPlaying = true;
        postInterruptionBegan();
        background->setMode(BackgroundMode::paused);
        held.let();
        device.join();
    }
    check(opened, "the start returns");
    stream.idle(200ms);
    check(StderrCapture::count(lines.finish(), "Audio muted") == 0,
        "a paused output is not muted by the interruption that refused the "
        "start");
    // The interruption ends, with its hint clear, and the output stays paused.
    otherAudioPlaying = false;
    postInterruptionEnded(true);
    bool recovering = false;
    {
        HeldActivation held;
        check(held.inside(), "an activation is held inside the system call");
        const auto limit = std::chrono::steady_clock::now() + 2500ms;
        while (!recovering && std::chrono::steady_clock::now() < limit) {
            stream.idle(10ms);
            recovering = aThreadWaitsOnAMutex();
        }
        check(!recovering,
            "no thread was started to take the session back for a paused "
            "output");
        held.let();
    }
    stream.idle(300ms);
    check(activations.load() == taken + 1,
        "the paused output took no session of its own (one activation is "
        "the held one)",
        std::to_string(activations.load() - taken) + " activations");
    background->setMode(BackgroundMode::front);
    auto seen = stream.window(recoveryLimit, 1000ms);
    check(seen.playing(), "the stream plays once the pause ends", seen.text());
    stream.close();
    stream.idle(200ms);
}

/* M3 A recovery whose engine does not start, collected while a newer
 * interruption holds the session, gives its own claim back and leaves that
 * interruption in force: the guest's next start takes no session from the app
 * that holds it. The recovery is collected by the guest's stop in the first
 * arm and by the output's own event in the second. */
void aRecoveryThatFailsDuringANewerInterruptionLeavesThatInterruptionInForce()
{
    for (const bool byStop : {true, false}) {
        StderrCapture lines;
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        Stream stream(background);
        check(stream.open(), "the stream opens");
        auto seen = stream.window(300ms, 600ms);
        check(seen.playing(), "the stream plays", seen.text());
        otherAudioPlaying = true;
        postInterruptionBegan();
        seen = stream.window(400ms, 800ms);
        check(seen.muted(), "an interruption mutes the stream", seen.text());

        otherAudioPlaying = false;
        startsToFail = 2;
        const auto gone = deactivations.load();
        insideHeldActivation = false;
        letHeldActivationGo = false;
        holdNextActivation = true;
        postInterruptionEnded(true);
        const auto begun = std::chrono::steady_clock::now();
        while (!insideHeldActivation.load() &&
            std::chrono::steady_clock::now() - begun < recoveryLimit + 1500ms)
            stream.pump(20ms);
        check(insideHeldActivation.load(),
            "the recovery's activation is under way");
        // Another app takes the session while the thread is at work.
        otherAudioPlaying = true;
        postInterruptionBegan();
        stream.pump(100ms);
        letHeldActivationGo = true;
        if (byStop) {
            // The thread ends and nothing looks at it: the guest's stop does.
            std::this_thread::sleep_for(500ms);
            stream.pause();
        } else {
            stream.idle(1000ms);
        }
        startsToFail = 0;
        check(deactivations.load() == gone + 1,
            "the failed recovery's claim went back once",
            std::to_string(deactivations.load() - gone) + " deactivations");
        const auto taken = activations.load();
        check(stream.resume(), "the guest starts the stream again");
        stream.idle(500ms);
        check(activations.load() == taken,
            "the start took no session from the app that holds it",
            std::to_string(activations.load() - taken) + " activations");
        otherAudioPlaying = false;
        postInterruptionEnded(true);
        seen = stream.window(recoveryLimit + 1000ms, 1000ms);
        check(seen.playing(), "the stream plays once that interruption ends",
            seen.text());
        (void)lines.finish();
        stream.close();
        stream.idle(200ms);
    }
}

/* M5 A recovery the host cancelled by pausing the output, handed back after
 * the pause was observed, schedules none of the guest's periods and starts no
 * player: the output goes quiet before the guest's audio is touched. Without
 * the pause the same recovery plays, which is the control. */
void aRecoveryThePauseCancelledPlaysNothingWhenItIsHandedBack()
{
    for (const bool pause : {true, false}) {
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        DeviceGuest guest(3600, background);
        check(guest.open(), "the stream opens before the interruption");
        auto seen = guest.window(500ms, 1000ms);
        check(seen.playing(), "the stream plays before the interruption",
            seen.text());
        otherAudioPlaying = true;
        postInterruptionBegan();
        seen = guest.window(400ms, 800ms);
        check(seen.muted(), "an interruption mutes the stream", seen.text());

        otherAudioPlaying = false;
        insideHeldActivation = false;
        letHeldActivationGo = false;
        holdNextActivation = true;
        postInterruptionEnded(true);
        const auto begun = std::chrono::steady_clock::now();
        while (!insideHeldActivation.load() &&
            std::chrono::steady_clock::now() - begun < recoveryLimit + 1500ms)
            guest.pump(20ms);
        check(insideHeldActivation.load(),
            "the recovery's activation is under way");
        const auto before = scheduledPeriods.load();
        if (pause) {
            background->setMode(BackgroundMode::paused);
            guest.pump(150ms);
        }
        letHeldActivationGo = true;
        guest.pump(1500ms);
        const auto scheduled = scheduledPeriods.load() - before;
        if (pause) {
            // The recovery's own silence for the first cycle may reach the
            // player; none of the guest's periods do.
            check(scheduled <= 1,
                "a recovery cancelled by the pause schedules none of the "
                "guest's periods",
                std::to_string(scheduled) + " scheduled");
            seen = guest.window(100ms, 800ms);
            check(seen.scheduled == 0 && seen.nominal() && guest.errors() == 0,
                "nothing plays under the pause and the guest keeps its rate",
                seen.text());
            background->setMode(BackgroundMode::front);
            seen = guest.window(1000ms, 1000ms);
            check(seen.playing(), "the output plays when the pause ends",
                seen.text());
        } else {
            check(scheduled > 4,
                "control: the same recovery without a pause plays",
                std::to_string(scheduled) + " scheduled");
        }
        guest.close();
        background->setMode(BackgroundMode::front);
        guest.pump(200ms);
    }
}

/* M6 The final release of a media stream whose claim the system ended while
 * the stream was only prepared gives the stale claim back; with the claim
 * still good the media mode keeps it, which is the control. */
void aFinalReleaseGivesBackAMediaClaimThatWentStale()
{
    for (const bool stale : {true, false}) {
        routeComesBack();
        otherAudioPlaying = false;
        const auto background = std::make_shared<AudioBackground>();
        background->setMode(BackgroundMode::media);
        Stream stream(background);
        const auto taken = activations.load();
        stream.idle(300ms);
        check(activations.load() == taken + 1,
            "the media request claimed the session once",
            std::to_string(activations.load() - taken) + " activations");
        check(stream.openPrepared(), "a stream is prepared with no period");
        if (stale) {
            otherAudioPlaying = true;
            postInterruptionBegan();
            stream.idle(300ms);
            otherAudioPlaying = false;
            postInterruptionEnded(true);
            stream.idle(300ms);
        }
        const auto gone = deactivations.load();
        // The guest's release is the last thing the output hears: no wake
        // follows, so nothing but the release itself can give the claim back.
        stream.releaseOnly();
        if (stale) {
            check(deactivations.load() == gone + 1,
                "the final release gave back the claim the system had ended",
                std::to_string(deactivations.load() - gone) + " deactivations");
        } else {
            check(deactivations.load() == gone,
                "control: a claim that is still good is kept in the media mode",
                std::to_string(deactivations.load() - gone) + " deactivations");
        }
        background->setMode(BackgroundMode::front);
        stream.idle(300ms);
    }
}

/* M7 The end of an interruption that the output reads in the same pass as the
 * end of the host's hold does not leave the idle media output without its
 * session: the pre-claim of the media mode rests on the interruption as the
 * end left it. */
void anEndReadAtTheEndOfTheHoldDoesNotLoseTheIdleMediaClaim()
{
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<AudioBackground>();
    background->setMode(BackgroundMode::media);
    Stream stream(background);
    stream.idle(300ms);
    const auto taken = activations.load();
    otherAudioPlaying = true;
    postInterruptionBegan();
    stream.idle(300ms);
    otherAudioPlaying = false;
    check(background->beginHold(), "the host's hold begins");
    stream.idle(300ms);
    // The end is queued while the output does not look, and the hold ends
    // before it does.
    postInterruptionEnded(true);
    background->endHold();
    stream.idle(1000ms);
    check(activations.load() == taken + 1,
        "the end of the hold took the session once",
        std::to_string(activations.load() - taken) + " activations");
    background->setMode(BackgroundMode::front);
    stream.idle(300ms);
}

/* With no argument every test runs; with names, only those (after the first
 * output's), so that one case can be run alone as often as a flaky one needs. */
// The periods a stream of the media cushion reserves beyond the guest's.
constexpr std::size_t cushionPeriods = 4;

// Pumps `stream` until the lines written so far say `line` `times` times, or
// `limit` has passed.
[[nodiscard]] bool untilSaid(Stream& stream, StderrCapture& lines,
    const char* line, std::size_t times, std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (StderrCapture::count(lines.peek(), line) < times &&
        std::chrono::steady_clock::now() < deadline)
        stream.pump(10ms);
    return StderrCapture::count(lines.peek(), line) >= times;
}

constexpr const char* waitForRestart = "the output would not restart";

/* A stream of the media cushion that plays, the interruption of another app
 * that begins and ends, and a thread that takes the session back and whose
 * engine fails twice (the engine that will not start is replaced once): the
 * stream is left waiting for the output in the mute that held its sound, with
 * `held` for the host's hold on the media. */
bool leaveACushionStreamWaiting(
    Stream& stream, StderrCapture& lines, bool held, const char* name)
{
    routeComesBack();
    otherAudioPlaying = false;
    check(stream.open(cushionPeriods), name);
    const auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the cushion's stream plays", seen.text());
    if (held) {
        stream.hold(true);
        stream.pump(100ms);
    }
    postInterruptionBegan();
    stream.pump(300ms);
    startsToFail = 2;
    postInterruptionEnded(true);
    const bool waiting = untilSaid(stream, lines, waitForRestart, 1, 3s);
    startsToFail = 0;
    check(waiting, "a recovery whose engine will not start is a wait");
    return waiting;
}

/* F1 A hand-back to the device thread, under the host's hold, whose player
 * does not play: the hold keeps the mute going, and the mute would not stop
 * the engine the thread started, which would run through the wait. */
void aHeldHandbackWhosePlayerWillNotPlayStopsTheEngine()
{
    StderrCapture lines;
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(cushionPeriods), "the cushion's stream opens");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the cushion's stream plays", seen.text());
    stream.hold(true);
    stream.pump(100ms);
    postInterruptionBegan();
    stream.pump(300ms);
    // The thread that takes the session back plays its player; the device
    // thread's own play at the hand-back does not play.
    playsToPass = 1;
    playsToFail = 1;
    postInterruptionEnded(true);
    check(untilSaid(stream, lines, waitForRestart, 1, 3s),
        "a hand-back whose player will not play is a wait");
    check(!anEngineRuns(),
        "and the engine the thread started is stopped, not left to run in the "
        "mute");
    playsToPass = 0;
    playsToFail = 0;
    stream.hold(false);
    stream.close();
    (void)lines.finish();
}

/* F2 A start that ends a wait and raises: the player stops before the sound it
 * held goes back, and the wait ends with the mute that timed it, so that a
 * start that fails again begins a wait of its own, with its own line. */
void aStartThatRaisesAfterAWaitEndsTheWaitAndStopsTheOutput()
{
    StderrCapture lines;
    Stream stream;
    if (!leaveACushionStreamWaiting(stream, lines, false,
            "the cushion's stream opens before a start that raises")) {
        stream.close();
        (void)lines.finish();
        return;
    }
    playsToRaise = 1;
    check(stream.resume(), "the start requests a retry of the wait");
    check(untilSaid(stream, lines, "Audio output unavailable", 1,
              uml::audio::routeRetryInterval) && playsToRaise.load() == 0,
        "the early retry consumes the exception and ends the wait");
    playsToRaise = 0;
    check(!anEngineRuns(),
        "an output that raised is stopped, not left to run under the sound "
        "it retired");
    stream.forgetFailures();
    startsToFail = 2;
    check(stream.resume(), "a start that follows is made");
    startsToFail = 0;
    check(StderrCapture::count(lines.peek(), waitForRestart) == 2,
        "and fails into a wait of its own, with the wait that raised ended",
        lines.peek());
    stream.close();
    (void)lines.finish();
}

/* F3 An interruption that begins while the thread takes the session back
 * leaves the thread's output no owner: it stops at the hand-back, whatever
 * the thread found, and does not run through the interruption. */
void anInterruptionThatBeganDuringTheHandbackStopsTheOutputTheThreadStarted()
{
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the stream plays", seen.text());
    postInterruptionBegan();
    stream.pump(300ms);
    // The next activation is the thread's, and the system lets another app
    // take the session while it is at work.
    beginInsideNextActivation = true;
    const auto taken = activations.load();
    postInterruptionEnded(true);
    const auto begun = std::chrono::steady_clock::now();
    while (activations.load() == taken &&
        std::chrono::steady_clock::now() - begun < 3s)
        stream.pump(10ms);
    check(activations.load() == taken + 1, "the thread takes the session");
    otherAudioPlaying = true;
    stream.pump(800ms);
    check(!anEngineRuns(),
        "the output the thread started stops at the hand-back that an "
        "interruption overtook");
    otherAudioPlaying = false;
    postInterruptionEnded(true);
    stream.pump(200ms);
    stream.close();
}

/* F4 A start that ends a wait under the host's hold hands the sound the mute
 * held to the player only once the player runs and is paused: no period is on
 * a player when it plays, and the host's hold ends with that sound still
 * there to be heard. */
void aStartThatEndsAWaitUnderTheHoldHandsBackToAPausedPlayer()
{
    StderrCapture lines;
    Stream stream;
    if (!leaveACushionStreamWaiting(stream, lines, true,
            "the cushion's stream opens before a start under the hold")) {
        stream.hold(false);
        stream.close();
        (void)lines.finish();
        return;
    }
    mostQueuedAtPlay = 0;
    const auto played = playsMade.load();
    check(stream.resume(), "the start requests a retry under the hold");
    const bool resumed = untilSaid(stream, lines, "Audio resumed after", 1,
        uml::audio::routeRetryInterval);
    check(playsMade.load() > played, "its player plays");
    check(mostQueuedAtPlay.load() == 0,
        "no period is on the player when it plays under the hold",
        std::to_string(mostQueuedAtPlay.load()) + " periods");
    check(resumed && StderrCapture::count(lines.peek(), "Audio resumed after") == 1,
        "the wait ends once, with its line", lines.peek());
    stream.hold(false);
    const auto seen = stream.window(300ms, 800ms);
    check(seen.playing(), "the sound plays when the hold ends", seen.text());
    stream.close();
    (void)lines.finish();
}

/* F4 A start that ends a wait and finds its player will not play keeps the
 * wait with its mute (nothing of the sound goes to the player), and stops the
 * engine that runs: the mute that goes on would not. The poll then takes the
 * output back. */
void aStartThatEndsAWaitAndFailsKeepsTheWaitAndStopsTheEngine()
{
    StderrCapture lines;
    Stream stream;
    if (!leaveACushionStreamWaiting(stream, lines, false,
            "the cushion's stream opens before a start whose player fails")) {
        stream.close();
        (void)lines.finish();
        return;
    }
    // Fail the play during hand-back, after the worker's probe played.
    playsToPass = 1;
    playsToFail = 1;
    check(stream.resume(), "the start requests a retry whose hand-back fails");
    const auto deadline = std::chrono::steady_clock::now() + earlyRetryLimit;
    while ((playsToFail.load() != 0 || anEngineRuns()) &&
        std::chrono::steady_clock::now() < deadline)
        stream.pump(10ms);
    check(playsToFail.load() == 0, "the early retry consumes the failed play");
    playsToPass = 0;
    playsToFail = 0;
    check(!anEngineRuns(),
        "the engine under a player that would not play is stopped");
    check(StderrCapture::count(lines.peek(), waitForRestart) == 1,
        "and the wait goes on as the one it was", lines.peek());
    const auto polled = stream.untilPlayed(recoveryLimit);
    check(polled < recoveryLimit, "the poll takes the output back",
        std::to_string(polled.count()) + " ms");
    const auto seen = stream.window(300ms, 800ms);
    check(seen.playing(), "and the stream plays", seen.text());
    stream.close();
    (void)lines.finish();
}

void aSecondStartPreservesTheHealthyQueuedTail()
{
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(cushionPeriods), "the output opens with a queued tail");
    stream.hold(true);
    stream.pump(100ms);
    const auto played = playsMade.load();
    const auto taken = activations.load();
    check(stream.resume(), "the healthy output accepts a second START");
    check(playsMade.load() == played && activations.load() == taken,
        "a healthy second START adds no play or activation");
    stream.hold(false);
    const auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "the healthy tail continues playing", seen.text());
    stream.close();
}

void aStartInARestartWaitYieldsToOtherAudioAndKeepsTheDeadline()
{
    StderrCapture lines;
    Stream stream;
    if (leaveACushionStreamWaiting(stream, lines, false,
            "the stream opens before START competes with another app")) {
        otherAudioPlaying = true;
        stream.idle(uml::audio::routeWaitLimit - 2s);
        const auto taken = activations.load();
        check(stream.resume(), "START is accepted with another app playing");
        stream.pump(200ms);
        check(activations.load() == taken && !anEngineRuns(),
            "START leaves the other app alone and the output halted");
        check(StderrCapture::count(lines.peek(), waitForRestart) == 1 &&
                StderrCapture::count(lines.peek(), "Audio resumed after") == 0,
            "START leaves the existing restart wait in force", lines.peek());
        check(untilSaid(stream, lines, "the output did not restart in time", 1, 3s),
            "START keeps the restart wait's first deadline", lines.peek());
    }
    stream.close();
    otherAudioPlaying = false;
    (void)lines.finish();
}

void aStartLeavesAnInFlightRetryToItsHandback()
{
    StderrCapture lines;
    Stream stream;
    if (leaveACushionStreamWaiting(stream, lines, false,
            "the stream opens before START overlaps the retry worker")) {
        insideRetryEngineStart = false;
        letRetryEngineFinish = false;
        afterStart = [](AVAudioEngine*) {
            insideRetryEngineStart = true;
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (!letRetryEngineFinish &&
                std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
        };
        const auto untilWorker = std::chrono::steady_clock::now() + 3s;
        while (!insideRetryEngineStart &&
            std::chrono::steady_clock::now() < untilWorker)
            stream.pump(10ms);
        const auto played = playsMade.load();
        const auto taken = activations.load();
        const bool inFlight = insideRetryEngineStart.load();
        check(inFlight, "the scheduled retry is inside engine bring-up");
        if (inFlight) {
            std::atomic<bool> returned {};
            bool started = false;
            std::thread start([&] {
                started = stream.resume();
                returned = true;
            });
            const auto untilReturn = std::chrono::steady_clock::now() + 1s;
            while (!returned && std::chrono::steady_clock::now() < untilReturn)
                std::this_thread::sleep_for(1ms);
            check(returned, "START returns before the retry worker finishes");
            otherAudioPlaying = true;
            postInterruptionBegan();
            letRetryEngineFinish = true;
            start.join();
            check(started, "the in-flight START is accepted");
            stream.pump(1500ms);
            check(playsMade.load() == played + 1 && activations.load() == taken,
                "the in-flight START adds no second bring-up");
            check(!anEngineRuns(),
                "the interruption overtakes hand-back and halts the worker's engine");
        }
        letRetryEngineFinish = true;
        afterStart = nullptr;
    }
    stream.close();
    otherAudioPlaying = false;
    (void)lines.finish();
}

void aHeldStartLeavesAQueuedInterruptionEndToTheDevice()
{
    StderrCapture lines;
    Stream stream;
    if (leaveACushionStreamWaiting(stream, lines, true,
            "the stream opens with held sound before a queued interruption end")) {
        mostQueuedAtPlay = 0;
        heldPeriodsScheduled = 0;
        heldPeriodsScheduledWhilePlaying = 0;
        watchHeldScheduling = true;
        postInterruptionBegan();
        postInterruptionEnded(true);
        check(stream.resume(), "START is accepted with the interruption end queued");
        const bool resumed = untilSaid(stream, lines, "Audio resumed after", 1, 3s);
        watchHeldScheduling = false;
        check(resumed && mostQueuedAtPlay.load() == 0 &&
                heldPeriodsScheduled.load() != 0 &&
                heldPeriodsScheduledWhilePlaying.load() == 0,
            "the queued interruption end hands back held sound after play and pause");
        stream.hold(false);
        const auto seen = stream.window(300ms, 600ms);
        check(seen.playing(), "the held sound plays when let go", seen.text());
    }
    stream.close();
    (void)lines.finish();
}

void aStartMakesAnUncontestedRestartWaitRetryEarly()
{
    StderrCapture lines;
    Stream stream;
    if (leaveACushionStreamWaiting(stream, lines, false,
            "the stream opens before START asks for an early retry")) {
        const auto began = std::chrono::steady_clock::now();
        const auto played = playsMade.load();
        check(stream.resume(), "START is accepted in the restart wait");
        check(playsMade.load() == played && !anEngineRuns(),
            "START leaves bring-up to the device's retry");
        const auto polled = stream.untilOutputPlayed(earlyRetryLimit);
        const auto elapsed = std::chrono::steady_clock::now() - began;
        check(polled < earlyRetryLimit && elapsed < earlyRetryLimit,
            "guest sound returns before the ordinary retry poll",
            std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                elapsed).count()) + " ms");
    }
    stream.close();
    (void)lines.finish();
}

/* The held pause: media the person paused keeps its queue behind a paused
 * engine once its card is confirmed paused, and the end of the hold starts the
 * engine off the device thread. The stream holds four periods of the guest's
 * and the cushion's eight. */
constexpr std::size_t heldCushion = 8;
constexpr std::size_t heldQueue = heldCushion + 4;
// A start slower than a guest's write bears.
constexpr int slowStartMilliseconds = 300;

// Steps the device thread for `span`, over a second output's stream too, and
// says how long its longest step took.
std::chrono::milliseconds stepBoth(
    Stream& first, Stream* second, std::chrono::milliseconds span)
{
    std::chrono::steady_clock::duration longest {};
    const auto deadline = std::chrono::steady_clock::now() + span;
    do {
        const auto begun = std::chrono::steady_clock::now();
        first.pump(0ms);
        if (second != nullptr)
            second->pump(0ms);
        longest = std::max(longest, std::chrono::steady_clock::now() - begun);
    } while (std::chrono::steady_clock::now() < deadline);
    return std::chrono::duration_cast<std::chrono::milliseconds>(longest);
}

void heldPauseSetUp()
{
    routeComesBack();
    otherAudioPlaying = false;
    startDelayMilliseconds = 0;
    startsToFail = 0;
    activationsToFail = 0;
    periodsScheduledTwice = 0;
    periodsRewrittenWhileHeld = 0;
}

void heldPauseEnd()
{
    check(periodsScheduledTwice == 0, "no period was given to a player twice",
        std::to_string(periodsScheduledTwice.load()) + " periods");
    check(periodsRewrittenWhileHeld == 0,
        "no buffer changed while a player held it",
        std::to_string(periodsRewrittenWhileHeld.load()) + " periods");
}

[[nodiscard]] std::shared_ptr<AudioBackground> mediaHub()
{
    auto background = std::make_shared<AudioBackground>();
    background->setMode(BackgroundMode::media);
    return background;
}

// The person's Pause, and then the guest's paused card.
void pauseAndConfirm(Stream& stream, AudioBackground& background,
    Stream* second = nullptr)
{
    stream.hold(true);
    (void)stepBoth(stream, second, 100ms);
    background.setMediaPaused(true);
    (void)stepBoth(stream, second, 300ms);
}

void aConfirmedPauseStopsTheEngineAndPlayPlaysTheRestOnce()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream other(background, uml::audio::PlaybackOutput::second);
    Stream media(background);
    check(other.open() && media.open(heldCushion),
        "a second output and a media stream start");
    (void)stepBoth(media, &other, 800ms);

    media.hold(true);
    (void)stepBoth(media, &other, 200ms);
    check(runningEngines() == 2,
        "until the card is confirmed paused both engines run");
    background->setMediaPaused(true);
    (void)stepBoth(media, &other, 300ms);
    check(runningEngines() == 1,
        "the confirmed pause pauses the held engine and no other",
        std::to_string(runningEngines()) + " running");
    const auto frozen = media.completed();
    const auto played = other.completed();
    (void)stepBoth(media, &other, 700ms);
    check(media.completed() == frozen, "no held period completes while held");
    check(other.completed() > played + 20, "the other output plays on");

    startDelayMilliseconds = slowStartMilliseconds;
    engineStartsOnDeviceThread = 0;
    const auto before = other.completed();
    media.hold(false);
    const auto longest = stepBoth(media, &other, 250ms);
    check(longest < 100ms,
        "the device thread goes on while the engine starts",
        std::to_string(longest.count()) + " ms in one step");
    check(media.completed() == frozen,
        "nothing of the held sound is consumed before the start is checked");
    check(other.completed() > before + 6, "and the other output plays on",
        std::to_string(other.completed() - before) + " periods");
    (void)stepBoth(media, &other, 1200ms);
    check(runningEngines() == 2 && engineStartsOnDeviceThread == 0,
        "the engine started off the device thread",
        std::to_string(engineStartsOnDeviceThread.load()) +
            " starts on it");
    check(media.latest() > frozen + heldQueue + 10,
        "the media plays on");
    const auto order = media.playedOnceInOrder();
    check(order.empty(), "every period was played once, in order", order);
    check(media.healthy() && other.healthy(), "neither output refused any");
    startDelayMilliseconds = 0;
    media.close();
    other.close();
    heldPauseEnd();
}

void aPauseTheGuestDoesNotConfirmKeepsTheEngine()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(800ms);

    // A Pause the guest refuses, or has not answered: Play at once.
    engineStarts = 0;
    media.hold(true);
    media.pump(400ms);
    check(anEngineRuns(), "an unconfirmed pause keeps the engine");
    media.hold(false);
    const auto resumed = media.untilOutputPlayed(1000ms);
    check(resumed < 80ms && engineStarts == 0,
        "Play before the confirmation resumes the player at once",
        std::to_string(resumed.count()) + " ms");
    // A confirmation that comes after the hold ended pauses nothing.
    background->setMediaPaused(true);
    media.pump(300ms);
    check(anEngineRuns() && engineStarts == 0 &&
            StderrCapture::count(lines.peek(), "held media is paused") == 0,
        "and no engine is paused without a hold");
    const auto order = media.playedOnceInOrder();
    check(order.empty(), "every period was played once, in order", order);
    background->setMediaPaused(false);
    media.close();
    heldPauseEnd();
}

void aSecondPauseWhileTheEngineStartsKeepsItPaused()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);
    check(!anEngineRuns(), "the engine is paused");
    const auto frozen = media.completed();

    startDelayMilliseconds = slowStartMilliseconds;
    media.hold(false);
    media.pump(60ms);
    media.hold(true);
    media.pump(700ms);
    check(media.completed() == frozen && !anEngineRuns(),
        "a second Pause during the start keeps the media where it was",
        std::to_string(media.completed() - frozen) + " periods");

    // The second Pause without a confirmation: the engine runs, the player
    // waits.
    media.hold(false);
    media.pump(60ms);
    background->setMediaPaused(false);
    media.hold(true);
    media.pump(700ms);
    check(media.completed() == frozen && anEngineRuns(),
        "unconfirmed, it leaves the player waiting on a running engine",
        std::to_string(media.completed() - frozen) + " periods");

    startDelayMilliseconds = 0;
    media.hold(false);
    media.pump(800ms);
    check(media.latest() > frozen + heldQueue + 10, "the media plays on");
    const auto order = media.playedOnceInOrder();
    check(order.empty(), "every period was played once, in order", order);
    media.close();
    heldPauseEnd();
}

void aFlushWhilePausedOrStartingPlaysOnlyWhatFollows()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);

    // A seek while paused: the guest writes the new position.
    media.flush();
    media.pump(200ms);
    check(!anEngineRuns() && media.handedIn() - media.latest() == heldQueue,
        "what follows a seek waits behind the paused engine");
    startDelayMilliseconds = slowStartMilliseconds;
    media.hold(false);
    media.pump(60ms);
    // And another track, while the engine starts.
    media.flush();
    const auto first = media.latest() + 1;
    media.pump(1200ms);
    check(queuedAtLastPlay == heldQueue,
        "the player is given the new sound and none that was dropped",
        std::to_string(queuedAtLastPlay.load()) + " periods queued at play");
    check(media.latest() > first + heldQueue + 10, "and it plays on");
    const auto order = media.playedOnceInOrder(first);
    check(order.empty(), "every new period was played once, in order", order);
    check(media.returnedOnce(), "and every dropped one came back once");
    startDelayMilliseconds = 0;
    media.close();
    heldPauseEnd();
}

void aRouteChangeKeepsThePausedQueue()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);
    const auto frozen = media.completed();

    engineStartsOnDeviceThread = 0;
    routeGoesDown();
    postEngineChanges();
    media.pump(200ms);
    routeComesBack();
    postEngineChanges();
    media.pump(400ms);
    check(!anEngineRuns() && engineStartsOnDeviceThread == 0,
        "a route change starts no engine behind a paused card");
    check(media.completed() == frozen, "and no held period comes back");
    media.hold(false);
    media.pump(1000ms);
    check(anEngineRuns() && media.latest() > frozen + heldQueue + 10,
        "Play starts the engine on the new route");
    const auto order = media.playedOnceInOrder();
    check(order.empty(), "every period was played once, in order", order);
    media.close();
    heldPauseEnd();
}

void aRouteChangeDuringTheStartIsDealtWithFirst()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);
    const auto frozen = media.completed();

    startDelayMilliseconds = slowStartMilliseconds;
    engineStarts = 0;
    engineStartsOnDeviceThread = 0;
    media.hold(false);
    media.pump(60ms);
    postEngineChanges();
    media.pump(1500ms);
    check(anEngineRuns() && engineStarts == 2 &&
            engineStartsOnDeviceThread == 0,
        "the change is handled and the engine started again, off the thread",
        std::to_string(engineStarts.load()) + " starts, " +
            std::to_string(engineStartsOnDeviceThread.load()) +
            " on the device thread");
    check(media.latest() > frozen + heldQueue + 10, "the media plays on");
    const auto order = media.playedOnceInOrder();
    check(order.empty(), "every period was played once, in order", order);
    startDelayMilliseconds = 0;
    media.close();
    heldPauseEnd();
}

void aRouteThatGoesWhileTheEngineStartsIsWaitedFor()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);

    startDelayMilliseconds = slowStartMilliseconds;
    media.hold(false);
    background->setMediaPaused(false);
    media.pump(60ms);
    routeGoesDown();
    media.pump(800ms);
    check(!anEngineRuns() &&
            StderrCapture::count(
                lines.peek(), "the output route is not available") == 1,
        "the stream waits muted for the route");
    startDelayMilliseconds = 0;
    routeComesBack();
    postEngineChanges();
    const auto resumed = media.untilOutputPlayed(recoveryLimit);
    check(resumed < recoveryLimit && anEngineRuns(),
        "and the media plays when the route is back",
        std::to_string(resumed.count()) + " ms");
    check(media.returnedOnce() && media.healthy(),
        "each period came back once");
    media.close();
    heldPauseEnd();
}

void anInterruptionWhileTheEngineStartsLeavesItStopped()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);

    startDelayMilliseconds = slowStartMilliseconds;
    media.hold(false);
    media.pump(60ms);
    postInterruptionBegan();
    media.pump(800ms);
    check(!anEngineRuns(),
        "the output the thread started does not play over the interrupter");
    check(StderrCapture::count(lines.peek(), "Audio muted: another app") == 1,
        "the interruption mutes the stream");
    startDelayMilliseconds = 0;
    postInterruptionEnded(true);
    const auto resumed = media.untilOutputPlayed(recoveryLimit);
    check(resumed < recoveryLimit && anEngineRuns(),
        "and the media plays when the interrupter lets go",
        std::to_string(resumed.count()) + " ms");
    check(media.returnedOnce() && media.healthy(),
        "each period came back once");
    media.close();
    heldPauseEnd();
}

void aStreamTornDownWhileTheEngineStartsReturnsItsPeriodsOnce()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);
    startDelayMilliseconds = slowStartMilliseconds;

    // A STOP and START, with another track's periods handed in while the
    // thread has the player.
    media.hold(false);
    media.pump(60ms);
    media.flush();
    const auto first = media.latest() + 1;
    media.pump(30ms);
    media.pause();
    check(media.resume(), "the stopped stream starts again");
    media.pump(1000ms);
    check(media.latest() > first + heldQueue + 10,
        "the periods handed in while the thread ran are played");
    auto order = media.playedOnceInOrder(first);
    check(order.empty(), "once each, in order", order);

    // A RELEASE while the thread has the player.
    pauseAndConfirm(media, *background);
    media.hold(false);
    media.pump(60ms);
    media.close();
    check(media.returnedOnce() && media.latest() == media.handedIn(),
        "a release returns every period once",
        std::to_string(media.latest()) + " of " +
            std::to_string(media.handedIn()));
    media.pump(700ms);
    check(!anEngineRuns(), "and leaves no engine running");

    // A reset of the device while the thread has the player.
    check(media.open(heldCushion), "the guest opens the stream again");
    startDelayMilliseconds = 0;
    media.pump(600ms);
    pauseAndConfirm(media, *background);
    startDelayMilliseconds = slowStartMilliseconds;
    media.hold(false);
    media.pump(60ms);
    media.reset();
    check(!anEngineRuns(), "a reset leaves no engine running");
    startDelayMilliseconds = 0;
    check(media.open(heldCushion), "and the stream can be opened again");
    media.forgetFailures();
    const auto after = media.untilOutputPlayed(recoveryLimit);
    check(after < recoveryLimit && media.healthy(), "and plays");
    media.close();
    heldPauseEnd();
}

void aQuiescedGuestKeepsThePausedMediaStopped()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);
    media.markAhead();
    const auto frozen = media.completed();

    // Play, and the guest is quiesced while the engine starts.
    startDelayMilliseconds = slowStartMilliseconds;
    auto gone = deactivations.load();
    const auto plays = playsMade.load();
    media.hold(false);
    media.pump(60ms);
    check(background->beginHold(), "the host's hold begins");
    media.pump(800ms);
    check(!anEngineRuns() && deactivations.load() == gone + 1,
        "the started output stops and the session goes back");
    check(playsMade == plays, "and nothing was played to the quiesced guest");
    check(media.completed() == frozen, "the cushion's sound is kept");
    startDelayMilliseconds = 0;
    background->endHold();
    media.pump(1000ms);
    check(anEngineRuns() && media.latest() > frozen + heldQueue + 10,
        "and plays after the hold");
    auto order = media.playedOnceInOrder();
    check(order.empty(), "once each, in order", order);

    // The guest is quiesced and woken while the media stays paused: nothing
    // starts until Play.
    background->setMediaPaused(false);
    media.pump(200ms);
    pauseAndConfirm(media, *background);
    media.markAhead();
    const auto kept = media.completed();
    check(background->beginHold(), "the host's hold begins again");
    media.pump(400ms);
    engineStartsOnDeviceThread = 0;
    background->endHold();
    media.pump(600ms);
    check(!anEngineRuns() && engineStartsOnDeviceThread == 0,
        "the wake leaves the paused engine paused",
        std::to_string(engineStartsOnDeviceThread.load()) + " starts");
    check(media.completed() == kept, "and the sound where it was");
    media.hold(false);
    media.pump(1000ms);
    check(anEngineRuns() && media.latest() > kept + heldQueue + 10,
        "Play starts it");
    order = media.playedOnceInOrder();
    check(order.empty(), "once each, in order", order);

    // Play while quiesced.
    background->setMediaPaused(false);
    media.pump(200ms);
    pauseAndConfirm(media, *background);
    media.markAhead();
    check(background->beginHold(), "the host's hold begins a third time");
    media.pump(400ms);
    const auto quiet = media.completed();
    media.hold(false);
    media.pump(400ms);
    check(!anEngineRuns() && media.completed() == quiet,
        "Play under the hold starts nothing");
    background->endHold();
    media.pump(1000ms);
    check(anEngineRuns() && media.latest() > quiet + heldQueue + 10,
        "and plays after it");
    order = media.playedOnceInOrder();
    check(order.empty(), "once each, in order", order);
    background->setMediaPaused(false);
    media.close();
    heldPauseEnd();
}

void silenceBehindAPausedCardRestsNoQueueAway()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);

    // A guest that writes silence and seeks behind its paused card: more
    // silence than the output rests after, with nothing consumed.
    media.silence(true);
    media.flush();
    media.pump(100ms);
    media.flush();
    const auto first = media.latest() + 1;
    media.pump(700ms);
    check(media.latest() == first - 1 &&
            media.handedIn() - media.latest() == heldQueue,
        "the queue behind the paused engine is kept",
        std::to_string(media.latest() - (first - 1)) + " periods completed");
    check(StderrCapture::count(lines.peek(), "media session is paused") == 0,
        "and no rest takes it over");
    media.silence(false);
    media.hold(false);
    background->setMediaPaused(false);
    media.pump(1000ms);
    check(anEngineRuns() && media.latest() > first + heldQueue + 10,
        "Play plays it");
    const auto order = media.playedOnceInOrder(first);
    check(order.empty(), "once each, in order", order);
    media.close();
    heldPauseEnd();
}

// An interruption that arrives while a restart from the rest is under way
// mutes it, and the figures say so: only the restart itself says nothing.
void theFiguresSayInterruptedWhenARestartIsInterrupted()
{
    namespace platform = uml::platform;
    heldPauseSetUp();
    const auto background = mediaHub();
    Stream stream(background);
    check(stream.open(), "the media stream starts");
    stream.pump(600ms);
    background->setMediaPaused(true);
    stream.silence(true);
    stream.pump(1000ms);
    check(!anEngineRuns(), "the output rests behind the paused card");

    insideHeldActivation = false;
    letHeldActivationGo = false;
    holdNextActivation = true;
    background->setMediaPaused(false);
    const auto limit = std::chrono::steady_clock::now() + 3s;
    while (!insideHeldActivation.load() &&
        std::chrono::steady_clock::now() < limit)
        stream.pump(20ms);
    check(insideHeldActivation.load() &&
            platform::soundFigures().outputs[0].state ==
                platform::SoundOutput::playing,
        "the restart is under way and says nothing");
    otherAudioPlaying = true;
    postInterruptionBegan();
    stream.pump(200ms);
    check(platform::soundFigures().outputs[0].state ==
            platform::SoundOutput::interrupted,
        "an interruption during it is said");
    letHeldActivationGo = true;
    stream.pump(600ms);
    check(platform::soundFigures().outputs[0].state ==
            platform::SoundOutput::interrupted,
        "and it stays said after the restart gave up");
    stream.close();
    otherAudioPlaying = false;
    heldPauseEnd();
}

// A route change that comes while the output holds no session, as the one the
// session's own category change posts once a recording has ended, prepares
// nothing: preparing may activate the session, which nothing would then give
// back.
void aRouteChangeWithoutTheSessionPreparesNothing()
{
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the stream opens");
    (void)stream.window(300ms, 600ms);
    const auto gone = deactivations.load();
    stream.close();
    stream.settleRelease();
    check(deactivations.load() == gone + 1, "the session is given back");

    const auto prepared = enginePrepares.load();
    const auto taken = activations.load();
    const auto starts = engineStarts.load();
    [[NSNotificationCenter defaultCenter]
        postNotificationName:AVAudioSessionRouteChangeNotification
                      object:[AVAudioSession sharedInstance]];
    stream.idle(500ms);
    check(enginePrepares.load() == prepared && activations.load() == taken &&
            engineStarts.load() == starts,
        "a route change with no session held prepares and starts nothing",
        std::to_string(enginePrepares.load() - prepared) + " prepares, " +
            std::to_string(activations.load() - taken) + " activations, " +
            std::to_string(engineStarts.load() - starts) + " starts");
    check(stream.recover(), "the guest starts its stream again");
    auto seen = stream.window(300ms, 600ms);
    check(seen.playing(), "and it plays", seen.text());
    stream.close();
}

// Nothing these programs play is heard, and the render path runs all the same:
// the player renders what the hook left of the guest's periods, which is
// silence, into a mixer whose output gain is zero (silent_output.hpp).
void theOutputRendersAndSendsOutSilence()
{
    routeComesBack();
    otherAudioPlaying = false;
    Stream stream;
    check(stream.open(), "the output opens");
    (void)stream.window(300ms, 300ms);
    AVAudioEngine* engine = nil;
    {
        const std::lock_guard guard(enginesLock);
        for (AVAudioEngine* each in engines.allObjects) {
            if (each.isRunning)
                engine = each;
        }
    }
    AVAudioPlayerNode* player = nil;
    for (AVAudioNode* node in engine.attachedNodes) {
        if ([node isKindOfClass:[AVAudioPlayerNode class]])
            player = static_cast<AVAudioPlayerNode*>(node);
    }
    check(player != nil, "the running engine has the stream's player");
    if (player == nil) {
        stream.close();
        return;
    }
    static std::atomic<std::uint64_t> rendered {};
    static std::atomic<bool> soundSeen {};
    rendered = 0;
    soundSeen = false;
    // iOS 27 deprecates this call; the floor has no other.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [player installTapOnBus:0
                 bufferSize:1024
                     format:nil
                      block:^(AVAudioPCMBuffer* buffer, AVAudioTime*) {
                        rendered += buffer.frameLength;
                        const AudioBufferList* const list = buffer.audioBufferList;
                        for (UInt32 index = 0; index < list->mNumberBuffers;
                             ++index) {
                            const auto* const bytes = static_cast<const std::uint8_t*>(
                                list->mBuffers[index].mData);
                            if (std::any_of(bytes,
                                    bytes + list->mBuffers[index].mDataByteSize,
                                    [](std::uint8_t byte) { return byte != 0; }))
                                soundSeen = true;
                        }
                      }];
#pragma clang diagnostic pop
    (void)stream.window(600ms, 300ms);
    [player removeTapOnBus:0];
    check(rendered.load() > 0, "the player renders",
        std::to_string(rendered.load()) + " frames");
    check(!soundSeen.load() && engine.mainMixerNode.outputVolume == 0.0F,
        "and nothing audible leaves it: silent periods into a silent mixer");
    stream.close();
}

// The device's stream over the sink: the host's buffer is kept through the
// guest's STOP and RELEASE, and the next stream goes on behind it.
void aGuestThatReleasesBehindItsPausedCardPlaysOnAtPlay()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    background->setCushion(600);
    DeviceGuest guest(3600, background);
    check(guest.open(), "the guest's media stream starts");
    guest.pump(1500ms);
    background->setPlaybackHeld(true);
    guest.pump(100ms);
    background->setMediaPaused(true);
    guest.pump(400ms);
    check(!anEngineRuns(), "the confirmed pause pauses the engine");

    engineStartsOnDeviceThread = 0;
    guest.close();
    check(guest.open(), "the guest's next stream opens behind the held sound");
    guest.pump(500ms);
    check(!anEngineRuns() && engineStartsOnDeviceThread == 0,
        "and starts no engine before Play",
        std::to_string(engineStartsOnDeviceThread.load()) + " starts");

    startDelayMilliseconds = slowStartMilliseconds;
    background->setPlaybackHeld(false);
    background->setMediaPaused(false);
    const auto seen = guest.window(1500ms, 1500ms);
    check(anEngineRuns() && seen.playing() && engineStartsOnDeviceThread == 0,
        "Play starts the engine off the device thread, and it plays",
        seen.text());
    check(StderrCapture::count(lines.peek(), "kept sound handed to") == 1,
        "the kept sound went to the new stream");
    check(guest.errors() == 0, "and the guest saw no error");
    startDelayMilliseconds = 0;
    guest.close();
    background->setCushion(0);
    heldPauseEnd();
}

void aStartThatFailsAtTheEndOfTheHoldIsRecovered()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    for (const bool session : {false, true}) {
        pauseAndConfirm(media, *background);
        check(!anEngineRuns(), "the engine is paused");
        if (session)
            activationsToFail = 1;
        else
            startsToFail = 2;
        media.hold(false);
        background->setMediaPaused(false);
        const auto recovered = media.untilOutputPlayed(recoveryLimit);
        // Not on the next turn: a failed start waits muted for its poll.
        check(recovered >= 900ms && recovered < recoveryLimit &&
                anEngineRuns(),
            session ? "a refused session is asked for again at the poll"
                    : "an engine that would not start is tried again at the "
                      "poll",
            std::to_string(recovered.count()) + " ms");
        check(startsToFail == 0 && activationsToFail == 0 &&
                media.returnedOnce(),
            "and each period came back once");
    }
    media.close();
    heldPauseEnd();
}

// The host holds the guest and the system interrupts, and the host's hold ends
// before the start's thread is done: no turn of the device thread saw an output
// that it could mute.
void aPauseAndAnInterruptionThatPassDuringTheStartLeaveItMuted(bool fails)
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);
    const auto frozen = media.completed();

    startDelayMilliseconds = 3 * slowStartMilliseconds;
    startsToFail = fails ? 2 : 0;
    engineStartsOnDeviceThread = 0;
    media.hold(false);
    background->setMediaPaused(false);
    media.pump(60ms);
    check(background->beginHold(), "the host's hold begins");
    media.pump(60ms);
    postInterruptionBegan();
    media.pump(60ms);
    background->endHold();
    media.pump(60ms);
    // The paused mode refused what the guest wrote under it.
    media.forgetFailures();
    media.pump(fails ? 2400ms : 1500ms);
    startDelayMilliseconds = 0;
    check(StderrCapture::count(lines.peek(), "Audio muted: another app") == 1 &&
            media.completed() > frozen + 4,
        "the interrupted stream is muted and its clock goes on",
        std::to_string(media.completed() - frozen) + " periods");
    check(!anEngineRuns(), "and nothing plays over the interrupter");
    postInterruptionEnded(true);
    const auto resumed = media.untilOutputPlayed(recoveryLimit);
    check(resumed < recoveryLimit && anEngineRuns(),
        "and the media plays when the interrupter lets go",
        std::to_string(resumed.count()) + " ms");
    check(media.returnedOnce() && media.healthy() &&
            engineStartsOnDeviceThread == 0,
        "each period came back once, with no start on the device thread");
    media.close();
    heldPauseEnd();
}

void aPauseAndAnInterruptionThatPassLeaveTheStartedOutputMuted()
{
    aPauseAndAnInterruptionThatPassDuringTheStartLeaveItMuted(false);
}

void aPauseAndAnInterruptionThatPassLeaveTheFailedOutputMuted()
{
    aPauseAndAnInterruptionThatPassDuringTheStartLeaveItMuted(true);
}

// The system says without advice that the interruption is over while that
// thread is still at work. The output plays nothing then, so the end is not
// used up: coming to front takes the session from an app that keeps playing.
void anEndHeardWhileTheEngineStartsCountsInFront()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);

    startDelayMilliseconds = 3 * slowStartMilliseconds;
    media.hold(false);
    background->setMediaPaused(false);
    media.pump(60ms);
    check(background->beginHold(), "the host's hold begins");
    media.pump(60ms);
    postInterruptionBegan();
    media.pump(60ms);
    otherAudioPlaying = true;
    postInterruptionEnded(false);
    background->endHold();
    media.pump(60ms);
    // The paused mode refused what the guest wrote under it.
    media.forgetFailures();
    media.pump(1500ms);
    startDelayMilliseconds = 0;
    check(StderrCapture::count(lines.peek(), "Audio muted: another app") == 1 &&
            !anEngineRuns(),
        "the other app keeps the session");
    background->setMode(BackgroundMode::front);
    const auto taken = media.untilOutputPlayed(recoveryLimit);
    check(taken < recoveryLimit && anEngineRuns(), "coming to front takes it",
        std::to_string(taken.count()) + " ms");
    check(media.returnedOnce() && media.healthy(),
        "each period came back once");
    media.close();
    otherAudioPlaying = false;
    heldPauseEnd();
}

// The same, and the guest stops the stream before the device thread has
// turned again: the stop settles the start, whose thread has started the
// engine, and finds an interruption that no turn saw a stream to mute. The
// engine of a stopped stream waits behind the interrupter, paused.
void aStopThatSettlesAStartDuringAnInterruptionLeavesTheEnginePaused()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);
    const auto frozen = media.completed();

    startDelayMilliseconds = 3 * slowStartMilliseconds;
    engineStartsOnDeviceThread = 0;
    media.hold(false);
    background->setMediaPaused(false);
    media.pump(60ms);
    check(background->beginHold(), "the host's hold begins");
    media.pump(60ms);
    postInterruptionBegan();
    media.pump(60ms);
    background->endHold();
    media.pause();
    startDelayMilliseconds = 0;
    check(!anEngineRuns(),
        "the stop leaves no engine running over the interrupter",
        std::to_string(runningEngines()) + " running");

    // The paused mode refused what the guest wrote under it.
    media.forgetFailures();
    postInterruptionEnded(true);
    check(media.resume(), "the guest starts the stream again");
    const auto resumed = media.untilOutputPlayed(recoveryLimit);
    media.pump(500ms);
    check(resumed < recoveryLimit && anEngineRuns() &&
            media.latest() > frozen + 4,
        "and the media plays when the interrupter lets go",
        std::to_string(resumed.count()) + " ms, " +
            std::to_string(media.latest() - frozen) + " periods");
    // The guest's own start is the one start on the device thread.
    check(media.returnedOnce() && media.healthy() &&
            engineStartsOnDeviceThread == 1,
        "each period came back once, and only the guest's start ran on the "
        "device thread",
        std::to_string(engineStartsOnDeviceThread.load()) + " starts");
    media.close();
    heldPauseEnd();
}

// A change of configuration that is read with a Pause: the queue is held
// media's, whether the Pause came again during a start, was just confirmed, or
// is not confirmed at all, and whether the guest's stream runs or stopped.
void aChangeUnderAKeptQueueStartsNothing()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    enum class Arrival {
        secondPause,
        unconfirmedSecondPause,
        confirmation,
        unconfirmedPause,
        stoppedPause,
    };
    for (const auto arrival : {Arrival::secondPause,
             Arrival::unconfirmedSecondPause, Arrival::confirmation,
             Arrival::unconfirmedPause, Arrival::stoppedPause}) {
        const std::string name = arrival == Arrival::secondPause
            ? "a second Pause"
            : arrival == Arrival::unconfirmedSecondPause
            ? "an unconfirmed second Pause"
            : arrival == Arrival::confirmation ? "a confirmation"
            : arrival == Arrival::unconfirmedPause ? "an unconfirmed Pause"
                                                   : "a STOP behind a Pause";
        if (arrival == Arrival::confirmation ||
            arrival == Arrival::unconfirmedPause ||
            arrival == Arrival::stoppedPause) {
            media.hold(true);
            media.pump(200ms);
            if (arrival == Arrival::stoppedPause)
                media.pause();
        } else {
            pauseAndConfirm(media, *background);
            startDelayMilliseconds = slowStartMilliseconds;
            media.hold(false);
            media.pump(60ms);
            if (arrival == Arrival::unconfirmedSecondPause)
                background->setMediaPaused(false);
            media.hold(true);
        }
        engineStartsOnDeviceThread = 0;
        const auto kept = media.completed();
        if (arrival == Arrival::confirmation)
            background->setMediaPaused(true);
        postEngineChanges();
        media.pump(800ms);
        startDelayMilliseconds = 0;
        check(media.completed() == kept && media.healthy(),
            (name + " with a change: no held period comes back").c_str(),
            std::to_string(media.completed() - kept) + " periods");
        check(engineStartsOnDeviceThread == 0,
            (name + " with a change: no start on the device thread").c_str(),
            std::to_string(engineStartsOnDeviceThread.load()) + " starts");
        media.hold(false);
        background->setMediaPaused(false);
        if (arrival == Arrival::stoppedPause) {
            media.pump(200ms);
            check(media.resume(), "the guest starts the stopped stream");
        }
        media.pump(900ms);
        check(anEngineRuns() && media.latest() > kept + heldQueue + 10 &&
                engineStartsOnDeviceThread == 0,
            (name + " with a change: Play plays it").c_str(),
            std::to_string(engineStartsOnDeviceThread.load()) + " starts");
        const auto order = media.playedOnceInOrder();
        check(order.empty(), "every period was played once, in order", order);
    }
    media.close();
    heldPauseEnd();
}

// A route that keeps changing while the engine starts: each change is followed
// by another start, up to three, and then the stream waits for the route.
void changesDuringEveryStartEndInAWaitForTheRoute()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);

    // Play, with a change during each of the first `changes` starts.
    const auto playThrough = [&](int changes) {
        pauseAndConfirm(media, *background);
        startDelayMilliseconds = slowStartMilliseconds;
        engineStarts = 0;
        engineStartsOnDeviceThread = 0;
        const auto frozen = media.completed();
        media.hold(false);
        background->setMediaPaused(false);
        for (std::uint64_t start = 1;
             start <= static_cast<std::uint64_t>(changes); ++start) {
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while (engineStarts.load() < start &&
                std::chrono::steady_clock::now() < deadline)
                media.pump(0ms);
            media.pump(30ms);
            postEngineChanges();
        }
        startDelayMilliseconds = 0;
        media.pump(1500ms);
        const auto name = std::to_string(changes) + " changes";
        check(anEngineRuns() && media.latest() > frozen + heldQueue + 10 &&
                media.returnedOnce() && media.healthy(),
            (name + ": the media plays on").c_str(),
            std::to_string(media.latest() - frozen) + " periods");
        check(engineStartsOnDeviceThread == 0,
            (name + ": no start on the device thread").c_str(),
            std::to_string(engineStartsOnDeviceThread.load()) + " of " +
                std::to_string(engineStarts.load()) + " starts");
    };
    const auto waits = [&lines] {
        return StderrCapture::count(
            lines.peek(), "the output route is not available");
    };
    playThrough(0);
    // The count begins again with each Pause: this one has its three starts.
    playThrough(2);
    check(waits() == 0, "two changes are followed without a wait");
    playThrough(3);
    check(waits() == 1, "after the third change the stream waits for the route",
        std::to_string(waits()) + " waits");
    media.close();
    heldPauseEnd();
}

// An engine that would not start, behind media that is paused again, leaves
// nothing to recover: the queue waits for the next Play.
void aStartThatFailsBehindASecondPauseKeepsTheQueue()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    enum class Pause { confirmed, unconfirmed, stopped };
    // With the cushion's slots a failed start waits for the output; without
    // them it fails the output for good.
    for (const std::size_t cushion : {heldCushion, std::size_t {}}) {
        Stream media(background);
        check(media.open(cushion), "a media stream starts");
        media.pump(600ms);
        for (const auto pause :
            {Pause::confirmed, Pause::unconfirmed, Pause::stopped}) {
            const std::string name =
                std::string(pause == Pause::confirmed ? "a second Pause"
                        : pause == Pause::unconfirmed
                        ? "an unconfirmed second Pause"
                        : "a second Pause and a STOP") +
                (cushion != 0 ? "" : " without a cushion");
            pauseAndConfirm(media, *background);
            const auto recoveries =
                StderrCapture::count(lines.peek(), "would not restart");
            engineStarts = 0;
            startsToFail = 2;
            startDelayMilliseconds = slowStartMilliseconds / 2;
            media.hold(false);
            media.pump(60ms);
            if (pause == Pause::unconfirmed)
                background->setMediaPaused(false);
            media.hold(true);
            const auto kept = media.completed();
            if (pause == Pause::stopped)
                media.pause();
            media.pump(1500ms);
            startDelayMilliseconds = 0;
            check(startsToFail == 0 && engineStarts == 2 && !anEngineRuns(),
                (name + ": the engine that would not start is left alone")
                    .c_str(),
                std::to_string(engineStarts.load()) + " starts");
            check(media.completed() == kept && media.healthy() &&
                    StderrCapture::count(lines.peek(), "would not restart") ==
                        recoveries,
                (name + ": nothing recovers behind the paused media").c_str(),
                std::to_string(media.completed() - kept) + " periods");
            if (pause == Pause::stopped) {
                engineStartsOnDeviceThread = 0;
                check(media.resume(), "the stopped stream starts again");
                media.pump(300ms);
                check(engineStartsOnDeviceThread == 0 && !anEngineRuns(),
                    (name + ": the guest's START starts no engine").c_str(),
                    std::to_string(engineStartsOnDeviceThread.load()) +
                        " starts");
            }
            media.hold(false);
            background->setMediaPaused(false);
            const auto resumed = media.untilOutputPlayed(recoveryLimit);
            media.pump(500ms);
            check(resumed < recoveryLimit && anEngineRuns() &&
                    media.latest() > kept + 10 &&
                    media.returnedOnce() && media.healthy(),
                (name + ": the next Play plays it").c_str(),
                std::to_string(resumed.count()) + " ms");
        }
        background->setMediaPaused(false);
        media.close();
    }
    heldPauseEnd();
}

// Slots that a seek frees while the start's thread has the player: that player
// still holds their buffers, so what the guest writes next goes elsewhere
// (heldPauseEnd checks that no held buffer changed).
void aSeekDuringTheStartLeavesTheHeldBuffersAlone()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    pauseAndConfirm(media, *background);

    startDelayMilliseconds = slowStartMilliseconds;
    media.hold(false);
    background->setMediaPaused(false);
    media.pump(60ms);
    media.flush();
    const auto first = media.latest() + 1;
    media.pump(1200ms);
    startDelayMilliseconds = 0;
    check(media.latest() > first + heldQueue + 10 && media.returnedOnce(),
        "what follows the seek plays");
    media.close();
    heldPauseEnd();
}

// A start that was overtaken is no restart to report, so that a later return of
// the output does not log it.
void aStartThatWasNotPlayedReportsNoRestart()
{
    heldPauseSetUp();
    StderrCapture lines;
    const auto background = mediaHub();
    Stream media(background);
    check(media.open(heldCushion), "a media stream starts");
    media.pump(600ms);
    for (const bool interrupted : {false, true}) {
        const std::string name = interrupted
            ? "an interruption"
            : "an unconfirmed second Pause";
        pauseAndConfirm(media, *background);
        const auto reports =
            StderrCapture::count(lines.peek(), "Audio engine restarted");
        startDelayMilliseconds = slowStartMilliseconds;
        media.hold(false);
        background->setMediaPaused(false);
        media.pump(60ms);
        if (interrupted)
            postInterruptionBegan();
        else
            media.hold(true);
        media.pump(800ms);
        startDelayMilliseconds = 0;
        if (interrupted) {
            postInterruptionEnded(true);
        } else {
            media.hold(false);
            media.pump(300ms);
            postInterruptionBegan();
            media.pump(300ms);
            postInterruptionEnded(true);
        }
        const auto resumed = media.untilOutputPlayed(recoveryLimit);
        media.pump(300ms);
        check(resumed < recoveryLimit &&
                StderrCapture::count(
                    lines.peek(), "Audio engine restarted") == reports,
            (name + " overtakes the start: no restart is reported").c_str(),
            std::to_string(
                StderrCapture::count(lines.peek(), "Audio engine restarted") -
                reports) + " reports");
    }
    media.close();
    heldPauseEnd();
}

// What can happen while the start's thread has the engine.
struct DuringTheStart final {
    const char* name;
    void (*happens)(Stream&, AudioBackground&);
    // Faults the start meets.
    int startsToFail {};
    int activationsToFail {};
    // Starts on the device thread that are not the held pause's own: the mode's
    // restart when the host's hold ends.
    std::uint64_t ownStarts {};
    // The row puts the output in the paused mode, which refuses what the guest
    // writes under it.
    bool refuses {};
    // The row leaves the media held behind a paused card.
    bool staysPaused {};
    // The row stops the guest's stream, which the guest starts again.
    bool stopped {};
};

// Every event against a start under way. Whatever came, everything is then let
// go, and the media plays on, each period back once and none refused, with no
// start of the held pause's on the device thread.
void aStartUnderWayMeetsEveryEvent()
{
    static const DuringTheStart rows[] = {
        {"nothing", [](Stream&, AudioBackground&) {}},
        {"a second Pause",
            [](Stream& media, AudioBackground& background) {
                background.setMediaPaused(true);
                media.hold(true);
            },
            0, 0, 0, false, true},
        {"an unconfirmed second Pause",
            [](Stream& media, AudioBackground& background) {
                background.setMediaPaused(false);
                media.hold(true);
            }},
        {"a change",
            [](Stream&, AudioBackground&) { postEngineChanges(); }},
        {"a second Pause and a change",
            [](Stream& media, AudioBackground& background) {
                background.setMediaPaused(true);
                media.hold(true);
                postEngineChanges();
            },
            0, 0, 0, false, true},
        {"an unconfirmed second Pause and a change",
            [](Stream& media, AudioBackground& background) {
                background.setMediaPaused(false);
                media.hold(true);
                postEngineChanges();
            }},
        {"a seek",
            [](Stream& media, AudioBackground&) { media.flush(); }},
        {"an interruption",
            [](Stream&, AudioBackground&) { postInterruptionBegan(); }},
        {"an interruption that passes",
            [](Stream& media, AudioBackground&) {
                postInterruptionBegan();
                media.pump(40ms);
                postInterruptionEnded(true);
            }},
        {"a second Pause and a STOP",
            [](Stream& media, AudioBackground& background) {
                background.setMediaPaused(true);
                media.hold(true);
                media.pause();
            },
            0, 0, 0, false, true, true},
        {"a host hold",
            [](Stream&, AudioBackground& background) {
                (void)background.beginHold();
            },
            0, 0, 1, true},
        {"a host hold and an interruption that pass",
            [](Stream& media, AudioBackground& background) {
                (void)background.beginHold();
                media.pump(40ms);
                postInterruptionBegan();
                media.pump(40ms);
                background.endHold();
            },
            0, 0, 0, true},
        {"the route going",
            [](Stream&, AudioBackground&) { routeGoesDown(); }},
        {"a STOP and a START",
            [](Stream& media, AudioBackground&) {
                media.pause();
                (void)media.resume();
            }},
        {"a failed start", [](Stream&, AudioBackground&) {}, 2},
        {"a failed start and a second Pause",
            [](Stream& media, AudioBackground&) { media.hold(true); }, 2},
        {"a refused session", [](Stream&, AudioBackground&) {}, 0, 1},
    };
    for (const auto& row : rows) {
        heldPauseSetUp();
        StderrCapture lines;
        const auto background = mediaHub();
        Stream media(background);
        const std::string name = row.name;
        if (!media.open(heldCushion)) {
            check(false, (name + ": a media stream starts").c_str());
            continue;
        }
        media.pump(500ms);
        pauseAndConfirm(media, *background);
        const auto frozen = media.completed();

        startDelayMilliseconds = slowStartMilliseconds;
        startsToFail = row.startsToFail;
        activationsToFail = row.activationsToFail;
        engineStartsOnDeviceThread = 0;
        media.hold(false);
        background->setMediaPaused(false);
        media.pump(60ms);
        row.happens(media, *background);
        media.pump(800ms);
        if (row.staysPaused)
            check(!anEngineRuns(),
                (name + ": the engine stays paused with the media").c_str());

        startDelayMilliseconds = 0;
        const bool routeWasDown = routeDown.load();
        routeComesBack();
        if (routeWasDown)
            postEngineChanges();
        postInterruptionEnded(true);
        background->endHold();
        media.hold(false);
        background->setMediaPaused(false);
        if (row.stopped)
            (void)media.resume();
        const auto resumed = media.untilOutputPlayed(recoveryLimit);
        media.pump(500ms);
        check(resumed < recoveryLimit && anEngineRuns() &&
                media.latest() > frozen + heldQueue + 10,
            (name + ": the media plays on").c_str(),
            std::to_string(resumed.count()) + " ms, " +
                std::to_string(media.latest() - frozen) + " periods");
        check(media.returnedOnce() && (row.refuses || media.healthy()),
            (name + ": each period came back once, none refused").c_str());
        check(engineStartsOnDeviceThread == row.ownStarts,
            (name + ": no start of the held pause's on the device thread")
                .c_str(),
            std::to_string(engineStartsOnDeviceThread.load()) + " starts");
        media.close();
        heldPauseEnd();
    }
}

[[nodiscard]] bool sessionMixes()
{
    return ([AVAudioSession sharedInstance].categoryOptions &
               AVAudioSessionCategoryOptionMixWithOthers) != 0;
}

/* With the level on in front, the output's category mixes: an interruption
 * mutes and an advised end resumes it as without; behind the screen, in the
 * media mode, it does not mix. */
void theOutputMixesWithTheLevelInFront()
{
    using uml::audio::BackgroundMode;
    using uml::audio::OutputMix;
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Stream stream(background);
    check(stream.open(), "the stream opens");
    auto seen = stream.window(300ms, 1000ms);
    check(seen.playing() && !sessionMixes(), "the stream plays, not mixing",
        seen.text());

    background->setOutputMix(OutputMix::on);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing() && sessionMixes(),
        "the level makes the playing session mix", seen.text());

    const auto mark = activations.load();
    // Another app plays: the mute's poll does not take the session back.
    otherAudioPlaying = true;
    postInterruptionBegan();
    seen = stream.window(400ms, 1500ms);
    check(seen.muted(), "an interruption stops a mixing stream as another",
        seen.text());
    otherAudioPlaying = false;
    postInterruptionEnded(true);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing() && activations.load() == mark + 1 && sessionMixes(),
        "and an advised end resumes it, mixing", seen.text());

    background->setMode(BackgroundMode::media);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing() && !sessionMixes(),
        "behind the screen the media mode does not mix", seen.text());
    background->setMode(BackgroundMode::front);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing() && sessionMixes(), "and in front it mixes again",
        seen.text());

    const auto held = activations.load();
    background->setOutputMix(OutputMix::off);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing() && sessionMixes(),
        "the level's end waits for the output's next start", seen.text());
    background->setOutputMix(OutputMix::offNow);
    seen = stream.window(400ms, 1500ms);
    check(seen.playing() && !sessionMixes() && activations.load() == held,
        "an end asked at once reaches the playing stream, with no activation",
        seen.text());
    check(stream.healthy(), "no period failed");
    stream.close();
    (void)uml::audio::session::mixPlayback(false, false);
}

/* A level the sink could not give, while another output's activation held the
 * session, is given at a later look. */
void aLevelTheSessionWasTooBusyForIsGivenLater()
{
    using uml::audio::OutputMix;
    using uml::audio::session::Client;
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Stream stream(background);
    check(stream.open(), "the stream opens");
    auto seen = stream.window(300ms, 1000ms);
    check(seen.playing() && !sessionMixes(), "the stream plays, not mixing",
        seen.text());

    insideHeldActivation = false;
    letHeldActivationGo = false;
    holdNextActivation = true;
    std::thread other([] {
        (void)uml::audio::session::acquire(Client::playbackSecond, {});
    });
    const auto begun = std::chrono::steady_clock::now();
    while (!insideHeldActivation.load() &&
        std::chrono::steady_clock::now() - begun < 5s)
        std::this_thread::sleep_for(1ms);
    check(insideHeldActivation.load(),
        "another output's activation is in progress");
    background->setOutputMix(OutputMix::on);
    seen = stream.window(300ms, 1000ms);
    check(seen.playing() && !sessionMixes(),
        "the stream plays on, and the category is not changed yet", seen.text());
    letHeldActivationGo = true;
    other.join();
    seen = stream.window(400ms, 1500ms);
    check(seen.playing() && sessionMixes(),
        "the level reaches the session at a later look", seen.text());
    uml::audio::session::release(Client::playbackSecond);
    stream.close();
    (void)uml::audio::session::mixPlayback(false, false);
}

/* With the level on, another app that plays is no reason to stay muted when
 * the route goes and returns: the output mixes with its sound. */
void aMixingOutputReturnsToItsRouteWhileAnotherAppPlays()
{
    using uml::audio::OutputMix;
    routeComesBack();
    otherAudioPlaying = false;
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    background->setOutputMix(OutputMix::on);
    Stream stream(background);
    check(stream.open(), "the stream opens");
    auto seen = stream.window(400ms, 1500ms);
    check(seen.playing() && sessionMixes(), "the stream plays, mixing",
        seen.text());

    otherAudioPlaying = true;
    routeGoesDown();
    postEngineChanges();
    seen = stream.window(300ms, 1500ms);
    check(seen.muted(), "a route that goes mutes it", seen.text());
    routeComesBack();
    const auto taken = stream.untilPlayed(recoveryLimit + 500ms);
    check(taken < recoveryLimit + 500ms && sessionMixes(),
        "and the route's return brings it back, mixing",
        std::to_string(taken.count()) + " ms");
    check(stream.healthy(), "with no period failed");
    stream.close();
    otherAudioPlaying = false;
    (void)uml::audio::session::mixPlayback(false, false);
}

int main(int argc, char** argv)
{
    struct Test {
        const char* name;
        void (*run)();
    };
    static const Test tests[] = {
        {"firstOutputOfTheProcessComesUp", firstOutputOfTheProcessComesUp},
        {"interruptionMutesAndResumes", interruptionMutesAndResumes},
        {"endsAndBeginningsThatWaitTogetherAreActedOnInOrder", endsAndBeginningsThatWaitTogetherAreActedOnInOrder},
        {"beganWithNoEnd", beganWithNoEnd},
        {"slowActivationKeepsTheClock", slowActivationKeepsTheClock},
        {"idleMuteBuildsNoCredit", idleMuteBuildsNoCredit},
        {"noActivationWhileInterrupted", noActivationWhileInterrupted},
        {"interruptionBeforeStart", interruptionBeforeStart},
        {"restartDuringInterruption", restartDuringInterruption},
        {"destroyWhileInterrupted", destroyWhileInterrupted},
        {"devicePaceAcrossSuspend", devicePaceAcrossSuspend},
        {"reportsAGuestThatRunsAhead", reportsAGuestThatRunsAhead},
        {"backgroundReturnWaitsForTheRoute", backgroundReturnWaitsForTheRoute},
        {"backgroundReturnAfterTheRoute", backgroundReturnAfterTheRoute},
        {"streamThroughTheBackground", streamThroughTheBackground},
        {"aRouteThatDoesNotReturnIsReported", aRouteThatDoesNotReturnIsReported},
        {"aWaitThatRanOutBehindTheScreenIsAskedOnceInFront", aWaitThatRanOutBehindTheScreenIsAskedOnceInFront},
        {"aStartThatFailsBehindTheScreenIsAskedAgainInFront", aStartThatFailsBehindTheScreenIsAskedAgainInFront},
        {"interruptionThatEndsIntoNoRoute", interruptionThatEndsIntoNoRoute},
        {"interruptionDuringTheWaitForTheRoute", interruptionDuringTheWaitForTheRoute},
        {"routeLostDuringTheHandback", routeLostDuringTheHandback},
        {"aStreamThatFailedForGoodStaysFailed", aStreamThatFailedForGoodStaysFailed},
        {"aPlayerThatDidNotStartIsNotTakenForPlaying", aPlayerThatDidNotStartIsNotTakenForPlaying},
        {"aConnectionThatRaisesLeavesNoObserverBehind", aConnectionThatRaisesLeavesNoObserverBehind},
        {"refusedActivationAtStartIsTriedAgain", refusedActivationAtStartIsTriedAgain},
        {"aSessionThatNeverActivatesIsReported", aSessionThatNeverActivatesIsReported},
        {"theMediaModeKeepsTheSessionAcrossAStreamRelease", theMediaModeKeepsTheSessionAcrossAStreamRelease},
        {"aReleaseThatAStartFollowsKeepsTheEngineAndTheSession", aReleaseThatAStartFollowsKeepsTheEngineAndTheSession},
        {"aStreamSetUpAgainInFrontPlaysOnAFreshEngine", aStreamSetUpAgainInFrontPlaysOnAFreshEngine},
        {"aStartTheEngineRefusesIsTriedOnceMore", aStartTheEngineRefusesIsTriedOnceMore},
        {"thePausedModePlaysNothingAndHoldsNoSession", thePausedModePlaysNothingAndHoldsNoSession},
        {"aPauseThatEndsDuringAnInterruptionStaysMuted", aPauseThatEndsDuringAnInterruptionStaysMuted},
        {"enteringPausedStopsTheOutputBeforeTheSessionGoesBack", enteringPausedStopsTheOutputBeforeTheSessionGoesBack},
        {"aStartInFrontPlaysOnceTheInterruptionIsOver", aStartInFrontPlaysOnceTheInterruptionIsOver},
        {"aMutedRunningStreamPlaysWhenItsAppComesToFront", aMutedRunningStreamPlaysWhenItsAppComesToFront},
        {"aSecondOutputMadeAfterTheEndPlaysInFront", aSecondOutputMadeAfterTheEndPlaysInFront},
        {"aTakeThatFailsInFrontIsMadeAgain", aTakeThatFailsInFrontIsMadeAgain},
        {"aSessionThatKeepsRefusingInFrontIsAskedOnlySoOften", aSessionThatKeepsRefusingInFrontIsAskedOnlySoOften},
        {"anAppThatLeftBeforeTheActivationTakesNothing", anAppThatLeftBeforeTheActivationTakesNothing},
        {"anAppThatLeftIsAskedNothingBeforeTheActivation", anAppThatLeftIsAskedNothingBeforeTheActivation},
        {"theFiguresSayInterruptedWhenARestartIsInterrupted", theFiguresSayInterruptedWhenARestartIsInterrupted},
        {"aRouteChangeWithoutTheSessionPreparesNothing", aRouteChangeWithoutTheSessionPreparesNothing},
        {"theOutputRendersAndSendsOutSilence", theOutputRendersAndSendsOutSilence},
        {"theSoundFiguresSayWhatHappened", theSoundFiguresSayWhatHappened},
        {"aStartWithNoWordFromTheHostTakesNothing", aStartWithNoWordFromTheHostTakesNothing},
        {"aSecondOutputMadeDuringAnInterruptionJoinsIt", aSecondOutputMadeDuringAnInterruptionJoinsIt},
        {"aMediaClaimDoesNotOutliveAnOutputThatFailed", aMediaClaimDoesNotOutliveAnOutputThatFailed},
        {"aModeChangeDuringASlowResumptionDoesNotStallTheClock", aModeChangeDuringASlowResumptionDoesNotStallTheClock},
        {"aModeSetBeforeTheOutputExistsIsInForceFromItsFirstUse", aModeSetBeforeTheOutputExistsIsInForceFromItsFirstUse},
        {"aMediaRequestAheadOfAResetClaimsNothingBehindIt", aMediaRequestAheadOfAResetClaimsNothingBehindIt},
        {"pausedToMediaDuringAnInterruptionClaimsNothingFromTheOtherApp", pausedToMediaDuringAnInterruptionClaimsNothingFromTheOtherApp},
        {"anEndQueuedBeforeAPauseStartsNoWorker", anEndQueuedBeforeAPauseStartsNoWorker},
        {"aWorkerQueuedOnTheSessionIsSupersededWhenTheWorldMoves", aWorkerQueuedOnTheSessionIsSupersededWhenTheWorldMoves},
        {"anInterruptionBetweenTheDecisionAndTheThreadsStartSupersedesIt", anInterruptionBetweenTheDecisionAndTheThreadsStartSupersedesIt},
        {"aHoldIsNotSettledWhileAThreadTakesTheSessionBack", aHoldIsNotSettledWhileAThreadTakesTheSessionBack},
        {"aRecoveryWhoseEngineFailsEndsTheClaimAndNothingClaimsAfterIt", aRecoveryWhoseEngineFailsEndsTheClaimAndNothingClaimsAfterIt},
        {"anIdlePreClaimThatTheWorldMovedDuringIsGivenBackAtOnce", anIdlePreClaimThatTheWorldMovedDuringIsGivenBackAtOnce},
        {"aStartQueuedOnTheSessionIsSupersededByAnInterruption", aStartQueuedOnTheSessionIsSupersededByAnInterruption},
        {"aHoldPausesAMediaStreamAndItsEndTakesTheSessionOnce", aHoldPausesAMediaStreamAndItsEndTakesTheSessionOnce},
        {"aStopThatFollowsAnEndLeavesNoRecoveryForTheHoldToWaitFor", aStopThatFollowsAnEndLeavesNoRecoveryForTheHoldToWaitFor},
        {"aStartThatWaitsOnTheSessionIsRefusedByASecondInterruption", aStartThatWaitsOnTheSessionIsRefusedByASecondInterruption},
        {"aPauseDuringAStartThatASecondInterruptionRefusesLeavesNoRecoveryRunning", aPauseDuringAStartThatASecondInterruptionRefusesLeavesNoRecoveryRunning},
        {"aRecoveryThatFailsDuringANewerInterruptionLeavesThatInterruptionInForce", aRecoveryThatFailsDuringANewerInterruptionLeavesThatInterruptionInForce},
        {"aRecoveryThePauseCancelledPlaysNothingWhenItIsHandedBack", aRecoveryThePauseCancelledPlaysNothingWhenItIsHandedBack},
        {"aFinalReleaseGivesBackAMediaClaimThatWentStale", aFinalReleaseGivesBackAMediaClaimThatWentStale},
        {"anEndReadAtTheEndOfTheHoldDoesNotLoseTheIdleMediaClaim", anEndReadAtTheEndOfTheHoldDoesNotLoseTheIdleMediaClaim},
        {"aHeldHandbackWhosePlayerWillNotPlayStopsTheEngine", aHeldHandbackWhosePlayerWillNotPlayStopsTheEngine},
        {"aStartThatRaisesAfterAWaitEndsTheWaitAndStopsTheOutput", aStartThatRaisesAfterAWaitEndsTheWaitAndStopsTheOutput},
        {"anInterruptionThatBeganDuringTheHandbackStopsTheOutputTheThreadStarted", anInterruptionThatBeganDuringTheHandbackStopsTheOutputTheThreadStarted},
        {"aStartThatEndsAWaitUnderTheHoldHandsBackToAPausedPlayer", aStartThatEndsAWaitUnderTheHoldHandsBackToAPausedPlayer},
        {"aStartThatEndsAWaitAndFailsKeepsTheWaitAndStopsTheEngine", aStartThatEndsAWaitAndFailsKeepsTheWaitAndStopsTheEngine},
        {"aSecondStartPreservesTheHealthyQueuedTail", aSecondStartPreservesTheHealthyQueuedTail},
        {"aStartInARestartWaitYieldsToOtherAudioAndKeepsTheDeadline", aStartInARestartWaitYieldsToOtherAudioAndKeepsTheDeadline},
        {"aStartLeavesAnInFlightRetryToItsHandback", aStartLeavesAnInFlightRetryToItsHandback},
        {"aHeldStartLeavesAQueuedInterruptionEndToTheDevice", aHeldStartLeavesAQueuedInterruptionEndToTheDevice},
        {"aStartMakesAnUncontestedRestartWaitRetryEarly", aStartMakesAnUncontestedRestartWaitRetryEarly},
        {"aConfirmedPauseStopsTheEngineAndPlayPlaysTheRestOnce", aConfirmedPauseStopsTheEngineAndPlayPlaysTheRestOnce},
        {"aPauseTheGuestDoesNotConfirmKeepsTheEngine", aPauseTheGuestDoesNotConfirmKeepsTheEngine},
        {"aSecondPauseWhileTheEngineStartsKeepsItPaused", aSecondPauseWhileTheEngineStartsKeepsItPaused},
        {"aFlushWhilePausedOrStartingPlaysOnlyWhatFollows", aFlushWhilePausedOrStartingPlaysOnlyWhatFollows},
        {"aRouteChangeKeepsThePausedQueue", aRouteChangeKeepsThePausedQueue},
        {"aRouteChangeDuringTheStartIsDealtWithFirst", aRouteChangeDuringTheStartIsDealtWithFirst},
        {"aRouteThatGoesWhileTheEngineStartsIsWaitedFor", aRouteThatGoesWhileTheEngineStartsIsWaitedFor},
        {"anInterruptionWhileTheEngineStartsLeavesItStopped", anInterruptionWhileTheEngineStartsLeavesItStopped},
        {"aStreamTornDownWhileTheEngineStartsReturnsItsPeriodsOnce", aStreamTornDownWhileTheEngineStartsReturnsItsPeriodsOnce},
        {"aQuiescedGuestKeepsThePausedMediaStopped", aQuiescedGuestKeepsThePausedMediaStopped},
        {"silenceBehindAPausedCardRestsNoQueueAway", silenceBehindAPausedCardRestsNoQueueAway},
        {"aGuestThatReleasesBehindItsPausedCardPlaysOnAtPlay", aGuestThatReleasesBehindItsPausedCardPlaysOnAtPlay},
        {"aStartThatFailsAtTheEndOfTheHoldIsRecovered", aStartThatFailsAtTheEndOfTheHoldIsRecovered},
        {"aPauseAndAnInterruptionThatPassLeaveTheStartedOutputMuted", aPauseAndAnInterruptionThatPassLeaveTheStartedOutputMuted},
        {"aPauseAndAnInterruptionThatPassLeaveTheFailedOutputMuted", aPauseAndAnInterruptionThatPassLeaveTheFailedOutputMuted},
        {"anEndHeardWhileTheEngineStartsCountsInFront", anEndHeardWhileTheEngineStartsCountsInFront},
        {"aStopThatSettlesAStartDuringAnInterruptionLeavesTheEnginePaused", aStopThatSettlesAStartDuringAnInterruptionLeavesTheEnginePaused},
        {"ordinaryPeriodsAskTheSessionNothing", ordinaryPeriodsAskTheSessionNothing},
        {"theSessionIsAskedAtTheEdgesThatDecideOnIt", theSessionIsAskedAtTheEdgesThatDecideOnIt},
        {"aMuteAsksTheSessionOnlyAtItsPoll", aMuteAsksTheSessionOnlyAtItsPoll},
        {"aChangeUnderAKeptQueueStartsNothing", aChangeUnderAKeptQueueStartsNothing},
        {"changesDuringEveryStartEndInAWaitForTheRoute", changesDuringEveryStartEndInAWaitForTheRoute},
        {"aStartThatFailsBehindASecondPauseKeepsTheQueue", aStartThatFailsBehindASecondPauseKeepsTheQueue},
        {"aSeekDuringTheStartLeavesTheHeldBuffersAlone", aSeekDuringTheStartLeavesTheHeldBuffersAlone},
        {"aStartThatWasNotPlayedReportsNoRestart", aStartThatWasNotPlayedReportsNoRestart},
        {"aStartUnderWayMeetsEveryEvent", aStartUnderWayMeetsEveryEvent},
        {"theOutputMixesWithTheLevelInFront", theOutputMixesWithTheLevelInFront},
        {"aLevelTheSessionWasTooBusyForIsGivenLater", aLevelTheSessionWasTooBusyForIsGivenLater},
        {"aMixingOutputReturnsToItsRouteWhileAnotherAppPlays", aMixingOutputReturnsToItsRouteWhileAnotherAppPlays},
    };
    @autoreleasepool {
        installHooks();
        for (const auto& test : tests) {
            // The first output of the process comes up before any other test
            // measures, whichever are asked for.
            bool wanted = argc < 2 || test.run == firstOutputOfTheProcessComesUp;
            for (int index = 1; index < argc; ++index)
                wanted = wanted || std::strcmp(argv[index], test.name) == 0;
            if (!wanted)
                continue;
            const auto began = std::chrono::steady_clock::now();
            test.run();
            std::printf("CASE %s (%.1f s)\n", test.name,
                std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - began)
                    .count());
            std::fflush(stdout);
        }
    }
    std::printf("%s: %d failure(s)\n", failures == 0 ? "PASS" : "FAIL",
        failures);
    return failures == 0 ? 0 : 1;
}
