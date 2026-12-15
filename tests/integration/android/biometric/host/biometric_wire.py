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
of REASONS. The shared test vectors (biometric_wire_vectors.json) are produced by `build_vectors` and checked in beside
this file for the guest's own codec test.
"""

from __future__ import annotations

import hashlib
import hmac
import json
import struct
import sys
from dataclasses import dataclass
from pathlib import Path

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
    "zero-nonce",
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
    "number-not-consecutive",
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

    def fields(self) -> dict[str, object]:
        """The decoded content, in the vectors' own terms (hex for bytes)."""
        if self.kind in (ENROL, AUTH):
            fields: dict[str, object] = {
                "user": self.user,
                "template": self.template,
                "enrolment_nonce": self.enrolment_nonce.hex(),
            }
            if self.kind == AUTH:
                fields["tag"] = self.tag.hex()
            return fields
        if self.kind == RESULT:
            fields = {"result": RESULT_NAMES[self.code]}
            if self.tag:
                fields["tag"] = self.tag.hex()
            return fields
        return {}

    def describe(self) -> str:
        """A line for a log: the kind, the number and the result, never a nonce or a tag."""
        text = f"{KIND_NAMES[self.kind]} #{self.number}"
        if self.kind in (ENROL, AUTH):
            text += f" user {self.user} template {self.template}"
        if self.kind == RESULT:
            text += f" {RESULT_NAMES[self.code]}" + (" with tag" if self.tag else "")
        return text


# ---- Encoding.


def encode_raw(
    version: int, kind: int, length: int, nonce: bytes, number: int, payload: bytes = b""
) -> bytes:
    """A frame with every header field as given, for the malformed ones the tests need."""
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

    def __init__(self, perspective: str, consecutive: bool = False) -> None:
        kinds_of(perspective)
        self.perspective = perspective
        self.consecutive = consecutive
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
        if frame.nonce == bytes(NONCE_SIZE):
            raise WireError("zero-nonce")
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
        if self.consecutive and frame.number != self.last_number + 1:
            raise WireError("number-not-consecutive", f"{frame.number} after {self.last_number}")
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
        if frame.number in self.cancelled:
            # A late answer to a request that is over: the sensor ignores it, and does not take it as the answer.
            self.late.append(frame)
            return "late"
        self.answered.add(frame.number)
        if self.outstanding == frame.number:
            self.outstanding = None
        return "ok"


class Endpoint:
    """One end of a link: the other end's bytes in, this end's frames out, every one judged by the frame rules and
    the order rules. `receive` returns the frames that arrived whole and acceptable (a late RESULT is left out and
    kept in `link.late`); `send` returns the bytes of a frame this end sends, after the order rules have seen it."""

    def __init__(self, perspective: str, consecutive: bool = False) -> None:
        self.perspective = perspective
        self.peer = HOST if perspective == SENSOR else SENSOR
        self.reader = FrameReader(self.peer)
        self.link = Link(perspective, consecutive)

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


# ---- The shared test vectors.

BOOT_NONCE = bytes(range(0xA0, 0xB0))
OTHER_NONCE = bytes(range(0xC0, 0xD0))
ENROLMENT_NONCE = bytes(range(0x20, 0x40))
TAG = bytes(range(0x60, 0x80))
TAG_SECRET = bytes(range(32))
USER = 10
TEMPLATE = 0x01020304


