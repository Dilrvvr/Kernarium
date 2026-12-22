#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Ask a model that can hear to describe one sound clip, and print its answer as JSON.

The judge is blind by construction. It gets a freshly re-encoded anonymous PCM
copy of the clip (all container metadata such as LIST/INFO stripped) and one
fixed neutral question (`PROMPT`) and nothing else: no expected sentence, no
name of the check, no video, and a clip name that says nothing. Whether the
answer is the right one is decided afterwards by `ear_compare.py`, which holds
the expectation; this file does not import it.

When `--slice-meta` is supplied (required for step evidence verified by
`ear_compare.py`), the judge verifies the clip's SHA-256 against that record
and derives `run_id`, `step`, `window`, and `source_audio_sha256` from the
verified slice record — never from the command line alone.

    ear_judge.py --clip sample.wav --slice-meta clip.slice.json \\
        --backend appserver --appserver-command "<codex> app-server ..." [--out DIR]
    ear_judge.py --clip sample.wav --backend command --command "<script> {clip}" [--out DIR]

Exit status: 0 answer valid, 2 usage (or slice-meta mismatch), 3 backend
error (or tool use), 4 wrong answer shape.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import math
import os
import queue
import re
import shlex
import subprocess
import sys
import tempfile
import threading
import wave
from pathlib import Path
from typing import Any

import ear_files

PROMPT = """\
You are given one audio clip, attached to this message. Listen to it and report only \
what you hear. Do not use any tool, and do not guess or fill in words you cannot hear.

Answer with one JSON object and nothing else (no markdown fence). Its keys:
- "has_speech": true if any human or synthetic speech is audible, false if the clip is \
silent or holds only noise.
- "utterances": every spoken utterance, in the order it starts. Each item has \
"start_s" and "end_s" (seconds, approximate), "language" (a BCP-47 tag such as "en", \
"zh-Hans" or "zh-Hant"), "speaker_id" ("S1", "S2", ... consistent within this clip), \
"verbatim_transcript" (exactly what is said, in the language and script spoken, not \
translated), and "intelligibility" (one of "clear", "muffled", "garbled", \
"unintelligible").
- "overlaps": every interval where two voices speak at the same time, each as \
{"start_s", "end_s"}; an empty list if there is none.
- "overlap_count": the number of those intervals.
- "notes": one short sentence on anything unusual, or an empty string.
"""

INTELLIGIBILITY = ("clear", "muffled", "garbled", "unintelligible")
ENVIRONMENT_ALLOW = ("PATH", "HOME", "USER", "LOGNAME", "LANG", "LC_ALL", "TMPDIR", "TERM", "SHELL")
MAX_CLIP_BYTES = 15 * 1024 * 1024
MAX_RESPONSE_LINE_BYTES = 1024 * 1024
MAX_RESPONSE_TOTAL_BYTES = 4 * 1024 * 1024
SHA256_HEX = re.compile(r"[0-9a-f]{64}")
EXIT_USAGE, EXIT_BACKEND, EXIT_SHAPE = 2, 3, 4


class BackendError(RuntimeError):
    """The backend could not give an answer."""


def allowed_environment(source: dict[str, str] | None = None) -> dict[str, str]:
    """The environment a spawned agent gets: the allow-listed names that are set."""
    source = os.environ if source is None else source
    return {name: source[name] for name in ENVIRONMENT_ALLOW if name in source}


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest()


def verify_slice_meta(path: Path, clip: Path) -> dict[str, Any]:
    """Validate a mandatory slice record and bind it to `clip`'s exact bytes."""
    try:
        record = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise ValueError(f"cannot read slice record {path}: {error}") from error
    if not isinstance(record, dict) or record.get("kind") != "ear-slice":
        raise ValueError("slice record is missing kind='ear-slice'")
    if record.get("manual") is True:
        raise ValueError("manual recorder_ctl.py slice record cannot be judged as evidence")
    run_id = record.get("run_id")
    step = record.get("step")
    window = record.get("window")
    source_sha = record.get("source_audio_sha256")
    clip_sha = record.get("clip_sha256")
    start_ns = record.get("window_start_ns")
    end_ns = record.get("window_end_ns")
    if not isinstance(run_id, str) or not run_id or run_id.startswith("ctl-"):
        raise ValueError(f"slice record has invalid or manual run_id {run_id!r}")
    if not isinstance(step, str) or not step:
        raise ValueError("slice record has no step")
    if not isinstance(window, str) or not window:
        raise ValueError("slice record has no window")
    if not isinstance(source_sha, str) or not SHA256_HEX.fullmatch(source_sha):
        raise ValueError("slice record has no valid source_audio_sha256")
    if not isinstance(clip_sha, str) or not SHA256_HEX.fullmatch(clip_sha):
        raise ValueError("slice record has no valid clip_sha256")
    if (
        not isinstance(start_ns, int)
        or isinstance(start_ns, bool)
        or not isinstance(end_ns, int)
        or isinstance(end_ns, bool)
        or end_ns <= start_ns
    ):
        raise ValueError("slice record has invalid window bounds")
    actual_sha = _sha256_file(clip)
    if actual_sha != clip_sha:
        raise ValueError("clip bytes do not match slice record clip_sha256")
    return record


