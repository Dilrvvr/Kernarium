#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The phone stand-in for the guest's fingerprint sensor.

The sensor (android.hardware.biometrics.fingerprint-service.andarium) listens on vsock port 706 and the host connects.
This process plays the host: it connects through the launcher's `--vsock-forward=127.0.0.1:0-706` (the runner decides
when, once the guest has booted), reads HELLO, answers READY, then serves ENROL and AUTH requests under a scripted
scenario and logs every request. The wire is biometric_wire.py's; every frame the sensor sends is also judged by its
order rules, so a sensor that breaks the contract ends the link with a logged reason.

A scenario gives each request an outcome: a queue of outcomes taken in order (each optionally only for ENROL or only for
AUTH), and defaults for when the queue holds nothing for it. An outcome is one of

- match, miss, cancel, unavailable, timeout: answer with that result. A match for ENROL carries the tag
  HMAC-SHA256(secret, version | user | template | enrolment nonce); a match for AUTH is given only when the tag it
  carries is the one that derivation gives (any other tag is a miss, as a phone whose face set changed would answer);
- hold: say nothing until the sensor's CANCEL comes (or `release`, or the `then` answer after `hold_ms`);
- drop: close the link;
- wrong-nonce, wrong-number: answer with a nonce or a request number that is not the request's;
- junk: send bytes that are no frame;

and any of them can wait `delay_ms` first. A spec is a string (`match`, `miss+800` for a delay in milliseconds, `hold`)
or an object (`{"action": "hold", "hold_ms": 5000, "then": "timeout", "for": "auth"}`).

The runner drives a running responder through a Unix socket (`--control`): one JSON object per line in, one JSON object
per line out. Commands: connect (port, host, seconds), scenario (default, enrol, auth, queue), push (outcome), clear,
release (result), drop, rotate-secret, log (since), status, stop. The log is JSON lines with monotonic timestamps: the
kind of event, the request number, the user and template numbers, outcomes and latencies, never a nonce, a tag or the
secret. A secret file (created 0600) lets the same phone answer across boots; without one the secret is per process.