def sequence_cases() -> list[dict[str, object]]:
    """Orders of frames as one end handled them. A rejected sequence fails at its last step; a RESULT for a cancelled
    request is accepted and counted late."""
    n, o, e = BOOT_NONCE, OTHER_NONCE, ENROLMENT_NONCE
    hello_ = (SENSOR, hello(n))
    ready_ = (HOST, ready(n))
    opening = [hello_, ready_]
    enrol1 = (SENSOR, enrol(n, 1, USER, TEMPLATE, e))
    match1 = (HOST, result(n, 1, "match", TAG))
    auth2 = (SENSOR, auth(n, 2, USER, TEMPLATE, e, TAG))
    auth3 = (SENSOR, auth(n, 3, USER, TEMPLATE, e, TAG))
    match2 = (HOST, result(n, 2, "match"))
    miss2 = (HOST, result(n, 2, "miss"))
    match3 = (HOST, result(n, 3, "match"))
    cancel2 = (SENSOR, cancel(n, 2))
    enrolled = [*opening, enrol1, match1]
    tag_with_miss = encode(Frame(RESULT, n, 1, bytes([RESULT_MISS]) + TAG))
    cases: list[dict[str, object]] = []

    def case(
        name: str,
        perspective: str,
        steps: list[tuple[str, bytes]],
        reason: str | None = None,
        late: int = 0,
    ) -> None:
        cases.append(
            {
                "name": f"{name}-{perspective}",
                "perspective": perspective,
                "steps": [{"from": sender, "hex": data.hex()} for sender, data in steps],
                "accepted": len(steps) - (reason is not None),
                "late": late,
                "reason": reason,
            }
        )

    for end in (HOST, SENSOR):
        case("open", end, opening)
        case("enrol-then-auth", end, [*enrolled, auth2, match2])
        case("auth-miss-then-retry", end, [*enrolled, auth2, miss2, auth3, match3])
        case("cancel-then-late-result", end, [*enrolled, auth2, cancel2, match2], None, 1)
        case("cancel-then-next-request", end, [*enrolled, auth2, cancel2, auth3, match3])
        case("hello-not-first", end, [enrol1], "first-not-hello")
        case("duplicate-hello", end, [hello_, hello_], "duplicate-hello")
        case("hello-number", end, [(SENSOR, encode(Frame(HELLO, n, 1)))], "hello-number")
        case("zero-boot-nonce", end, [(SENSOR, hello(bytes(NONCE_SIZE)))], "zero-nonce")
        case("ready-before-hello", end, [ready_], "ready-before-hello")
        case("duplicate-ready", end, [*opening, ready_], "duplicate-ready")
        case("ready-wrong-nonce", end, [hello_, (HOST, ready(o))], "wrong-nonce")
        case("ready-number", end, [hello_, (HOST, encode(Frame(READY, n, 1)))], "ready-number")
        case("request-before-ready", end, [hello_, enrol1], "request-before-ready")
        case(
            "request-wrong-nonce",
            end,
            [*opening, (SENSOR, enrol(o, 1, USER, TEMPLATE, e))],
            "wrong-nonce",
        )
        case(
            "request-number-zero",
            end,
            [*opening, (SENSOR, enrol(n, 0, USER, TEMPLATE, e))],
            "number-zero",
        )
        case("replayed-request", end, [*enrolled, enrol1], "number-not-increasing")
        case(
            "request-number-goes-down",
            end,
            [*opening, auth3, match3, auth2],
            "number-not-increasing",
        )
        case("overlapping-requests", end, [*opening, enrol1, auth2], "overlap")
        case("cancel-of-nothing", end, [*opening, cancel2], "cancel-unknown")
        case(
            "cancel-of-an-older-request",
            end,
            [*enrolled, auth2, miss2, (SENSOR, cancel(n, 1))],
            "cancel-unknown",
        )
        case("duplicate-cancel", end, [*enrolled, auth2, cancel2, cancel2], "cancel-duplicate")
        case(
            "result-before-ready",
            end,
            [hello_, (HOST, result(n, 1, "miss"))],
            "result-before-ready",
        )
        case("result-for-nothing", end, [*opening, (HOST, result(n, 1, "miss"))], "result-unknown")
        case(
            "result-from-another-boot",
            end,
            [*opening, enrol1, (HOST, result(o, 1, "match", TAG))],
            "wrong-nonce",
        )
        case(
            "result-with-another-number",
            end,
            [*opening, enrol1, (HOST, result(n, 2, "match", TAG))],
            "result-unknown",
        )
        case("duplicate-result", end, [*enrolled, match1], "duplicate-result")
        case(
            "enrol-match-without-tag",
            end,
            [*opening, enrol1, (HOST, result(n, 1, "match"))],
            "tag-missing",
        )
        case(
            "auth-match-with-tag",
            end,
            [*enrolled, auth2, (HOST, result(n, 2, "match", TAG))],
            "tag-unexpected",
        )
        case(
            "enrol-miss-with-tag", end, [*opening, enrol1, (HOST, tag_with_miss)], "tag-unexpected"
        )
        case(
            "host-sends-a-request",
            end,
            [hello_, (HOST, enrol(n, 1, USER, TEMPLATE, e))],
            "wrong-direction",
        )
    # The host's RESULT and the sensor's CANCEL crossed on the wire: the host sees the CANCEL last and takes it, the
    # sensor never sends one for a request it has had answered.
    crossed = [*enrolled, auth2, match2, cancel2]
    case("result-and-cancel-crossed", HOST, crossed)
    case("result-and-cancel-crossed", SENSOR, crossed, "cancel-after-result")
    return cases


