#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The application's own host code on the other end of the guest's sensor, in place of the phone stand-in.

`andarium-faceid-probe` (Andarium/AndariumCore/Sources/andarium-faceid-probe) runs the application's machine, stream and
pairing (BiometricLinkRun) against the guest's sensor through the launcher's `--vsock-forward` to port 706, with a
scripted person and a scripted device where the application has a screen and iOS. `ProbeHandle` has the surface of
`biometric_guest.ResponderHandle`, so the runner's stages run against it unchanged: a scenario is the queue of what the
person does for each request (match: tap and iOS says yes; miss: tap and iOS does not recognise the face; cancel: the
person closes the control; unavailable: the application is not in front; hold: nobody acts; drop: the link is cut), and
the log has the responder's shapes (hello, ready, request, answer, cancel, closed, connect, protocol-error) with the
probe's own (control, faces-changed, link-lost, trace). A match for AUTH is the application's: it answers a scan only
when the tag the guest holds is the one its own derivation gives.

The log never holds a nonce, a tag, a secret or a face; `trace` lines are event names and numbers.
"""

from __future__ import annotations

import contextlib
import json
import pathlib
import subprocess
import sys
import threading
import time

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import biometric_parsers as parsers  # noqa: E402

# The person's actions the probe plays; the responder's `timeout` is the sensor's own minute, which no person scripts.
OUTCOMES = ("match", "miss", "cancel", "unavailable", "hold", "drop")
START_SECONDS = 10.0
STOP_SECONDS = 10.0
RECONNECT_SECONDS = 1.0


class ProbeHandle:
    """The probe on a process of its own, with its log kept in the run's directory."""

    def __init__(
        self, private: pathlib.Path, executable: pathlib.Path, machine: str = "probe-machine"
    ) -> None:
        self.log_path = private / "probe-log.jsonl"
        self.log_file = self.log_path.open("a", buffering=1)
        self.stderr_path = private / "probe-stderr.txt"
        self.stderr = self.stderr_path.open("a")
        self.store = private / "faceid-store"
        self.changed = threading.Condition()
        self.log: list[dict] = []
        self.current: tuple[str, list[str]] = ("match", [])
        self.started = time.monotonic()
        self.process = subprocess.Popen(
            [str(executable), "--folder", str(self.store), "--machine", machine],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=self.stderr,
            text=True,
            bufsize=1,
            start_new_session=True,
        )
        self.reader = threading.Thread(target=self._read, name="probe-log", daemon=True)
        self.reader.start()
        self.wait_event(0, "started", START_SECONDS)

    # ---- The log.

    def _read(self) -> None:
        assert self.process.stdout is not None
        for line in self.process.stdout:
            try:
                entry = json.loads(line)
            except ValueError:
                entry = {"ev": "unreadable"}
            entry["t"] = round(float(entry.get("t", 0.0)), 3)
            with self.changed:
                entry["seq"] = len(self.log)
                self.log.append(entry)
                self.log_file.write(json.dumps(entry) + "\n")
                self.changed.notify_all()
        with self.changed:
            entry = {
                "seq": len(self.log),
                "t": round(time.monotonic() - self.started, 3),
                "ev": "probe-exited",
            }
            self.log.append(entry)
            self.changed.notify_all()

    def mark(self) -> int:
        """The length of the log now: the `since` of the events a step produces."""
        with self.changed:
            return len(self.log)

    def log_lines(self, since: int = 0) -> list[dict]:
        with self.changed:
            return list(self.log[since:])

    def events(self, since: int, event: str | None = None, **match: object) -> list[dict]:
        return [
            entry
            for entry in self.log_lines(since)
            if (event is None or entry.get("ev") == event)
            and all(entry.get(name) == value for name, value in match.items())
        ]

    def wait_event(self, since: int, event: str, seconds: float, **match: object) -> dict:
        """The first matching event at or after `since`; a Failure after `seconds` or when the probe has exited."""
        deadline = time.monotonic() + seconds
        with self.changed:
            while True:
                for entry in self.log[since:]:
                    if entry.get("ev") == event and all(
                        entry.get(k) == v for k, v in match.items()
                    ):
                        return entry
                if any(entry.get("ev") == "probe-exited" for entry in self.log[since:]):
                    raise parsers.Failure("the host probe exited")
                left = deadline - time.monotonic()
                if left <= 0:
                    raise parsers.Failure(f"no {event} event in {seconds:.0f} s")
                self.changed.wait(min(left, 0.2))

    # ---- Commands.

    def command(self, line: str) -> None:
        assert self.process.stdin is not None
        try:
            self.process.stdin.write(line + "\n")
            self.process.stdin.flush()
        except (BrokenPipeError, OSError, ValueError) as problem:
            raise parsers.Failure(f"the host probe does not take commands: {problem}") from problem

    def scenario(self, default: str = "match", queue: list[str] | None = None) -> None:
        names = [default, *(queue or [])]
        bad = [name for name in names if name not in OUTCOMES]
        if bad:
            raise parsers.Failure(
                f"the host probe does not play {', '.join(bad)} (it plays {', '.join(OUTCOMES)})"
            )
        self.current = (default, list(queue or []))
        mark = self.mark()
        self.command(f"scenario {default} {','.join(queue)}" if queue else f"scenario {default}")
        self.wait_event(mark, "scenario", STOP_SECONDS)

    def connect(self, port: int, seconds: float) -> float:
        """Android has booted: the application's machine connects to the forward on `port` until the sensor says HELLO
        and READY is sent. A forward that closes at once (the guest does not listen yet) is the machine's to retry;
        a machine that gave up for this boot is told the boot again. The seconds it took; a Failure past the deadline."""
        started = time.monotonic()
        deadline = started + seconds
        mark = self.mark()
        self.command(f"boot {port}")
        while time.monotonic() < deadline:
            try:
                self.wait_event(
                    mark, "ready", min(RECONNECT_SECONDS * 5, max(0.1, deadline - time.monotonic()))
                )
            except parsers.Failure as problem:
                if "exited" in str(problem):
                    raise
                ended = self.events(mark, "closed")
                if ended and ended[-1].get("reason") not in ("closed-before-hello", "no-hello"):
                    raise parsers.Failure(
                        f"the link to the sensor ended: {ended[-1].get('reason')}"
                    ) from problem
                if ended:
                    mark = self.mark()
                    self.command(f"boot {port}")
                continue
            return time.monotonic() - started
        raise parsers.Failure(f"the sensor did not answer the host probe in {seconds:.0f} s")

    def attempt(self, port: int) -> dict:
        raise parsers.Failure(
            "the off stage counts the guest's refusals of a bare connection: it needs the responder"
        )

    def drop(self) -> None:
        self.command("drop")

    def guest_stopped(self) -> None:
        """The guest the machine was connected to is gone: the machine's link ends with it."""
        if self.process.poll() is None:
            with contextlib.suppress(parsers.Failure):
                self.command("guest-stop")

    # ---- What the person's device does.

    def domain_change(self) -> None:
        self.command("domain-change")

    def domain_restore(self) -> None:
        self.command("domain-restore")

    def machine(self, name: str, own: bool = False) -> None:
        """The run is another virtual machine's; `own` first gives it a generation of its own, as a machine already
        set up on this device has."""
        mark = self.mark()
        self.command(f"machine {name} own" if own else f"machine {name}")
        self.wait_event(mark, "machine", STOP_SECONDS)

    def retire(self) -> None:
        mark = self.mark()
        self.command("retire")
        self.wait_event(mark, "retired", STOP_SECONDS)

    def regenerate(self) -> None:
        """The machine's generation is retired and made again, with the guest still holding the old tag."""
        mark = self.mark()
        self.command("regenerate")
        self.wait_event(mark, "regenerated", STOP_SECONDS)

    def arm_stale(self) -> dict:
        """The control that shows now is the one the next `stale_taps` are for; the probe says whether one shows."""
        mark = self.mark()
        self.command("arm-stale")
        return self.wait_event(mark, "armed", STOP_SECONDS)

    def stale_taps(self, count: int) -> dict:
        """`count` taps made for the control armed by `arm_stale`, whatever the control is now: how many ended as a
        tap for a request that is gone (`withdrawn`), how many ended otherwise (`other`) and how often iOS was asked."""
        mark = self.mark()
        self.command(f"stale-tap {count}")
        return self.wait_event(mark, "stale-tap", STOP_SECONDS + count * 0.1)

    def stale_close(self) -> dict:
        """The person closes the control armed by `arm_stale`, whatever control shows now; the probe says whether a
        control still shows afterwards (the one that shows now must)."""
        mark = self.mark()
        self.command("stale-close")
        return self.wait_event(mark, "stale-close", STOP_SECONDS)

    def act(self) -> None:
        """The person taps the control that shows now, and iOS says yes."""
        mark = self.mark()
        self.command("act")
        self.wait_event(mark, "act", STOP_SECONDS)

    def background(self) -> None:
        self.command("background")

    def foreground(self) -> None:
        self.command("foreground")

    def pause(self) -> None:
        self.command("pause")

    def resume(self) -> None:
        self.command("resume")

    # ---- What the machine and the sensor have done.

    def status(self) -> dict:
        """The responder's status, read from the log: the links made, whether the last one is ready or ended, the
        request a `hold` keeps open, the last request and how many outcomes are queued."""
        log = self.log_lines()
        start = max((i for i, entry in enumerate(log) if entry["ev"] == "connect"), default=-1)
        links = sum(1 for entry in log if entry["ev"] == "connect")
        after = log[start + 1 :] if start >= 0 else []
        closed = [entry for entry in after if entry["ev"] == "closed"]
        ended = closed[-1].get("reason") if closed else None
        errors = [entry for entry in log if entry["ev"] == "protocol-error"]
        requests = [entry for entry in log if entry["ev"] == "request"]
        held = None
        if requests and requests[-1]["outcome"] == "hold":
            number = requests[-1]["n"]
            index = next(i for i, entry in enumerate(log) if entry is requests[-1])
            later = log[index + 1 :]
            settled = any(
                entry["ev"] in ("answer", "cancel")
                and entry.get("n") == number
                or entry["ev"] == "closed"
                for entry in later
            )
            held = None if settled else number
        queued = next(
            (entry["queued"] for entry in reversed(log) if entry["ev"] in ("scenario", "request")),
            0,
        )
        return {
            "links": links,
            "connected": start >= 0 and ended is None and self.process.poll() is None,
            "ready": any(entry["ev"] == "ready" for entry in after) and ended is None,
            "ended": ended,
            "protocol_error": errors[-1].get("reason") if errors else None,
            "held": held,
            "last_request": requests[-1]["n"] if requests else 0,
            "queued": queued,
        }

    def stop(self) -> None:
        """Ends the probe it started: asked to quit, then ended through its own process id."""
        if self.process.poll() is None:
            with contextlib.suppress(parsers.Failure):
                self.command("quit")
            try:
                self.process.wait(timeout=STOP_SECONDS)
            except subprocess.TimeoutExpired:
                self.process.terminate()
                with contextlib.suppress(subprocess.TimeoutExpired):
                    self.process.wait(timeout=STOP_SECONDS)
        self.reader.join(timeout=STOP_SECONDS)
        for stream in (self.process.stdin, self.process.stdout):
            if stream is not None:
                with contextlib.suppress(OSError, ValueError):
                    stream.close()
        self.log_file.close()
        self.stderr.close()
