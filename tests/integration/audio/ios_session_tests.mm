// SPDX-License-Identifier: GPL-2.0-or-later
//
// The audio session layer in the iOS Simulator: what an acquire asks of the
// system and when, and what a release never does. The session's own calls are
// counted through hooks that run the originals, and the guard that an acquire
// carries is moved from the test (an epoch standing for an interruption, a
// category change or a pause) at the moments the layer is between its system
// calls. run_ios_interruption.py builds this file with audio_session.mm and
// runs it.

#include "audio_session.hpp"
#include "ios_session_notifications.hpp"
#include "platform/audio_figures.hpp"

#import <AVFAudio/AVFAudio.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include <mach/mach.h>
#include <pthread.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

namespace {

using namespace std::chrono_literals;
using uml::audio::session::Acquired;
using uml::audio::session::Client;
using uml::audio::session::Guard;

int failures = 0;

void check(bool passed, const char* name, const std::string& detail = {})
{
    failures += passed ? 0 : 1;
    std::printf("%s %s%s%s\n", passed ? "PASS" : "FAIL", name,
        detail.empty() ? "" : ": ", detail.c_str());
    std::fflush(stdout);
}

// What the hooks count.
std::atomic<int> activations {};
std::atomic<int> deactivations {};
std::atomic<int> categories {};
std::atomic<int> cycles {};
// Run inside the hooked calls, to move the world while the layer is in them.
std::atomic<void (*)()> afterCategory {};
std::atomic<void (*)()> insideActivation {};
// Makes the next activations fail as the system's refusal does.
std::atomic<bool> refuseActivation {};
// The same for the layer's category changes, as while a call holds the audio.
// The Ambient category is the test's own, which the layer never sets.
std::atomic<bool> refuseCategory {};
// The deactivations (off), category changes (play, record) and activations
// (on), in the order they were asked for.
std::mutex callsLock;
std::string calls;

void called(const char* what)
{
    const std::lock_guard held(callsLock);
    calls += what;
}

[[nodiscard]] std::string callsMade()
{
    const std::lock_guard held(callsLock);
    return calls;
}

void clearCounts()
{
    activations = 0;
    deactivations = 0;
    categories = 0;
    cycles = 0;
    const std::lock_guard held(callsLock);
    calls.clear();
}

void installHooks()
{
    Class session = [AVAudioSession class];

    using Activate = BOOL (*)(id, SEL, BOOL, NSError* __autoreleasing*);
    Method activate = class_getInstanceMethod(session, @selector(setActive:error:));
    static const auto activateOriginal =
        reinterpret_cast<Activate>(method_getImplementation(activate));
    method_setImplementation(activate,
        imp_implementationWithBlock(^BOOL(
            id self, BOOL active, NSError* __autoreleasing* error) {
          if (active) {
              ++activations;
              called("on ");
              if (const auto hook = insideActivation.load())
                  hook();
              if (refuseActivation.load())
                  return NO;
          }
          return activateOriginal(
              self, @selector(setActive:error:), active, error);
        }));

    using Deactivate =
        BOOL (*)(id, SEL, BOOL, NSUInteger, NSError* __autoreleasing*);
    Method deactivate = class_getInstanceMethod(
        session, @selector(setActive:withOptions:error:));
    static const auto deactivateOriginal =
        reinterpret_cast<Deactivate>(method_getImplementation(deactivate));
    method_setImplementation(deactivate,
        imp_implementationWithBlock(^BOOL(id self, BOOL active,
            NSUInteger options, NSError* __autoreleasing* error) {
          if (!active) {
              ++deactivations;
              called("off ");
          }
          return deactivateOriginal(self,
              @selector(setActive:withOptions:error:), active, options, error);
        }));

    using Category = BOOL (*)(id, SEL, AVAudioSessionCategory,
        AVAudioSessionMode, AVAudioSessionCategoryOptions,
        NSError* __autoreleasing*);
    Method category = class_getInstanceMethod(
        session, @selector(setCategory:mode:options:error:));
    static const auto categoryOriginal =
        reinterpret_cast<Category>(method_getImplementation(category));
    method_setImplementation(category,
        imp_implementationWithBlock(^BOOL(id self, AVAudioSessionCategory name,
            AVAudioSessionMode mode, AVAudioSessionCategoryOptions options,
            NSError* __autoreleasing* error) {
          ++categories;
          called([name isEqualToString:AVAudioSessionCategoryPlayAndRecord]
                  ? "record "
                  : "play ");
          if (refuseCategory.load() &&
              ![name isEqualToString:AVAudioSessionCategoryAmbient])
              return NO;
          const BOOL done = categoryOriginal(self,
              @selector(setCategory:mode:options:error:), name, mode, options,
              error);
          if (const auto hook = afterCategory.load())
              hook();
          return done;
        }));

    using Cycle = BOOL (*)(id, SEL, NSTimeInterval, NSError* __autoreleasing*);
    Method cycle = class_getInstanceMethod(
        session, @selector(setPreferredIOBufferDuration:error:));
    static const auto cycleOriginal =
        reinterpret_cast<Cycle>(method_getImplementation(cycle));
    method_setImplementation(cycle,
        imp_implementationWithBlock(^BOOL(
            id self, NSTimeInterval duration, NSError* __autoreleasing* error) {
          ++cycles;
          return cycleOriginal(self,
              @selector(setPreferredIOBufferDuration:error:), duration, error);
        }));
}

// The test's stand-in for what moves a decision: an interruption, a category
// change, a pause, a hold. A guard holds while the epoch is the one it began
// at.
std::atomic<unsigned> epoch {};

struct EpochGuard final {
    unsigned expected {};

