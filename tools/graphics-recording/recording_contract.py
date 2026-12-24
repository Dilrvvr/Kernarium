#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The recording of a release's graphics pipelines that an application carries.

The recording is what the system programs of one Android release draw with on
the host (darwin/device/gpu/pipeline_recording.hpp describes the lines). It is
installed below .build/android, and the tracked descriptor names the accepted
one: its release and its digest. Staging copies it into the system the
application packages, and the archive check refuses any other file.
"""

from __future__ import annotations

import hashlib
import json
import re
from pathlib import Path
from typing import NamedTuple

FORMAT = 1
# The revision of the walk that draws what is recorded (walk.py).
WALK = 1
SCHEMA = 1
DESCRIPTOR = "android/lineage-24/metadata/accepted-prewarm.env"
INSTALLED = ".build/android/prewarm"
# The name of the recording in the system the application packages.
STAGED_NAME = "prewarm.jsonl"
PREFIX = "LINEAGE24_ACCEPTED_PREWARM_"
# The limits the replay holds a recording to (pipeline_recording.hpp).
MAX_BYTES = 16 << 20
MAX_LINE_BYTES = 1 << 20
MAX_SOURCES = 4096
MAX_PIPELINES = 4096
RELEASE_ID_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{0,63}$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
STAGES = ("v", "c", "e", "g", "f")


class RecordingError(Exception):
    pass


class Descriptor(NamedTuple):
    release_id: str
    sha256: str


class Recording(NamedTuple):
    release_id: str
    walk: int
    sources: int
    pipelines: int


def installed_path(root: Path, release_id: str) -> Path:
    """Where the recording of a release is installed below a work tree."""
    if not RELEASE_ID_RE.fullmatch(release_id):
        raise RecordingError(f"not a release ID: {release_id!r}")
    return root / INSTALLED / f"{release_id}.jsonl"


def descriptor_text(release_id: str, sha256: str) -> str:
    if not RELEASE_ID_RE.fullmatch(release_id) or not SHA256_RE.fullmatch(sha256):
        raise RecordingError("the release ID or the digest is not one")
    return (
        "# SPDX-License-Identifier: GPL-2.0-or-later\n"
        "# The accepted recording of the graphics pipelines of an Android release\n"
        "# (tools/graphics-recording).\n"
        f"{PREFIX}SCHEMA={SCHEMA}\n"
        f"{PREFIX}RELEASE_ID='{release_id}'\n"
        f"{PREFIX}SHA256='{sha256}'\n"
        f"{PREFIX}FORMAT={FORMAT}\n"
        f"{PREFIX}WALK={WALK}\n"
    )


def descriptor_of(values: dict[str, str]) -> Descriptor:
    """The descriptor from its parsed assignments."""
    try:
        schema = values[f"{PREFIX}SCHEMA"]
        form = values[f"{PREFIX}FORMAT"]
        walk = values[f"{PREFIX}WALK"]
        release_id = values[f"{PREFIX}RELEASE_ID"]
        sha256 = values[f"{PREFIX}SHA256"]
    except KeyError as error:
        raise RecordingError(f"the descriptor has no {error.args[0]}") from error
    if schema != str(SCHEMA) or form != str(FORMAT) or walk != str(WALK):
        raise RecordingError(
            f"the descriptor is of schema {schema}, format {form} and walk {walk}, "
            f"and this checkout reads schema {SCHEMA}, format {FORMAT} and walk {WALK}"
        )
    if not RELEASE_ID_RE.fullmatch(release_id) or not SHA256_RE.fullmatch(sha256):
        raise RecordingError("the descriptor's release ID or digest is not one")
    return Descriptor(release_id, sha256)


def sha256_of(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _object(line: bytes, number: int) -> dict:
    if len(line) > MAX_LINE_BYTES:
        raise RecordingError(f"line {number} is longer than {MAX_LINE_BYTES} bytes")
    try:
        value = json.loads(line.decode("utf-8"))
    except (UnicodeError, ValueError) as error:
        raise RecordingError(f"line {number} is not JSON: {error}") from error
    if not isinstance(value, dict):
        raise RecordingError(f"line {number} is not an object")
    return value


def _lines(data: bytes) -> list[bytes]:
    if len(data) > MAX_BYTES:
        raise RecordingError(f"the recording is longer than {MAX_BYTES} bytes")
    return [line for line in data.split(b"\n") if line]


def _source_of(value: dict, number: int) -> tuple[str, str]:
    name, stage, text = value.get("S"), value.get("stage"), value.get("glsl")
    if not (isinstance(name, str) and name and stage in STAGES and isinstance(text, str) and text):
        raise RecordingError(f"line {number} is not a shader source")
    return name, stage


def _stages_of(value: dict, number: int) -> tuple[str, dict[str, str]]:
    key, stages = value.get("P"), value.get("stages")
    if not (
        isinstance(key, str)
        and key
        and isinstance(stages, dict)
        and "v" in stages
        and all(stage in STAGES and isinstance(name, str) for stage, name in stages.items())
    ):
        raise RecordingError(f"line {number} is not a pipeline")
    return key, stages


def read(data: bytes) -> Recording:
    """What a recording holds. Every line is a source or a pipeline whose sources
    precede it; anything else is refused, since the replay would leave it out."""
    lines = _lines(data)
    if not lines:
        raise RecordingError("the recording is empty")
    header = _object(lines[0], 1)
    release_id, walk = header.get("release"), header.get("walk")
    if header.get("H") != FORMAT or not isinstance(walk, int):
        raise RecordingError("the first line is not the header of this format")
    if not isinstance(release_id, str) or not RELEASE_ID_RE.fullmatch(release_id):
        raise RecordingError("the header names no release")
    sources: dict[str, str] = {}
    pipelines: set[str] = set()
    for number, line in enumerate(lines[1:], start=2):
        value = _object(line, number)
        if "S" in value:
            name, stage = _source_of(value, number)
            if name in sources:
                raise RecordingError(f"line {number} repeats a source")
            sources[name] = stage
        elif "P" in value:
            key, stages = _stages_of(value, number)
            if key in pipelines:
                raise RecordingError(f"line {number} repeats a pipeline")
            for stage, name in stages.items():
                if sources.get(name) != stage:
                    raise RecordingError(f"line {number} names a source the recording lacks")
            pipelines.add(key)
        else:
            raise RecordingError(f"line {number} is neither a source nor a pipeline")
    if not pipelines:
        raise RecordingError("the recording has no pipeline")
    if len(sources) > MAX_SOURCES or len(pipelines) > MAX_PIPELINES:
        raise RecordingError("the recording has more sources or pipelines than the replay reads")
    return Recording(release_id, walk, len(sources), len(pipelines))


def canonical(raw: bytes, release_id: str) -> bytes:
    """The recording of a release from what the recorder appended: the header, then
    each pipeline once in draw order, each source once before its first use. A
    source no pipeline names is left out; a line the recorder did not finish, or
    any other damage, is refused."""
    if not RELEASE_ID_RE.fullmatch(release_id):
        raise RecordingError(f"not a release ID: {release_id!r}")
    sources: dict[str, bytes] = {}
    written: set[str] = set()
    keys: set[str] = set()
    out = [json.dumps({"H": FORMAT, "release": release_id, "walk": WALK}).encode("utf-8")]
    for number, line in enumerate(_lines(raw), start=1):
        value = _object(line, number)
        if "S" in value:
            name, _ = _source_of(value, number)
            sources.setdefault(name, line)
            continue
        key, stages = _stages_of(value, number)
        if key in keys:
            continue
        keys.add(key)
        for name in stages.values():
            if name not in sources:
                raise RecordingError(f"line {number} names a source the recorder did not write")
            if name not in written:
                written.add(name)
                out.append(sources[name])
        out.append(line)
    result = b"\n".join(out) + b"\n"
    read(result)
    return result
