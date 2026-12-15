# SPDX-License-Identifier: GPL-2.0-or-later
"""The media bridge's frames as the host reads and writes them.

android/lineage-24/overlay/media_bridge is `kernarium_media serve 1`, a tool that writes frames on standard output
and reads the host's on standard input. The contract is the header of the golden frames
(tests/unit/andarium/fixtures/media-bridge-golden-frames.txt), which the tool's JVM test and the host's tests read
too. This module is the guest runner's own reading of that header, written from the header and not from the tool's
sources: a decoder that refuses everything the header's bounds refuse, the encoders of the host's frames, the golden
file's parser, and the judgement of a whole stream (order, serials, the picture before the NOW that names it, rates).
The runner's tooling test decodes every vector of the golden file with it.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import dataclasses
import math
import pathlib
import re
import struct

MAGIC = b"KM"
VERSION = 1
HEADER_BYTES = 8

HELLO, NOW, ARTWORK, RESULT, COMMAND = 0x01, 0x02, 0x03, 0x04, 0x81

# Bounds, as the golden file's header states them.
MAX_PAYLOAD = 16384
MAX_ARTWORK_SIDE = 512
MAX_ARTWORK_PAYLOAD = 8 + MAX_ARTWORK_SIDE * MAX_ARTWORK_SIDE * 4
MAX_STRING = 1024
MAX_PACKAGE = 255
MAX_STATE = 11
MAX_MS = 10**12
MAX_SPEED = 16.0
MAX_PLAYBACK_TYPE = 2
NOW_INTERVAL_MS = 250
ARTWORK_INTERVAL_MS = 1000
ARTWORK_BYTES_PER_MINUTE = 4194304
COMMANDS_PER_SECOND = 8

(
    OP_PLAY,
    OP_PAUSE,
    OP_TOGGLE,
    OP_NEXT,
    OP_PREVIOUS,
    OP_SEEK,
    OP_SKIP_FORWARD,
    OP_SKIP_BACKWARD,
    OP_STOP,
) = range(1, 10)
STATUS_SENT, STATUS_NO_SESSION, STATUS_NOT_SUPPORTED, STATUS_FAILED = range(4)

# PlaybackState actions.
ACTION_STOP, ACTION_PAUSE, ACTION_PLAY, ACTION_REWIND = 1, 2, 4, 8
ACTION_SKIP_TO_PREVIOUS, ACTION_SKIP_TO_NEXT, ACTION_FAST_FORWARD = 16, 32, 64
ACTION_SEEK_TO, ACTION_PLAY_PAUSE = 256, 512

STATE_PAUSED, STATE_PLAYING = 2, 3

PACKAGE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)*")
#: How much later than the stated interval a frame may arrive earlier than the rate allows: adb batches writes.
JITTER_SECONDS = 0.2


class FrameError(ValueError):
    """Bytes that the protocol does not allow."""


@dataclasses.dataclass(frozen=True)
class Hello:
    version: int
    side: int
    flags: int


@dataclasses.dataclass(frozen=True)
class Now:
    serial: int
    present: bool
    package: str = ""
    state: int = 0
    position: int = -1
    speed: float = 0.0
    actions: int = 0
    usage: int = 0
    content: int = 0
    playback_type: int = 0
    title: str = ""
    artist: str = ""
    album: str = ""
    duration: int = -1
    artwork: int = 0


@dataclasses.dataclass(frozen=True)
class Picture:
    id: int
    width: int
    height: int
    rgba: bytes


@dataclasses.dataclass(frozen=True)
class Result:
    id: int
    status: int


@dataclasses.dataclass(frozen=True)
class Unknown:
    kind: int
    payload: bytes


def is_package_name(text: str) -> bool:
    return 0 < len(text.encode("utf-8")) <= MAX_PACKAGE and PACKAGE.fullmatch(text) is not None


# ---- Decoding (guest to host).


class Cursor:
    """A payload being read: every read is bounds-checked, and the end must be exact."""

    def __init__(self, payload: bytes) -> None:
        self.payload, self.at = payload, 0

    def take(self, count: int) -> bytes:
        if count < 0 or self.at + count > len(self.payload):
            raise FrameError("the payload ends before its fields do")
        chunk = self.payload[self.at : self.at + count]
        self.at += count
        return chunk

    def unpack(self, form: str) -> tuple:
        return struct.unpack("<" + form, self.take(struct.calcsize("<" + form)))

    def string(self, limit: int) -> str:
        (length,) = self.unpack("H")
        if length > limit:
            raise FrameError(f"a string of {length} bytes, over the bound {limit}")
        try:
            return self.take(length).decode("utf-8")
        except UnicodeDecodeError as problem:
            raise FrameError(f"a string that is not UTF-8: {problem}") from None

    def finish(self) -> None:
        if self.at != len(self.payload):
            raise FrameError(f"{len(self.payload) - self.at} byte(s) after the last field")


def parse_header(header: bytes) -> tuple[int, int]:
    """The type and payload length of an 8-byte header; raises for anything the bounds refuse."""
    if header[:2] != MAGIC:
        raise FrameError(f"the magic is {header[:2]!r}")
    kind, reserved, length = struct.unpack("<BBI", header[2:8])
    if reserved != 0:
        raise FrameError(f"the reserved byte is {reserved}")
    limit = MAX_ARTWORK_PAYLOAD if kind == ARTWORK else MAX_PAYLOAD
    if length > limit:
        raise FrameError(f"a payload of {length} bytes (type {kind:#x}), over the bound {limit}")
    return kind, length


def decode(kind: int, payload: bytes) -> Hello | Now | Picture | Result | Unknown:
    """One frame the tool writes. A frame of a type the contract does not name is skipped by a host, so it is returned
    as Unknown for the caller to judge."""
    cursor = Cursor(payload)
    if kind == HELLO:
        frame = Hello(*cursor.unpack("HHI"))
        cursor.finish()
        if frame.version != VERSION:
            raise FrameError(f"HELLO names version {frame.version}, not {VERSION}")
        if not 1 <= frame.side <= MAX_ARTWORK_SIDE:
            raise FrameError(f"HELLO names a largest picture side of {frame.side}")
        return frame
    if kind == NOW:
        return decode_now(cursor)
    if kind == ARTWORK:
        id_, width, height = cursor.unpack("IHH")
        if id_ == 0:
            raise FrameError("an ARTWORK with the id 0")
        if not (1 <= width <= MAX_ARTWORK_SIDE and 1 <= height <= MAX_ARTWORK_SIDE):
            raise FrameError(f"an ARTWORK of {width} by {height}")
        if len(payload) != 8 + width * height * 4:
            raise FrameError(
                f"an ARTWORK of {width} by {height} with {len(payload) - 8} bytes of picture"
            )
        return Picture(id_, width, height, payload[8:])
    if kind == RESULT:
        id_, status = cursor.unpack("IB")
        cursor.finish()
        if status > STATUS_FAILED:
            raise FrameError(f"a RESULT with the status {status}")
        return Result(id_, status)
    return Unknown(kind, payload)


def decode_now(cursor: Cursor) -> Now:
    serial, present = cursor.unpack("IB")
    if present > 1:
        raise FrameError(f"a NOW with present = {present}")
    if present == 0:
        cursor.finish()
        return Now(serial, False)
    package = cursor.string(MAX_PACKAGE)
    if not is_package_name(package):
        raise FrameError(f"a NOW with the package {package!r}")
    state, position, speed, actions, usage, content, playback_type = cursor.unpack("BqfQHHB")
    if state > MAX_STATE:
        raise FrameError(f"a NOW with the state {state}")
    if position != -1 and not 0 <= position <= MAX_MS:
        raise FrameError(f"a NOW with the position {position}")
    if not math.isfinite(speed) or abs(speed) > MAX_SPEED:
        raise FrameError(f"a NOW with the speed {speed}")
    if playback_type > MAX_PLAYBACK_TYPE:
        raise FrameError(f"a NOW with the playback type {playback_type}")
    title = cursor.string(MAX_STRING)
    artist = cursor.string(MAX_STRING)
    album = cursor.string(MAX_STRING)
    duration, artwork = cursor.unpack("qI")
    if duration != -1 and not 1 <= duration <= MAX_MS:
        raise FrameError(f"a NOW with the duration {duration}")
    cursor.finish()
    return Now(
        serial,
        True,
        package,
        state,
        position,
        speed,
        actions,
        usage,
        content,
        playback_type,
        title,
        artist,
        album,
        duration,
        artwork,
    )


class Splitter:
    """Cuts a byte stream into frames, refusing at the first header that breaks a bound."""

    def __init__(self) -> None:
        self.buffer = bytearray()

    def feed(self, data: bytes) -> list[tuple[int, bytes]]:
        self.buffer += data
        frames = []
        while len(self.buffer) >= HEADER_BYTES:
            kind, length = parse_header(bytes(self.buffer[:HEADER_BYTES]))
            if len(self.buffer) < HEADER_BYTES + length:
                break
            frames.append((kind, bytes(self.buffer[HEADER_BYTES : HEADER_BYTES + length])))
            del self.buffer[: HEADER_BYTES + length]
        return frames

    @property
    def pending(self) -> int:
        return len(self.buffer)


# ---- Encoding (host to guest, and the tool's frames for a stand-in).


def frame(kind: int, payload: bytes) -> bytes:
    return MAGIC + struct.pack("<BBI", kind, 0, len(payload)) + payload


def string(text: str) -> bytes:
    data = text.encode("utf-8")
    return struct.pack("<H", len(data)) + data


def command(id_: int, op: int, argument: int = 0, package: str = "") -> bytes:
    return frame(COMMAND, struct.pack("<IBq", id_, op, argument) + string(package))


def encode(value: Hello | Now | Picture | Result) -> bytes:
    if isinstance(value, Hello):
        return frame(HELLO, struct.pack("<HHI", value.version, value.side, value.flags))
    if isinstance(value, Result):
        return frame(RESULT, struct.pack("<IB", value.id, value.status))
    if isinstance(value, Picture):
        return frame(ARTWORK, struct.pack("<IHH", value.id, value.width, value.height) + value.rgba)
    if not value.present:
        return frame(NOW, struct.pack("<IB", value.serial, 0))
    return frame(
        NOW,
        struct.pack("<IB", value.serial, 1)
        + string(value.package)
        + struct.pack(
            "<BqfQHHB",
            value.state,
            value.position,
            value.speed,
            value.actions,
            value.usage,
            value.content,
            value.playback_type,
        )
        + string(value.title)
        + string(value.artist)
        + string(value.album)
        + struct.pack("<qI", value.duration, value.artwork),
    )


# ---- The golden file.


def load_golden(path: pathlib.Path) -> dict[str, tuple[str, bytes]]:
    """name -> (the fields as written, the bytes). A vector is `name: fields => hex`, or `name: hex` for the kinds
    that are bytes only."""
    vectors: dict[str, tuple[str, bytes]] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        name, separator, rest = line.partition(": ")
        if not separator:
            raise FrameError(f"a golden line that is no vector: {line[:80]!r}")
        fields, arrow, hex_text = rest.rpartition(" => ")
        if not arrow:
            fields, hex_text = "", rest
        vectors[name] = (fields, bytes.fromhex(hex_text) if hex_text != "-" else b"")
    return vectors


# ---- A whole stream.


class StreamJudge:
    """What the header says of a stream as a whole, judged frame by frame as each arrives: HELLO first and once, the
    serial of each NOW counting from 0, the picture right before the NOW that names it, and (at the end) the rates."""

    def __init__(self) -> None:
        self.hello: Hello | None = None
        self.next_serial = 0
        self.waiting: Picture | None = None
        self.kept: Picture | None = None
        self.now_times: list[float] = []
        self.picture_times: list[tuple[float, int]] = []

    def accept(self, at: float, value: Hello | Now | Picture | Result | Unknown) -> None:
        if isinstance(value, Unknown):
            raise FrameError(f"a frame of the type {value.kind:#x}, which the tool does not write")
        if self.hello is None:
            if not isinstance(value, Hello):
                raise FrameError(f"the stream starts with {type(value).__name__}, not HELLO")
            self.hello = value
            return
        if isinstance(value, Hello):
            raise FrameError("a second HELLO")
        if self.waiting is not None and not isinstance(value, Now):
            raise FrameError("an ARTWORK that is not followed by the NOW that names it")
        if isinstance(value, Picture):
            self.waiting = value
            self.picture_times.append((at, 8 + len(value.rgba)))
        elif isinstance(value, Now):
            if value.serial != self.next_serial:
                raise FrameError(f"NOW serial {value.serial}, expected {self.next_serial}")
            self.next_serial = (self.next_serial + 1) & 0xFFFFFFFF
            if self.waiting is not None:
                if value.artwork != self.waiting.id:
                    raise FrameError(
                        f"the NOW names picture {value.artwork}, the ARTWORK before it is {self.waiting.id}"
                    )
                self.kept, self.waiting = self.waiting, None
            elif value.artwork != 0 and (self.kept is None or value.artwork != self.kept.id):
                raise FrameError(
                    f"the NOW names picture {value.artwork}, which the host does not hold"
                )
            if not value.present and value.artwork:
                raise FrameError("a NOW with no session that names a picture")
            self.now_times.append(at)

    def check_rates(self) -> None:
        # Four a second: any five consecutive NOW span at least a second (less the batching of adb).
        span = 4 * NOW_INTERVAL_MS / 1000 - JITTER_SECONDS
        for index in range(4, len(self.now_times)):
            if self.now_times[index] - self.now_times[index - 4] < span:
                raise FrameError(
                    f"5 NOW within {self.now_times[index] - self.now_times[index - 4]:.2f} s"
                )
        for earlier, later in zip(self.picture_times, self.picture_times[1:]):
            if later[0] - earlier[0] < ARTWORK_INTERVAL_MS / 1000 - JITTER_SECONDS:
                raise FrameError(f"two ARTWORK {later[0] - earlier[0]:.2f} s apart")
        for index, (at, _) in enumerate(self.picture_times):
            window = sum(
                size for when, size in self.picture_times[index:] if when < at + 60 - JITTER_SECONDS
            )
            if window > ARTWORK_BYTES_PER_MINUTE:
                raise FrameError(f"{window} bytes of ARTWORK within a minute")