def run_sequence(case: dict[str, object]) -> tuple[int, int, str | None]:
    """(frames accepted, late results, rejection) of a sequence case, judged by the frame and the order rules."""
    link = Link(str(case["perspective"]))
    accepted = 0
    steps = case["steps"]
    assert isinstance(steps, list)
    for step in steps:
        sender = step["from"]
        try:
            frame = decode(bytes.fromhex(step["hex"]), sender)
            link.observe(sender, frame)
        except WireError as problem:
            return accepted, len(link.late), problem.reason
        accepted += 1
    return accepted, len(link.late), None


def malformed_cases() -> list[dict[str, object]]:
    """Frames that must be rejected alone; each has exactly one fault."""
    n = BOOT_NONCE
    e = ENROLMENT_NONCE
    good_enrol = enrol(n, 1, USER, TEMPLATE, e)
    good_auth = auth(n, 2, USER, TEMPLATE, e, TAG)
    cases: list[tuple[str, str, bytes, str]] = [
        ("version-0", SENSOR, encode_raw(0, HELLO, 0, n, 0), "bad-version"),
        ("version-2", SENSOR, encode_raw(2, HELLO, 0, n, 0), "bad-version"),
        ("kind-0", SENSOR, encode_raw(1, 0, 0, n, 0), "bad-kind"),
        ("kind-7", SENSOR, encode_raw(1, 7, 0, n, 0), "bad-kind"),
        ("kind-255", HOST, encode_raw(1, 255, 0, n, 0), "bad-kind"),
        ("payload-129", SENSOR, encode_raw(1, ENROL, 129, n, 1, bytes(129)), "payload-too-long"),
        ("payload-65535", SENSOR, encode_raw(1, ENROL, 65535, n, 1), "payload-too-long"),
        ("hello-from-host", HOST, hello(n), "wrong-direction"),
        ("ready-from-sensor", SENSOR, ready(n), "wrong-direction"),
        ("enrol-from-host", HOST, good_enrol, "wrong-direction"),
        ("auth-from-host", HOST, good_auth, "wrong-direction"),
        ("cancel-from-host", HOST, cancel(n, 1), "wrong-direction"),
        ("result-from-sensor", SENSOR, result(n, 1, "miss"), "wrong-direction"),
        ("hello-with-payload", SENSOR, encode_raw(1, HELLO, 1, n, 0, b"\0"), "bad-length"),
        ("ready-with-payload", HOST, encode_raw(1, READY, 1, n, 0, b"\0"), "bad-length"),
        ("cancel-with-payload", SENSOR, encode_raw(1, CANCEL, 1, n, 1, b"\0"), "bad-length"),
        (
            "enrol-short",
            SENSOR,
            encode_raw(1, ENROL, 39, n, 1, good_enrol[HEADER_SIZE:-1]),
            "bad-length",
        ),
        (
            "enrol-long",
            SENSOR,
            encode_raw(1, ENROL, 41, n, 1, good_enrol[HEADER_SIZE:] + b"\0"),
            "bad-length",
        ),
        (
            "enrol-with-tag",
            SENSOR,
            encode_raw(1, ENROL, 72, n, 1, good_auth[HEADER_SIZE:]),
            "bad-length",
        ),
        (
            "auth-short",
            SENSOR,
            encode_raw(1, AUTH, 71, n, 2, good_auth[HEADER_SIZE:-1]),
            "bad-length",
        ),
        (
            "auth-without-tag",
            SENSOR,
            encode_raw(1, AUTH, 40, n, 2, good_enrol[HEADER_SIZE:]),
            "bad-length",
        ),
        ("result-empty", HOST, encode_raw(1, RESULT, 0, n, 1), "bad-length"),
        ("result-two-bytes", HOST, encode_raw(1, RESULT, 2, n, 1, b"\1\0"), "bad-length"),
        ("result-32-bytes", HOST, encode_raw(1, RESULT, 32, n, 1, b"\1" + bytes(31)), "bad-length"),
        ("result-code-0", HOST, encode_raw(1, RESULT, 1, n, 1, b"\0"), "bad-result-code"),
        ("result-code-6", HOST, encode_raw(1, RESULT, 1, n, 1, b"\6"), "bad-result-code"),
        (
            "result-code-255-with-tag",
            HOST,
            encode_raw(1, RESULT, 33, n, 1, b"\xff" + TAG),
            "bad-result-code",
        ),
        (
            "result-miss-with-tag",
            HOST,
            encode_raw(1, RESULT, 33, n, 1, b"\2" + TAG),
            "tag-unexpected",
        ),
        (
            "result-timeout-with-tag",
            HOST,
            encode_raw(1, RESULT, 33, n, 1, b"\5" + TAG),
            "tag-unexpected",
        ),
        ("truncated-header", SENSOR, hello(n)[:-1], "truncated"),
        ("truncated-payload", SENSOR, good_enrol[:-1], "truncated"),
        ("trailing-byte", SENSOR, hello(n) + b"\0", "trailing-bytes"),
        ("two-frames-in-one", SENSOR, hello(n) + hello(n), "trailing-bytes"),
    ]
    return [
        {"name": name, "from": sender, "hex": data.hex(), "reason": reason}
        for name, sender, data, reason in cases
    ]


