#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The speech guest proof's independent host-side codec."""

from __future__ import annotations

from dataclasses import dataclass
from enum import IntEnum
import hashlib
import io
import math
import re
import select
import socket
import struct
import threading
import time
from typing import BinaryIO

PORT = 5564
MAX_FRAME = 16384
MAX_PCM = 8192
STUB_PCM_BYTES = 4096
SAMPLE_RATE = 22050
HEADER = struct.Struct("<I4sBBHIII")
MAGIC = b"KSPH"
VERSION = 1
TAG = re.compile(rb"[a-zA-Z]{2,3}(-[a-zA-Z]{4})?(-([a-zA-Z]{2}|[0-9]{3}))?")


class ProtocolError(ValueError):
    pass


class Kind(IntEnum):
    HELLO_G = 0x01
    SPEAK = 0x02
    STOP = 0x03
    CREDIT = 0x04
    PREWARM = 0x05
    READER = 0x06
    HELLO_H = 0x81
    VOICES = 0x82
    AVAIL = 0x83
    ACK = 0x84
    PCM = 0x85
    RANGE = 0x86
    DONE = 0x87


@dataclass(frozen=True)
class Frame:
    code: int
    generation: int
    request: int
    chunk: int
    body: bytes

    def encode(self) -> bytes:
        size = HEADER.size + len(self.body)
        if size > MAX_FRAME:
            raise ProtocolError("length")
        return (
            HEADER.pack(
                size - 4, MAGIC, VERSION, self.code, 0, self.generation, self.request, self.chunk
            )
            + self.body
        )


def idle_hold(connection: socket.socket, seconds: float) -> float:
    """Observe the original host connection while no engine has bound."""
    started = time.monotonic()
    readable, _, _ = select.select([connection], [], [], seconds)
    if readable:
        raise ProtocolError("held host connection unexpectedly readable or closed")
    return time.monotonic() - started


def tone_frequency(request: int) -> int:
    return 420 + (request % 128) * 17


def tone(request: int, offset: int, samples: int) -> bytes:
    if offset < 0 or not 1 <= samples <= MAX_PCM // 2:
        raise ValueError("speech stub tone bounds")
    step = 2 * math.pi * tone_frequency(request) / SAMPLE_RATE
    return struct.pack(
        f"<{samples}h",
        *(round(6000 * math.sin(step * index)) for index in range(offset, offset + samples)),
    )


def read_exact(input_file: BinaryIO, size: int, *, first: bool = False) -> bytes:
    result = bytearray()
    while len(result) < size:
        data = input_file.read(size - len(result))
        if not data:
            if first and not result:
                return b""
            raise EOFError("incomplete speech frame")
        result += data
    return bytes(result)


def read_frame(input_file: BinaryIO, *, from_host: bool) -> Frame | None:
    prefix = read_exact(input_file, 4, first=True)
    if not prefix:
        return None
    (length,) = struct.unpack("<I", prefix)
    if not HEADER.size - 4 <= length <= MAX_FRAME - 4:
        raise ProtocolError("length")
    data = prefix + read_exact(input_file, length)
    _, magic, version, code, flags, generation, request, chunk = HEADER.unpack_from(data)
    if magic != MAGIC:
        raise ProtocolError("magic")
    if version != VERSION:
        raise ProtocolError("version")
    if flags:
        raise ProtocolError("flags")
    if code in (0, 0x80) or bool(code & 0x80) != from_host:
        raise ProtocolError("direction")
    frame = Frame(code, generation, request, chunk, data[HEADER.size :])
    if body_fields(frame) is not None:
        if (generation == 0) != (code == Kind.HELLO_G):
            raise ProtocolError("generation")
        if code in (Kind.SPEAK, Kind.ACK, Kind.PCM, Kind.RANGE, Kind.DONE):
            valid_ids = request > 0 and chunk > 0
        elif code == Kind.STOP:
            valid_ids = request > 0
        else:
            valid_ids = request == chunk == 0
        if not valid_ids:
            raise ProtocolError("id")
    return frame


def tags(payload: bytes, *, voices: bool) -> tuple[str, ...]:
    if not payload:
        raise ProtocolError("body")
    count = payload[0]
    if not voices and not 1 <= count <= 8:
        raise ProtocolError("count")
    offset = 1
    names = []
    for _ in range(count):
        if offset >= len(payload):
            raise ProtocolError("body")
        end = offset + 1 + payload[offset]
        if end > len(payload):
            raise ProtocolError("body")
        name = payload[offset + 1 : end]
        if TAG.fullmatch(name) is None:
            raise ProtocolError("tag")
        names.append(name.decode("ascii"))
        offset = end
    if offset != len(payload):
        raise ProtocolError("body")
    if voices and (names != sorted(names) or len({name.lower() for name in names}) != count):
        raise ProtocolError("tag")
    return tuple(names)


