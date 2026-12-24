// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio_session.hpp"

#include "audio_session_category.hpp"
#include "platform/audio_figures.hpp"

#import <AVFAudio/AVFAudio.h>
#import <Foundation/Foundation.h>
#import <TargetConditionals.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <optional>
#include <utility>

namespace uml::audio::session {

#if TARGET_OS_IPHONE

namespace {

std::mutex lock;
constexpr std::size_t clientCount = 3;
static_assert(static_cast<std::size_t>(Client::playbackSecond) + 1 ==
    clientCount);

[[nodiscard]] constexpr std::size_t slot(Client client) noexcept
{
    return static_cast<std::size_t>(client);
}

// Whether each client needs the session, and the IO cycle it asked for.
std::array<bool, clientCount> needs {};
std::array<double, clientCount> cycles {};

[[nodiscard]] bool captureNeeds() noexcept
{
    return needs[slot(Client::capture)];
}

[[nodiscard]] bool anyNeeds() noexcept
{
    for (const bool needed : needs) {
        if (needed)
            return true;
    }
    return false;
}
// What the session holds from the last category apply() set: the plan, and the
// category, mode and options the session itself reported right after. A later
// apply() sets a category only when the plan or those reports differ, so that
// whatever else changes the session (a media-services reset, another part of
// the app) is set again.
std::optional<CategoryPlan> heldPlan;
NSString* __strong heldCategory;
NSString* __strong heldMode;
NSUInteger heldOptions {};
// A category change that gives the session back was refused (retryOwedRestore()
// below): what the session was in then, and a null category while nothing is
// owed.
NSString* __strong owedCategory;
NSString* __strong owedMode;
NSUInteger owedOptions {};
// The session refused the Bluetooth options since the microphone last took it.
bool bluetoothRefused {};
// Whether the playback category is to mix with other audio (mixPlayback()).
std::atomic<bool> mixesPlayback {};

/* The shortest IO cycle a client that needs the session asks for, or 0. */
double preferredCycle() noexcept
{
    double cycle = 0.0;
    for (std::size_t client = 0; client < clientCount; ++client) {
        const double asked = cycles[client];
        if (needs[client] && asked > 0.0 && (cycle == 0.0 || asked < cycle))
            cycle = asked;
    }
    return cycle;
}

/* The plan's option bits are the SDK's. */
static_assert(option::mixWithOthers ==
    AVAudioSessionCategoryOptionMixWithOthers);
static_assert(option::allowBluetoothHandsFree ==
    AVAudioSessionCategoryOptionAllowBluetoothHFP);
static_assert(option::defaultToSpeaker ==
    AVAudioSessionCategoryOptionDefaultToSpeaker);
static_assert(option::allowBluetoothA2DP ==
    AVAudioSessionCategoryOptionAllowBluetoothA2DP);
static_assert(option::bluetoothHighQualityRecording ==
    AVAudioSessionCategoryOptionBluetoothHighQualityRecording);

/* A refused call, for the session record, in the host's own words. */
void noteRefused(platform::SoundCall call, NSError* error, NSString* category,
    NSString* mode) noexcept
{
    const auto categoryWord =
        [category isEqualToString:AVAudioSessionCategoryPlayback]
        ? platform::SoundCategory::playback
        : [category isEqualToString:AVAudioSessionCategoryPlayAndRecord]
        ? platform::SoundCategory::record
        : platform::SoundCategory::other;
    const auto modeWord = [mode isEqualToString:AVAudioSessionModeDefault]
        ? platform::SoundMode::standard
        : [mode isEqualToString:AVAudioSessionModeMoviePlayback]
        ? platform::SoundMode::movie
        : [mode isEqualToString:AVAudioSessionModeSpokenAudio]
        ? platform::SoundMode::spoken
        : [mode isEqualToString:AVAudioSessionModeVoiceChat] ||
            [mode isEqualToString:AVAudioSessionModeVideoChat]
        ? platform::SoundMode::chat
        : platform::SoundMode::other;
    platform::noteRefusedSoundCall(
        call, static_cast<std::int32_t>(error.code), categoryWord, modeWord);
}

/* The option bits whose loss changes where the audio goes. */
constexpr std::uint32_t routingOptions = option::allowBluetoothHandsFree |
    option::allowBluetoothA2DP | option::bluetoothHighQualityRecording;

bool setCategory(AVAudioSession* session, const CategoryPlan& plan,
    NSError** error) noexcept
{
    NSString* const category = plan.category == Category::playAndRecord
        ? AVAudioSessionCategoryPlayAndRecord
        : AVAudioSessionCategoryPlayback;
    if (![session
            setCategory:category
                   mode:AVAudioSessionModeDefault
                options:static_cast<AVAudioSessionCategoryOptions>(plan.options)
                  error:error]) {
        noteRefused(platform::SoundCall::category, *error, category,
            AVAudioSessionModeDefault);
        return false;
    }
    heldPlan.reset();
    owedCategory = nil;
    // The session lock does not cover the rest of the application, and the
    // picture-in-picture window sets the category too. A call of that kind
    // between the set above and the reads below leaves the session in its
    // state, and what is read then must not stand for the plan: it is
    // remembered only if it agrees with what was asked for, so that otherwise
    // the next apply() sets the category again.
    NSString* const reportedCategory = session.category;
    NSString* const reportedMode = session.mode;
    const NSUInteger reportedOptions = session.categoryOptions;
    if (![reportedCategory isEqualToString:category] ||
        ![reportedMode isEqualToString:AVAudioSessionModeDefault] ||
        (reportedOptions & plan.options & routingOptions) !=
            (plan.options & routingOptions)) {
        static bool reported = false;
        if (!std::exchange(reported, true)) {
            std::fprintf(stderr,
                "Audio session settings differ from the category just set "
                "(options %u asked for, %lu reported); setting it again with "
                "the next use\n",
                plan.options, static_cast<unsigned long>(reportedOptions));
        }
        return true;
    }
    heldPlan = plan;
    heldCategory = reportedCategory;
    heldMode = reportedMode;
    heldOptions = reportedOptions;
    return true;
}

/* Whether the session holds `plan` as setCategory() left it. Setting a
 * category the session already has is not free: on an iPhone a
 * play-and-record one takes hundreds of milliseconds and posts a
 * category-change route notification, on which the output restarts and takes
 * the session again (apply() below). Each such turn blocks the thread that
 * serves the guest's audio, and the guest's capture loses the periods it is
 * owed.
 *
 * The host's picture-in-picture window sets the movie-playback mode on the
 * same session. The guest's sound plays in that mode too, so the playback
 * category in that mode, with the options asked for, holds the playback plan
 * whoever set it. The session itself is asked before anything remembered,
 * which may be older than the window's call (the state left after a
 * recording) or nothing yet: a stream that opens behind the window leaves its
 * mode as it is. */
bool holds(AVAudioSession* session, const CategoryPlan& plan) noexcept
{
    if (plan.category == Category::playback &&
        [session.category isEqualToString:AVAudioSessionCategoryPlayback] &&
        [session.mode isEqualToString:AVAudioSessionModeMoviePlayback] &&
        session.categoryOptions == plan.options)
        return true;
    return heldPlan == plan &&
        [session.category isEqualToString:heldCategory] &&
        [session.mode isEqualToString:heldMode] &&
        session.categoryOptions == heldOptions;
}

enum class Applied : std::uint8_t {
    done,
    failed,
    superseded,
};

/* Gives the session's activation back. */
void deactivate(AVAudioSession* session) noexcept
{
    NSError* error = nil;
    if (![session
              setActive:NO
            withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                  error:&error])
        noteRefused(platform::SoundCall::deactivate, error, session.category,
            session.mode);
}

/* Sets the category the current clients need, when the session does not hold
 * it, and sends the preferred cycle; with `activate`, then activates the
 * session. The guard is asked before each system call, and the activation is
 * the statement right after its last answer.
 *
 * A microphone that takes the session alone deactivates it before it changes
 * the category. Something may have activated the session since its last
 * release, and a category changed on an active one can stop another app's
 * sound, mixing or not. */
Applied apply(const Guard& guard, bool activate) noexcept
{
    @try {
        AVAudioSession* session = [AVAudioSession sharedInstance];
        NSError* error = nil;
        const bool recording = captureNeeds();
        const CategoryPlan wanted =
            categoryPlan(recording, !bluetoothRefused, mixesPlayback);
        if (!holds(session, wanted)) {
            if (activate && recording && !needs[slot(Client::playback)] &&
                !needs[slot(Client::playbackSecond)]) {
                if (!guard())
                    return Applied::superseded;
                deactivate(session);
            }
            if (!guard())
                return Applied::superseded;
            if (!setCategory(session, wanted, &error)) {
                // The microphone worked before the Bluetooth options, and a
                // session that refuses them must not cost the guest it.
                static bool reported = false;
                const CategoryPlan fallback =
                    categoryPlan(recording, false, mixesPlayback);
                if (!recording || bluetoothRefused)
                    return Applied::failed;
                if (!holds(session, fallback)) {
                    if (!guard())
                        return Applied::superseded;
                    if (!setCategory(session, fallback, &error))
                        return Applied::failed;
                }
                bluetoothRefused = true;
                if (!std::exchange(reported, true)) {
                    std::fprintf(stderr,
                        "Audio session refused the Bluetooth microphone "
                        "options; the guest records from the built-in "
                        "microphone\n");
                }
            }
        }
        // Only a preference: a session that keeps another cycle still plays.
        if (const double cycle = preferredCycle(); cycle > 0.0) {
            if (!guard())
                return Applied::superseded;
            (void)[session setPreferredIOBufferDuration:cycle error:&error];
        }
        if (!activate)
            return Applied::done;
        if (!guard())
            return Applied::superseded;
        if ([session setActive:YES error:&error])
            return Applied::done;
        noteRefused(platform::SoundCall::activate, error, session.category,
            session.mode);
        return Applied::failed;
    } @catch (NSException*) {
        return Applied::failed;
    }
}

void retryOwedRestore() noexcept;

/* The system refuses to change the category while a call holds the audio, and
 * a release or a failed acquire that had to give the session back then leaves
 * it in play-and-record. The change is owed: it is tried again at the two
 * moments at which the system may allow it, the end of an interruption and a
 * change of route. Called under the lock. */
void oweRestore() noexcept
{
    static bool watching = false;
    @try {
        AVAudioSession* session = [AVAudioSession sharedInstance];
        owedCategory = session.category;
        owedMode = session.mode;
        owedOptions = session.categoryOptions;
        if (std::exchange(watching, true))
            return;
        // The retry leaves the posting thread: a notification posted by a call
        // made under the lock must not wait for the lock on that thread.
        void (^retry)(NSNotification*) = ^(NSNotification*) {
          dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
              ^{
                retryOwedRestore();
              });
        };
        NSNotificationCenter* const center = NSNotificationCenter.defaultCenter;
        (void)[center addObserverForName:AVAudioSessionRouteChangeNotification
                                  object:session
                                   queue:nil
                              usingBlock:retry];
        if (@available(iOS 27.0, *)) {
            (void)[center
                addObserverForName:
                    AVAudioSessionResumptionRecommendationNotification
                            object:session
                             queue:nil
                        usingBlock:retry];
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            (void)[center
                addObserverForName:AVAudioSessionInterruptionNotification
                            object:session
                             queue:nil
                        usingBlock:^(NSNotification* notification) {
                          // Posted for a beginning too.
                          NSNumber* const type =
                              notification.userInfo[AVAudioSessionInterruptionTypeKey];
                          if ([type isEqual:@(AVAudioSessionInterruptionTypeEnded)])
                              retry(notification);
                        }];
#pragma clang diagnostic pop
        }
    } @catch (NSException*) {
    }
}

/* With no client left, a session the microphone left in play-and-record goes
 * back to playback (idlePlan()), with no activation and no deactivation. A
 * session in any other category is not touched: nothing of the recording is in
 * it, and it may be the host application's. */
void leaveRecordingCategory() noexcept
{
    @try {
        AVAudioSession* session = [AVAudioSession sharedInstance];
        if (![session.category
                isEqualToString:AVAudioSessionCategoryPlayAndRecord])
            return;
        NSError* error = nil;
        if (!setCategory(session, idlePlan(), &error))
            oweRestore();
    } @catch (NSException*) {
    }
}

/* A client that was not given the session took its need back. The category
 * the acquire set for it (play-and-record, for a microphone that then did not
 * open) is not what the clients that remain need: they get theirs again, or,
 * with none left, the session leaves the recording category. Nothing is
 * activated. */
void restoreCategory() noexcept
{
    if (!anyNeeds()) {
        leaveRecordingCategory();
        return;
    }
    @try {
        AVAudioSession* session = [AVAudioSession sharedInstance];
        const CategoryPlan wanted =
            categoryPlan(captureNeeds(), !bluetoothRefused, mixesPlayback);
        NSError* error = nil;
        if (!holds(session, wanted) && !setCategory(session, wanted, &error))
            oweRestore();
    } @catch (NSException*) {
    }
}

/* Tries the owed change again, for the clients there are now, activating
 * nothing. A category that something else set since the refusal stands. */
void retryOwedRestore() noexcept
{
    const std::lock_guard held(lock);
    if (owedCategory == nil)
        return;
    bool untouched = false;
    @try {
        AVAudioSession* session = [AVAudioSession sharedInstance];
        untouched = [session.category isEqualToString:owedCategory] &&
            [session.mode isEqualToString:owedMode] &&
            session.categoryOptions == owedOptions;
    } @catch (NSException*) {
    }
    owedCategory = nil;
    if (untouched)
        restoreCategory();
}

} // namespace

