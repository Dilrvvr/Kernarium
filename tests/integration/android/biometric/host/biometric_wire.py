# SPDX-License-Identifier: GPL-2.0-or-later
"""The wire between the guest's fingerprint sensor and the host (vsock port 706), as the phone stand-in speaks it.

Every number is big endian. A frame is a 28-byte header (version 1, kind, payload length of at most 128, the sensor's
random 16-byte boot nonce, a 64-bit request number) and the payload. The guest listens and the host (CID 2) connects.

Kinds, in the order the contract lists them: 1 HELLO and 2 READY open the link; 3 ENROL and 4 AUTH are the sensor's
requests; 5 CANCEL withdraws the request it names; 6 RESULT answers one. HELLO, ENROL, AUTH and CANCEL go from the sensor,
READY and RESULT from the host, and the host sends nothing else.

    HELLO   sensor -> host  empty; number 0; the boot nonce
    READY   host -> sensor  empty; the boot nonce echoed; number 0
    ENROL   sensor -> host  u32 user, u32 template, 32-byte enrolment nonce (the sensor generates it)
    AUTH    sensor -> host  u32 user, u32 template, 32-byte enrolment nonce, 32-byte tag (the one ENROL returned)
    CANCEL  sensor -> host  empty; the boot nonce and the number of the request it cancels
    RESULT  host -> sensor  boot nonce and request number echoed; one byte of result (1 match, 2 miss, 3 cancel,
                            4 unavailable, 5 timeout) and, for a matching ENROL only, 32 bytes of tag

Request numbers start at 1 and rise. One request is outstanding at a time. A duplicate or malformed frame closes the
link, and a late RESULT for a cancelled number is ignored. The operation id never goes on the wire.

`decode` and `FrameReader` judge a frame alone and a byte stream that arrives in any pieces; `Link` judges the order of
the frames of one link from either end; `Endpoint` joins the three. A rejection is a `WireError` whose `reason` is one
of REASONS. The guest's own codec test and this one read the same
golden frames (tests/unit/andarium/fixtures/biometric-golden-frames.txt).
"""

from __future__ import annotations

import hashlib
import hmac
import struct
from dataclasses import dataclass

PORT = 706
VERSION = 1
HEADER_SIZE = 28
MAXIMUM_PAYLOAD = 128
NONCE_SIZE = 16
ENROLMENT_NONCE_SIZE = 32
TAG_SIZE = 32
MAXIMUM_NUMBER = (1 << 64) - 1

HELLO, READY, ENROL, AUTH, CANCEL, RESULT = 1, 2, 3, 4, 5, 6
KIND_NAMES = {
    HELLO: "HELLO",
    READY: "READY",
    ENROL: "ENROL",
    AUTH: "AUTH",
    CANCEL: "CANCEL",
    RESULT: "RESULT",
}
SENSOR_KINDS = (HELLO, ENROL, AUTH, CANCEL)
HOST_KINDS = (READY, RESULT)

RESULT_MATCH, RESULT_MISS, RESULT_CANCEL, RESULT_UNAVAILABLE, RESULT_TIMEOUT = 1, 2, 3, 4, 5
RESULT_NAMES = {
    RESULT_MATCH: "match",
    RESULT_MISS: "miss",
    RESULT_CANCEL: "cancel",
    RESULT_UNAVAILABLE: "unavailable",
    RESULT_TIMEOUT: "timeout",
}
RESULT_CODES = {name: code for code, name in RESULT_NAMES.items()}

#: The payload sizes a kind may have; a RESULT is one byte, or 33 for the tag of a matching ENROL.
PAYLOAD_SIZES = {
    HELLO: (0,),
    READY: (0,),
    ENROL: (8 + ENROLMENT_NONCE_SIZE,),
    AUTH: (8 + ENROLMENT_NONCE_SIZE + TAG_SIZE,),
    CANCEL: (0,),
    RESULT: (1, 1 + TAG_SIZE),
}

SENSOR = "sensor"
HOST = "host"

#: Every reason a frame or a link can be rejected for, in the order frames are judged.
REASONS = (
    "bad-version",
    "bad-kind",
    "payload-too-long",
    "wrong-direction",
    "bad-length",
    "bad-result-code",
    "tag-unexpected",
    "truncated",
    "trailing-bytes",
    "first-not-hello",
    "duplicate-hello",
    "hello-number",
    "ready-before-hello",
    "duplicate-ready",
    "ready-number",
    "wrong-nonce",
    "request-before-ready",
    "number-zero",
    "number-not-increasing",
    "overlap",
    "cancel-unknown",
    "cancel-duplicate",
    "cancel-after-result",
    "result-before-ready",
    "result-unknown",
    "duplicate-result",
    "tag-missing",
    "link-closed",
)


