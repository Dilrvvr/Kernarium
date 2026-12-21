<!-- SPDX-License-Identifier: GPL-2.0-or-later -->

# Ear checks by automation

Tools that judge what a check sounds like without a person listening. A driver
runs the check on the test iPad through the
[automation kit](../../Kernarium/scripts/ipad-automation.py), a recorder
captures the iPad's sound, a model that accepts audio describes the clip
without being told what to expect, and a comparator holds the expectation. The
tools use the Python standard library only and play no sound on the host.

| File | Owns |
| --- | --- |
| `ear_audio.py` | WAV reading and writing (mode 0600), level and burst measurement, SHA-256, capture gate |
| `ear_judge.py` | the one neutral question, anonymous PCM re-encoding, and the judge backends |
| `ear_compare.py` | expectations, run/step/clip binding, and the verdict |
| `ear_controls.py` | the five calibration clips |
| `ear_clock.py` | step times against media time, strict step slicing, device-proven video-gate check |
| `ear_driver.py`, `drive_b1.py` | the step runner and the plan of check B1 (the card hand-over) |
| `recorder_ctl.py` | one command to the recorder, by hand |

## Judge

`ear_judge.py --clip FILE --backend appserver|command [--run-id ID --step STEP]`
prints the model's answer as one JSON object (the question in `ear_judge.PROMPT`
fixes its shape; `meta` records the backend, `tool_calls`, `clip_sha256`,
`pcm_sha256`, `clip_seconds`, optional `run_id`/`step`, and elapsed seconds).
Exit status 0 is a valid answer, 2 usage, 3 no usable answer (including tool
use, missing executable, or response over the size bound), 4 wrong shape.

- The judge is blind. Before invoking any backend (`appserver` or `command`),
  it re-encodes validated PCM frames into a fresh anonymous `clip.wav` (mode
  0600) in a private 0700 folder, stripping all container metadata chunks.
- `appserver` runs `codex app-server` on stdio and hands the clip as a
  `localAudio` input item of one ephemeral turn. The caller owns the command
  line (`--appserver-command` or `$EAR_JUDGE_APPSERVER_COMMAND`), so no sign-in
  file or key is read, named or passed here; the server gets an allow-listed
  environment, an empty working folder, and a refusal to every request it makes
  of the client. Any tool call discards the answer with exit status 3.
- `validate` requires finite, non-negative, ordered intervals for every
  utterance and overlap, plus an `overlap_count` that equals `len(overlaps)`.
- `command` runs any wrapper that receives the sanitized anonymous clip at
  `{clip}`.

## Expectation and capture gate

`ear_compare.py --expect NAME --judgement FILE --clip FILE --run-id ID --step STEP`
binds the judgement to the exact clip (`clip_sha256`), `run_id` and `step`,
rejects tool-assisted or incomplete judge turns, runs the capture gate first
(`CAPTURE_EMPTY`, `CAPTURE_TOO_SHORT`, `CAPTURE_SILENT`), and matches the
expectation rules. Exit status 0 is `pass`, 1 `fail` or `not_judged`, 2 usage.

Pass `--transcript-only` to score text rules alone; its output carries
`"mode": "transcript-only"` and never claims a step passed.

## Calibration

`ear_controls.py make --out DIR` writes five clips with the macOS `say` and
`afconvert` tools (to files; nothing plays) under names that say nothing, and
a manifest that decodes them: a good English-then-Chinese pair, silence, the
pair reversed, the pair spoken at once, and the second word in the wrong
language. Before a backend is trusted, the good clip must pass
`control-english-chinese` and each bad one must fail on fresh verdicts over
repeated runs.

## Logs and the recorder

The driver and the recorder share the Mac monotonic clock
(`time.monotonic_ns()`, the same ticks as `CLOCK_UPTIME_RAW`) and write private
output (directories mode 0700, files mode 0600).

- `events.jsonl` (driver), one record per step: `step`, `kind`, `op`, `argv`,
  `bundle`, `front` (planned only, never trusted for video), `front_probes`
  (device `state --host` readings with timestamps), `run_id`,
  `t_push_start_mono_ns`, `t_push_done_mono_ns`, `t_reply_mono_ns`, `ok`, and
  the recorder commands sent.
- `capture.jsonl` (recorder), one record per event, each with `kind` and
  `host_ns`: `start` (`audio_first_pts_ns`, `sample_rate`, `run_id`,
  `device_digest`, `max_duration_s`, `lease_s`), `gate` (`open`,
  `kept_segment`), `mark` (`label`), `gap`, `frames` (`kept`, `dropped`) and
  `end` (`reason`, `incomplete`, `audio_seconds`).

The recorder is a separate macOS application with its own signature, so that
macOS's Camera and Microphone permission belongs to it alone. It listens on a
Unix-domain socket (mode 0600, refusing non-socket paths) and takes one JSON
object per line, `{"cmd": ...}`:

| `cmd` | Meaning |
| --- | --- |
| `status` | permissions, recording state, `run_id`, `device_digest`, front state, frame counts |
| `authorize` | asks macOS for the Camera and Microphone permission; the only command that can raise a system prompt |
| `start` (`dir`, `allow`, `ttl_s`, `device`, `run_id`, `max_duration_s`, optional `lease_s`) | records the named wired device into private `dir` (0700/0600); logs only `device_digest`; answered once the first sound sample is written; refused with no prompt while a permission is missing |
| `front` (`bundle`, `ttl_s`, optional `observed_ns`, `proven_bundle`, `run_id`) | device foreground reading; an allowed bundle requires a fresh `observed_ns`; closing without `proven_bundle` drops the segment |
| `heartbeat` (`run_id`) | renews the control lease without opening or extending the video gate |
| `mark` (`label`, optional `run_id`) | a labelled time stamp |
| `stop` (optional `run_id`) | ends the matching recording; fails on any write, format, finalize, or zero-audio error |
| `quit` | stops a running recording, then ends the application |

The recorder stops sound and video on its own at `max_duration_s` and when no
control message for the active `run_id` arrives within `lease_s`. Incomplete
runs write `.incomplete` and may be retried in the same folder; completed runs
block reuse. Video finalization runs outside the engine lock so audio
callbacks never stall.

`ear_clock.py slice` requires matching sample rate, full duration coverage,
successful steps, and a completed capture, invalidating any prior output file
on failure. `ear_clock.py verify-gate` verifies that every kept video span
lies wholly inside consecutive timely device foreground readings (`state == 4`)
at both ends.

## Driver rules

- Every kit command is validated with the kit's own parser before anything is
  sent. `siri`, iOS Settings, screenshots, `tree` outside our two apps, and
  `state` outside our two apps are refused; an Andarium launch names a test
  guest.
- The capture device is resolved to the single wired iPad (zero or multiple
  matches are refused) and never printed or logged raw.
- An ambiguous `start` is reconciled by `run_id` through `status` and never
  retried.
- Video is opened and renewed only from fresh device `state --host` readings
  (`state == 4`); any failed, late, or unexpected reading closes the gate
  unproven and aborts the run.
- Cleanup executes only steps whose required main step succeeded, sends no
  `front` tells after recording stops, and touches nothing on the device when
  `recorder-start` was refused.
- `drive_b1.py` requires VoiceOver to be enabled beforehand as a separate step
  and verifies it narrowly via `wait --id screen-reader-card` inside Andarium.
  It is a dry run unless `--execute` is given.

## Tests

`ctest --test-dir <build> -R '^ear-checks-'` (tooling suite): synthetic tones
and a stand-in app server stand for voices and the model.