def frame_cases() -> list[dict[str, object]]:
    n = BOOT_NONCE
    e = ENROLMENT_NONCE
    cases: list[tuple[str, str, bytes]] = [
        ("hello", SENSOR, hello(n)),
        ("ready", HOST, ready(n)),
        ("enrol", SENSOR, enrol(n, 1, USER, TEMPLATE, e)),
        ("enrol-large-numbers", SENSOR, enrol(n, MAXIMUM_NUMBER, 0xFFFFFFFF, 0xFFFFFFFF, e)),
        ("auth", SENSOR, auth(n, 2, USER, TEMPLATE, e, TAG)),
        ("cancel", SENSOR, cancel(n, 2)),
        ("result-match-with-tag", HOST, result(n, 1, "match", TAG)),
        ("result-match", HOST, result(n, 2, "match")),
        ("result-miss", HOST, result(n, 2, "miss")),
        ("result-cancel", HOST, result(n, 2, "cancel")),
        ("result-unavailable", HOST, result(n, 2, "unavailable")),
        ("result-timeout", HOST, result(n, 2, "timeout")),
    ]
    vectors = []
    for name, sender, data in cases:
        frame = decode(data, sender)
        vectors.append(
            {
                "name": name,
                "from": sender,
                "hex": data.hex(),
                "kind": frame.kind,
                "kind_name": KIND_NAMES[frame.kind],
                "version": VERSION,
                "payload_length": len(frame.payload),
                "boot_nonce": frame.nonce.hex(),
                "number": frame.number,
                "payload": frame.payload.hex(),
                "fields": frame.fields(),
            }
        )
    return vectors


def stream_cases() -> list[dict[str, object]]:
    """Byte streams cut at every awkward place: what comes out must not depend on the cuts."""
    n = BOOT_NONCE
    e = ENROLMENT_NONCE
    sensor_bytes = hello(n) + enrol(n, 1, USER, TEMPLATE, e) + cancel(n, 1)
    host_bytes = ready(n) + result(n, 1, "match", TAG)

    def one_byte_each(data: bytes) -> list[str]:
        return [data[index : index + 1].hex() for index in range(len(data))]

    def cut_at(data: bytes, *points: int) -> list[str]:
        edges = [0, *points, len(data)]
        return [data[edges[i] : edges[i + 1]].hex() for i in range(len(edges) - 1)]

    cases: list[tuple[str, str, list[str], int, str | None]] = [
        ("sensor-whole", SENSOR, [sensor_bytes.hex()], 3, None),
        ("sensor-one-byte-at-a-time", SENSOR, one_byte_each(sensor_bytes), 3, None),
        ("sensor-cut-inside-header", SENSOR, cut_at(sensor_bytes, 5, 27, 28), 3, None),
        ("sensor-cut-inside-payload", SENSOR, cut_at(sensor_bytes, 40, 67, 68), 3, None),
        ("host-whole", HOST, [host_bytes.hex()], 2, None),
        ("host-one-byte-at-a-time", HOST, one_byte_each(host_bytes), 2, None),
        ("host-cut-between-frames", HOST, cut_at(host_bytes, len(ready(n))), 2, None),
        (
            "host-cut-inside-tag",
            HOST,
            cut_at(host_bytes, len(ready(n)) + HEADER_SIZE + 10),
            2,
            None,
        ),
        (
            "sensor-bad-version-after-a-good-frame",
            SENSOR,
            [hello(n).hex(), encode_raw(2, HELLO, 0, n, 0).hex()],
            1,
            "bad-version",
        ),
        (
            "sensor-bad-header-is-judged-before-its-payload",
            SENSOR,
            [encode_raw(1, ENROL, 200, n, 1).hex()],
            0,
            "payload-too-long",
        ),
        ("sensor-ends-inside-a-frame", SENSOR, cut_at(sensor_bytes, 60)[:1], 1, "truncated"),
    ]
    return [
        {"name": name, "from": sender, "chunks": chunks, "frames": frames, "reason": reason}
        for name, sender, chunks, frames, reason in cases
    ]