    [[nodiscard]] Guard guard() const noexcept
    {
        return {[](const void* context) noexcept {
                    return static_cast<const EpochGuard*>(context)->expected ==
                        epoch.load();
                },
            this};
    }
};

[[nodiscard]] bool refuses(const void*) noexcept
{
    return false;
}

// Every client gives the session back and the category goes to one the layer
// does not plan, so that each test starts from the layer's first use.
void reset()
{
    afterCategory = nullptr;
    insideActivation = nullptr;
    refuseActivation = false;
    refuseCategory = false;
    uml::audio::session::release(Client::capture);
    uml::audio::session::release(Client::playback);
    uml::audio::session::release(Client::playbackSecond);
    (void)uml::audio::session::mixPlayback(false, false);
    uml::audio::session::preferIoCycle(Client::playback, 0.0);
    uml::audio::session::preferIoCycle(Client::capture, 0.0);
    NSError* error = nil;
    [[AVAudioSession sharedInstance]
        setCategory:AVAudioSessionCategoryAmbient
              error:&error];
    clearCounts();
}

// Whether `thread` is blocked in the kernel: its only way to block here is the
// session's lock.
bool waiting(std::thread& thread)
{
    const auto port = pthread_mach_thread_np(thread.native_handle());
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(port, THREAD_BASIC_INFO,
            reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS)
        return false;
    return info.run_state == TH_STATE_WAITING;
}

bool untilWaiting(std::thread& thread, std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (waiting(thread))
            return true;
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

/* T1.1 Giving the output's claim back while the microphone holds the session
 * activates nothing: the session stays active for the microphone, whatever
 * the system did meanwhile, and the microphone's claim is the one that ends
 * it. */
void releasingPlaybackWhileCaptureHoldsTheSessionActivatesNothing()
{
    reset();
    check(uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "the microphone takes the session");
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated,
        "the output takes the session too");
    postInterruptionBegan();
    std::this_thread::sleep_for(100ms);
    const auto taken = activations.load();
    const auto gone = deactivations.load();
    uml::audio::session::release(Client::playback);
    check(activations.load() == taken,
        "giving the output's claim back activates nothing",
        std::to_string(activations.load() - taken) + " activations");
    check(deactivations.load() == gone,
        "and the microphone's claim keeps the session");
    uml::audio::session::release(Client::capture);
    check(deactivations.load() == gone + 1,
        "the last claim given back deactivates it once");
    postInterruptionEnded(false);
}

/* T1.2 A guard that says no stops an acquire before any system call. */
void aFalseGuardMakesNoSystemCall()
{
    reset();
    const auto none = uml::audio::session::acquire(Client::playback, {refuses, nullptr});
    check(none == Acquired::superseded, "a false guard supersedes the acquire");
    check(activations.load() == 0 && categories.load() == 0 && cycles.load() == 0 &&
            deactivations.load() == 0,
        "and no system call was made",
        std::to_string(categories.load()) + " categories " +
            std::to_string(cycles.load()) + " cycles " +
            std::to_string(activations.load()) + " activations");
    // A superseded client is not counted: the microphone's release is the last.
    check(uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "the microphone takes the session after it");
    const auto gone = deactivations.load();
    uml::audio::session::release(Client::capture);
    check(deactivations.load() == gone + 1,
        "and its release deactivates the session: the output was never counted");

    // The same run's control: a true guard activates once.
    reset();
    uml::audio::session::preferIoCycle(Client::playback, 0.005);
    const EpochGuard standing {epoch.load()};
    check(uml::audio::session::acquire(Client::playback, standing.guard()) ==
            Acquired::activated,
        "a guard that holds activates");
    check(activations.load() == 1 && cycles.load() == 1,
        "with its category, cycle and activation each once",
        std::to_string(categories.load()) + " categories " +
            std::to_string(cycles.load()) + " cycles " +
            std::to_string(activations.load()) + " activations");
    uml::audio::session::release(Client::playback);
}

// An activation, held inside the system call until the test lets go: the
// layer's lock is held with it.
std::atomic<bool> insideCapture {};
std::atomic<bool> letGo {};

void holdTheActivation()
{
    insideCapture = true;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!letGo.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
}

/* T1.3 An acquire queued behind another client's activation is superseded when
 * the world moved while it waited, and activates when it did not. The epoch
 * moves only once the queued thread is shown blocked in the kernel, on the
 * session's lock, its only blocking point. */
void aQueuedAcquireIsSupersededWhenTheEpochMoves()
{
    for (const bool move : {true, false}) {
        reset();
        insideCapture = false;
        letGo = false;
        insideActivation = holdTheActivation;
        std::thread microphone([] {
            (void)uml::audio::session::acquire(Client::capture, {});
        });
        const auto begun = std::chrono::steady_clock::now();
        while (!insideCapture.load() &&
            std::chrono::steady_clock::now() - begun < 5s)
            std::this_thread::sleep_for(1ms);
        check(insideCapture.load(), "the microphone's activation is in progress");
        insideActivation = nullptr;

        const EpochGuard decision {epoch.load()};
        Acquired result = Acquired::refused;
        std::thread output([&] {
            result = uml::audio::session::acquire(Client::playback, decision.guard());
        });
        check(untilWaiting(output, 5s),
            "the output's acquire is blocked behind it in the kernel");
        if (move)
            ++epoch;
        letGo = true;
        microphone.join();
        output.join();
        if (move) {
            check(result == Acquired::superseded,
                "an acquire whose epoch moved while it waited is superseded");
            check(activations.load() == 1,
                "and only the microphone's activation was made",
                std::to_string(activations.load()) + " activations");
        } else {
            check(result == Acquired::activated,
                "control: the same acquire with the epoch still activates");
            check(activations.load() == 2,
                "and its activation was made",
                std::to_string(activations.load()) + " activations");
        }
        reset();
    }
}

void movesTheEpoch()
{
    ++epoch;
}

/* T1.4 The category change is a system call too: a guard checked only after
 * the lock is taken would go on to set the cycle and activate. */
void aCategoryChangeThatMovesTheEpochStopsTheRest()
{
    for (const bool move : {true, false}) {
        reset();
        uml::audio::session::preferIoCycle(Client::playback, 0.005);
        afterCategory = move ? movesTheEpoch : nullptr;
        const EpochGuard decision {epoch.load()};
        const auto result =
            uml::audio::session::acquire(Client::playback, decision.guard());
        afterCategory = nullptr;
        if (move) {
            check(result == Acquired::superseded && categories.load() == 1,
                "an epoch that moves during the category change supersedes",
                std::to_string(categories.load()) + " categories");
            check(cycles.load() == 0 && activations.load() == 0,
                "and neither the cycle nor the activation follows",
                std::to_string(cycles.load()) + " cycles " +
                    std::to_string(activations.load()) + " activations");
        } else {
            check(result == Acquired::activated && cycles.load() == 1 &&
                    activations.load() == 1,
                "control: without the move the cycle and the activation follow");
        }
        uml::audio::session::release(Client::playback);
    }
}

[[nodiscard]] bool categoryIs(NSString* name)
{
    return [[AVAudioSession sharedInstance].category isEqualToString:name];
}

/* T1.5 The microphone's acquire sets play-and-record for itself and is then
 * superseded (the app left the front for media while the category changed):
 * the output that holds the session gets its own category back, and nothing is
 * activated for it. */
void aSupersededMicrophoneGivesTheOutputItsCategoryBack()
{
    for (const bool move : {true, false}) {
        reset();
        check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated,
            "the output takes the session");
        check(categoryIs(AVAudioSessionCategoryPlayback), "and its category is playback");
        clearCounts();
        afterCategory = move ? movesTheEpoch : nullptr;
        const EpochGuard decision {epoch.load()};
        const auto result =
            uml::audio::session::acquire(Client::capture, decision.guard());
        afterCategory = nullptr;
        if (move) {
            check(result == Acquired::superseded,
                "a microphone whose epoch moved during the category change is superseded");
            check(categoryIs(AVAudioSessionCategoryPlayback),
                "and the output has its playback category back");
            check(categories.load() == 2 && activations.load() == 0 && deactivations.load() == 0,
                "with one category set for the microphone, one for the output and no activation",
                std::to_string(categories.load()) + " categories " +
                    std::to_string(activations.load()) + " activations");
        } else {
            check(result == Acquired::activated &&
                    categoryIs(AVAudioSessionCategoryPlayAndRecord),
                "control: the same acquire with the epoch still is play-and-record");
            check(categories.load() == 1 && activations.load() == 1,
                "with its category and its activation each once");
            uml::audio::session::release(Client::capture);
            check(categoryIs(AVAudioSessionCategoryPlayback),
                "and its release gives the output's category back");
        }
        uml::audio::session::release(Client::playback);
    }
}

