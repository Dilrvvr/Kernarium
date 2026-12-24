# Virtio Sound

`UML::AudioDevice` serves Virtio device 25 over the common vhost-user
transport, exposing three 48 kHz signed-16-bit streams on guest PCM device 0:
two stereo playback substreams and one 1- or 2-channel capture substream (no
mixer controls or jacks). The device owns protocol validation and stream state;
host output belongs to `PlaybackSink` and capture to `CaptureSource`.

macOS and Android launchers enable it with `--audio`; Kernarium supplies it to
every guest. A launch with the device gives the guest's driver 10 s for the
answer to a control message instead of its own 1 s
(`virtio_snd.msg_timeout_ms`, `message_timeout.hpp`; a value stated for the
launch wins), and the device names an answer that took 300 ms or more on the
standard error.

## Streams

| Stream id | Direction | The guest sees |
| --- | --- | --- |
| 0 | playback, first | playback substream 0 |
| 1 | capture | capture substream 0 |
| 2 | playback, second | playback substream 1 |

Stream IDs are fixed; the two playback substreams share one transmit queue and
channel map but maintain independent state, pacing, latency and host outputs.
The second playback output is created lazily on first setup and torn down on
device reset, so single-stream guests allocate only one audio-session client.

## Playback

- **Timing and IO cycle.** The `uml-audio` transport worker runs at
  user-initiated QoS on a single `PeriodClock` (injectable for tests); Apple
  AVFAudio callbacks signal it via a lock-free bounded completion ring. While
  playing, host IO cycle adapts to a quarter of the guest buffer within
  `OutputCycle` bounds (`playback_output_cycle.hpp`).
- **Pacing, latency and underruns.** When host output cannot play, the device
  discards audio and paces completions on `PeriodClock` so the guest never sees
  an I/O error. Completed periods report downstream output latency (plus any
  cushion ahead; 0 when paced, muted or released) for `snd_pcm_delay()`.
  `UnderrunWatch` counts dry-player gaps on the device thread as a process-wide
  platform figure reported in session records
  ([`../../runtime/session_record.hpp`](../../runtime/session_record.hpp)),
  with what the output and the audio session last did: iOS's answers about
  other apps' audio, the last interruption, each stream's state and the last
  refused session call, in numbers and the host's own words.
- **The shared session's category** is set only when the plan or the session's
  reported settings changed. Playback alone does not mix with other apps'
  audio unless the host says so (`set_audio_output_mix`, in front only); a
  recording's category mixes either way. In the playback category the movie-playback mode,
  which the host's Picture in Picture window sets, counts as the standard one
  the output sets: it alone does not make a stream that opens behind that
  window set the category again.
- **Deferred release.** `PCM_RELEASE` returns queued periods immediately but
  defers pausing the engine and releasing the iOS audio session for
  `ReleaseDeferral::bound` (`release_deferral.hpp`) so rapid underrun recovery
  reuses the active session; forced releases (`ReleaseDeferral::mustEndAtOnce`)
  end immediately.
- **iOS interruptions and recovery.** During system audio interruptions
  `ApplePlaybackSink` mutes and paces completions on `MuteClock` without
  stealing the session from an active app, sharing interruption state across
  outputs via `interruption_record.hpp`. An interrupted output takes the
  session back when iOS advises resuming or no other app plays. One rule lets
  it take the session whatever plays: iOS has said that the interruption is
  over, the application is in front, and it came to front, or the guest started
  there, since that interruption began. It is asked at a start and at the muted
  stream's poll, until the output has taken the session back and plays, another
  interruption begins or the application leaves; an activation it allowed is
  refused if the application has left the front by then. A take that fails is
  made again at the poll's pace a bounded number of times. A host that never
  sets a mode has no such front, and media the host holds are left as they are.
  Stale engines from lost routes are replaced and retried on a bounded
  schedule (`playback_output_recovery.hpp`). A guest START that reaches an
  output in a restart wait requests an immediate retry unless one is already
  in flight.