def run_stream(case: dict[str, object]) -> tuple[int, str | None]:
    """(frames out, rejection) of a stream case: every chunk fed in turn, and the end of the stream."""
    reader = FrameReader(str(case["from"]))
    count = 0
    chunks = case["chunks"]
    assert isinstance(chunks, list)
    try:
        for chunk in chunks:
            count += len(reader.feed(bytes.fromhex(chunk)))
        reader.finish()
    except WireError as problem:
        return count, problem.reason
    return count, None


def header_cases() -> list[dict[str, object]]:
    n = BOOT_NONCE
    return [
        {
            "name": name,
            "from": sender,
            "hex": data.hex(),
            "kind": kind,
            "payload_length": length,
            "boot_nonce": n.hex(),
            "number": number,
        }
        for name, sender, data, kind, length, number in [
            ("hello", SENSOR, hello(n)[:HEADER_SIZE], HELLO, 0, 0),
            ("ready", HOST, ready(n)[:HEADER_SIZE], READY, 0, 0),
            (
                "enrol",
                SENSOR,
                enrol(n, 7, USER, TEMPLATE, ENROLMENT_NONCE)[:HEADER_SIZE],
                ENROL,
                40,
                7,
            ),
            (
                "auth",
                SENSOR,
                auth(n, 8, USER, TEMPLATE, ENROLMENT_NONCE, TAG)[:HEADER_SIZE],
                AUTH,
                72,
                8,
            ),
            ("cancel", SENSOR, cancel(n, 8)[:HEADER_SIZE], CANCEL, 0, 8),
            ("result", HOST, result(n, 7, "match", TAG)[:HEADER_SIZE], RESULT, 33, 7),
        ]
    ]


def build_vectors() -> dict[str, object]:
    return {
        "description": (
            "Shared vectors of the biometric wire (vsock port 706). Every number is big endian; hex is lower case. "
            "'from' names the sender (sensor or host). A 'malformed' frame has exactly one fault and its 'reason' "
            "names it; 'streams' cut a byte stream at awkward places; 'sequences' are orders of frames as one end "
            "('perspective') handled them. Generated by biometric_wire.py: do not edit."
        ),
        "constants": {
            "port": PORT,
            "version": VERSION,
            "header_size": HEADER_SIZE,
            "maximum_payload": MAXIMUM_PAYLOAD,
            "nonce_size": NONCE_SIZE,
            "enrolment_nonce_size": ENROLMENT_NONCE_SIZE,
            "tag_size": TAG_SIZE,
            "kinds": {name: kind for kind, name in KIND_NAMES.items()},
            "results": {name: code for code, name in RESULT_NAMES.items()},
            "reasons": list(REASONS),
        },
        "headers": header_cases(),
        "frames": frame_cases(),
        "malformed": malformed_cases(),
        "streams": stream_cases(),
        "sequences": sequence_cases(),
        "tag": {
            "note": "the host's own derivation; the sensor never derives or checks a tag",
            "secret": TAG_SECRET.hex(),
            "version": VERSION,
            "user": USER,
            "template": TEMPLATE,
            "enrolment_nonce": ENROLMENT_NONCE.hex(),
            "message": (struct.pack(">BII", VERSION, USER, TEMPLATE) + ENROLMENT_NONCE).hex(),
            "tag": derive_tag(TAG_SECRET, USER, TEMPLATE, ENROLMENT_NONCE).hex(),
        },
    }


VECTORS_FILE = Path(__file__).resolve().with_name("biometric_wire_vectors.json")


def vectors_text() -> str:
    return json.dumps(build_vectors(), indent=2, sort_keys=False) + "\n"


def main(argv: list[str] | None = None) -> int:
    """`biometric_wire.py --write` refreshes the vectors file; `--check` fails when it is not what build_vectors gives."""
    arguments = sys.argv[1:] if argv is None else argv
    if arguments == ["--write"]:
        VECTORS_FILE.write_text(vectors_text())
        return 0
    if arguments == ["--check"]:
        if VECTORS_FILE.read_text() != vectors_text():
            print(
                f"{VECTORS_FILE} is not what biometric_wire.py builds: run it with --write",
                file=sys.stderr,
            )
            return 1
        return 0
    print(main.__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