// The category and the options the session is in.
[[nodiscard]] std::string sessionState()
{
    AVAudioSession* const session = [AVAudioSession sharedInstance];
    return std::string(session.category.UTF8String) + " " +
        session.mode.UTF8String + " options " +
        std::to_string(static_cast<unsigned long>(session.categoryOptions));
}

[[nodiscard]] bool idle()
{
    return categoryIs(AVAudioSessionCategoryPlayback) &&
        [AVAudioSession sharedInstance].categoryOptions ==
        AVAudioSessionCategoryOptionMixWithOthers;
}

/* The microphone, the only client, gives the session back: after the one
 * deactivation the category goes back to playback, mixing, and nothing is
 * activated. The next stream sets its own playback category. */
void aReleasedMicrophoneLeavesThePlaybackCategory()
{
    reset();
    check(uml::audio::session::acquire(Client::capture, {}) == Acquired::activated &&
            categoryIs(AVAudioSessionCategoryPlayAndRecord),
        "the microphone takes the session in play-and-record");
    clearCounts();
    uml::audio::session::release(Client::capture);
    check(idle(), "its release leaves playback that mixes", sessionState());
    check(categories.load() == 1 && activations.load() == 0 && deactivations.load() == 1,
        "with one category set, no activation and one deactivation",
        std::to_string(categories.load()) + " categories " +
            std::to_string(activations.load()) + " activations " +
            std::to_string(deactivations.load()) + " deactivations");
    check(callsMade() == "off play ",
        "and the category changed on the deactivated session", callsMade());
    clearCounts();
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated,
        "the output takes the session after it");
    check(categories.load() == 1 &&
            [AVAudioSession sharedInstance].categoryOptions == 0,
        "and sets its playback category, which does not mix", sessionState());
    clearCounts();
    uml::audio::session::release(Client::playback);
    check(categories.load() == 0 && deactivations.load() == 1,
        "a playback client's release sets no category",
        std::to_string(categories.load()) + " categories");
}