def anonymous_pcm_wav(source: Path) -> tuple[bytes, str, str, float]:
    """Re-encode validated PCM frames into a minimal anonymous WAV.

    Drops every non-PCM chunk (LIST/INFO/INAM/id3/bext/trailing data) so no
    embedded label or path can reach any backend. Returns
    `(wav_bytes, source_sha256, pcm_sha256, duration_s)`.
    """
    source_sha = _sha256_file(source)
    if source.stat().st_size > MAX_CLIP_BYTES:
        raise BackendError(f"the clip is over {MAX_CLIP_BYTES} bytes")
    try:
        with wave.open(str(source), "rb") as reader:
            if reader.getcomptype() != "NONE":
                raise BackendError(f"clip is not uncompressed PCM ({reader.getcomptype()})")
            channels = reader.getnchannels()
            width = reader.getsampwidth()
            rate = reader.getframerate()
            frames = reader.getnframes()
            if channels < 1 or width not in (1, 2, 3, 4) or rate < 1:
                raise BackendError("clip has an unsupported PCM format")
            raw = reader.readframes(frames)
    except (wave.Error, EOFError, OSError) as error:
        raise BackendError(f"clip is not a valid PCM WAV: {error}") from error
    pcm_sha = hashlib.sha256(raw).hexdigest()
    actual_frames = len(raw) // (channels * width)
    duration_s = actual_frames / rate
    buffer = io.BytesIO()
    with wave.open(buffer, "wb") as writer:
        writer.setnchannels(channels)
        writer.setsampwidth(width)
        writer.setframerate(rate)
        writer.writeframes(raw)
    data = buffer.getvalue()
    if len(data) > MAX_CLIP_BYTES:
        raise BackendError(f"the sanitized clip is over {MAX_CLIP_BYTES} bytes")
    return data, source_sha, pcm_sha, duration_s


def _hand_over(scratch: str, clip: Path) -> tuple[ear_files.RunFolder, Path, tuple]:
    """A new folder in `scratch` holding the anonymous copy of `clip` as `clip.wav`."""
    data, *facts = anonymous_pcm_wav(clip)
    work = ear_files.RunFolder(Path(os.path.realpath(scratch)) / "work")
    return work, work.write("clip.wav", data), tuple(facts)


def extract_json(text: str) -> Any:
    """The first JSON object in text, tolerating a fence or a sentence around it."""
    start = text.find("{")
    end = text.rfind("}")
    if start < 0 or end < start:
        raise ValueError("no JSON object in the answer")
    return json.loads(text[start : end + 1])


def _finite_number(value: Any) -> bool:
    return (
        isinstance(value, (int, float))
        and not isinstance(value, bool)
        and math.isfinite(float(value))
    )


def _check_interval(
    item: dict[str, Any], label: str, clip_seconds: float | None, problems: list[str]
) -> tuple[float | None, float | None]:
    start = item.get("start_s")
    end = item.get("end_s")
    if start is None or not _finite_number(start) or float(start) < 0:
        problems.append(f"{label}.start_s is not a finite non-negative number")
        start_f = None
    else:
        start_f = float(start)
    if end is None or not _finite_number(end) or float(end) < 0:
        problems.append(f"{label}.end_s is not a finite non-negative number")
        end_f = None
    else:
        end_f = float(end)
    if start_f is not None and end_f is not None and end_f < start_f:
        problems.append(f"{label}.end_s is before start_s")
    if clip_seconds is not None:
        upper = clip_seconds + 1.0
        if start_f is not None and start_f > upper:
            problems.append(f"{label}.start_s exceeds clip duration")
        if end_f is not None and end_f > upper:
            problems.append(f"{label}.end_s exceeds clip duration")
    return start_f, end_f