- **Back in front.** A wait that was behind the screen at some time while it
  lasted (it began there, or the app left the front during it) and ran out
  (the app was suspended past its deadline, or the session was refused to an
  app that was not active) leaves the output failed with the stream running.
  So does a start behind the screen whose engine refuses it and that is not
  waited for (a stream with no cushion); an exception is never asked again.
  The sink must observe the non-front mode for this: it reads the mode's
  latest level (`audio_background.hpp`) whenever it refreshes, so a mode that
  is replaced before the next read is not seen. When the app is in front
  again, nothing else owns the output and the stream still runs, the output is
  asked for once more: a fresh wait with a full limit whose first poll is at
  once and declines while another app plays. On every stream, whatever its
  cushion, that wait's attempts check as late as the session layer allows that
  no other app plays (`FrontRetry`, `guardsActivation`,
  `playback_output_recovery.hpp`). On iOS a kept engine is prepared, at the
  guest's PREPARE or after a change of its configuration, only while the output
  holds its session, because preparing may activate it (`mayPrepareEngine`);
  otherwise the start prepares it.
  Where the rule above for an ended interruption applies, that wait takes the
  session whatever plays. That wait owes nothing; a wait that was in front
  throughout, and every other failure, asks again only on a change of the route
  or a start.
- **A stream set up again.** On iOS the second and later set ups of a stream
  in the front mode make the output's engine stale
  (`replaceEngineWhenSetUpAgain`, `playback_output_recovery.hpp`): the next
  start the session allows replaces it with an engine made for the stream,
  and the set up itself makes none. A kept engine can stall at its first play
  after the session's category changes under it, as a recording that starts
  over reopened playback changes it. The first set up, a start with no new set
  up (underrun recovery), any other mode and macOS keep the engine. An engine
  that refuses to start with its route up is replaced and tried once more,
  whether it was kept or made for that start. A replacement of an engine that
  had its route, which finds none, is followed by one more engine at once,
  before the wait for the route begins.

## Background

The host application sets background playback policy via `AudioBackground`
(`audio_background.hpp`, runtime API `set_audio_background`), applied on the
device thread to all playback outputs:

- `front`: releases the audio session on stream release (after deferred release).
- `paused`: plays nothing, holds no session, and paces periods on `PeriodClock`
  so iOS can suspend the app while the guest keeps writing.
- `media`: retains the audio session across stream releases and standbys until
  host hold, reset, failure or mode change with no stream, allowing background
  restarts without reactivation. On iOS, when `set_audio_media_paused` is set
  and the guest writes sustained digital silence, the engine rests while
  keeping the session and restarts asynchronously on audible audio
  (`playback_rest.hpp`).

During a confirmed guest hold (`runtime/guest_hold_participant.hpp`), outputs
behave as `paused` regardless of mode and acknowledge the hold once no session
claim or activation thread remains active. Session claims are guarded against
stale epochs, mode changes and holds (`output_claim.hpp`, `audio_session.hpp`).
Whether another app plays (the system's secondary-audio hint, a round trip to
the audio daemon) is asked of the session only where a decision rests on it,
never per device event: the plan's media pre-claim (once, at the head of a look
at the media mode's edge, so that the answer is the one from before anything
the look does), a start or an end of an interruption with no advice to resume,
an attempt to take the session back, and the mute's once-a-second poll.

## Media cushion

For background media resilience, `set_audio_cushion` (runtime API 57; 0
disables) and `audio_cushion_command` (`hold`, `resume`, `flush`) maintain a
host-buffered playback cushion ahead of the guest on deep-buffer streams
(`media_cushion.hpp`, built only in `media` mode when unheld):

- Early period completions keep the cushion filled while holding back the
  oldest outstanding period so guest stalls do not underrun; reported latency
  includes periods ahead so `snd_pcm_delay()` and `AudioTrack.getTimestamp`
  track audible playback (after a host-held pause, `getTimestamp` may read
  ahead until heard sound catches up).
- Leaving `media` for `front` (or setting depth 0) drains the cushion smoothly
  at half real time without a clock jump.