/* A microphone that takes the session alone changes its category on a
 * deactivated one, though something has activated it since its release; with
 * the output holding the session, nothing is deactivated. */
void aMicrophoneStartsOnADeactivatedSession()
{
    reset();
    check(uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "a first recording takes the session");
    uml::audio::session::release(Client::capture);
    NSError* error = nil;
    check([[AVAudioSession sharedInstance] setActive:YES error:&error],
        "the session is activated behind the layer's back");
    clearCounts();
    check(uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "a second recording takes it");
    check(callsMade() == "off record on ",
        "deactivated, then given its category, then activated", callsMade());
    uml::audio::session::release(Client::capture);

    reset();
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated,
        "control: the output takes the session");
    clearCounts();
    check(uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "control: and the microphone joins it");
    check(callsMade() == "record on ",
        "control: with no deactivation under the output", callsMade());
    uml::audio::session::release(Client::capture);
    uml::audio::session::release(Client::playback);
}

/* The microphone, the only client, is not given the session, superseded
 * during the category change or refused at the activation: play-and-record is
 * not what it leaves behind, and nothing more is activated or deactivated for
 * it. */
void aMicrophoneThatGetsNoSessionLeavesThePlaybackCategory()
{
    for (const bool superseded : {true, false}) {
        reset();
        afterCategory = superseded ? movesTheEpoch : nullptr;
        refuseActivation = !superseded;
        const EpochGuard decision {epoch.load()};
        const auto result =
            uml::audio::session::acquire(Client::capture, decision.guard());
        afterCategory = nullptr;
        refuseActivation = false;
        const std::string how = superseded ? "superseded" : "refused";
        check(result == (superseded ? Acquired::superseded : Acquired::refused),
            "the microphone alone is not given the session", how);
        const auto figures = uml::platform::soundFigures();
        check(superseded ||
                (figures.call == uml::platform::SoundCall::activate &&
                    figures.category == uml::platform::SoundCategory::record),
            "and the figures say which activation was refused", how);
        check(idle(), "and leaves playback that mixes", how + ": " + sessionState());
        check(callsMade() ==
                (superseded ? "off record play " : "off record on play "),
            "with its category, then playback, and no deactivation after it",
            how + ": " + callsMade());
    }
}