class WireError(ValueError):
    """A frame or a link the contract rejects; `reason` is one of REASONS."""

    def __init__(self, reason: str, detail: str = "") -> None:
        assert reason in REASONS, reason
        super().__init__(f"{reason}: {detail}" if detail else reason)
        self.reason = reason


def derive_tag(
    secret: bytes, user: int, template: int, enrolment_nonce: bytes, version: int = VERSION
) -> bytes:
    """HMAC-SHA256(secret, version | user | template | enrolment nonce): the tag the host returns for a matching
    ENROL and requires again in every AUTH. The sensor keeps it as it is and never derives one."""
    if len(enrolment_nonce) != ENROLMENT_NONCE_SIZE:
        raise ValueError("an enrolment nonce is 32 bytes")
    message = struct.pack(">BII", version, user, template) + enrolment_nonce
    return hmac.new(secret, message, hashlib.sha256).digest()


@dataclass(frozen=True)
class Frame:
    kind: int
    nonce: bytes
    number: int
    payload: bytes = b""

    # ---- What the payload holds, by kind.

    @property
    def user(self) -> int:
        return struct.unpack(">I", self._request()[0:4])[0]

    @property
    def template(self) -> int:
        return struct.unpack(">I", self._request()[4:8])[0]

    @property
    def enrolment_nonce(self) -> bytes:
        return self._request()[8 : 8 + ENROLMENT_NONCE_SIZE]

    @property
    def tag(self) -> bytes:
        """An AUTH's tag, or the tag a matching ENROL's RESULT carries (empty when there is none)."""
        if self.kind == AUTH:
            return self.payload[8 + ENROLMENT_NONCE_SIZE :]
        if self.kind == RESULT:
            return self.payload[1:]
        raise ValueError("only AUTH and RESULT carry a tag")

    @property
    def code(self) -> int:
        if self.kind != RESULT:
            raise ValueError("only RESULT has a result byte")
        return self.payload[0]

    def _request(self) -> bytes:
        if self.kind not in (ENROL, AUTH):
            raise ValueError("only ENROL and AUTH carry a request")
        return self.payload


# ---- Encoding.


def encode_raw(
    version: int, kind: int, length: int, nonce: bytes, number: int, payload: bytes = b""
) -> bytes:
    """A frame with every header field as given."""
    return struct.pack(">BBH16sQ", version, kind, length, nonce, number) + payload


def encode(frame: Frame) -> bytes:
    if frame.kind not in KIND_NAMES:
        raise ValueError(f"kind {frame.kind}")
    if len(frame.nonce) != NONCE_SIZE:
        raise ValueError("a boot nonce is 16 bytes")
    if not 0 <= frame.number <= MAXIMUM_NUMBER:
        raise ValueError("a request number is 64 bits")
    if len(frame.payload) > MAXIMUM_PAYLOAD:
        raise ValueError(f"a payload of {len(frame.payload)} bytes is over the limit")
    return encode_raw(
        VERSION, frame.kind, len(frame.payload), frame.nonce, frame.number, frame.payload
    )


def hello(nonce: bytes) -> bytes:
    return encode(Frame(HELLO, nonce, 0))


def ready(nonce: bytes) -> bytes:
    return encode(Frame(READY, nonce, 0))


def enrol(nonce: bytes, number: int, user: int, template: int, enrolment_nonce: bytes) -> bytes:
    if len(enrolment_nonce) != ENROLMENT_NONCE_SIZE:
        raise ValueError("an enrolment nonce is 32 bytes")
    payload = struct.pack(">II", user, template) + enrolment_nonce
    return encode(Frame(ENROL, nonce, number, payload))


def auth(
    nonce: bytes, number: int, user: int, template: int, enrolment_nonce: bytes, tag: bytes
) -> bytes:
    if len(enrolment_nonce) != ENROLMENT_NONCE_SIZE or len(tag) != TAG_SIZE:
        raise ValueError("an enrolment nonce and a tag are 32 bytes each")
    payload = struct.pack(">II", user, template) + enrolment_nonce + tag
    return encode(Frame(AUTH, nonce, number, payload))


def cancel(nonce: bytes, number: int) -> bytes:
    return encode(Frame(CANCEL, nonce, number))


def result(nonce: bytes, number: int, code: int | str, tag: bytes = b"") -> bytes:
    if isinstance(code, str):
        code = RESULT_CODES[code]
    if tag and len(tag) != TAG_SIZE:
        raise ValueError("a tag is 32 bytes")
    return encode(Frame(RESULT, nonce, number, bytes([code]) + tag))


# ---- Decoding of a frame alone.


def kinds_of(sender: str) -> tuple[int, ...]:
    if sender == SENSOR:
        return SENSOR_KINDS
    if sender == HOST:
        return HOST_KINDS
    raise ValueError(f"sender {sender!r}")


