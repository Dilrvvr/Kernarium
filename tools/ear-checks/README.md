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
| `ear_audio.py` | WAV reading and writing, level and burst measurement, the capture gate |
| `ear_judge.py` | the one neutral question and the judge backends |
| `ear_compare.py` | the expectations and the verdict |
| `ear_controls.py` | the five calibration clips |
| `ear_clock.py` | step times against media time, the clip of a step, the video-gate check |
| `ear_driver.py`, `drive_b1.py` | the step runner and the plan of check B1 (the card hand-over) |
| `recorder_ctl.py` | one command to the recorder, by hand |

## Judge

`ear_judge.py --clip FILE --backend appserver|command` prints the model's
answer as one JSON object (the question in `ear_judge.PROMPT` fixes its shape;
`meta` records the backend, the tool calls and the seconds). Exit status 0 is a
valid answer, 3 no answer from the backend, 4 an answer of the wrong shape.

- The judge is blind. It receives the clip under an anonymous name and one
  question that holds no expected word; it does not import the comparator.
- `appserver` runs `codex app-server` on stdio and hands the clip as a
  `localAudio` input item of one ephemeral turn. The model must list `audio` among
  its input modalities. The caller owns the command line (`--appserver-command`
  or `$EAR_JUDGE_APPSERVER_COMMAND`: the Codex home, the permission profile,
  extra options), so no sign-in file or key is read, named or passed here; the
  server gets an allow-listed environment, an empty working folder, and a
  refusal to every request it makes of the client.
- A nonzero `meta.tool_calls` means the answer did not come from hearing
  alone; discard it.
- `command` runs any wrapper that prints the answer for the clip at `{clip}`.
  A further backend is one function and one entry in `BACKENDS`.

## Expectation and capture gate

`ear_compare.py --expect NAME --judgement FILE [--clip FILE]` exits 0 for a
pass and 1 for a fail; `--list` prints the built-in expectations. A stage lists
the utterances it needs (language and accepted words), ordered or not; an
expectation also bounds the utterance count and the overlaps.

With `--clip`, the capture gate runs first: a clip whose level is below
-60 dBFS, or that holds no speech burst, is `CAPTURE_SILENT` and fails whatever
the judge said.

## Calibration

`ear_controls.py make --out DIR` writes five clips with the macOS `say` and
`afconvert` tools (to files; nothing plays) under names that say nothing, and
a manifest that decodes them: a good English-then-Chinese pair, silence, the
pair reversed, the pair spoken at once, and the second word in the wrong
language. Before a backend is trusted, the good clip must pass
`control-english-chinese` and each bad one must fail, over repeated runs.

## Logs and the recorder

The driver and the recorder share the Mac monotonic clock
(`time.monotonic_ns()`, the same ticks as `CLOCK_UPTIME_RAW`) and write JSON
lines.

- `events.jsonl` (driver), one record per step: `step`, `kind`, `op`, `argv`,
  `bundle`, `front` (the application in front once the step is done),
  `t_push_start_mono_ns`, `t_push_done_mono_ns`, `t_reply_mono_ns`, `ok`, and
  the recorder commands sent.
- `capture.jsonl` (recorder), one record per event, each with `kind` and
  `host_ns`: `start` (written when the first sound sample arrives, with
  `audio_first_pts_ns`, the clock time of that sample, and `sample_rate`),
  `gate` (`open`), `mark` (`label`), `gap` (silence the recorder inserted into
  the sound to keep it level with the clock), `frames` (`kept`, `dropped`) and
  `end`.

The recorder is a separate macOS application with its own signature, so that
macOS's Camera and Microphone permission belongs to it alone; this tree holds
the driver's side of its contract. It listens on a Unix-domain socket and
takes one JSON object per line, `{"cmd": ...}`, answering with one line that
holds `ok` (and `error` when it is false):

| `cmd` | Meaning |
| --- | --- |
| `status` | the permissions, whether it records, whether sound has arrived, who is in front, whether the video gate is open |
| `authorize` | asks macOS for the Camera and Microphone permission; the only command that can raise a system prompt |
| `start` (`dir`, `allow`, `ttl_s`, optional `device`) | records the wired device's screen and sound into `dir`; without `device` exactly one wired device must be present; the answer comes once sound is arriving; refused, with no prompt, while a permission is missing |
| `front` (`bundle`, `ttl_s`) | the application now in front; `bundle` null means none |
| `mark` (`label`) | a labelled time stamp |
| `stop` | ends the recording; the answer comes once its files are closed |
| `quit` | stops a running recording, then ends the application |

`dir` receives `audio.wav` (16-bit PCM at the device's rate), `video-N.mov`
(one file per span of open gate) and `capture.jsonl`. Sound is kept from
`start` to `stop`; the Mac plays none of it. Video is kept only while the gate
is open: it opens a short delay after a `front` that names a bundle in `allow`
and closes at the next `front` (another bundle or null), when `ttl_s` passes
without one, and at `stop`. A frame that arrives while the gate is closed is
dropped, never held back for later. `ear_driver.ALLOWED_FRONT` is the list the
driver sends as `allow`.

`recorder_ctl.py --socket PATH COMMAND` sends one command by hand.
`ear_clock.py slice` cuts the clip a step (or a run of steps) caused, from the
end of its push to the start of the next one; `ear_clock.py verify-gate`
checks after a run that video was kept only while an allowed application was
in front.

## Driver rules

- Every kit command is validated with the kit's own parser before anything is
  sent. `siri` is never used, and an Andarium launch names a test guest.
- The device is the one the kit's environment names (and its lease renewal);
  the driver never picks one.
- The recorder is told who is in front before any step that takes another
  application to the front or addresses one, and is reminded while a pad waits.
  Only Andarium and Kernarium are recorded; Settings and the home screen never
  are.
- A failed step ends the main steps; the cleanup steps (end the application,
  erase the guest, turn VoiceOver off) still run.
- `drive_b1.py` is a dry run unless `--execute` is given: it runs the plan on a
  virtual clock against stand-ins and touches no device.

## Tests

`ctest --test-dir <build> -R '^ear-checks-'` (tooling suite): synthetic tones
and a stand-in app server stand for voices and the model.
