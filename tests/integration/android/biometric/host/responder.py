#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The phone stand-in for the guest's fingerprint sensor.

The sensor (android.hardware.biometrics.fingerprint-service.andarium) listens on vsock port 706 and the host connects.
This object plays the host, on threads of the runner's own process: it connects through the launcher's
`--vsock-forward=127.0.0.1:0-706` (the runner decides when, once the guest has booted), reads HELLO, answers READY, then
serves ENROL and AUTH requests under a scripted scenario and logs every request. The wire is biometric_wire.py's; every
frame the sensor sends is also judged by its order rules, so a sensor that breaks the contract ends the link with a
logged reason.

A scenario is a queue of outcomes taken one per request in order, and the default for when the queue is empty. The
sensor asks again at once after a miss, so a scenario that must stop a retry ends in `hold`. An outcome is one of

- match, miss, cancel, unavailable, timeout: answer with that result. A match for ENROL carries the tag
  HMAC-SHA256(secret, version | user | template | enrolment nonce); a match for AUTH is given only when the tag it
  carries is the one that derivation gives (any other tag is a miss, as a phone whose face set changed would answer);
- hold: say nothing until the sensor's CANCEL comes;
- drop: close the link.

The log holds JSON-ready entries: the kind of event, the request number, the user and template numbers, outcomes and
latencies, never a nonce, a tag or the secret. The secret lives as long as the object, across links.
"""

from __future__ import annotations

import collections
import contextlib
import dataclasses
import hmac
import secrets
import selectors
import socket
import sys
import threading
import time
from collections.abc import Callable, Iterable
from pathlib import Path

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import biometric_wire as wire  # noqa: E402

ANSWERS = tuple(wire.RESULT_CODES)
OUTCOMES = (*ANSWERS, "hold", "drop")
SEND_SECONDS = 5.0
HELLO_SECONDS = 15.0
CONNECT_SECONDS = 5.0
POLL_SECONDS = 0.05
SECRET_SIZE = 32


class ScenarioError(ValueError):
    pass


def check_outcome(outcome: str) -> str:
    if outcome not in OUTCOMES:
        raise ScenarioError(f"outcome {outcome!r} is none of {', '.join(OUTCOMES)}")
    return outcome


class Scenario:
    """The queue of outcomes and the default that stands in when the queue is empty."""

    def __init__(self, default: str = "match", queue: Iterable[str] = ()) -> None:
        self.default = check_outcome(default)
        self.queue: collections.deque[str] = collections.deque(
            check_outcome(item) for item in queue
        )

    def take(self) -> str:
        return self.queue.popleft() if self.queue else self.default


@dataclasses.dataclass
class Pending:
    number: int
    kind: str
    frame: wire.Frame
    outcome: str
    started: float
    cancelled: bool = False
    done: bool = False


class Responder:
    """The host's end of one sensor link at a time, with the secret, the scenario and the log across links."""

    def __init__(
        self,
        secret: bytes | None = None,
        scenario: Scenario | None = None,
        clock: Callable[[], float] = time.monotonic,
        sink: Callable[[dict], None] | None = None,
        hello_seconds: float = HELLO_SECONDS,
    ) -> None:
        self.secret = secret if secret is not None else secrets.token_bytes(SECRET_SIZE)
        self.scenario = scenario or Scenario()
        self.clock = clock
        self.sink = sink
        self.hello_seconds = hello_seconds
        self.started = clock()
        self.lock = threading.RLock()
        self.changed = threading.Condition(self.lock)
        self.log: list[dict] = []
        self.thread: threading.Thread | None = None
        self.sock: socket.socket | None = None
        self.wake_reader, self.wake_writer = socket.socketpair()
        self.wake_reader.setblocking(False)
        self.posted: collections.deque[Callable[[], None]] = collections.deque()
        self.links = 0
        self._reset_link()

    def _reset_link(self) -> None:
        self.endpoint = wire.Endpoint(wire.HOST)
        self.boot_nonce: bytes | None = None
        self.ready = False
        self.ended: str | None = None
        self.protocol_error: str | None = None
        self.current: Pending | None = None

    # ---- The log.

    def _log(self, event: str, **fields: object) -> None:
        with self.lock:
            entry = {"seq": len(self.log), "t": round(self.clock() - self.started, 3), "ev": event}
            entry.update(fields)
            self.log.append(entry)
            if self.sink is not None:
                with contextlib.suppress(OSError, ValueError):
                    self.sink(entry)

    def log_lines(self, since: int = 0) -> list[dict]:
        with self.lock:
            return list(self.log[since:])

    # ---- Control, from any thread.

    def set_scenario(self, scenario: Scenario) -> None:
        with self.lock:
            self.scenario = scenario
        self._log("scenario", default=scenario.default, queued=len(scenario.queue))

    def _post(self, call: Callable[[], None]) -> None:
        with self.lock:
            self.posted.append(call)
        with contextlib.suppress(OSError):
            self.wake_writer.send(b"\0")

    def drop(self) -> None:
        self._post(lambda: self._end("dropped"))

    def stop(self, seconds: float = 5.0) -> None:
        self._post(lambda: self._end("stopped"))
        thread = self.thread
        if thread is not None and thread is not threading.current_thread():
            thread.join(timeout=seconds)
        for end in (self.wake_reader, self.wake_writer):
            with contextlib.suppress(OSError):
                end.close()

    # ---- The link.

    def attach(self, sock: socket.socket) -> None:
        """Serves a connected stream on a thread of its own: the guest's stream, or one end of a socket pair."""
        with self.lock:
            if self.thread is not None and self.thread.is_alive():
                raise RuntimeError("a link is still open")
            self._reset_link()
            self.sock = sock
            self.links += 1
            thread = threading.Thread(
                target=self._run, args=(sock,), name="responder-link", daemon=True
            )
            self.thread = thread
        self._log("connect", link=self.links)
        thread.start()

    def connect(self, port: int, host: str = "127.0.0.1", timeout: float = 20.0) -> dict:
        """Connects to the launcher's forward and waits for the sensor's HELLO and the READY that answers it. A guest
        that does not listen yet gives a forward that closes at once: `closed-before-hello`, to try again."""
        deadline = self.clock() + timeout
        try:
            sock = socket.create_connection((host, port), timeout=min(CONNECT_SECONDS, timeout))
        except OSError as problem:
            self._log("connect-failed", error=type(problem).__name__)
            return {"ready": False, "ended": None, "error": f"connect: {type(problem).__name__}"}
        self.attach(sock)
        ready = self.wait_ready(max(0.0, deadline - self.clock()))
        with self.lock:
            return {
                "ready": ready,
                "ended": self.ended,
                "error": None if ready else self.ended or "timeout",
            }

    def wait_ready(self, seconds: float) -> bool:
        deadline = self.clock() + seconds
        with self.changed:
            while not self.ready and self.ended is None:
                left = deadline - self.clock()
                if left <= 0:
                    return False
                self.changed.wait(min(left, 0.1))
            return self.ready

    def status(self) -> dict:
        with self.lock:
            current = self.current
            return {
                "links": self.links,
                "connected": self.thread is not None
                and self.thread.is_alive()
                and self.ended is None,
                "ready": self.ready,
                "ended": self.ended,
                "protocol_error": self.protocol_error,
                "held": current.number
                if current
                and not current.done
                and not current.cancelled
                and current.outcome == "hold"
                else None,
                "last_request": self.endpoint.link.last_number,
                "queued": len(self.scenario.queue),
            }

    # ---- The link thread.

    def _run(self, sock: socket.socket) -> None:
        selector = selectors.DefaultSelector()
        selector.register(sock, selectors.EVENT_READ, "link")
        selector.register(self.wake_reader, selectors.EVENT_READ, "wake")
        sock.settimeout(SEND_SECONDS)
        hello_by = self.clock() + self.hello_seconds
        try:
            while self.ended is None:
                for key, _ in selector.select(POLL_SECONDS):
                    if key.data == "wake":
                        with contextlib.suppress(BlockingIOError, OSError):
                            self.wake_reader.recv(4096)
                    else:
                        self._read(sock)
                        if self.ended is not None:
                            break
                self._run_posted()
                if self.boot_nonce is None and self.ended is None and self.clock() > hello_by:
                    self._end("no-hello")
        finally:
            selector.close()
            with contextlib.suppress(OSError):
                sock.shutdown(socket.SHUT_RDWR)
            with contextlib.suppress(OSError):
                sock.close()

    def _read(self, sock: socket.socket) -> None:
        try:
            data = sock.recv(4096)
        except OSError as problem:
            self._end(
                "closed-before-hello" if self.boot_nonce is None else "reset",
                error=type(problem).__name__,
            )
            return
        if not data:
            if self.boot_nonce is None:
                self._end("closed-before-hello")
                return
            try:
                self.endpoint.finish()
            except wire.WireError as problem:
                self._protocol_error(problem)
                return
            self._end("peer-closed")
            return
        try:
            frames = self.endpoint.receive(data)
        except wire.WireError as problem:
            self._protocol_error(problem)
            return
        for frame in frames:
            self._handle(frame)
            if self.ended is not None:
                return

    def _protocol_error(self, problem: wire.WireError) -> None:
        with self.lock:
            self.protocol_error = problem.reason
        self._log("protocol-error", reason=problem.reason)
        self._end("protocol-error")

    def _end(self, reason: str, **fields: object) -> None:
        with self.changed:
            if self.ended is not None:
                return
            self.ended = reason
            self.changed.notify_all()
        self._log("closed", reason=reason, **fields)

    def _run_posted(self) -> None:
        while True:
            with self.lock:
                if not self.posted:
                    return
                call = self.posted.popleft()
            call()
            if self.ended is not None:
                return

    def _send(self, data: bytes) -> bool:
        sock = self.sock
        assert sock is not None
        try:
            sock.sendall(self.endpoint.send(data))
        except OSError as problem:
            self._end("send-failed", error=type(problem).__name__)
            return False
        return True

    # ---- What the sensor sends.

    def _handle(self, frame: wire.Frame) -> None:
        if frame.kind == wire.HELLO:
            self.boot_nonce = frame.nonce
            self._log("hello")
            if self._send(wire.ready(frame.nonce)):
                self._log("ready")
                with self.changed:
                    self.ready = True
                    self.changed.notify_all()
        elif frame.kind in (wire.ENROL, wire.AUTH):
            self._request(frame)
        elif frame.kind == wire.CANCEL:
            self._cancel(frame)

    def _request(self, frame: wire.Frame) -> None:
        kind = "enrol" if frame.kind == wire.ENROL else "auth"
        with self.lock:
            outcome = self.scenario.take()
        pending = Pending(frame.number, kind, frame, outcome, self.clock())
        self.current = pending
        self._log(
            "request",
            n=frame.number,
            kind=kind,
            user=frame.user,
            template=frame.template,
            outcome=outcome,
        )
        if outcome == "drop":
            self._end("scripted-drop")
        elif outcome != "hold":
            self._answer(pending, outcome)

    def _cancel(self, frame: wire.Frame) -> None:
        pending = self.current
        after = None
        answered = False
        if pending is not None and pending.number == frame.number:
            pending.cancelled = True
            after = round((self.clock() - pending.started) * 1000)
            answered = pending.done
        self._log("cancel", n=frame.number, after_ms=after, after_answer=answered)

    def _tag_for(self, pending: Pending) -> tuple[bytes, bool | None]:
        """The tag a matching ENROL returns, or whether the AUTH's tag is the one this phone would have issued."""
        frame = pending.frame
        expected = wire.derive_tag(self.secret, frame.user, frame.template, frame.enrolment_nonce)
        if pending.kind == "enrol":
            return expected, None
        return b"", hmac.compare_digest(expected, frame.tag)

    def _answer(self, pending: Pending, result: str) -> None:
        tag = b""
        tag_ok = None
        if result == "match":
            tag, tag_ok = self._tag_for(pending)
            if pending.kind == "auth" and not tag_ok:
                result = "miss"
        pending.done = True
        # Logged before it is sent: whoever sees the guest react to the answer finds it in the log.
        self._log(
            "answer",
            n=pending.number,
            result=result,
            with_tag=bool(tag),
            tag_ok=tag_ok,
            latency_ms=round((self.clock() - pending.started) * 1000),
        )
        self._send(wire.result(pending.frame.nonce, pending.number, result, tag))
