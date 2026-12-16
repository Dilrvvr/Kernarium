# Virtio Sound

`UML::AudioDevice` serves Virtio device 25 over the common vhost-user
transport, exposing three 48 kHz signed-16-bit streams on guest PCM device 0:
two stereo playback substreams and one 1- or 2-channel capture substream (no
mixer controls or jacks). The device owns protocol validation and stream state;
host output belongs to `PlaybackSink` and capture to `CaptureSource`.

macOS and Android launchers enable it with `--audio`; Kernarium supplies it to
every guest.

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
  ([`../../runtime/session_record.hpp`](../../runtime/session_record.hpp)).
- **Deferred release.** `PCM_RELEASE` returns queued periods immediately but
  defers pausing the engine and releasing the iOS audio session for
  `ReleaseDeferral::bound` (`release_deferral.hpp`) so rapid underrun recovery
  reuses the active session; forced releases (`ReleaseDeferral::mustEndAtOnce`)
  end immediately.
- **iOS interruptions and recovery.** During system audio interruptions
  `ApplePlaybackSink` mutes and paces completions on `MuteClock` without
  stealing the session from an active app, sharing interruption state across
  outputs via `interruption_record.hpp`. Stale engines from lost routes are
  replaced and retried on a bounded schedule (`playback_output_recovery.hpp`).
  A guest START that reaches an output in a restart wait requests an immediate
  retry unless one is already in flight.
- **Back in front.** A wait that began behind the screen and ran out (the
  app was suspended past its deadline, or the session was refused to an app
  that was not active) leaves the output failed with the stream running. When
  the app is in front again, nothing else owns the output and the stream still
  runs, the output is asked for once more: a fresh wait with a full limit whose
  first poll is at once and declines while another app plays
  (`FrontRetry`, `playback_output_recovery.hpp`). That wait began in front and
  so owes nothing; a wait that began in front, and every other failure, asks
  again only on a change of the route or a start.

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
- System interruptions and route changes are not hub events; the application
  observes them from iOS.

## Limits

- Guest media paused by an interruption resumes only on an iOS end notice with
  "should resume"; automatic unmuting covers running streams only.
- An in-flight `setActive` call has no wall-clock bound and may outlast a
  concurrent pause, interruption or hold; if the sound thread cannot settle
  within the hold budget, the hold fails and playback remains paused until
  resume.
- `SILENT`/`SOUND` reflect periods accepted by the device, up to one buffer
  before output; up to 32 loader events may queue ahead of the main queue.
- Host holds release playback clients only; an enabled microphone retains its
  own claim on the shared session. A guest crash that freezes the sound thread
  holds its claim until process exit.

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
  resets the capture ring and resampler (`CaptureRing::restart`) so pre-start
  audio is never recorded.
- On iOS, the microphone shares `audio_session.hpp` with playback, never steals
  the session from another active app, and switches to play-and-record with
  Bluetooth hands-free (high-quality recording where supported) only while
  recording, returning to playback/A2DP afterwards (`audio_session_category.hpp`).
  Route changes rebuild the input engine and remeasure output latency.
- Opening and closing the input never block the thread that serves the guest:
  `AppleMicrophoneInput` makes the engine what is wanted on a serial queue of
  its own, `start()` returns at once, and a failed open is asked for again about
  once a second (`revive()`). `CaptureDeliveryGate` makes `stop()` final
  without waiting for the system: nothing reaches the ring once it returns.
- The input is an `AVAudioSinkNode`, so audio arrives in the I/O cycle's
  blocks (a few milliseconds), not the 100 ms an input tap is limited to. The
  real-time callback only copies the planes into `CaptureBlockRing`; the
  relay thread (`apple_microphone_relay.hpp`) converts them in short runs and
  writes the ring. A rate change (a Bluetooth headset) builds a new relay off
  the real-time thread.

macOS enables host capture with `--audio-input=host` (default `silent`).
Kernarium's setting is in [`../../../Kernarium/README.md`](../../../Kernarium/README.md).

## Null output

`--audio-output=null` (default `host`) discards audio while keeping real-time
pacing, cushion holds, activity events and host holds without touching the host
audio session. iOS Simulator runtimes (never device runtimes) select the null
output when `KERNARIUM_AUDIO_OUTPUT=null`
([`Kernarium/README.md`](../../../Kernarium/README.md#automation-runs)).

## Tests

Unit: `virtio-sound-protocol`, `virtio-sound-microphone`,
`virtio-sound-microphone-relay`, `audio-capture-block-ring`,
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