bool otherAudioPlaying() noexcept
{
    @try {
        AVAudioSession* const session = [AVAudioSession sharedInstance];
        const bool holds = session.secondaryAudioShouldBeSilencedHint;
        platform::noteOtherAudio(holds, session.isOtherAudioPlaying);
        return holds;
    } @catch (NSException*) {
        return false;
    }
}

Acquired acquire(Client client, Guard guard) noexcept
{
    const std::lock_guard held(lock);
    bool& needed = needs[slot(client)];
    const bool before = needed;
    needed = true;
    // The microphone starting, or built again after a route change that may
    // allow them, asks for the Bluetooth options once more; the output taking
    // the session does not.
    if (client == Client::capture)
        bluetoothRefused = false;
    switch (apply(guard, true)) {
    case Applied::done:
        return Acquired::activated;
    case Applied::superseded:
        needed = before;
        restoreCategory();
        return Acquired::superseded;
    case Applied::failed:
        break;
    }
    needed = before;
    restoreCategory();
    return Acquired::refused;
}

void release(Client client) noexcept
{
    const std::lock_guard guard(lock);
    needs[slot(client)] = false;
    if (anyNeeds()) {
        // The client that remains holds the session; what changed for it is
        // the category it needs, and giving this one back activates nothing.
        if (apply({}, false) == Applied::failed)
            oweRestore();
        return;
    }
    @try {
        deactivate([AVAudioSession sharedInstance]);
    } @catch (NSException*) {
    }
    // After the deactivation: a category changed on a session that is still
    // active can stop another app's sound. A session left in play-and-record
    // opens a headset's voice link again as soon as something activates it.
    leaveRecordingCategory();
}