def parse_header(header: bytes, sender: str) -> tuple[int, int, bytes, int]:
    """(kind, payload length, nonce, number) of a 28-byte header sent by `sender`, or WireError."""
    if len(header) != HEADER_SIZE:
        raise WireError("truncated", f"a header of {len(header)} bytes")
    version, kind, length, nonce, number = struct.unpack(">BBH16sQ", header)
    if version != VERSION:
        raise WireError("bad-version", str(version))
    if kind not in KIND_NAMES:
        raise WireError("bad-kind", str(kind))
    if length > MAXIMUM_PAYLOAD:
        raise WireError("payload-too-long", str(length))
    if kind not in kinds_of(sender):
        raise WireError("wrong-direction", f"{KIND_NAMES[kind]} from the {sender}")
    if length not in PAYLOAD_SIZES[kind]:
        raise WireError("bad-length", f"{KIND_NAMES[kind]} with {length} bytes")
    return kind, length, nonce, number


def check_payload(kind: int, payload: bytes) -> None:
    """What a payload must hold on its own: a RESULT's byte, and a tag only with a match."""
    if kind != RESULT:
        return
    code = payload[0]
    if code not in RESULT_NAMES:
        raise WireError("bad-result-code", str(code))
    if len(payload) > 1 and code != RESULT_MATCH:
        raise WireError("tag-unexpected", f"a tag with {RESULT_NAMES[code]}")


def decode(data: bytes, sender: str) -> Frame:
    """The one frame that `data` is, whole and nothing more."""
    if len(data) < HEADER_SIZE:
        raise WireError("truncated", f"{len(data)} bytes")
    kind, length, nonce, number = parse_header(data[:HEADER_SIZE], sender)
    if len(data) < HEADER_SIZE + length:
        raise WireError("truncated", f"{len(data) - HEADER_SIZE} of {length} payload bytes")
    if len(data) > HEADER_SIZE + length:
        raise WireError("trailing-bytes", f"{len(data) - HEADER_SIZE - length}")
    payload = data[HEADER_SIZE:]
    check_payload(kind, payload)
    return Frame(kind, nonce, number, payload)


class FrameReader:
    """The frames `sender` sends, out of a byte stream that arrives in any pieces. A header is judged as soon as its
    28 bytes are in, so that a frame that cannot be one never waits for a payload. After a WireError the reader is of
    no more use: the link is closed."""

    def __init__(self, sender: str) -> None:
        kinds_of(sender)
        self.sender = sender
        self.buffer = b""
        self.failure: WireError | None = None

    def feed(self, data: bytes) -> list[Frame]:
        if self.failure is not None:
            raise WireError("link-closed", self.failure.reason)
        self.buffer += data
        frames: list[Frame] = []
        try:
            while len(self.buffer) >= HEADER_SIZE:
                kind, length, nonce, number = parse_header(self.buffer[:HEADER_SIZE], self.sender)
                if len(self.buffer) < HEADER_SIZE + length:
                    break
                payload = self.buffer[HEADER_SIZE : HEADER_SIZE + length]
                check_payload(kind, payload)
                self.buffer = self.buffer[HEADER_SIZE + length :]
                frames.append(Frame(kind, nonce, number, payload))
        except WireError as problem:
            self.failure = problem
            raise
        return frames

    def pending(self) -> int:
        """Bytes of a frame that has started and not finished."""
        return len(self.buffer)

    def finish(self) -> None:
        """The stream ended: a frame that was started and never finished is a truncation."""
        if self.failure is None and self.buffer:
            self.failure = WireError("truncated", f"{len(self.buffer)} bytes at the end")
        if self.failure is not None:
            raise self.failure


# ---- The order of the frames of one link.