def validate(answer: Any, clip_seconds: float | None = None) -> tuple[dict[str, Any], list[str]]:
    """The answer in the shape the comparator reads, and the problems found with it."""
    problems: list[str] = []
    if not isinstance(answer, dict):
        return {}, ["the answer is not a JSON object"]
    has_speech = answer.get("has_speech")
    if not isinstance(has_speech, bool):
        problems.append("has_speech is not true or false")
    utterances = answer.get("utterances")
    if not isinstance(utterances, list):
        problems.append("utterances is not a list")
        utterances = []
    cleaned = []
    for index, item in enumerate(utterances):
        if not isinstance(item, dict):
            problems.append(f"utterances[{index}] is not an object")
            continue
        language = item.get("language")
        text = item.get("verbatim_transcript")
        if not isinstance(language, str) or not language:
            problems.append(f"utterances[{index}] has no language")
        if not isinstance(text, str):
            problems.append(f"utterances[{index}] has no verbatim_transcript")
        start_f, end_f = _check_interval(item, f"utterances[{index}]", clip_seconds, problems)
        cleaned.append(
            {
                "start_s": start_f,
                "end_s": end_f,
                "language": language if isinstance(language, str) else "",
                "speaker_id": str(item.get("speaker_id", "")),
                "verbatim_transcript": text if isinstance(text, str) else "",
                "intelligibility": item.get("intelligibility"),
            }
        )
        if cleaned[-1]["intelligibility"] not in INTELLIGIBILITY:
            problems.append(f"utterances[{index}].intelligibility is not one of {INTELLIGIBILITY}")
    if "overlaps" not in answer:
        problems.append("overlaps is missing")
        overlaps_raw: list[Any] = []
    elif not isinstance(answer["overlaps"], list):
        problems.append("overlaps is not a list")
        overlaps_raw = []
    else:
        overlaps_raw = answer["overlaps"]
    cleaned_overlaps = []
    for index, overlap in enumerate(overlaps_raw):
        if not isinstance(overlap, dict):
            problems.append(f"overlaps[{index}] is not an object")
            continue
        start_f, end_f = _check_interval(overlap, f"overlaps[{index}]", clip_seconds, problems)
        cleaned_overlaps.append({"start_s": start_f, "end_s": end_f})
    if "overlap_count" not in answer:
        problems.append("overlap_count is missing")
        count = 0
    else:
        raw_count = answer["overlap_count"]
        if not isinstance(raw_count, int) or isinstance(raw_count, bool) or raw_count < 0:
            problems.append("overlap_count is not a count")
            count = 0
        else:
            count = raw_count
            if count != len(overlaps_raw):
                problems.append(
                    f"overlap_count ({count}) disagrees with overlaps ({len(overlaps_raw)})"
                )
    notes = answer.get("notes", "")
    normalized = {
        "has_speech": has_speech is True,
        "utterances": cleaned,
        "overlaps": cleaned_overlaps,
        "overlap_count": count,
        "notes": notes if isinstance(notes, str) else "",
    }
    return normalized, problems