// What the host's picture-in-picture window does to the session.
void theWindowSets(
    AVAudioSessionMode mode, AVAudioSessionCategoryOptions options = 0)
{
    NSError* error = nil;
    (void)[[AVAudioSession sharedInstance]
        setCategory:AVAudioSessionCategoryPlayback
               mode:mode
            options:options
              error:&error];
    clearCounts();
}

[[nodiscard]] bool movieModeIsKept()
{
    return categories.load() == 0 &&
        [[AVAudioSession sharedInstance].mode
            isEqualToString:AVAudioSessionModeMoviePlayback];
}

[[nodiscard]] bool playsAlone()
{
    return categoryIs(AVAudioSessionCategoryPlayback) &&
        [AVAudioSession sharedInstance].categoryOptions == 0;
}

[[nodiscard]] std::string categoriesAndState()
{
    return std::to_string(categories.load()) + " categories, " + sessionState();
}

/* The layer has set no category yet and the window has: the first stream
 * leaves the window's mode as it is. It runs before every other test, so that
 * the layer remembers nothing. */
void aFirstStreamKeepsTheWindowsMode()
{
    reset();
    theWindowSets(AVAudioSessionModeMoviePlayback);
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated,
        "the first stream of the process opens behind the window");
    check(movieModeIsKept(), "with no category set, the window's mode kept",
        categoriesAndState());
    uml::audio::session::release(Client::playback);
}

/* After a recording the layer remembers the playback category it left the
 * session with, which mixes. The window sets the movie mode over it, and the
 * next stream leaves that mode as it is. */
void aStreamAfterARecordingKeepsTheWindowsMode()
{
    reset();
    check(uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "the microphone takes the session");
    uml::audio::session::release(Client::capture);
    theWindowSets(AVAudioSessionModeMoviePlayback);
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated,
        "a stream opens after the recording, behind the window");
    check(movieModeIsKept(), "with no category set, the window's mode kept",
        categoriesAndState());
    uml::audio::session::release(Client::playback);
}

/* A stream opened behind the picture-in-picture window, or again after the
 * last one was released, finds the window's movie-playback mode: it sets no
 * category. Another mode is set again. */