class Link:
    """What the contract allows in what order, as one end of the link sees it. `perspective` is that end: the host
    sees a CANCEL arrive after its own RESULT (the two crossed on the wire), the sensor never sends one then.

    `observe(sender, frame)` takes each frame in the order this end handled it, its own and the other's, and returns
    "ok", or "late" for a RESULT that answers a request already cancelled (the sensor ignores it). A rejection leaves
    the link closed: every later frame is `link-closed`."""

    def __init__(self, perspective: str) -> None:
        kinds_of(perspective)
        self.perspective = perspective
        self.boot_nonce: bytes | None = None
        self.ready = False
        self.last_number = 0
        self.outstanding: int | None = None
        self.requests: dict[int, int] = {}
        self.answered: set[int] = set()
        self.cancelled: set[int] = set()
        self.late: list[Frame] = []
        self.failure: WireError | None = None

    def observe(self, sender: str, frame: Frame) -> str:
        if self.failure is not None:
            raise WireError("link-closed", self.failure.reason)
        try:
            return self._observe(sender, frame)
        except WireError as problem:
            self.failure = problem
            raise

    def _observe(self, sender: str, frame: Frame) -> str:
        if frame.kind not in kinds_of(sender):
            raise WireError("wrong-direction", f"{KIND_NAMES[frame.kind]} from the {sender}")
        if frame.kind == HELLO:
            return self._hello(frame)
        if self.boot_nonce is None and sender == SENSOR:
            raise WireError("first-not-hello", KIND_NAMES[frame.kind])
        if frame.kind == READY:
            return self._ready(frame)
        if frame.kind in (ENROL, AUTH):
            return self._request(frame)
        if frame.kind == CANCEL:
            return self._cancel(frame)
        return self._result(frame)

    def _hello(self, frame: Frame) -> str:
        if self.boot_nonce is not None:
            raise WireError("duplicate-hello")
        if frame.number != 0:
            raise WireError("hello-number", str(frame.number))
        self.boot_nonce = frame.nonce
        return "ok"

    def _ready(self, frame: Frame) -> str:
        if self.boot_nonce is None:
            raise WireError("ready-before-hello")
        if self.ready:
            raise WireError("duplicate-ready")
        if frame.nonce != self.boot_nonce:
            raise WireError("wrong-nonce")
        if frame.number != 0:
            raise WireError("ready-number", str(frame.number))
        self.ready = True
        return "ok"

    def _request(self, frame: Frame) -> str:
        if not self.ready:
            raise WireError("request-before-ready")
        if frame.nonce != self.boot_nonce:
            raise WireError("wrong-nonce")
        if frame.number == 0:
            raise WireError("number-zero")
        if frame.number <= self.last_number:
            raise WireError("number-not-increasing", f"{frame.number} after {self.last_number}")
        if self.outstanding is not None:
            raise WireError("overlap", f"{frame.number} while {self.outstanding} is open")
        self.last_number = frame.number
        self.outstanding = frame.number
        self.requests[frame.number] = frame.kind
        return "ok"

    def _cancel(self, frame: Frame) -> str:
        if not self.ready:
            raise WireError("request-before-ready")
        if frame.nonce != self.boot_nonce:
            raise WireError("wrong-nonce")
        if frame.number == 0 or frame.number != self.last_number:
            raise WireError("cancel-unknown", str(frame.number))
        if frame.number in self.cancelled:
            raise WireError("cancel-duplicate", str(frame.number))
        if frame.number in self.answered and self.perspective == SENSOR:
            raise WireError("cancel-after-result", str(frame.number))
        self.cancelled.add(frame.number)
        if self.outstanding == frame.number:
            self.outstanding = None
        return "ok"

    def _result(self, frame: Frame) -> str:
        if not self.ready:
            raise WireError("result-before-ready")
        if frame.nonce != self.boot_nonce:
            raise WireError("wrong-nonce")
        kind = self.requests.get(frame.number)
        if kind is None:
            raise WireError("result-unknown", str(frame.number))
        if frame.number in self.answered:
            raise WireError("duplicate-result", str(frame.number))
        carries_tag = kind == ENROL and frame.code == RESULT_MATCH
        if carries_tag and not frame.tag:
            raise WireError("tag-missing", f"the match for ENROL #{frame.number}")
        if not carries_tag and frame.tag:
            raise WireError("tag-unexpected", f"a tag for {KIND_NAMES[kind]} #{frame.number}")
        self.answered.add(frame.number)
        if frame.number in self.cancelled:
            # A late answer to a request that is over: the sensor ignores it. It is the request's one answer all
            # the same, so a second RESULT for the number is a duplicate.
            self.late.append(frame)
            return "late"
        if self.outstanding == frame.number:
            self.outstanding = None
        return "ok"


class Endpoint:
    """One end of a link: the other end's bytes in, this end's frames out, every one judged by the frame rules and
    the order rules. `receive` returns the frames that arrived whole and acceptable (a late RESULT is left out and
    kept in `link.late`); `send` returns the bytes of a frame this end sends, after the order rules have seen it."""

    def __init__(self, perspective: str) -> None:
        self.perspective = perspective
        self.peer = HOST if perspective == SENSOR else SENSOR
        self.reader = FrameReader(self.peer)
        self.link = Link(perspective)

    def receive(self, data: bytes) -> list[Frame]:
        accepted = []
        for frame in self.reader.feed(data):
            if self.link.observe(self.peer, frame) == "ok":
                accepted.append(frame)
        return accepted

    def send(self, data: bytes) -> bytes:
        self.link.observe(self.perspective, decode(data, self.perspective))
        return data

    def finish(self) -> None:
        self.reader.finish()
