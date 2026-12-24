// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace uml::audio::session {

/* `playback` is the guest's first output stream, `playbackSecond` its second
 * one (a second player of the host's output); each is a client of its own, so
 * that one stream's release never gives the session back under the other. */
enum class Client : std::uint8_t {
    playback,
    capture,
    playbackSecond,
};

/* The process's one audio session, shared by the guest's playback streams and
 * its microphone. iOS routes audio by the session's category, so it is chosen
 * from who needs it: playback alone uses the playback category, and the
 * category becomes play-and-record, still mixing with other audio, only while
 * the microphone is being captured, and returns to playback when capture
 * leaves. Only while the microphone is captured may a Bluetooth headset be the
 * input (audio_session_category.hpp has the options and what they cost the
 * headset's output). The category is set only when the plan or the session's
 * reported settings changed, and in the playback category the movie-playback
 * mode of the host's picture-in-picture window is no change. The session is
 * deactivated when no client is left, and one still in play-and-record then
 * returns to playback, mixing with other audio. A category changed on an
 * active session can stop another app's sound, so a microphone that takes the
 * session alone deactivates it before it changes the category too. A category
 * change that gives the session back is best effort: one the system refuses,
 * as while a call holds the audio, is tried again when an interruption ends or
 * the route changes, with no activation and only if nothing else set a
 * category since.
 *
 * acquire() reports whether the session was activated, refused by the system
 * (the client then is not counted), or superseded: the caller's guard said
 * no. macOS has no audio session, and the calls do nothing. */

/* What a caller asks again, just before each system call an acquire makes: the
 * category change, the preferred IO cycle and the activation. A false answer
 * makes no further call for the client, takes back the client's need and
 * returns `superseded`. A client that is not given the session, superseded or
 * refused, may have had the category changed for it by then (play-and-record
 * for the microphone), and the clients that remain get the category they need
 * again, with no activation; with none left the session returns from
 * play-and-record to playback. The guard runs under the session's lock, so it
 * must be quick, never call back into this layer, and read live values only. A
 * null `check` always says yes. The call itself, once begun, and the window
 * between the last answer and it, are not covered. */
struct Guard final {
    bool (*check)(const void* context) noexcept {nullptr};
    const void* context {nullptr};

    [[nodiscard]] bool operator()() const noexcept
    {
        return check == nullptr || check(context);
    }
};

enum class Acquired : std::uint8_t {
    activated,
    refused,
    superseded,
};

[[nodiscard]] Acquired acquire(Client client, Guard guard) noexcept;

/* An acquire nothing can supersede. */
[[nodiscard]] inline bool acquire(Client client) noexcept
{
    return acquire(client, {}) == Acquired::activated;
}

/* Whether the playback category mixes with other audio, for the process's one
 * session, false at the start (audio_session_category.hpp has the plan; a
 * recording mixes either way). A session that a client holds is set at once,
 * with no activation, when `mixes` begins; its end waits for the next
 * acquire() unless `atOnce`. A change the system refuses is made again at the
 * next acquire(). It waits for no other thread: false where another's call
 * holds the session, and the caller asks again; every plan made meanwhile has
 * the level. Does nothing on macOS. */
[[nodiscard]] bool mixPlayback(bool mixes, bool atOnce) noexcept;

/* Takes back the client's need. The session is deactivated only when no client
 * is left, and then leaves the recording category if it is in it; while the
 * other client still needs it, release sets the category that client needs and
 * sends its cycle, and never activates the session. */
void release(Client client) noexcept;

/* The IO cycle, in seconds, that `client` asks for while it holds the session
 * (0 asks for none). The session runs at the shortest cycle its clients ask
 * for, rounded by the system to one the hardware supports. It is sent with the
 * next acquire(), and at once when the shortest cycle changes while a client
 * holds the session. macOS configures each output engine itself, and the call
 * does nothing there. */
void preferIoCycle(Client client, double seconds) noexcept;

/* Whether another app plays audio that wants the session to itself (the
 * session's secondaryAudioShouldBeSilencedHint). It is the question a client
 * asks before it takes the session back without being told to: a client must
 * never take it from an app that is playing or recording, such as a call.
 * Always false on macOS. */
[[nodiscard]] bool otherAudioPlaying() noexcept;

} // namespace uml::audio::session