void aStreamOpenedBehindTheWindowSetsNoCategory()
{
    reset();
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated,
        "the output takes the session");
    theWindowSets(AVAudioSessionModeMoviePlayback);
    check([[AVAudioSession sharedInstance].mode
              isEqualToString:AVAudioSessionModeMoviePlayback],
        "the window's movie mode is set", sessionState());
    check(uml::audio::session::acquire(Client::playbackSecond, {}) ==
            Acquired::activated,
        "the second stream opens behind the window");
    uml::audio::session::release(Client::playbackSecond);
    uml::audio::session::release(Client::playback);
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated,
        "and the first one opens again after both were released");
    check(categories.load() == 0 &&
            [[AVAudioSession sharedInstance].mode
                isEqualToString:AVAudioSessionModeMoviePlayback],
        "with no category set, the window's mode kept",
        std::to_string(categories.load()) + " categories, " + sessionState());

    theWindowSets(AVAudioSessionModeSpokenAudio);
    check(uml::audio::session::acquire(Client::playbackSecond, {}) ==
            Acquired::activated,
        "control: a stream opens over another mode");
    check(categories.load() == 1 &&
            [[AVAudioSession sharedInstance].mode
                isEqualToString:AVAudioSessionModeDefault],
        "control: and sets the output's category again",
        std::to_string(categories.load()) + " categories, " + sessionState());

    uml::audio::session::release(Client::playbackSecond);
    theWindowSets(AVAudioSessionModeMoviePlayback,
        AVAudioSessionCategoryOptionMixWithOthers);
    check(uml::audio::session::acquire(Client::playbackSecond, {}) ==
                Acquired::activated &&
            categories.load() == 1 && playsAlone(),
        "control: a window that mixes is not the plan, which does not",
        categoriesAndState());
    uml::audio::session::release(Client::playbackSecond);
    uml::audio::session::release(Client::playback);
}

// Whether `done` holds within two seconds: the layer tries an owed change on a
// queue of the system's.
bool soon(bool (*done)())
{
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!done() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    return done();
}

/* The session refuses the change back while a call holds the audio: it is made
 * at the end of the interruption, with no activation. */
void aRefusedIdleCategoryIsSetAtTheInterruptionsEnd()
{
    reset();
    check(uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "the microphone takes the session");
    refuseCategory = true;
    uml::audio::session::release(Client::capture);
    check(categoryIs(AVAudioSessionCategoryPlayAndRecord),
        "a refused change leaves play-and-record", sessionState());
    const auto figures = uml::platform::soundFigures();
    check(figures.call == uml::platform::SoundCall::category &&
            figures.category == uml::platform::SoundCategory::playback &&
            figures.mode == uml::platform::SoundMode::standard,
        "and the figures say the refused category");
    refuseCategory = false;
    clearCounts();
    postInterruptionEnded(false);
    check(soon(idle), "the end of the interruption sets the idle category",
        sessionState());
    check(activations.load() == 0 && deactivations.load() == 0,
        "with no activation and no deactivation");
}

/* Before iOS 27 one notification says both: the beginning of another
 * interruption is no moment at which the system allows the change. */
void anInterruptionsBeginningLeavesTheChangeOwed()
{
    reset();
    check(uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "the microphone takes the session");
    refuseCategory = true;
    uml::audio::session::release(Client::capture);
    refuseCategory = false;
    clearCounts();
    postInterruptionBegan();
    std::this_thread::sleep_for(500ms);
    check(categoryIs(AVAudioSessionCategoryPlayAndRecord) && categories.load() == 0,
        "an interruption's beginning tries nothing", categoriesAndState());
    postInterruptionEnded(false);
    check(soon(idle), "and its end sets the idle category", sessionState());
}

/* The same with an output that goes on playing: it gets its own category back
 * at a route change. */
void aRefusedPlaybackCategoryIsSetAtARouteChange()
{
    reset();
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated &&
            uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "the output and the microphone take the session");
    refuseCategory = true;
    uml::audio::session::release(Client::capture);
    check(categoryIs(AVAudioSessionCategoryPlayAndRecord),
        "a refused change leaves the output in play-and-record", sessionState());
    refuseCategory = false;
    clearCounts();
    [[NSNotificationCenter defaultCenter]
        postNotificationName:AVAudioSessionRouteChangeNotification
                      object:[AVAudioSession sharedInstance]
                    userInfo:nil];
    check(soon(playsAlone), "a route change sets the output's category",
        sessionState());
    check(activations.load() == 0 && deactivations.load() == 0,
        "with no activation and no deactivation");
    uml::audio::session::release(Client::playback);
}

