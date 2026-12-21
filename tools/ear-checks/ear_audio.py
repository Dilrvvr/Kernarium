#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""WAV helpers and the local measurements the ear checks make before a judge hears a clip.

Standard library only. A clip is mono samples in -1..1 at one rate. The
measurements are the level, the speech bursts and the capture gate: a clip
that is empty, too short, or silent is a failed capture and never reaches a
judge.
"""

from __future__ import annotations

import array
import hashlib
import math
import os
import struct
import wave
from dataclasses import dataclass
from pathlib import Path

# A clip whose level is below this is a silent capture, not quiet speech.
SILENT_DBFS = -60.0
# A 20 ms frame above this level belongs to a speech burst.
BURST_DBFS = -45.0
FRAME_SECONDS = 0.02
# A burst ends after this long below the threshold, and one shorter than the
# minimum is a click, not speech.
HANG_SECONDS = 0.15
MIN_BURST_SECONDS = 0.08
MIN_CLIP_SECONDS = 0.2
FLOOR_DBFS = -120.0


class AudioError(ValueError):
    """A clip the helpers cannot read or combine."""


@dataclass(frozen=True)
class Audio:
    rate: int
    samples: array.array  # typecode "d", mono, -1..1

    @property
    def seconds(self) -> float:
        return len(self.samples) / self.rate if self.rate > 0 else 0.0


@dataclass(frozen=True)
class Burst:
    start_s: float
    end_s: float
    rms_dbfs: float


@dataclass(frozen=True)
class Gate:
    status: str  # "OK", "CAPTURE_EMPTY", "CAPTURE_TOO_SHORT", or "CAPTURE_SILENT"
    rms_dbfs: float
    peak_dbfs: float
    bursts: tuple[Burst, ...]


def sha256_file(path: str | Path) -> str:
    """Hex SHA-256 digest of a file's exact bytes."""
    digest = hashlib.sha256()
    with Path(path).open("rb") as handle:
        for chunk in iter(lambda: handle.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _decode(raw: bytes, width: int) -> array.array:
    if width == 1:
        return array.array("d", ((byte - 128) / 128.0 for byte in raw))
    if width == 2:
        return array.array("d", (value / 32768.0 for (value,) in struct.iter_unpack("<h", raw)))
    if width == 3:
        out = array.array("d")
        for offset in range(0, len(raw) - 2, 3):
            value = int.from_bytes(raw[offset : offset + 3], "little", signed=True)
            out.append(value / 8388608.0)
        return out
    if width == 4:
        return array.array(
            "d", (value / 2147483648.0 for (value,) in struct.iter_unpack("<i", raw))
        )
    raise AudioError(f"unsupported sample width {width}")


def read_wav(path: str | Path) -> Audio:
    """Read an integer PCM WAV and average its channels to mono."""
    try:
        with wave.open(str(path), "rb") as handle:
            if handle.getcomptype() != "NONE":
                raise AudioError(f"{path}: compressed WAV ({handle.getcomptype()})")
            channels = handle.getnchannels()
            width = handle.getsampwidth()
            rate = handle.getframerate()
            if channels < 1 or rate < 1:
                raise AudioError(f"{path}: invalid WAV header")
            raw = handle.readframes(handle.getnframes())
    except (wave.Error, EOFError) as error:
        raise AudioError(f"{path}: not a PCM WAV ({error})") from error
    samples = _decode(raw, width)
    if channels > 1:
        usable = len(samples) - len(samples) % channels
        samples = array.array(
            "d",
            (
                sum(samples[index : index + channels]) / channels
                for index in range(0, usable, channels)
            ),
        )
    return Audio(rate, samples)


def write_wav(path: str | Path, audio: Audio) -> None:
    """Write mono 16-bit PCM with private mode 0600; samples beyond full scale are clipped."""
    clipped = (max(-1.0, min(1.0, value)) for value in audio.samples)
    raw = b"".join(struct.pack("<h", round(value * 32767.0)) for value in clipped)
    target = Path(path)
    target.unlink(missing_ok=True)
    fd = os.open(target, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    os.fchmod(fd, 0o600)
    with os.fdopen(fd, "wb") as handle:
        with wave.open(handle, "wb") as wav:
            wav.setnchannels(1)
            wav.setsampwidth(2)
            wav.setframerate(audio.rate)
            wav.writeframes(raw)


def _dbfs(power: float) -> float:
    return FLOOR_DBFS if power <= 0.0 else max(FLOOR_DBFS, 10.0 * math.log10(power))


def rms_dbfs(samples: array.array | list[float]) -> float:
    if len(samples) == 0:
        return FLOOR_DBFS
    return _dbfs(math.fsum(value * value for value in samples) / len(samples))


def peak_dbfs(samples: array.array | list[float]) -> float:
    if len(samples) == 0:
        return FLOOR_DBFS
    peak = max(abs(value) for value in samples)
    return _dbfs(peak * peak)


def speech_bursts(audio: Audio) -> tuple[Burst, ...]:
    """Energy segmentation: 20 ms frames above BURST_DBFS, a 150 ms hang-over."""
    frame = max(1, round(audio.rate * FRAME_SECONDS))
    hang = max(1, round(HANG_SECONDS / FRAME_SECONDS))
    bursts: list[Burst] = []
    start: int | None = None
    last_active = 0
    total = len(audio.samples) // frame
    for index in range(total + 1):
        chunk = audio.samples[index * frame : (index + 1) * frame]
        active = len(chunk) > 0 and rms_dbfs(chunk) >= BURST_DBFS
        if active:
            if start is None:
                start = index
            last_active = index
        elif start is not None and index - last_active > hang:
            bursts.append(_burst(audio, frame, start, last_active))
            start = None
    if start is not None:
        bursts.append(_burst(audio, frame, start, last_active))
    return tuple(burst for burst in bursts if burst.end_s - burst.start_s >= MIN_BURST_SECONDS)


def _burst(audio: Audio, frame: int, first: int, last: int) -> Burst:
    begin = first * frame
    end = min(len(audio.samples), (last + 1) * frame)
    return Burst(
        round(begin / audio.rate, 3),
        round(end / audio.rate, 3),
        round(rms_dbfs(audio.samples[begin:end]), 1),
    )


def gate(audio: Audio) -> Gate:
    """Classify empty, too-short, or silent captures before any judge runs."""
    if len(audio.samples) == 0:
        return Gate("CAPTURE_EMPTY", FLOOR_DBFS, FLOOR_DBFS, ())
    level = rms_dbfs(audio.samples)
    peak = peak_dbfs(audio.samples)
    if audio.seconds < MIN_CLIP_SECONDS:
        return Gate("CAPTURE_TOO_SHORT", round(level, 1), round(peak, 1), ())
    bursts = speech_bursts(audio)
    status = "CAPTURE_SILENT" if level < SILENT_DBFS or not bursts else "OK"
    return Gate(status, round(level, 1), round(peak, 1), bursts)


def silence(seconds: float, rate: int) -> Audio:
    return Audio(rate, array.array("d", [0.0]) * round(seconds * rate))


def concat(parts: list[Audio]) -> Audio:
    """Join clips of one rate end to end."""
    if not parts:
        raise AudioError("nothing to join")
    rate = parts[0].rate
    samples = array.array("d")
    for part in parts:
        if part.rate != rate:
            raise AudioError(f"rates differ: {part.rate} and {rate}")
        samples.extend(part.samples)
    return Audio(rate, samples)


def mix(parts: list[Audio]) -> Audio:
    """Sum clips of one rate sample by sample from the same start; the longest sets the length."""
    if not parts:
        raise AudioError("nothing to mix")
    rate = parts[0].rate
    length = max(len(part.samples) for part in parts)
    out = array.array("d", [0.0]) * length
    for part in parts:
        if part.rate != rate:
            raise AudioError(f"rates differ: {part.rate} and {rate}")
        for index, value in enumerate(part.samples):
            out[index] += value
    return Audio(rate, out)


def scale(audio: Audio, factor: float) -> Audio:
    return Audio(audio.rate, array.array("d", (value * factor for value in audio.samples)))


def slice_audio(audio: Audio, start_s: float, end_s: float) -> Audio:
    """The samples from start_s to end_s, clamped to the clip."""
    if end_s < start_s:
        raise AudioError(f"slice ends before it starts: {start_s} {end_s}")
    first = max(0, round(start_s * audio.rate))
    last = min(len(audio.samples), round(end_s * audio.rate))
    return Audio(audio.rate, audio.samples[first:last])