bool mixPlayback(bool mixes, bool atOnce) noexcept
{
    // Every plan made from now on has it, whoever makes it.
    mixesPlayback.store(mixes);
    // The end of the mixing otherwise waits for the next acquire: a category
    // changed while the session plays is heard by VoiceOver as a new start.
    if (!mixes && !atOnce)
        return true;
    // The caller keeps a stream's clock, so it does not wait out another
    // thread's activation.
    const std::unique_lock held(lock, std::try_to_lock);
    if (!held.owns_lock())
        return false;
    // Recording mixes with the level and without it, so it is left alone.
    if (!anyNeeds() || captureNeeds())
        return true;
    @try {
        AVAudioSession* session = [AVAudioSession sharedInstance];
        // There is nothing to end where the session does not mix.
        if (!mixes &&
            (session.categoryOptions &
             AVAudioSessionCategoryOptionMixWithOthers) == 0)
            return true;
        const CategoryPlan wanted =
            categoryPlan(false, !bluetoothRefused, mixes);
        NSError* error = nil;
        if (!holds(session, wanted))
            (void)setCategory(session, wanted, &error);
    } @catch (NSException*) {
    }
    return true;
}

void preferIoCycle(Client client, double seconds) noexcept
{
    const std::lock_guard guard(lock);
    const double before = preferredCycle();
    cycles[slot(client)] = seconds;
    // A session a client holds runs at the new cycle now, not at the next
    // activation, which a held claim may never make.
    const double cycle = preferredCycle();
    if (!anyNeeds() || cycle == before || cycle <= 0.0)
        return;
    @try {
        NSError* error = nil;
        (void)[[AVAudioSession sharedInstance] setPreferredIOBufferDuration:cycle
                                                                      error:&error];
    } @catch (NSException*) {
    }
}

#else

bool otherAudioPlaying() noexcept
{
    return false;
}

void preferIoCycle(Client, double) noexcept {}

bool mixPlayback(bool, bool) noexcept { return true; }

Acquired acquire(Client, Guard) noexcept
{
    return Acquired::activated;
}

void release(Client) noexcept {}

#endif

} // namespace uml::audio::session