/* A category that something else set since the refusal stands. */
void anOwedCategoryLeavesAnotherCategoryAlone()
{
    reset();
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated &&
            uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "the output and the microphone take the session");
    refuseCategory = true;
    uml::audio::session::release(Client::capture);
    NSError* error = nil;
    [[AVAudioSession sharedInstance]
        setCategory:AVAudioSessionCategoryAmbient
              error:&error];
    check(categoryIs(AVAudioSessionCategoryAmbient),
        "another category is set meanwhile", sessionState());
    refuseCategory = false;
    clearCounts();
    postInterruptionEnded(false);
    std::this_thread::sleep_for(500ms);
    check(categoryIs(AVAudioSessionCategoryAmbient) && categories.load() == 0,
        "and the end of the interruption leaves it", sessionState());
    uml::audio::session::release(Client::playback);
}

/* The cycle a client asks for reaches a session it holds at once, and a
 * session nobody holds is left alone. */
void aCycleChangedWhileTheSessionIsHeldIsSentAtOnce()
{
    reset();
    uml::audio::session::preferIoCycle(Client::playback, 0.01);
    check(cycles.load() == 0, "a cycle asked for with no session held is not sent");
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated,
        "the output takes the session");
    check(cycles.load() == 1, "and the activation sends it");
    uml::audio::session::preferIoCycle(Client::playback, 0.005);
    check(cycles.load() == 2, "a shorter cycle reaches the held session at once");
    uml::audio::session::preferIoCycle(Client::playback, 0.005);
    check(cycles.load() == 2, "the same cycle is not sent again");
    uml::audio::session::release(Client::playback);
}

[[nodiscard]] bool mixing()
{
    return ([AVAudioSession sharedInstance].categoryOptions &
               AVAudioSessionCategoryOptionMixWithOthers) != 0;
}

/* With the level on, the output's category mixes, and the acquire sets it
 * before it activates. */
void anAcquireSetsTheMixBeforeItActivates()
{
    reset();
    (void)uml::audio::session::mixPlayback(true, false);
    check(categories.load() == 0, "a level with no session held sets no category");
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated &&
            categoryIs(AVAudioSessionCategoryPlayback) && mixing(),
        "the output takes the session, mixing", sessionState());
    check(callsMade() == "play on ", "with the category set before the activation",
        callsMade());
    uml::audio::session::release(Client::playback);
}

/* The mixing's start reaches a held session at once; its end waits for the
 * next acquire, unless it is asked for at once. */
void theMixOfAHeldSessionStartsAtOnceAndEndsAtTheNextAcquire()
{
    reset();
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated &&
            !mixing(),
        "the output takes the session, not mixing", sessionState());
    clearCounts();
    (void)uml::audio::session::mixPlayback(true, false);
    check(mixing() && callsMade() == "play ",
        "the level's start sets the category and activates nothing", callsMade());
    clearCounts();
    (void)uml::audio::session::mixPlayback(true, false);
    (void)uml::audio::session::mixPlayback(false, false);
    check(mixing() && categories.load() == 0, "its end leaves the held session",
        sessionState());
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated &&
            !mixing(),
        "and the next acquire takes the mixing away", sessionState());
    (void)uml::audio::session::mixPlayback(true, false);
    clearCounts();
    (void)uml::audio::session::mixPlayback(false, true);
    check(!mixing() && callsMade() == "play ",
        "an end asked at once sets the category and activates nothing", callsMade());
    clearCounts();
    (void)uml::audio::session::mixPlayback(false, true);
    check(categories.load() == 0, "and sets nothing where nothing mixes");
    uml::audio::session::release(Client::playback);
}

/* A change the system refuses is made at the next acquire. */
void aRefusedMixIsMadeAtTheNextAcquire()
{
    reset();
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated,
        "the output takes the session");
    refuseCategory = true;
    (void)uml::audio::session::mixPlayback(true, false);
    check(!mixing(), "a refused change leaves the session", sessionState());
    refuseCategory = false;
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated &&
            mixing(),
        "and the next acquire makes it", sessionState());
    uml::audio::session::release(Client::playback);
}

/* A recording's category mixes either way: the level changes nothing while the
 * microphone holds the session. */
