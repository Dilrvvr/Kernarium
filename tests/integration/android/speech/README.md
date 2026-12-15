<!-- SPDX-License-Identifier: Apache-2.0 -->

# Android speech engine proof

The `android-speech-proof` row exercises speech selection, plain and markup
PCM passthrough, eSpeak NG loss and recovery, caller isolation, and TalkBack
during Direct Boot on an enforcing unsigned proof image. Its instrumentation sends
synthetic speech. A disposable enforcing boot uses the image's Magisk files
only to remove eSpeak NG for the absent-package check. The SELinux audit
covers both unrooted logcat captures through shutdown. Every boot uses the
null audio output.

Build the probe using `build-apk.sh ANDROID_ROOT OUTPUT_DIR` with the pinned
Android SDK in the build tree. Configure the
[Android integration preset](../../../../docs/testing.md#opt-in-android-guest-suites)
with the proof release as `UML_ANDROID_SPEECH_RELEASE` and
`AndariumSpeechProbe.apk` as `UML_ANDROID_SPEECH_PROBE`.

The host-profile proof uses the same probe and the SMS proof DEX with
`run_android_speech.py --stage2b`. Its stub plays synthetic PCM through
the guest relay, and it opens the engine's description page through
Android's speech settings lookup, with night mode off and on. The sink check uses Android's one-time
MediaProjection permission in the disposable guest. The
`--allow-playback-capture` option authorizes that prompt for this test.

The host-loss rows abort the TCP connection before speech completion. The
post-PCM rows wait for guest consumption credit so they can check that
acknowledged PCM plays before fallback. The uncredited tail check detects
the third frame's opening tone when at least its first 16 samples appear
at the fallback boundary.

The capture check uses the probe's `record-start` and `record-stop`
commands after granting the probe microphone access. It records up to
three minutes of 48 kHz mono signed 16-bit little-endian PCM into the
probe's private `files/speech-microphone.pcm`. The capture harness reads it
through ADB with `run-as` and deletes it after taking the measurements.
