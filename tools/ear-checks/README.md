<!-- SPDX-License-Identifier: GPL-2.0-or-later -->

# Ear checks by automation

Tools that judge what a check sounds like without a person listening. A driver
runs the check on the test iPad through the
[automation kit](../../Kernarium/scripts/ipad-automation.py), a sound-only
recorder captures the iPad's sound, a model that accepts audio describes the
clip without being told what to expect, and a comparator holds the expectation.
The tools use the Python standard library only and play no sound on the host.

This version keeps no video at all: no video writer exists, no frame is written
or held, the recorder protocol has no `front` or video command, and the
driver's `state --host` check serves only as a step precondition and record
evidence.

| File | Owns |
| --- | --- |
| `ear_audio.py` | WAV reading and encoding, level and burst measurement, SHA-256, capture gate |
| `ear_files.py` | the one place that creates files, and the clock of every time limit |
| `ear_judge.py` | the one neutral question, anonymous PCM re-encoding, slice-meta label derivation, and judge backends |
| `ear_compare.py` | expectations, the verdict on a named run and step, slice binding, manual-run refusal, contradictory-timing check |
| `ear_controls.py` | the eight calibration clips (including two word-only controls and one alternate-script good clip) |
| `ear_clock.py` | step times against media time, recorder-digest and matching-stop verification, mandatory slice record |
| `ear_driver.py`, `drive_b1.py` | the step runner, shared freshness constants, and the plan of check B1 (the card hand-over) |
| `recorder_ctl.py` | one manual command to the recorder (always marked `manual: true`, refused as evidence) |

## Files and time limits

A tool that writes takes `--out DIR`, a folder that must not exist yet, and
makes it (0700) with fixed file names (0600) inside. Nothing is removed,
truncated, replaced or re-moded: every other path a caller names is only read,
and an existing destination is refused.

Every time limit is measured on a clock that goes on while the Mac sleeps. A
reply or a probe that ends after its limit is a failure. A recording is good
when it is complete, however long its finish took.

## Judge

