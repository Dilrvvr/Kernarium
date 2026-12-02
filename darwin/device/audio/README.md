# Virtio Sound

`UML::AudioDevice` serves Virtio device 25 over the common vhost-user
transport. It exposes three 48 kHz signed-16-bit streams in one function group,
which the guest driver presents as PCM device 0: two stereo playback
substreams, and capture of one or two channels. Mixer controls and jacks are
not exposed. The device owns protocol validation and stream state; each host
output belongs to a `PlaybackSink` and the captured audio to a `CaptureSource`.

## Streams

| Stream id | Direction | The guest sees |
| --- | --- | --- |
| 0 | playback, the first | playback substream 0 |
| 1 | capture | capture substream 0 |
| 2 | playback, the second | playback substream 1 |

The ids are fixed: streams 0 and 1 are what they always were, and a guest that
never opens the second playback substream sees only the stream count change.
There are two channel maps, one per direction, so the second playback stream
shares the first one's. The guest driver numbers a direction's substreams in
stream order, and a second open of PCM device 0 takes the free one; a third
finds none.

Each playback stream has its own state, parameters, outstanding periods, pacing
clock, silence tally, host output and reported latency, so the two start, stop,
release, set up and underrun apart: one in standby (Android's output standby
releases its stream) leaves the other playing. They share the device's one
transmit queue, which carries the stream id of each request, and the output
state described under [Activity](#activity). The first stream is the low
latency one, with the output cycle below; the second runs the same output
with its own parameters, so a guest can give it a deep buffer and mix both on
the host. The second stream's output is made when the guest first sets that
stream up, and goes with the guest at a device reset, so a guest that plays on
one stream has one output in the audio session, as it always did: the other
makes no call into the session and reads nothing of it until the guest opens
its stream.

macOS and Android enable the service with `--audio`; Kernarium supplies it to
every guest it runs.

## Timing

The transport worker (`uml-audio`) runs the device at user-initiated quality of
service, never real-time, and polls one descriptor, which the
device's `PeriodClock` owns. The clock is the only time base the device uses,
so tests inject one and advance it by hand. The Apple output signals the worker
from AVFAudio callbacks through a bounded completion ring, and the callback path
does not allocate or lock. iOS owns `AVAudioSession` interruption and route
recovery inside `ApplePlaybackSink`.

## Output cycle

While a stream plays, the host output runs at an IO cycle of a quarter of the
guest's buffer, between 64 and 512 frames (`OutputCycle`): the output consumes
a cycle at a time, so a guest with a short buffer keeps time to refill it, and
a long buffer keeps the usual cycle. macOS sets the cycle on the output device
for this process, to the shortest either stream asks for (`OutputCycles`): a
stream that starts again after its release, as a guest recovering from an
underrun does without setting the stream up, asks again, and the release of one
stream sets the cycle the other asks. iOS asks the audio
session, which runs at the shortest cycle its clients ask for, rounded to one
the hardware supports. Each playback stream's output is a client of the session
(the second output has its own engine and player, as the microphone has), and
the session ends when the last client lets go.

## Playback pacing

The guest's playback pointer advances with each completion, so the device must
complete periods at the rate real playback would. When the host output cannot
play, the device discards the data and completes each period one period of real
time after the one before, on its `PeriodClock`. A start the output refuses
does not fail the guest's `PCM_START`, and the guest never sees an I/O error
from an output problem. A stopped stream holds its queued periods; a released
stream returns every queued period at once, as the Virtio sound specification
requires.

## Underruns

The Apple output counts the times it ran out of the guest's sound while the
guest played (`UnderrunWatch`): the player had consumed every period it was
given, and the next one reached it more than one output cycle later, so it
played silence in between. The output's completion handler only stores the
time the player ran dry; the device's thread, which hands the periods in,
counts, so nothing on the audio thread takes a lock. A stream that ends counts
nothing. The count is the process's, the sum of both streams' outputs, and a
platform figure (`platform/audio_figures.hpp`), and the
session record's history rows carry it as `underruns`
([`../../runtime/session_record.hpp`](../../runtime/session_record.hpp)).

## Latency

A completed period's status reports, as the device latency, how long its sound
still takes to be heard. The guest adds it to the frames it still has queued
(ALSA's `snd_pcm_delay()`), so it never counts queued periods. A period the
output consumed reports the output's own latency, including the IO cycle by
which it reads ahead, measured whenever the output starts; a period nothing
plays (paced, muted or released) reports 0. A media stream with a cushion adds
the periods ahead (see [Media cushion](#media-cushion)).

## Release

A guest recovers from an underrun by stopping, releasing, preparing and
starting its stream within about ten milliseconds, and Android's output standby
releases the stream too. A release therefore stops the player and hands its
periods back at once, and waits `ReleaseDeferral::bound` (400 ms) for a start
before it pauses the engine and gives the audio session back (`front`; the
`media` mode keeps the session). A start inside the bound finds the engine
running and the session claimed, and asks the system for neither. The first
release's time is the only one: a prepare or a further release of a stream that
was not started again does not move it, so a stream that is prepared and never
started ends at it like any other, and a start after that asks for the session
again. A release that waits counts as a live stream for the session's plan, so
that the media mode giving way to the front mode (the return from Picture in
Picture) keeps the claim for the start that follows, and a claim the system took
is given back by the end, after the engine's pause. What the release owes at
once is done at once (`ReleaseDeferral::mustEndAtOnce`): the host's pause or
hold, a session the output does not hold or the system took, an interruption, an
output that did not run the stream (failed, muted or waiting for a route or a
session, or an engine with no route to play on at the release), a stream set up
again with new parameters, and a reset. macOS has no session, so there only the
engine's pause waits. The device thread's timer wakes it at the deadline, and
the sink cancels the timer when it is reset or destroyed.

## Interruptions on iOS

When the system takes the audio session (a call, Siri, another app's audio),
`ApplePlaybackSink` mutes: nothing reaches the player, and the sink completes
the guest's periods as `played` on the schedule the hardware would have kept
(`MuteClock`), so the guest sees no pause and its clock keeps its rate. The sink
takes the session back when the system recommends resuming or once no other app
plays primary audio, and it never takes the session from an app that still
plays. The interruption belongs to the session, not the stream: a stream that
starts during one, or the guest suspending and resuming, joins the mute. The
interruptions are on record in the session layer (`interruption_record.hpp`),
counted by each output's observer in the notification itself, so the second
output, made when the guest first opens its stream, joins an interruption that
began before it existed: it asks for no session until the interruption is over.
Taking the session back runs on another thread while the mute clock goes on, so
no guest write waits longer than its stream's buffer lasts.

iOS 27 reports an interruption through the session becoming inactive, which
carries an interruption context for the system's own, and the system's
resumption recommendation. Earlier iOS reports both in
`AVAudioSessionInterruptionNotification`, whose end carries the same advice in
its options. The sink and the microphone observe whichever the running system
posts. The sink acts on interruption events in the order they arrived, an end
that a later beginning overtook being skipped, and the microphone ignores a
route change that began before an interruption did. The engine and player calls
that report an error exist from iOS 27; earlier systems use the calls without a
report, and a player that is not playing after its start is a failed start.

An engine made on an output route that was lost (the app spent time in the
background) never starts again, so the sink replaces it. A start with no route,
or with a session the system will not activate yet, plays muted and starts a
fresh engine once a second for up to 15 s before it reports the output as
unavailable, naming which of the two it waited for; an interruption ends that
wait, and the wait begins again if the route is missing when the interruption
ends.

On iOS a stream with the cushion's slots waits in the same mute when the output
does not start or restart (after a route change, at a start, or when the engine
or player will not run once the session came back), keeping the sound it holds
and the session it took: it asks again once a second, never while another app
plays, and gives up once after 15 s of time the app ran, a suspension counting
for nothing and one attempt made at the wake first. The sound goes to the
player only once the player runs (and, for media the host holds, is paused);
an engine under a player that would not play, or that raised, stops. The end
gives every period and the session back and leaves the stream running, so that
the next route change or start asks the output again; macOS and a stream with
no cushion fail as before.

## Background

The application that hosts the guest sets how the output behaves while it is
not in front, through the `AudioBackground` it gives the service
(`audio_background.hpp`; the runtime API exposes it as `set_audio_background`).
The mode is applied on the device thread, and setting it wakes that thread. It
applies to each playback stream's output alike, and each output claims and gives
back the session as its own client; the rules below are about one output.

- `front` is the output as described above: a stream's release gives the audio
  session back (see [Release](#release)).
- `paused` plays nothing, holds no session and refuses to take one. The output
  hands its queued periods back unplayed and the device paces the guest on its
  clock, so the guest sees no error and the system can suspend the application
  even if the guest went on sounding. A stream that starts while paused runs the
  same way. When the mode ends under a running stream, the output starts as the
  guest's own start would, with every check that has.
- `media` keeps the audio session when the guest releases its stream or sets it
  up again, until the host holds the guest, the device is reset, the output
  fails or the mode leaves with no stream. A guest that restarts its stream
  after Android's output standby reuses the claim and needs no new
  activation, which the system may refuse an application in the background.
  Setting the mode again, and the end of a hold, take a session the output no
  longer holds, which is how the application prepares the output for a remote
  command before it wakes the guest. While another app holds the session (an
  interruption) nothing is claimed; the stream's start takes it back once that
  app lets go. On iOS, while the application says the guest's media session is
  paused (`set_audio_media_paused`) and the guest has written only digital
  silence for 150 ms, its whole buffer and the output's latency (for a second
  once a rest has ended), the engine rests (`playback_rest.hpp`): it pauses
  with the session kept, and the periods keep completing on a clock that
  carries on the output's own schedule. At the first period that is not silent,
  or when the word, the mode or the hold ends it, the clock passes to the mute
  and the output starts again on the thread that takes the session back, as
  after an interruption, so the guest's ring never waits for the start. Sound
  that arrives while the engine restarts after a rest is completed on the
  clock and not played. No other silence rests, and macOS never does.

The hub keeps levels, not a history: the mode with the number of times the
application set it, whether the kept media session is paused, the media
cushion's depth, whether the host holds the cushion's media and how many times
it dropped it, and the host's hold (the generation of the latest hold and
whether it is on). The output reads them on the device thread at every turn,
and a setting wakes that thread, so the latest word is the one acted on. A
device reset ends the guest the earlier requests were about: the mode stays,
and a request that was not yet applied does not claim a session behind the
reset. An output made later starts from the mode in force. A mode change that
arrives while the thread that takes the session back is running waits for the
engine's hand-back, so the clock keeps serving the guest. Entering `paused`
ends that thread, stops the output's I/O, holds the periods it had on the
device's clock, and only then gives the session back.

The host's hold is the process's runtime telling the output that the guest is
confirmed asleep (`runtime/guest_hold_participant.hpp`): from its begin, after
the suspension is confirmed and before the guest's files are flushed, to its
end, after the guest is brought back, the output behaves as paused whatever the
mode. The hold ends before the guest is woken, but the end only wakes the sound
thread, which takes the media claim then; the guest's wake does not wait for
it, so a stream the guest starts at once is decided at its own `PCM_START`
request. The runtime's fence accepts a moment only when the hub says it is
settled: no thread of the device is inside a call, its construction or its
teardown, and an attached device has acknowledged the hold in force, which it
does at the end of a call once neither output holds a claim on the session or a
thread that could take one.

`output_claim.hpp` is the output's claim on the session and the rules for
changing it, over a port the Apple output backs with `audio_session.hpp`. A
claim is good while the session's epoch, which the output's notification
threads advance when the system takes or deactivates the session, is the one
the activation was decided at; every activation is decided from the inputs read
at one moment and the session layer asks its guard before each system call, so
that an activation does not start once the epoch, the mode or the hold moved.
A claim that is no longer good and serves no stream is given back, and giving
the session back never activates it.

## Media cushion

While the application keeps the guest's media going behind the screen, the
device counts a media stream's periods as played before the output has played
them, so that a stall of the guest shorter than the cushion costs no sound and
no restart of its stream. The application sets the depth
(`set_audio_cushion`, runtime API 57; 0, the default, leaves the output exactly
as it is without a cushion, and a process that never sets one never reads the
levels below) and tells the output what became of the media
(`audio_cushion_command`: hold, resume, flush). `media_cushion.hpp` is the
account of one stream: the periods the guest gave and is still owed a
completion for (`outstanding`) and the ones it was told are played that the
output has not consumed (`ahead`, the cushion); the device completes, and the
sink holds the sound.

- A media stream is a playback stream whose period is 1024 frames or longer
  (the image's deep output has 2048, its low-latency output 240), whichever
  stream id the guest gave it. The cushion builds only in the `media` mode
  while the host holds neither the guest nor its media.
- The device completes the oldest outstanding period early as soon as a newer
  one has arrived and fewer periods than the depth are ahead, so the guest
  refills as fast as it can and no faster. The last outstanding period is
  never completed early or by the output's consumption (the hold-back): the
  guest's ring never runs empty while it is stalled, so it never underruns and
  never restarts. It is completed by the next arrival, a stop, or after five
  seconds, so a drain that waits for it is not left waiting.
- Every completion of a stream with a cushion reports the periods ahead plus
  the output's own latency, so `snd_pcm_delay()` and the presentation position
  the HAL derives from it are what is heard: players that follow
  `AudioTrack.getTimestamp` or the media framework's clock keep the right
  position, and one that counts the frames it wrote shows its position ahead by
  up to the depth. A player that compares the timestamp with the playback head
  sees them differ by the depth plus the guest's ring (3199 ms at a depth of
  3000 ms and 6186 ms at 6000 ms on the image's deep output). After a pause
  the host held, `AudioTrack.getTimestamp` of a track on that output reads up
  to the depth ahead of the sound that is heard until the heard sound catches
  up; the sound and the playback head are right.
- The sink holds the cushion in slots beyond the guest's periods (`reserve`;
  8 KiB per 2048-frame period, about 0.6 MB per 3 s), is told which of its
  periods are the cushion (`markAhead`), and keeps them across the paused mode,
  a change of route, an interruption and a rest of the engine. A rest waits for
  the silence to outlast everything the sink holds. A sound held for a pause
  also keeps the guest's own ring, so what a stream retains is the depth's slots
  plus the ring's periods (70 plus 4 of 2048 frames at a depth of 3000 ms).
  The sink's clocks stand still while the host holds the media, and sound
  parked for a pause is scheduled once on recovery.
- Hold, flush and the delay of a release apply to a stream that owns a cushion
  or builds one in the `media` mode; a stream in front with none behaves as with
  a depth of 0, and the cushion that is there drains through the foreground. A
  stream already running when the cushion is turned on accounts for the periods
  it has outstanding in the order they came, and every period the guest owns
  is returned at its release.
- When the mode leaves `media` for `front`, the cushion drains: one period is
  completed early for every two the output consumes, so the guest runs at half
  of real time until the cushion is gone, and the reported delay shrinks
  without a jump. A depth of 0 does the same for what is still ahead.
- `hold` pauses the player and keeps everything it holds; nothing completes
  meanwhile and the cushion does not grow. `resume` plays on from where it
  stopped. `flush` drops all the sound the sink holds that the guest was told is
  played; the periods the guest still owes are timed on the device's clock and
  complete one period of real time apart.
- A stop of the guest's stream plays the cushion out and stops the sink when it
  has (when only periods the device times itself remain, as after a sink that
  gave up discarded the rest); a start before that needs no start of the sink.
  A release does the same
  with its release; new parameters of another geometry and a reset end the
  play-out and drop what is left.
- The sound held for the person's pause stays when the guest ends its stream
  meanwhile (the guest does so after about 17 s of a hold). The guest's next
  setup of the same geometry and its start continue behind that sound, which
  plays first and then the new data, with the sink neither set up nor started
  again; the delay it reports includes the held sound. A flush (a seek, a skip,
  a track change, the end of the session), new parameters of another geometry
  and a reset end it, as does a hold nobody resumes after ten minutes
  (`MediaCushion::heldReleaseBound`, which the guest's start does not cancel
  while the hold lasts). A flush also reaches sound that plays out after a
  release, and one that arrives with the replacement of a held session is
  applied before the sound plays. The adopted stream's new periods wait for its
  start, on the guest's ring, and the start wakes the transport to ask for
  them; a second release before the start gives the sink up, wakes the
  transport, and returns them as the released stream's periods (played, at no
  delay). Back at the
  front the held sound waits for the resume like the guest's own and then
  drains. A stream that ends with no hold plays out as above and is not
  continued. The null output keeps the guest's ring at such a release as the
  player does.
- The console says `Audio cushion: <state>, <ms> ahead of <ms> (<periods>), the
  guest holds <n>` when the state (`building`, `full`, `draining`, `held`,
  `empty`) changes and every two seconds while it builds or drains.

## Activity

The device and the output report what the guest's sound does, in the order it
happens, to the observer the application sets on the `AudioBackground`
(`set_audio_activity_callback`). The observer runs on the device thread and
returns promptly.

- `started`, `stopped` and `released` follow the guest's `PCM_START`,
  `PCM_STOP` and `PCM_RELEASE` of a playback stream when they succeed, as the
  output's state: the output is as active as its most active stream. A start is
  reported when no other stream runs, a stop when no other stream is still
  running, and a release when no other stream is running or stopped, so a guest
  that plays on one stream and starts and stops the other sees the events of
  the first. A device reset ends both streams the way the guest would:
  `stopped` if either ran, then `released` if either had been prepared.
- `silent` is said once when the guest has given a running stream 60 s of
  digital silence, in frames, or nothing at all for 60 s of the host's clock
  while it ran (a period covers its own length of the stream's time, up to the
  buffer; time stopped, released, prepared or held by the host counts for
  nothing). A stop of the whole process that no hold covers (system sleep, a
  suspension the guest did not confirm, a debugger) counts as idle time, since
  the clock keeps running, so `silent` and `sound` can be published together at
  the first wake. A hold begins or ends for the count at the moment the device
  first sees it, so the wake's latency (tens of milliseconds at most) counts as
  running time and spends a period's cover, and `silent` can come that much
  early around a hold. Each stream keeps its own count, which accumulates
  across its stops, releases and reopenings, and the output is silent only when
  every running stream's count is: a stream that plays is never called silent
  because the other is, and one that starts while the output is silent joins the
  silence, so only its own audible period ends it. A stream whose own count is
  silent that starts while the output is sound begins a fresh minute, since an
  audible period anywhere restarts it. When the stream that played stops, the
  output is silent if the streams still running are. The periods handed in
  while a stream prepared are folded at its start, against the count it starts
  with, in the order they came. A period counts when it
  reaches a running stream,
  at its acceptance, whatever the output does with it afterwards; the periods
  handed in while the stream only prepared (as many as the guest hands in: the
  output may give some back before the start) count in their order at
  `PCM_START`, and a release, new parameters or a reset drops them. `sound` follows at the first audible period the guest
  gives a running stream, on either stream, also a new one that was never itself
  reported, once per change from silence to sound. An audible period before any
  report restarts the count. Only a device reset (or a guest restart) returns
  to "not silent, zero accumulated".
- The output's state is one pair on the `AudioBackground`: the stream (started,
  stopped or released) and the silence (silent or sound), published as one word
  by the sound thread after each change and before the event is reported, and
  read with one load, which is the runtime's `get_audio_activity`. A reader
  never sees the stream of one moment with the silence of another; with no
  device the pair is released and sound.
- The system's interruptions and route changes are not events of the hub: the
  application observes them from iOS, and the output acts on them as described
  under Interruptions on iOS.

## Limits

- The hub knows nothing of interruptions or routes; the application learns
  them from iOS.
- Guest media that an interruption paused resumes only on iOS's end notice with
  "should resume"; the output's own unmute after the other app stops covers a
  running stream only.
- An activation can still begin after an interruption, a pause or a hold has
  started, in the window from the guard's last load to the system call of
  `setActive`, or as that call itself, which has no wall-clock bound; a success
  is given back by the plan or at the hand-back, and a refusal is treated as
  one.
- SILENT and SOUND describe the periods the guest gave a running stream, and up
  to one buffer of them can be cut by a stop before it is heard.
- A loader handler can hear events from before it was set, and up to 32 wait
  while the main queue is busy; the query returns the state at the query, which
  can be newer than the event.
- A media-services reset is handled as the application handles it; the output
  adds nothing.
- A guest that suspends itself keeps the media claim until the host holds it.
- A hold fails, as holds fail, and keeps the guest's files locked, when the
  output cannot acknowledge it within the hold's budget: the sound thread
  stays inside a device call, as an activation or a recovery (one activation
  and up to two engine starts) can make it, or a recovery that was cancelled is
  still running outside every call and is collected only when it ends; the
  output stays paused until the resume.
- An end notice posted while the process is suspended reaches the application
  only when iOS runs it again.
- The output state read when an interruption begins is the state at that read.
- A guest crash that freezes the sound thread keeps the claim until the process
  ends.
- The hold gives back the playback client only; a microphone the application
  left on keeps its own claim on the shared session.

## Capture

While the guest records, the device completes one receive buffer per period of
real time on its `PeriodClock`, from `PCM_START` on, whatever the capture source
holds, so the guest's capture clock never depends on a source. A guest that
falls behind loses the oldest audio. The `CaptureSource` fills the front of each
period and leaves the rest zero, and it cannot fail a stream: one that cannot
deliver audio returns nothing and the guest records silence. The default source
is silent, which is what the Android audio policy's built-in microphone needs
to open input streams.

## Microphone

The product records from the host microphone only when the user turns the
Microphone setting on. Off is the default: the guest records silence, nothing
reads or opens the microphone, and no permission prompt can appear.

- `MicrophoneSwitch` holds the setting and the system's permission behind it
  (`UML::MicrophoneAuthorization`). Only the user's act of turning the setting
  on, `enable()`, can show the system prompt; `restore()` carries an earlier
  choice into a new run and never asks. A denied or not-yet-asked microphone is
  the same silence as an off one.
- `MicrophoneCaptureSource` runs the `MicrophoneInput` only while the guest
  records and the switch is active, so the system's recording indicator is lit
  only while a guest listens, and while the switch's standby holds: a camera of
  the guest is in video mode (`CameraDeviceOptions::onVideoMode`), which is
  when the guest is about to record and the system needs time to open the
  microphone. Standby opens the input before the guest starts (mono until a
  recording has said otherwise, opened again if the recording asks for other
  channels). The guest's start is a boundary (`CaptureRing::restart`): what the
  ring held, what the sample-rate converter holds (`MicrophoneTap` resets it),
  a buffer the audio thread received before it and writes after it, and the
  frames of a buffer that began before it are dropped, so the recording begins
  with audio captured after the start, not with sound from before it, and keeps
  what the audio thread writes while the start is made. It
  changes neither the setting nor the permission, and it closes with video mode
  unless the guest is recording. The indicator is lit, and a Bluetooth headset
  is on the hands-free profile, from the open to the close, not from the
  recording's start to its end. An application that records with no preview is
  in video mode if it asks for the picture stabilized, as Android's record
  template does; one that records without asking opens the microphone when it
  starts, as before.
- On iOS the microphone never takes the audio session from an app that plays or
  records, such as a call. The session is shared with the output
  (`audio_session.hpp`); macOS has no audio session.
- The shared session's category is set only when the plan or the session's
  reported settings changed.
- While the guest records, a connected Bluetooth headset is the input, over the
  hands-free profile (full bandwidth where the headset supports high-quality
  recording), and the headset's output moves to that profile too, at telephone
  quality where it has no better, until the recording stops. Playback alone
  keeps the playback category and A2DP (`audio_session_category.hpp`). A route
  change under a recording, a headset connecting or leaving, builds the
  microphone's engine again on the same session, and the output restarts on the
  new route and measures its latency again.

macOS enables it with `--audio-input=host` (`silent` is the default): the
launcher turns the switch on at start, which is when macOS asks, on behalf of the
app that started it. Kernarium's Microphone setting is described in
[`../../../Kernarium/README.md`](../../../Kernarium/README.md).

## Null output

`--audio-output=null` selects a sink that plays nothing: every period is
discarded and paced as above, and a hold of the media stops the pacing as it
stops a player, so the cushion and the guest's position behave as with the
host's output. A conformance campaign uses it so that tone-playing
tests make no sound. `host` is the default.

The iOS Simulator's runtimes, and no device runtime, give the same sink to a
launch with `KERNARIUM_AUDIO_OUTPUT=null`, so that a test run makes no sound on
the Mac; the schemes and the Simulator test entry points state it
([`Kernarium/README.md`](../../../Kernarium/README.md#automation-runs)). The
device's activity events and the host's hold are the same as with the host's
output; only the claim on the audio session and its interruptions and route
changes are absent, since nothing is played.

## Tests

`virtio-sound-protocol` (with the activity events), `virtio-sound-microphone`
(over fakes, never opening the microphone or showing a prompt),
`audio-background-hold` (the mode, the observer, the session lease and the
release that waits for a start, over a fake session), `audio-mute-clock`,
`audio-output-recovery` (the output's waits, how they end and what a stream with
the cushion does when the output will not start), `audio-output-cycle`,
`audio-interruption-record` (what an
output made during an interruption knows), `audio-underrun` (when the output has run dry),
`audio-service-thread` (the worker's quality of service),
`audio-session-category` (the session's category and options),
`audio-output-rest` (when the engine rests and restarts for a paused media
session, with the guest's ring and a start that takes as long as the device
measured, and for the sound a cushion holds),
`audio-media-cushion` (the cushion's account) and `audio-media-cushion-device`
(the device with a player model on a test clock: build and drain rates, stalls,
a late worker, hold-back, pause, flush, play-out and the activity events),
`guest-virtio-sound-suspend` (a guest suspended under a playing and a paused
stream, see [`../../../kernel/common/README.md`](../../../kernel/common/README.md)),
`guest-virtio-sound-delay` (a guest's `snd_pcm_delay()` against when its
last period completes) and `guest-virtio-sound-two-streams` (a guest that opens
both playback substreams, plays on them at once, and closes and opens one
beside the other, with the null output) cover the device.
`UML_TEST_APPLE_AUDIO=ON` adds `apple-audio-playback`, `apple-audio-interruption` (on iOS 27, and
`apple-audio-interruption-ios26` on iOS 26, the floor; they check the
interruptions and the modes) and
`guest-virtio-sound-delay-host` (see
[`../../../docs/testing.md`](../../../docs/testing.md)); a real interruption on
a device comes from Kernarium's `AudioInterrupter` test application (see
[`../../../Kernarium/README.md`](../../../Kernarium/README.md)).

The real microphone is checked by hand, because granting access is the user's
act: start a guest with `--audio-input=host`, answer the prompt, and record in
the guest (`tinycap` on Android, `arecord` on Linux). The recording indicator
lights while the guest records and goes out when it stops; with the setting off,
or access denied, the capture is silence at the same rate. A Bluetooth headset
is checked the same way on an iPhone or iPad, connected before and during the
recording.