- `hold` pauses playback while preserving the cushion and guest ring. On iOS,
  once `set_audio_media_paused` also reports the media session paused, the
  held output's engine pauses with its queue kept, so that the system sees the
  output stop; the end of the hold starts the engine off the device thread and
  the queue plays on when nothing has changed meanwhile. A route or
  configuration change during a hold keeps the queue and starts nothing before
  the hold ends. When the guest tears down its stream during a hold, a matching
  restart can adopt the ahead sound for up to
  `MediaCushion::heldReleaseBound`. Behind the screen, a hold applied after a
  deferred release or a hold that keeps only the ring after a deferred stop
  drains the cushion allows a matching restart without arming an expiry.
  `resume` continues playback and `flush` drops buffered ahead audio.

## Activity

`AudioBackground` reports playback state changes to `set_audio_activity_callback`
on the device thread and publishes an atomic state pair `(stream, silence)` for
`get_audio_activity`:

- `started`, `stopped` and `released` track the aggregate state of both
  playback streams (most active wins; device reset unwinds active streams).
- `silent` fires once every running stream has written `silenceFrames` (60 s)
  of digital silence or idled while unheld; `sound` fires on the first audible
  period on any running stream (`audio_background.hpp`).
- `get_audio_heard` answers whether a running stream was given an audible
  period within the window the caller names, without waking anything.
- System interruptions and route changes are not hub events; the application
  observes them from iOS.

## Limits

- Guest media paused by an interruption resumes only on an iOS end notice with
  "should resume"; automatic unmuting covers running streams only.
- An in-flight `setActive` call has no wall-clock bound and may outlast a
  concurrent pause, interruption or hold; if the sound thread cannot settle
  within the hold budget, the hold fails and playback remains paused until
  resume.
- `SILENT`/`SOUND` and `get_audio_heard` reflect periods accepted by the
  device, up to one buffer before output; up to 32 loader events may queue
  ahead of the main queue.
- Host holds release playback clients only; an enabled microphone retains its
  own claim on the shared session. A guest crash that freezes the sound thread
  holds its claim until process exit.
- The session layer's lock is held across the system's activation call, so
  another client's session call waits for the microphone queue's while the
  system takes its time.

## Capture

While recording, the device completes one receive buffer per period on
`PeriodClock` regardless of source readiness; late guests drop oldest audio,
and unavailable sources deliver silence (the default source is silent).

## Microphone

Host microphone capture is off by default: the guest records silence and no
permission prompt can appear.

- `MicrophoneSwitch` (`microphone_switch.hpp`) guards the setting and
  `UML::MicrophoneAuthorization`. Only user-triggered `enable()` may prompt;
  `restore()` preserves prior choice without prompting.
- `MicrophoneCaptureSource` runs `MicrophoneInput` only while recording or
  during camera video-mode standby (`CameraDeviceOptions::onVideoMode`), so the
  recording indicator lights only when listening or in standby. Recording start
  resets the capture ring and resampler (`CaptureRing::restart`) and the tap
  leaves out the frames the system stamped before it, so audio captured before
  the start is not recorded. The cut is placed from the first block's time at
  each epoch and after each drop; a first block with no host time leaves
  nothing out of that run or of the blocks that continue it.
  A start that finds the input open (standby) calls
  `MicrophoneInput::recordingStarted()` and not `revive()`, so that a
  recording is not held back by an interruption that nothing ended.
- On iOS, the microphone shares `audio_session.hpp` with playback, never steals
  the session from another active app, and switches to play-and-record with
  Bluetooth hands-free (high-quality recording where supported) only while
  the microphone is open, recording or in standby, returning to playback/A2DP
  afterwards (`audio_session_category.hpp`). A capture that is superseded or
  refused after it set the category gives the remaining clients their category
  back; with none left the session returns from play-and-record to playback,
  mixing with other audio, and nothing is activated. The last release
  deactivates the session and then returns one still in play-and-record the
  same way, so that a headset is not left in call mode. These returns are best
  effort: a change the system refuses, as while a call holds the audio, is
  tried again, with no activation, when an interruption ends or the route
  changes, unless another category was set meanwhile. A category changed on an
  active session can stop another app's sound, so the microphone, when it
  takes the session alone, also deactivates it before it changes the category.
  Route changes rebuild the input engine and remeasure output latency.