usage: responder.py --control SOCKET_PATH [--log FILE] [--secret-file FILE] [--bound SECONDS] [--connect PORT]
"""

from __future__ import annotations

import argparse
import collections
import contextlib
import dataclasses
import heapq
import hmac
import json
import os
import pathlib
import secrets
import selectors
import socket
import sys
import threading
import time
from collections.abc import Callable

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import biometric_wire as wire  # noqa: E402

ANSWERS = tuple(wire.RESULT_CODES)
ACTIONS = (*ANSWERS, "hold", "drop", "junk", "wrong-nonce", "wrong-number")
KINDS = ("enrol", "auth")
SEND_SECONDS = 5.0
HELLO_SECONDS = 15.0
CONNECT_SECONDS = 5.0
POLL_SECONDS = 0.05
MAXIMUM_LINE = 1 << 16
DEFAULT_JUNK = b"\xffJUNK-NOT-A-FRAME-JUNK-NOT-A-FRAME"
SECRET_SIZE = 32


class ScenarioError(ValueError):
    pass


@dataclasses.dataclass(frozen=True)
class Outcome:
    action: str
    delay_ms: int = 0
    for_kind: str | None = None
    #: hold: the answer given after `hold_ms` when no CANCEL has come (none: held until the sensor cancels).
    then: str | None = None
    hold_ms: int = 0
    #: wrong-nonce and wrong-number: the answer the corrupted frame carries.
    result: str = "miss"
    #: wrong-number: the number it carries (default: the request's number plus 1000).
    number: int | None = None
    junk: bytes = b""
    #: Answer even when the sensor has cancelled the request meanwhile: a late RESULT, which the sensor must ignore.
    after_cancel: bool = False

    def __post_init__(self) -> None:
        if self.action not in ACTIONS:
            raise ScenarioError(f"outcome {self.action!r} is none of {', '.join(ACTIONS)}")
        if self.for_kind not in (None, *KINDS):
            raise ScenarioError(f"'for' is enrol or auth, not {self.for_kind!r}")
        if self.then is not None and self.then not in ANSWERS:
            raise ScenarioError(f"'then' is one of {', '.join(ANSWERS)}")
        if self.result not in ANSWERS:
            raise ScenarioError(f"'result' is one of {', '.join(ANSWERS)}")
        if self.delay_ms < 0 or self.hold_ms < 0:
            raise ScenarioError("a delay is not negative")

    @staticmethod
    def parse(spec: object) -> Outcome:
        if isinstance(spec, Outcome):
            return spec
        if isinstance(spec, str):
            action, plus, delay = spec.partition("+")
            if plus and not delay.isdigit():
                raise ScenarioError(f"{spec!r}: the delay after '+' is a number of milliseconds")
            return Outcome(action.strip(), int(delay) if plus else 0)
        if isinstance(spec, dict):
            fields = dict(spec)
            if "for" in fields:
                fields["for_kind"] = fields.pop("for")
            if isinstance(fields.get("junk"), str):
                fields["junk"] = bytes.fromhex(fields["junk"])
            known = {field.name for field in dataclasses.fields(Outcome)}
            if "action" not in fields or not set(fields) <= known:
                raise ScenarioError(
                    f"an outcome object has an action and fields of {sorted(known)}"
                )
            return Outcome(**fields)
        raise ScenarioError(f"an outcome is a string or an object, not {spec!r}")

    def describe(self) -> str:
        text = self.action
        if self.delay_ms:
            text += f"+{self.delay_ms}"
        return text


class Scenario:
    """The queue of outcomes and the defaults that stand in when the queue has nothing for a request."""

    def __init__(self, default: object = "match", **by_kind: object) -> None:
        self.default = Outcome.parse(default)
        self.by_kind = {kind: Outcome.parse(value) for kind, value in by_kind.items()}
        if not set(self.by_kind) <= set(KINDS):
            raise ScenarioError("a default by kind is for enrol or auth")
        self.queue: collections.deque[Outcome] = collections.deque()

    @staticmethod
    def from_command(command: dict) -> Scenario:
        by_kind = {kind: command[kind] for kind in KINDS if kind in command}
        scenario = Scenario(command.get("default", "match"), **by_kind)
        for spec in command.get("queue", []):
            scenario.queue.append(Outcome.parse(spec))
        return scenario

    def take(self, kind: str) -> Outcome:
        for index, outcome in enumerate(self.queue):
            if outcome.for_kind in (None, kind):
                del self.queue[index]
                return outcome
        return self.by_kind.get(kind, self.default)


@dataclasses.dataclass
class Pending:
    number: int
    kind: str
    frame: wire.Frame
    outcome: Outcome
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
        self.generation = 1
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
        self.stopped = False
        self.links = 0
        self.counters = {"requests": 0, "answers": 0, "cancels": 0, "late": 0}
        self._reset_link()

    def _reset_link(self) -> None:
        self.endpoint = wire.Endpoint(wire.HOST)
        self.boot_nonce: bytes | None = None
        self.ready = False
        self.ended: str | None = None
        self.protocol_error: str | None = None
        self.current: Pending | None = None
        self.timers: list[tuple[float, int, Callable[[], None]]] = []
        self.timer_number = 0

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
        self._log("scenario", default=scenario.default.describe(), queued=len(scenario.queue))

    def push(self, spec: object) -> None:
        outcome = Outcome.parse(spec)
        with self.lock:
            self.scenario.queue.append(outcome)

    def clear(self) -> None:
        with self.lock:
            self.scenario.queue.clear()

    def rotate_secret(self) -> None:
        """The phone's biometric state changed: tags issued so far no longer verify."""
        with self.lock:
            self.secret = secrets.token_bytes(SECRET_SIZE)
            self.generation += 1
        self._log("secret-rotated", generation=self.generation)

    def _post(self, call: Callable[[], None]) -> None:
        with self.lock:
            self.posted.append(call)
        with contextlib.suppress(OSError):
            self.wake_writer.send(b"\0")

    def release(self, result: str = "match") -> None:
        """Answers the held request now."""
        if result not in ANSWERS:
            raise ScenarioError(f"result is one of {', '.join(ANSWERS)}")
        self._post(lambda: self._release(result))

    def drop(self) -> None:
        self._post(lambda: self._end("dropped"))

    def stop(self, seconds: float = 5.0) -> None:
        with self.lock:
            self.stopped = True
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

    def wait_ended(self, seconds: float) -> str | None:
        deadline = self.clock() + seconds
        with self.changed:
            while self.ended is None:
                left = deadline - self.clock()
                if left <= 0:
                    return None
                self.changed.wait(min(left, 0.1))
            return self.ended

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
                and current.outcome.action == "hold"
                else None,
                "last_request": self.endpoint.link.last_number,
                "queued": len(self.scenario.queue),
                "generation": self.generation,
                **self.counters,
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
                now = self.clock()
                wait = POLL_SECONDS
                with self.lock:
                    if self.timers:
                        wait = max(0.0, min(wait, self.timers[0][0] - now))
                for key, _ in selector.select(wait):
                    if key.data == "wake":
                        with contextlib.suppress(BlockingIOError, OSError):
                            self.wake_reader.recv(4096)
                    else:
                        self._read(sock)
                        if self.ended is not None:
                            break
                self._run_posted()
                self._run_timers()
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

    def _later(self, delay_ms: int, call: Callable[[], None]) -> None:
        if delay_ms <= 0:
            call()
            return
        with self.lock:
            self.timer_number += 1
            heapq.heappush(self.timers, (self.clock() + delay_ms / 1000.0, self.timer_number, call))

    def _run_timers(self) -> None:
        while self.ended is None:
            with self.lock:
                if not self.timers or self.timers[0][0] > self.clock():
                    return
                _, _, call = heapq.heappop(self.timers)
            call()

    def _send(self, data: bytes, checked: bool = True) -> bool:
        sock = self.sock
        assert sock is not None
        try:
            sock.sendall(self.endpoint.send(data) if checked else data)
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
                with self.changed:
                    self.ready = True
                    self.changed.notify_all()
                self._log("ready")
        elif frame.kind in (wire.ENROL, wire.AUTH):
            self._request(frame)
        elif frame.kind == wire.CANCEL:
            self._cancel(frame)

    def _request(self, frame: wire.Frame) -> None:
        kind = "enrol" if frame.kind == wire.ENROL else "auth"
        with self.lock:
            outcome = self.scenario.take(kind)
            self.counters["requests"] += 1
        pending = Pending(frame.number, kind, frame, outcome, self.clock())
        self.current = pending
        self._log(
            "request",
            n=frame.number,
            kind=kind,
            user=frame.user,
            template=frame.template,
            outcome=outcome.describe(),
        )
        action = outcome.action
        if action == "hold":
            if outcome.then is not None and outcome.hold_ms > 0:
                self._later(outcome.hold_ms, lambda: self._answer(pending, outcome.then or "miss"))
            return
        if action == "drop":
            self._later(outcome.delay_ms, lambda: self._end("scripted-drop"))
        elif action == "junk":
            self._later(outcome.delay_ms, lambda: self._junk(pending))
        elif action in ("wrong-nonce", "wrong-number"):
            self._later(outcome.delay_ms, lambda: self._corrupt(pending))
        else:
            self._later(outcome.delay_ms, lambda: self._answer(pending, action))

    def _cancel(self, frame: wire.Frame) -> None:
        pending = self.current
        with self.lock:
            self.counters["cancels"] += 1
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
        if pending.done:
            return
        if pending.cancelled and not pending.outcome.after_cancel:
            pending.done = True
            self._log("answer-skipped", n=pending.number, why="cancelled")
            return
        tag = b""
        tag_ok = None
        if result == "match":
            tag, tag_ok = self._tag_for(pending)
            if pending.kind == "auth" and not tag_ok:
                result = "miss"
        pending.done = True
        if self._send(wire.result(pending.frame.nonce, pending.number, result, tag)):
            with self.lock:
                self.counters["answers"] += 1
                if pending.cancelled:
                    # The sensor withdrew the request: the RESULT is late, and the sensor ignores it.
                    self.counters["late"] += 1
            self._log(
                "answer",
                n=pending.number,
                result=result,
                with_tag=bool(tag),
                tag_ok=tag_ok,
                late=pending.cancelled,
                latency_ms=round((self.clock() - pending.started) * 1000),
            )

    def _release(self, result: str) -> None:
        pending = self.current
        if pending is None or pending.done or pending.outcome.action != "hold":
            self._log("release-nothing", result=result)
            return
        self._answer(pending, result)

    def _corrupt(self, pending: Pending) -> None:
        if pending.done:
            return
        pending.done = True
        nonce = pending.frame.nonce
        number = pending.number
        if pending.outcome.action == "wrong-nonce":
            nonce = bytes(byte ^ 0xFF for byte in nonce)
        else:
            number = pending.outcome.number if pending.outcome.number is not None else number + 1000
        tag = (
            bytes(wire.TAG_SIZE)
            if pending.outcome.result == "match" and pending.kind == "enrol"
            else b""
        )
        data = wire.result(nonce, number, pending.outcome.result, tag)
        if self._send(data, checked=False):
            self._log("corrupt", n=pending.number, what=pending.outcome.action)

    def _junk(self, pending: Pending) -> None:
        if pending.done:
            return
        pending.done = True
        data = pending.outcome.junk or DEFAULT_JUNK
        if self._send(data, checked=False):
            self._log("junk", n=pending.number, length=len(data))