class RpcSession:
    """One `codex app-server` process spoken to over newline-delimited JSON-RPC."""

    def __init__(self, argv: list[str], workdir: str, keep: ear_files.RunFolder | None) -> None:
        self.refused = 0
        self.items: dict[str, int] = {}
        self.final = ""
        self.turn_status: str | None = None
        self.turn_error = ""
        self._turn_id = ""
        self._next = 0
        self._bytes_read = 0
        self._lines: queue.Queue[dict | None] = queue.Queue()
        self._events = keep.create_text("events.jsonl") if keep else None
        try:
            self._proc = subprocess.Popen(
                argv,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                bufsize=1,
                cwd=workdir,
                env=allowed_environment(),
            )
        except OSError as error:
            if self._events:
                self._events.close()
                self._events = None
            raise BackendError(f"cannot start appserver {argv[0]}: {error}") from error
        threading.Thread(target=self._read, daemon=True).start()

    def _log(self, line: str) -> None:
        if self._events:
            self._events.write(line[:2000] + "\n")
            self._events.flush()

    def _read(self) -> None:
        assert self._proc.stdout is not None
        for line in self._proc.stdout:
            encoded = len(line.encode("utf-8", errors="replace"))
            self._bytes_read += encoded
            if encoded > MAX_RESPONSE_LINE_BYTES or self._bytes_read > MAX_RESPONSE_TOTAL_BYTES:
                self._lines.put({"__ear_error__": "server response exceeded size bound"})
                self._lines.put(None)
                return
            line = line.strip()
            if not line:
                continue
            self._log("< " + line)
            try:
                self._lines.put(json.loads(line))
            except ValueError:
                continue
        self._lines.put(None)

    def _send(self, message: dict) -> None:
        assert self._proc.stdin is not None
        text = json.dumps(message)
        self._log("> " + text)
        self._proc.stdin.write(text + "\n")
        self._proc.stdin.flush()

    def notify(self, method: str, params: dict | None = None) -> None:
        self._send({"method": method, **({"params": params} if params is not None else {})})

    def _handle(self, message: dict) -> None:
        """Take in a notification, or refuse a request the server makes of the client."""
        method = message.get("method", "")
        params = message.get("params") or {}
        if method and "id" in message:
            self.refused += 1
            error = {"code": -32601, "message": "not supported by the judge"}
            self._send({"id": message["id"], "error": error})
        elif method == "item/completed":
            item = params.get("item") or {}
            kind = str(item.get("type"))
            self.items[kind] = self.items.get(kind, 0) + 1
            if kind == "agentMessage":
                self.final = item.get("text") or self.final
        elif method == "turn/completed":
            turn = params.get("turn") or {}
            if turn.get("id") == self._turn_id:
                self.turn_status = str(turn.get("status"))
                self.turn_error = json.dumps(turn.get("error"))[:300] if turn.get("error") else ""
                for item in turn.get("items") or []:
                    if item.get("type") == "agentMessage" and item.get("text"):
                        self.final = item["text"]

    def call(self, method: str, params: dict, deadline: int) -> dict:
        self._next += 1
        wanted = self._next
        self._send({"id": wanted, "method": method, "params": params})
        while True:
            message = self._next_message(deadline, method)
            if message.get("id") == wanted and "method" not in message:
                if "error" in message:
                    raise BackendError(f"{method}: {json.dumps(message['error'])[:300]}")
                return message.get("result") or {}
            self._handle(message)

    def _next_message(self, deadline: int, what: str) -> dict:
        """The next message; `deadline` is on the limit clock and also refuses a late one."""
        late = f"no answer to {what} before the deadline"
        while True:
            left = (deadline - ear_files.limit_ns()) / 1e9
            if left <= 0:
                raise BackendError(late)
            try:
                message = self._lines.get(timeout=min(left, 0.5))
            except queue.Empty:
                continue
            if ear_files.limit_ns() >= deadline:
                raise BackendError(late)
            if message is None:
                raise BackendError("the server closed its output")
            if "__ear_error__" in message:
                raise BackendError(str(message["__ear_error__"]))
            return message

    def run_turn(self, thread_id: str, params: dict, deadline: int) -> None:
        """Start a turn and process the server's messages until it completes."""
        started = self.call("turn/start", {"threadId": thread_id, **params}, deadline)
        self._turn_id = (started.get("turn") or {}).get("id", "")
        try:
            while self.turn_status is None:
                self._handle(self._next_message(deadline, "the turn"))
        except BackendError:
            self.notify("turn/interrupt", {"threadId": thread_id, "turnId": self._turn_id})
            raise

    def close(self, grace_s: float = 5.0) -> None:
        """End the server: close its input, give it `grace_s` to leave, then kill it."""
        try:
            if self._proc.stdin is not None:
                self._proc.stdin.close()
        except OSError:
            pass
        try:
            self._proc.wait(timeout=grace_s)
        except subprocess.TimeoutExpired:
            self._proc.kill()
            self._proc.wait()
        if self._events:
            self._events.close()


APPSERVER_CONFIG = ("model", "effort", "service_tier")