- Opening and closing the input never wait for the system on the thread that
  serves the guest. `MicrophoneActor` (`microphone_actor.hpp`) makes the engine
  what is wanted on a serial queue of its own: the session, the engine and the
  relay thread are made there, and `start()` returns at once.
  One generation, `CaptureDeliveryGate`'s version, advances at every start,
  stop, interruption and change of the engine's configuration. Each queued step
  reads it when it runs: an engine is reused only for the generation it was
  built for, and the session's own guard asks it before each system call. A
  step that finds the generation moved stops there and gives back the engine it
  made; a session claim it had taken stays for the task that move queued, which
  uses or releases it. Interruptions are counted: an end notice ends only those
  begun before it, so a later one stays in force, and `start()` ends them all,
  as does `recordingStarted()` on an open microphone; `revive()` never does. An
  end is acted on while its interruption stands even if the engine of that
  interruption is still up, because the close for the begin is queued behind
  the end.
  `stop()` closes the gate and waits for the delivery under way, which is one
  conversion of a run of about 40 ms of input, or of a larger first block
  (a run's first block is taken whole, up to 8,192 frames), so nothing reaches
  the ring once it returns. The configuration observer is installed before the
  engine starts.
  A failed open (no route yet, a refused session, an engine or a thread that
  cannot be made) is asked for again by `revive()` at most once a second,
  driven by the capture source while the guest records; standby alone arms no
  periodic tick.
- The input is an `AVAudioSinkNode`, so audio arrives in the I/O cycle's
  blocks (a few milliseconds), not the 100 ms an input tap is limited to. The
  real-time callback only copies the planes into `CaptureBlockRing` and
  signals the relay's semaphore; the relay thread
  (`apple_microphone_relay.hpp`) converts them in short runs and writes the
  ring. A rate change (a Bluetooth headset) builds a new relay off the
  real-time thread. A block that does not fit the ring is dropped whole, and
  the first block after a drop is marked: the relay never converts a run
  across the mark, and the tap starts a new epoch there (converter reset, the
  frames to leave out counted again from that block's own time).

macOS enables host capture with `--audio-input=host` (default `silent`).
Kernarium's setting is in [`../../../Kernarium/README.md`](../../../Kernarium/README.md).

## Null output

`--audio-output=null` (default `host`) discards audio while keeping real-time
pacing, cushion holds, activity events and host holds without touching the host
audio session. iOS Simulator runtimes (never device runtimes) select the null
output when `KERNARIUM_AUDIO_OUTPUT=null`
([`Kernarium/README.md`](../../../Kernarium/README.md#automation-runs)).

## Tests

Unit: `virtio-sound-protocol`, `audio-message-timeout`,
`virtio-sound-microphone`,
`virtio-sound-microphone-relay`, `virtio-sound-microphone-tap`,
`audio-microphone-actor`, `audio-capture-block-ring`,
`audio-background-hold`, `audio-mute-clock`, `audio-output-recovery`,
`audio-output-cycle`, `audio-interruption-record`, `audio-underrun`,
`audio-service-thread`, `audio-session-category`, `audio-output-rest`,
`audio-media-cushion`, `audio-media-cushion-device`. Integration:
`guest-virtio-sound-suspend`, `guest-virtio-sound-delay`,
`guest-virtio-sound-two-streams`. Hardware (`UML_TEST_APPLE_AUDIO=ON`,
[`../../../docs/testing.md`](../../../docs/testing.md)): `apple-audio-playback`,
`apple-audio-interruption`, `apple-audio-interruption-ios26`,
`guest-virtio-sound-delay-host`, plus Kernarium's `AudioInterrupter` app.

Verify the real microphone manually (`--audio-input=host`, record with
`tinycap`/`arecord`, check indicator and Bluetooth headset transitions on
iOS).