# ---- The control socket.


class ControlServer:
    """JSON lines over a Unix socket: one thread accepts, one thread serves each client."""

    def __init__(self, responder: Responder, path: pathlib.Path) -> None:
        self.responder = responder
        self.path = path
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        with contextlib.suppress(FileNotFoundError):
            path.unlink()
        self.listener.bind(str(path))
        os.chmod(path, 0o600)
        self.listener.listen(4)
        self.listener.settimeout(0.2)
        self.finished = threading.Event()

    def serve(self, bound_seconds: float) -> None:
        deadline = time.monotonic() + bound_seconds
        threads: list[threading.Thread] = []
        try:
            while not self.finished.is_set() and time.monotonic() < deadline:
                try:
                    client, _ = self.listener.accept()
                except TimeoutError:
                    continue
                thread = threading.Thread(target=self._client, args=(client,), daemon=True)
                thread.start()
                threads.append(thread)
        finally:
            self.responder.stop()
            self.listener.close()
            with contextlib.suppress(FileNotFoundError):
                self.path.unlink()

    def _client(self, client: socket.socket) -> None:
        client.settimeout(1.0)
        buffer = b""
        with client:
            while not self.finished.is_set():
                try:
                    data = client.recv(4096)
                except TimeoutError:
                    continue
                except OSError:
                    return
                if not data:
                    return
                buffer += data
                while b"\n" in buffer:
                    line, _, buffer = buffer.partition(b"\n")
                    reply = self._command(line)
                    with contextlib.suppress(OSError):
                        client.sendall(json.dumps(reply).encode() + b"\n")
                if len(buffer) > MAXIMUM_LINE:
                    return

    def _command(self, line: bytes) -> dict:
        try:
            command = json.loads(line)
            if not isinstance(command, dict) or "cmd" not in command:
                raise ScenarioError("a command is an object with a cmd")
            return {"ok": True, **self._execute(command)}
        except (ValueError, KeyError, TypeError, RuntimeError) as problem:
            return {"ok": False, "error": f"{type(problem).__name__}: {problem}"}

    def _execute(self, command: dict) -> dict:
        responder = self.responder
        name = command["cmd"]
        if name == "connect":
            reply = responder.connect(
                int(command["port"]),
                str(command.get("host", "127.0.0.1")),
                float(command.get("seconds", 20.0)),
            )
            return reply
        if name == "scenario":
            responder.set_scenario(Scenario.from_command(command))
        elif name == "push":
            responder.push(command["outcome"])
        elif name == "clear":
            responder.clear()
        elif name == "release":
            responder.release(str(command.get("result", "match")))
        elif name == "drop":
            responder.drop()
        elif name == "rotate-secret":
            responder.rotate_secret()
        elif name == "log":
            return {"lines": responder.log_lines(int(command.get("since", 0)))}
        elif name == "status":
            return {"status": responder.status()}
        elif name == "stop":
            self.finished.set()
        else:
            raise ValueError(f"no command {name!r}")
        return {}