void theLevelChangesNothingWhileTheMicrophoneHoldsTheSession()
{
    reset();
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated &&
            uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "the output and the microphone take the session");
    clearCounts();
    (void)uml::audio::session::mixPlayback(true, false);
    (void)uml::audio::session::mixPlayback(false, true);
    (void)uml::audio::session::mixPlayback(true, false);
    (void)uml::audio::session::mixPlayback(false, false);
    check(categories.load() == 0 && activations.load() == 0 &&
            deactivations.load() == 0 &&
            categoryIs(AVAudioSessionCategoryPlayAndRecord),
        "no category, activation or deactivation follows", categoriesAndState());
    uml::audio::session::release(Client::capture);
    uml::audio::session::release(Client::playback);
}

/* With the level on, the microphone's release leaves the output, which still
 * holds the session, a playback category that mixes. */
void aMicrophoneReleasedWithTheLevelOnLeavesPlaybackMixing()
{
    reset();
    check(uml::audio::session::acquire(Client::playback, {}) == Acquired::activated &&
            uml::audio::session::acquire(Client::capture, {}) == Acquired::activated,
        "the output and the microphone take the session");
    (void)uml::audio::session::mixPlayback(true, false);
    clearCounts();
    uml::audio::session::release(Client::capture);
    check(categoryIs(AVAudioSessionCategoryPlayback) && mixing() &&
            activations.load() == 0,
        "the microphone's release leaves playback that mixes", sessionState());
    uml::audio::session::release(Client::playback);
}

/* A level told while another thread's activation holds the session waits for
 * nobody: the caller is told to ask again, and asked again it is obeyed. */
void aLevelToldDuringAnActivationDoesNotWaitForIt()
{
    reset();
    insideCapture = false;
    letGo = false;
    insideActivation = holdTheActivation;
    std::thread other([] {
        (void)uml::audio::session::acquire(Client::playbackSecond, {});
    });
    const auto begun = std::chrono::steady_clock::now();
    while (!insideCapture.load() &&
        std::chrono::steady_clock::now() - begun < 5s)
        std::this_thread::sleep_for(1ms);
    check(insideCapture.load(), "another output's activation is in progress");
    insideActivation = nullptr;
    // A call that waited would return only after the held one, and say true.
    check(!uml::audio::session::mixPlayback(true, false),
        "a level told meanwhile is not waited for");
    letGo = true;
    other.join();
    check(uml::audio::session::mixPlayback(true, false) && mixing(),
        "and told again it reaches the held session", sessionState());
    uml::audio::session::release(Client::playbackSecond);
}

} // namespace

int main()
{
    @autoreleasepool {
        installHooks();
        aFirstStreamKeepsTheWindowsMode();
        releasingPlaybackWhileCaptureHoldsTheSessionActivatesNothing();
        aFalseGuardMakesNoSystemCall();
        aQueuedAcquireIsSupersededWhenTheEpochMoves();
        aCategoryChangeThatMovesTheEpochStopsTheRest();
        aSupersededMicrophoneGivesTheOutputItsCategoryBack();
        aReleasedMicrophoneLeavesThePlaybackCategory();
        aMicrophoneStartsOnADeactivatedSession();
        aMicrophoneThatGetsNoSessionLeavesThePlaybackCategory();
        aStreamOpenedBehindTheWindowSetsNoCategory();
        aStreamAfterARecordingKeepsTheWindowsMode();
        aRefusedIdleCategoryIsSetAtTheInterruptionsEnd();
        anInterruptionsBeginningLeavesTheChangeOwed();
        aRefusedPlaybackCategoryIsSetAtARouteChange();
        anOwedCategoryLeavesAnotherCategoryAlone();
        aCycleChangedWhileTheSessionIsHeldIsSentAtOnce();
        anAcquireSetsTheMixBeforeItActivates();
        theMixOfAHeldSessionStartsAtOnceAndEndsAtTheNextAcquire();
        aRefusedMixIsMadeAtTheNextAcquire();
        theLevelChangesNothingWhileTheMicrophoneHoldsTheSession();
        aLevelToldDuringAnActivationDoesNotWaitForIt();
        aMicrophoneReleasedWithTheLevelOnLeavesPlaybackMixing();
    }
    std::printf("%s: %d failure(s)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