def ask_appserver(
    argv: list[str],
    clip: Path,
    configs: list[tuple[str, str]],
    timeout_s: float,
    keep: ear_files.RunFolder | None,
) -> tuple[str, dict[str, Any]]:
    """Send the prompt and an anonymous re-encoded PCM clip to `codex app-server`."""
    options = dict(configs)
    unknown = sorted(set(options) - set(APPSERVER_CONFIG))
    if unknown:
        raise BackendError(f"no such appserver option: {', '.join(unknown)}")
    started = ear_files.limit_ns()
    deadline = started + round(timeout_s * 1e9)
    with tempfile.TemporaryDirectory(prefix="ear-judge-") as scratch:
        work, handed, (source_sha, pcm_sha, duration_s) = _hand_over(scratch, clip)
        workdir = str(work.path)
        command = [part.replace("{workdir}", workdir) for part in argv]
        session = RpcSession(command, workdir, keep)
        failed = True
        try:
            session.call(
                "initialize",
                {"clientInfo": {"name": "ear-judge", "title": "ear judge", "version": "1"}},
                deadline,
            )
            session.notify("initialized")
            thread_params: dict[str, Any] = {
                "cwd": workdir,
                "approvalPolicy": "never",
                "ephemeral": True,
            }
            if "model" in options:
                thread_params["model"] = options["model"]
            if "service_tier" in options:
                thread_params["serviceTier"] = options["service_tier"]
            thread_id = session.call("thread/start", thread_params, deadline)["thread"]["id"]
            turn_params: dict[str, Any] = {
                "input": [
                    {"type": "text", "text": PROMPT},
                    {"type": "localAudio", "path": str(handed)},
                ]
            }
            if "effort" in options:
                turn_params["effort"] = options["effort"]
            session.run_turn(thread_id, turn_params, deadline)
            if session.turn_status != "completed":
                raise BackendError(f"the turn ended {session.turn_status}: {session.turn_error}")
            tools = sum(
                n
                for kind, n in session.items.items()
                if kind not in ("userMessage", "agentMessage", "reasoning")
            )
            if tools > 0:
                raise BackendError(f"the model used {tools} tool(s); answer discarded")
            meta = {
                "turn_status": session.turn_status,
                "tool_calls": tools,
                "requests_refused": session.refused,
                "clip_sha256": source_sha,
                "pcm_sha256": pcm_sha,
                "clip_seconds": round(duration_s, 3),
            }
            text = session.final
            failed = False
        finally:
            session.close(0.0 if failed else 5.0)
    meta["seconds"] = round((ear_files.limit_ns() - started) / 1e9, 1)
    return text, meta


def ask_command(argv: list[str], clip: Path, timeout_s: float) -> tuple[str, dict[str, Any]]:
    """Run a wrapper program with the anonymous re-encoded clip; its stdout is the answer."""
    started = ear_files.limit_ns()
    with tempfile.TemporaryDirectory(prefix="ear-judge-") as scratch:
        work, handed, (source_sha, pcm_sha, duration_s) = _hand_over(scratch, clip)
        workdir = str(work.path)
        command = [part.replace("{clip}", str(handed)) for part in argv]
        try:
            done = subprocess.run(
                command,
                capture_output=True,
                text=True,
                timeout=timeout_s,
                cwd=workdir,
                env=allowed_environment(),
                stdin=subprocess.DEVNULL,
                check=False,
            )
        except (OSError, subprocess.TimeoutExpired) as error:
            raise BackendError(f"{argv[0]}: {error}") from error
        seconds = (ear_files.limit_ns() - started) / 1e9
        if seconds > timeout_s:  # the Mac slept: the timeout above did not count that
            raise BackendError(f"{argv[0]} answered after its limit ({seconds:.0f} s)")
        if done.returncode != 0:
            raise BackendError(f"{argv[0]} ended with status {done.returncode}")
        if len(done.stdout.encode("utf-8", errors="replace")) > MAX_RESPONSE_TOTAL_BYTES:
            raise BackendError(f"{argv[0]} response exceeded size bound")
        meta = {
            "tool_calls": 0,
            "clip_sha256": source_sha,
            "pcm_sha256": pcm_sha,
            "clip_seconds": round(duration_s, 3),
            "seconds": round(seconds, 1),
        }
        return done.stdout, meta


def run_backend(
    options: argparse.Namespace, clip: Path, keep: ear_files.RunFolder | None
) -> tuple[str, dict[str, Any]]:
    configs = [tuple(item.split("=", 1)) for item in options.config]
    if options.backend == "appserver":
        return ask_appserver(
            shlex.split(options.appserver_command), clip, configs, options.timeout, keep
        )
    return ask_command(shlex.split(options.command), clip, options.timeout)