class ControlError(RuntimeError):
    pass


class ControlClient:
    """The runner's end of the control socket."""

    def __init__(self, path: pathlib.Path | str, timeout: float = 30.0) -> None:
        self.path = str(path)
        self.timeout = timeout

    def call(self, command: str, timeout: float | None = None, **arguments: object) -> dict:
        """The reply of one command; a reply with ok false is a ControlError carrying the responder's words."""
        limit = self.timeout if timeout is None else timeout
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(limit)
            sock.connect(self.path)
            sock.sendall(json.dumps({"cmd": command, **arguments}).encode() + b"\n")
            buffer = b""
            deadline = time.monotonic() + limit
            while b"\n" not in buffer:
                if time.monotonic() > deadline:
                    raise ControlError(f"{command}: no reply in {limit:.0f} s")
                data = sock.recv(65536)
                if not data:
                    raise ControlError(f"{command}: the responder closed the control socket")
                buffer += data
        reply = json.loads(buffer.split(b"\n", 1)[0])
        if not reply.get("ok"):
            raise ControlError(f"{command}: {reply.get('error')}")
        return reply

    def status(self) -> dict:
        return self.call("status")["status"]

    def log(self, since: int = 0) -> list[dict]:
        return self.call("log", since=since)["lines"]


def load_secret(path: pathlib.Path) -> bytes:
    """The secret the file holds, created 0600 when there is none: the phone's own memory across runs."""
    try:
        data = bytes.fromhex(path.read_text().strip())
        if len(data) == SECRET_SIZE:
            return data
        raise ValueError(f"{path} does not hold a {SECRET_SIZE}-byte secret")
    except FileNotFoundError:
        data = secrets.token_bytes(SECRET_SIZE)
        descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(descriptor, "w") as handle:
            handle.write(data.hex() + "\n")
        return data


def parse_arguments(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--control", type=pathlib.Path, required=True, help="the Unix socket to serve"
    )
    parser.add_argument(
        "--log", type=pathlib.Path, help="also write the request log here as JSON lines"
    )
    parser.add_argument(
        "--secret-file", type=pathlib.Path, help="keep the phone's secret in this file"
    )
    parser.add_argument(
        "--bound", type=float, default=7200.0, help="seconds after which the responder ends itself"
    )
    parser.add_argument("--connect", type=int, help="connect to this forwarded port at once")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    options = parse_arguments(argv)
    log_file = options.log.open("a", buffering=1) if options.log else None

    def sink(entry: dict) -> None:
        if log_file is not None:
            log_file.write(json.dumps(entry) + "\n")

    secret = load_secret(options.secret_file) if options.secret_file else None
    responder = Responder(secret=secret, sink=sink)
    server = ControlServer(responder, options.control)
    print(f"responder: control socket {options.control}", flush=True)
    if options.connect is not None:
        responder.connect(options.connect)
    try:
        server.serve(options.bound)
    except KeyboardInterrupt:
        pass
    finally:
        if log_file is not None:
            log_file.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