`ear_judge.py --clip FILE [--slice-meta FILE] --backend appserver|command`
prints the model's answer as one JSON object (`--out DIR` also keeps it, with
the raw answer and the server's protocol lines) (the question in `ear_judge.PROMPT`
fixes its shape; `meta` records the backend, `tool_calls`, `clip_sha256`,
`pcm_sha256`, `clip_seconds`, and elapsed seconds). When `--slice-meta` is
given, the judge checks the clip's SHA-256 against that record, rejects manual
records, and derives `run_id`, `step`, `window`, and `source_audio_sha256` from
the verified record rather than from the command line alone. Exit status 0 is a
valid answer, 2 usage or slice mismatch, 3 no usable answer (including tool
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

`ear_compare.py --expect NAME --run-id ID --step STEP --judgement FILE --clip
FILE --slice-meta FILE` runs default **step** mode. The run and step are what
the caller asks about, from the driver's summary (`run_id`, `clip.step`); the
slice record and the judgement must both be of them, and the verdict records
them. It validates the mandatory slice record (`kind: "ear-slice"`, non-manual,
matching clip/source digests and window), rejects manual `recorder_ctl.py` runs, rejects tool-assisted or
incomplete judge turns, flags contradictory timing (overlapping speakers with
an empty overlap list) as `not_judged`, runs the capture gate first
(`CAPTURE_EMPTY`, `CAPTURE_TOO_SHORT`, `CAPTURE_SILENT`), and matches the
expectation rules on returned transcripts. Exit status 0 is `pass`, 1 `fail` or
`not_judged`, 2 usage.

Pass `--control` (control expectations only, `"mode": "control"`) for
standalone calibration clips.

## Calibration

`ear_controls.py make --out DIR` writes eight clips with the macOS `say` and
`afconvert` tools (to files; nothing plays) under names that say nothing, and
a manifest that decodes them: `good`, `silence`, `reversed`, `overlap`,
`wrong-language`, two word-only controls (`wrong-words-1`, `wrong-words-2`)
matching `good`'s exact voices, order, speaker count, and sample duration, and
one good clip with a different script (`good-alt`, checked against
`control-science-chinese`). Before a backend is trusted, each clip must match
its expected verdict on fresh verdicts returning the spoken words.

## Logs and the recorder

The driver and the sound-only recorder line their records up on the Mac's
uptime clock (`time.monotonic_ns()`, the same ticks as `CLOCK_UPTIME_RAW`).

- `events.jsonl` (driver), one record per step: `step`, `kind`, `op`, `argv`,
  `bundle`, `front`, `front_probes` (`state --host` readings with phase
  `start`, `heartbeat`, or `end`), `front_verified`, `run_id`,
  `t_push_start_mono_ns`, `t_push_done_mono_ns`, `t_reply_mono_ns`, `ok`, and
  the recorder commands sent.
- `capture.jsonl` (recorder), one record per event, each with `kind` and
  `host_ns`: `start` (`audio_first_pts_ns`, `sample_rate`, `run_id`,
  `device_digest`, `max_duration_s`, `lease_s`, optional `manual`), `mark`
  (`label`), `gap`, and `end` (`ok`, `incomplete`, `reason`, `run_id`,
  `audio_seconds`, `audio_sha256`, optional `manual`).

The recorder is a separate macOS application with its own signature, so that
macOS's Camera and Microphone permission belongs to it alone. It listens on a
Unix-domain socket (mode 0600) in a folder of its own that did not exist, and
takes one JSON object per line, `{"cmd": ...}`:

| `cmd` | Meaning |
| --- | --- |
| `status` | permissions, recording state, `run_id`, `device_digest`, `expired_reason` |
| `authorize` | asks macOS for the Camera and Microphone permission; the only command that can raise a system prompt |
| `start` (`dir`, `device`, `run_id`, `max_duration_s`, optional `lease_s`, optional `manual`) | creates `dir`, which must not exist (0700/0600); logs only `device_digest`; answered once the first sound sample is written; fails and stops the recording if that takes over 10 s; refused with no prompt while a permission is missing |
| `heartbeat` (`run_id`) | renews the control lease if and only if the run has not expired |
| `mark` (`label`, optional `run_id`) | a labelled time stamp |
| `stop` (optional `run_id`) | finalizes, fsyncs, and digests `audio.wav` before writing `end`; fails on any write, format, expiry, finalize, digest, or zero-audio error; the reply says how long it took (`finish_s`) |
| `quit` | stops a running recording, with the reply `stop` would give, then ends the application |

Expiry (`max_duration` or `control_lost`) is latched and enforced on every
contact, on sample admission, and at stop, never only on a timer tick, so a
wake from sleep past a limit ends the run before anything more is written;
audio length (including gap silence) is clamped so it never exceeds
`max_duration_s`. A run's outcome is decided once, after finalization. While
finalization is pending (`.finalizing`), no other command can complete, renew,
or reuse the recorder. A failed run keeps what it wrote, marked incomplete.

`ear_clock.py slice --step ID [--through ID] --out DIR` writes `clip.wav` and
`clip.slice.json`. It requires a non-manual capture, an `end` record with
`ok: true`, `incomplete: false`, `reason: "stop"`, matching `audio_sha256`
against `--audio`, a matching successful `recorder-stop` in `events.jsonl` at
or after the window, and no failed `front_verified` step.

## Driver rules

- Every kit command is validated with the kit's own parser before anything is
  sent. `siri`, iOS Settings, screenshots, `tree` outside our two apps, and
  `state` outside our two apps are refused; an Andarium launch names a test
  guest.
- The capture device is named by the caller: it is the wired iPad's
  AVFoundation capture identifier, which is not its UDID (several wired devices
  all show as `iOS Device`; the one with the iPad's own name is it). It is never
  printed or logged raw.
- An empty reply, closed socket or late reply is treated as ambiguous and
  reconciled by `run_id` through `status`; `start` is never retried, and the
  recording counts as running until the recorder says otherwise.
- `front_probes` check `state --host` (`state == 4`) within the shared
  `FRONT_PROBE_MAX_S` bound at step begin and end as a precondition and record
  evidence; a failure marks the step `not_judged` and aborts.
- A successful acquisition step (such as `launch`) is recorded before any
  post-step state probe, so a failed probe still cleans up what this run
  acquired. Refused or lost `recorder-start` touches nothing on the device.
- `drive_b1.py` requires VoiceOver to be enabled beforehand as a separate step
  and verifies it post-launch via `wait --id screen-reader-card` inside
  Andarium (guarded on `UIAccessibility.isVoiceOverRunning` in the live app).
  It is a dry run unless `--execute` is given.
- `drive_b1.py --language` sets the language of Andarium and of the new guest
  for that launch; the words VoiceOver adds stay in the iPad's language. B1
  states its own maximum recording length, 300 s.

## Tests

`ctest --test-dir <build> -R '^ear-checks-'` (tooling suite): synthetic tones
and a stand-in app server stand for voices and the model.