BACKENDS = ("appserver", "command")


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--clip", required=True, type=Path, help="the WAV clip to judge")
    parser.add_argument(
        "--slice-meta",
        type=Path,
        help="verified slice record from ear_clock.py slice (labels derive from it)",
    )
    parser.add_argument("--backend", required=True, choices=BACKENDS)
    parser.add_argument(
        "--appserver-command",
        default=os.environ.get("EAR_JUDGE_APPSERVER_COMMAND"),
        help="the server's whole command line, transport arguments included; {workdir} stands "
        "for its empty scratch folder (default: $EAR_JUDGE_APPSERVER_COMMAND)",
    )
    parser.add_argument(
        "--command",
        default=os.environ.get("EAR_JUDGE_COMMAND"),
        help="a wrapper's command line; {clip} stands for the clip (default: $EAR_JUDGE_COMMAND)",
    )
    parser.add_argument(
        "--config",
        action="append",
        default=[],
        metavar="NAME=VALUE",
        help=f"an option of the appserver backend: {', '.join(APPSERVER_CONFIG)}",
    )
    parser.add_argument("--run-id", help="control-only run identifier (must match --slice-meta)")
    parser.add_argument("--step", help="control-only step identifier (must match --slice-meta)")
    parser.add_argument("--timeout", type=float, default=300.0, help="seconds for the whole ask")
    parser.add_argument(
        "--out",
        type=Path,
        help="a new folder for judgement.json, raw.txt and events.jsonl",
    )
    options = parser.parse_args(argv)
    if options.backend == "appserver" and not options.appserver_command:
        parser.error(
            "--backend appserver needs --appserver-command or $EAR_JUDGE_APPSERVER_COMMAND"
        )
    if options.backend == "command" and not options.command:
        parser.error("--backend command needs --command or $EAR_JUDGE_COMMAND")
    for item in options.config:
        if "=" not in item:
            parser.error(f"--config {item!r} is not NAME=VALUE")
    return options


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    if not options.clip.is_file():
        print(f"ear_judge: no clip {options.clip}", file=sys.stderr)
        return EXIT_USAGE
    slice_record: dict[str, Any] | None = None
    if options.slice_meta is not None:
        try:
            slice_record = verify_slice_meta(options.slice_meta, options.clip)
        except ValueError as error:
            print(f"ear_judge: {error}", file=sys.stderr)
            return EXIT_USAGE
        if options.run_id is not None and options.run_id != slice_record["run_id"]:
            print("ear_judge: --run-id disagrees with --slice-meta", file=sys.stderr)
            return EXIT_USAGE
        if options.step is not None and options.step != slice_record["step"]:
            print("ear_judge: --step disagrees with --slice-meta", file=sys.stderr)
            return EXIT_USAGE
    try:
        keep = ear_files.RunFolder(options.out) if options.out else None
    except OSError as error:
        print(f"ear_judge: {error}", file=sys.stderr)
        return EXIT_USAGE
    try:
        text, meta = run_backend(options, options.clip, keep)
    except BackendError as error:
        print(f"ear_judge: {error}", file=sys.stderr)
        return EXIT_BACKEND
    if keep:
        keep.write("raw.txt", text)
    try:
        answer = extract_json(text)
    except ValueError as error:
        print(f"ear_judge: {error}: {text[:300]!r}", file=sys.stderr)
        return EXIT_SHAPE
    judgement, problems = validate(answer, clip_seconds=meta.get("clip_seconds"))
    if problems:
        print("ear_judge: the answer has the wrong shape: " + "; ".join(problems), file=sys.stderr)
        return EXIT_SHAPE
    if slice_record is not None:
        # Derive all binding labels from the verified slice record, never from CLI alone.
        meta["run_id"] = slice_record["run_id"]
        meta["step"] = slice_record["step"]
        meta["window"] = slice_record["window"]
        meta["source_audio_sha256"] = slice_record["source_audio_sha256"]
        meta["manual"] = False
    else:
        if options.run_id:
            meta["run_id"] = options.run_id
        if options.step:
            meta["step"] = options.step
    judgement["meta"] = {"backend": options.backend, **meta}
    if keep:
        keep.write_json("judgement.json", judgement)
    print(json.dumps(judgement, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