def encode_tags(names: tuple[str, ...]) -> bytes:
    data = [name.encode("ascii") for name in names]
    return bytes([len(data)]) + b"".join(bytes([len(name)]) + name for name in data)


def speak_fields(payload: bytes) -> tuple[int, int, bytes, bytes]:
    rate, pitch, count = struct.unpack_from("<HHB", payload)
    end = 5 + count
    (text_length,) = struct.unpack_from("<H", payload, end)
    text = payload[end + 2 :]
    if len(text) != text_length:
        raise ProtocolError("body")
    return rate, pitch, payload[5:end], text


def speak_in_bounds(payload: bytes) -> bool:
    rate, pitch, tag, text = speak_fields(payload)
    if not (
        10 <= rate <= 600 and 25 <= pitch <= 400 and TAG.fullmatch(tag) and 1 <= len(text) <= 4096
    ):
        return False
    try:
        return len(text.decode("utf-8").encode("utf-16-le")) <= 600
    except UnicodeDecodeError:
        return False


def body_fields(frame: Frame) -> tuple | None:
    """Decode the body's syntax. Session state and SPEAK bounds are handled by the stub."""
    data = frame.body
    try:
        if frame.code in (Kind.HELLO_G, Kind.HELLO_H):
            major, minor = struct.unpack_from("<HH", data)
            if major != 1:
                return major, minor, data[4:]
            if frame.code == Kind.HELLO_G:
                (window,) = struct.unpack("<I", data[4:])
                if window % 2 or not 8192 <= window <= 32768:
                    raise ProtocolError("window")
                return major, minor, window
            audio = struct.unpack("<IBBH", data[4:])
            if audio != (22050, 1, 1, 0):
                raise ProtocolError("format")
            return major, minor, *audio
        if frame.code == Kind.SPEAK:
            return speak_fields(data)
        if frame.code == Kind.STOP:
            return struct.unpack("<", data)
        if frame.code == Kind.CREDIT:
            (consumed,) = struct.unpack("<Q", data)
            if consumed % 2:
                raise ProtocolError("value")
            return (consumed,)
        if frame.code in (Kind.PREWARM, Kind.VOICES):
            return (tags(data, voices=frame.code == Kind.VOICES),)
        if frame.code == Kind.READER:
            (on,) = struct.unpack("<B", data)
            if on > 1:
                raise ProtocolError("value")
            return (on,)
        if frame.code == Kind.AVAIL:
            state, reason = struct.unpack("<BB", data)
            if state > 1:
                raise ProtocolError("state")
            if (state, reason) not in ((1, 0), (0, 1), (0, 2), (0, 3)):
                raise ProtocolError("reason")
            return state, reason
        if frame.code == Kind.ACK:
            result, detail = struct.unpack("<BB", data)
            if not (result == 0 and detail <= 3 or result == 1 and 1 <= detail <= 5):
                raise ProtocolError("detail")
            return result, detail
        if frame.code == Kind.PCM:
            if not 2 <= len(data) <= MAX_PCM or len(data) % 2:
                raise ProtocolError("body")
            return (data,)
        if frame.code == Kind.RANGE:
            start, end, sample = struct.unpack("<III", data)
            if start >= end:
                raise ProtocolError("range")
            return start, end, sample
        if frame.code == Kind.DONE:
            outcome, samples = struct.unpack("<BI", data)
            if outcome > 3:
                raise ProtocolError("outcome")
            return outcome, samples
    except struct.error as problem:
        raise ProtocolError("body") from problem
    return None


@dataclass
class Trial:
    mode: str
    request: int = 0
    chunk: int = 0
    tag: str = ""
    units: int = 0
    text_sha256: str = ""
    marker: int = 0
    phase: str = ""
    byte_count: int = 0
    confirmed_bytes: int = 0
    pcm_sha256: str = ""
    acknowledged: bool = False
    stopped: bool = False


class StubHost:
    """Bounded test renderer connected to the relay's loopback forward."""

    VOICES = ("en-US", "fr-FR", "ja-JP", "zh-CN", "zh-HK", "zh-TW")

    def __init__(self, port: int, connection: socket.socket | None = None):
        self.port = port
        self.connection = connection
        self.generation = 0
        self.connects = 0
        self.paired = threading.Event()
        self.closing = threading.Event()
        self.restore = threading.Event()
        self.lock = threading.Lock()
        self.history: list[Trial] = []
        self.next_trial: Trial | None = None
        self.failure: Exception | None = None
        self.thread = threading.Thread(target=self.run, name="speech-proof-stub", daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.closing.set()
        active = self.connection
        if active is not None:
            try:
                active.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.thread.join(timeout=7)
        if self.thread.is_alive():
            raise ProtocolError("speech stub did not stop")
        self.check()

    def check(self) -> None:
        if self.failure is not None:
            raise ProtocolError("speech stub failed") from self.failure

    def plan(self, mode: str) -> Trial:
        with self.lock:
            self.check()
            if self.next_trial is not None:
                raise ProtocolError("the speech stub did not consume the previous planned render")
            self.next_trial = Trial(mode)
            return self.next_trial

    def observed(self) -> tuple[Trial, ...]:
        with self.lock:
            self.check()
            return tuple(self.history)

    def run(self) -> None:
        held = self.connection
        try:
            while not self.closing.is_set():
                try:
                    with held or socket.create_connection(
                        ("127.0.0.1", self.port), timeout=4
                    ) as active:
                        held = None
                        active.settimeout(4)
                        self.connection = active
                        self.connects += 1
                        self.generation += 1
                        try:
                            self.serve(active)
                        except (ConnectionError, TimeoutError):
                            if self.closing.is_set():
                                return
                        finally:
                            self.paired.clear()
                            self.connection = None
                except (ConnectionError, TimeoutError):
                    if self.closing.is_set():
                        return
                    raise
                self.closing.wait(0.1)
        except (OSError, EOFError, ProtocolError) as problem:
            if not self.closing.is_set():
                self.failure = problem

    def serve(self, active: socket.socket) -> None:
        data = bytearray()
        current = None
        newest = (0, 0)
        sent = credited = 0
        available = False
        window = 0
        last_available = 0.0
        pcm_start = 0

        def abort(trial: Trial) -> None:
            # Abort the TCP leg even if there happens to be no unread CREDIT.
            active.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            trial.phase = "killed"

        def write(kind: Kind, body: bytes, trial: Trial | None = None) -> None:
            header = (trial.request, trial.chunk) if trial is not None else (0, 0)
            active.sendall(Frame(kind, self.generation, *header, body).encode())

        def ack(trial: Trial, result: int, detail: int) -> None:
            write(Kind.ACK, bytes((result, detail)), trial)
            trial.acknowledged = result == 0

        def done(trial: Trial, outcome: int) -> None:
            write(Kind.DONE, struct.pack("<BI", outcome, trial.byte_count // 2), trial)

        def pcm(trial: Trial, frames: int, *, violate_credit: bool = False) -> None:
            nonlocal sent
            digest = hashlib.sha256()
            for _ in range(frames):
                payload = tone(trial.request, trial.byte_count // 2, STUB_PCM_BYTES // 2)
                if not violate_credit and sent - credited + len(payload) > window:
                    raise ProtocolError("stub normal render exceeded its credit window")
                write(Kind.PCM, payload, trial)
                sent += len(payload)
                trial.byte_count += len(payload)
                digest.update(payload)
            trial.pcm_sha256 = digest.hexdigest()

        while not self.closing.is_set():
            if (
                self.restore.is_set()
                and window
                and not available
                and time.monotonic() - last_available >= 1
            ):
                write(Kind.AVAIL, b"\x01\x00")
                available = True
                last_available = time.monotonic()
                self.restore.clear()
            readable, _, _ = select.select([active], [], [], 0.1)
            if not readable:
                continue
            part = active.recv(MAX_FRAME)
            if not part:
                if data:
                    raise EOFError("stub peer left an incomplete frame")
                return
            data.extend(part)
            while len(data) >= 4:
                size = 4 + struct.unpack_from("<I", data)[0]
                if not HEADER.size <= size <= MAX_FRAME:
                    raise ProtocolError("length")
                if len(data) < size:
                    break
                frame = read_frame(io.BytesIO(data[:size]), from_host=False)
                del data[:size]
                if frame is None:
                    raise ProtocolError("empty speech packet")
                if not window:
                    if frame.code != Kind.HELLO_G:
                        raise ProtocolError("guest did not start with HELLO_G")
                    hello = body_fields(frame)
                    if hello is None or hello[0] != 1:
                        raise ProtocolError("guest did not offer speech protocol 1")
                    window = hello[2]
                    write(Kind.HELLO_H, struct.pack("<HHIBBH", 1, 0, SAMPLE_RATE, 1, 1, 0))
                    write(Kind.VOICES, encode_tags(self.VOICES))
                    write(Kind.AVAIL, b"\x01\x00")
                    available = True
                    last_available = time.monotonic()
                    self.paired.set()
                    continue
                if frame.generation != self.generation or frame.code == Kind.HELLO_G:
                    raise ProtocolError("guest generation")
                if frame.code == Kind.CREDIT:
                    (consumed,) = struct.unpack("<Q", frame.body)
                    if not credited <= consumed <= sent:
                        raise ProtocolError("guest credit")
                    credited = consumed
                    if (
                        current is not None
                        and current.mode in ("kill-after-pcm", "kill-before-done")
                        and credited - pcm_start >= 2 * STUB_PCM_BYTES
                    ):
                        # Keep both post-PCM rows anchored to audio the guest consumed.
                        current.confirmed_bytes = credited - pcm_start
                        abort(current)
                        return
                elif frame.code == Kind.STOP:
                    ids = frame.request, frame.chunk
                    if ids > newest:
                        raise ProtocolError("guest STOP passed its highest SPEAK")
                    if (
                        current is not None
                        and frame.request == current.request
                        and frame.chunk in (0, current.chunk)
                    ):
                        if not current.acknowledged:
                            ack(current, 0, 0)
                        done(current, 1)
                        current.stopped = True
                        current.phase = "stopped"
                        current = None
                elif frame.code == Kind.SPEAK:
                    ids = frame.request, frame.chunk
                    if ids <= newest:
                        raise ProtocolError("guest repeated or reordered SPEAK")
                    newest = ids
                    _, _, tag, text = speak_fields(frame.body)
                    bounded = speak_in_bounds(frame.body)
                    with self.lock:
                        trial = self.next_trial or Trial("normal")
                        self.next_trial = None
                        trial.request, trial.chunk = ids
                        trial.tag = tag.decode("ascii", errors="replace")
                        trial.units = (
                            len(text.decode("utf-8", errors="replace").encode("utf-16-le")) // 2
                        )
                        trial.text_sha256 = hashlib.sha256(text).hexdigest()
                        trial.phase = "speak"
                        self.history.append(trial)
                    mode = trial.mode
                    if not bounded:
                        ack(trial, 1, 4)
                    elif not available:
                        ack(trial, 1, 5)
                    elif current is not None:
                        ack(trial, 1, 2)
                    elif mode.startswith("refuse-"):
                        ack(trial, 1, int(mode.removeprefix("refuse-")))
                    else:
                        current = trial
                        if mode == "kill-before-ack":
                            abort(trial)
                            return
                        if mode in ("never-ack", "flush-before-ack"):
                            continue
                        ack(trial, 0, 1 if mode.startswith("flush-") else 0)
                        trial.phase = "ack"
                        if mode == "kill-before-pcm":
                            abort(trial)
                            return
                        if mode in ("stall-before-pcm", "flush-before-pcm"):
                            continue
                        second_word = next(
                            (
                                index + 1
                                for index, char in enumerate(text)
                                if char == 32 and index + 1 < trial.units
                            ),
                            0,
                        )
                        marker = (
                            second_word
                            if mode in ("truncate", "stall-after-pcm", "kill-after-pcm")
                            else 0
                        )
                        trial.marker = marker
                        payload = struct.pack(
                            "<III",
                            marker,
                            min(marker + 1, trial.units),
                            6500 if mode == "range-ahead" else 0,
                        )
                        if mode == "withdraw":
                            write(Kind.AVAIL, b"\x00\x02")
                            available = False
                            done(trial, 3)
                        elif mode == "flood":
                            for _ in range(4):
                                write(Kind.RANGE, payload, trial)
                            continue
                        elif mode == "over-credit":
                            pcm(trial, 64, violate_credit=True)
                            continue
                        else:
                            write(Kind.RANGE, payload, trial)
                            if mode == "range-ahead":
                                trial.phase = "killed"
                                return
                            pcm_start = sent
                            pcm(
                                trial,
                                2
                                if mode in ("stall-after-pcm", "kill-after-pcm", "flush-after-pcm")
                                else 3,
                            )
                            trial.phase = "pcm"
                            if mode in (
                                "kill-after-pcm",
                                "kill-before-done",
                                "stall-after-pcm",
                                "stall-before-done",
                                "flush-after-pcm",
                                "flush-before-done",
                            ):
                                continue
                            done(trial, 2 if mode in ("truncate", "truncate-start") else 0)
                        trial.phase = "done"
                        current = None
