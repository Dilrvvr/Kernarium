#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The proof's phone stand-in without a guest.

responder.py plays the host's end of the fingerprint sensor's vsock stream. This test plays the sensor's end over a
socket pair (and, for the connection logic, over a loopback listener), with the contract's own order rules judging
every frame the responder sends: the handshake, the tag a match returns and the tag an AUTH must carry, the scenario's
queue and default (a default of `hold` is what keeps the sensor's retry after a miss from eating an answer), a held
request and the CANCEL that ends it, the faults the responder must survive, and a log that holds no nonce, tag or
secret.
"""

from __future__ import annotations

import contextlib
import json
import socket
import sys
import threading
import time
import unittest
from pathlib import Path

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
TESTS = Path(__file__).resolve().parents[2]
HOST_DIRECTORY = TESTS / "integration/android/biometric/host"
sys.path.insert(0, str(HOST_DIRECTORY))
import biometric_wire as wire  # noqa: E402
import responder  # noqa: E402

BOOT_NONCE = bytes(range(0xA0, 0xB0))
SECOND_BOOT_NONCE = bytes(range(0xC0, 0xD0))
ENROLMENT_NONCE = bytes(range(0x20, 0x40))
SECRET = bytes(range(0x80, 0xA0))
USER = 10
TEMPLATE = 0x01020304
SECONDS = 5.0


class Sensor:
    """The guest's end: its frames are judged by the sensor's own order rules before they leave, and what the
    responder sends is judged on arrival, so a responder that breaks the contract fails the test that saw it."""

    def __init__(self, nonce: bytes = BOOT_NONCE) -> None:
        self.near, self.far = socket.socketpair()
        self.near.settimeout(0.05)
        self.nonce = nonce
        self.number = 0
        self.endpoint = wire.Endpoint(wire.SENSOR)
        self.accepted: list[wire.Frame] = []
        self.closed = False

    def send(self, data: bytes) -> None:
        self.near.sendall(self.endpoint.send(data))

    def raw(self, data: bytes) -> None:
        self.near.sendall(data)

    def hello(self) -> None:
        self.send(wire.hello(self.nonce))

    def enrol(self, nonce: bytes = ENROLMENT_NONCE) -> int:
        self.number += 1
        self.send(wire.enrol(self.nonce, self.number, USER, TEMPLATE, nonce))
        return self.number

    def auth(self, tag: bytes, nonce: bytes = ENROLMENT_NONCE) -> int:
        self.number += 1
        self.send(wire.auth(self.nonce, self.number, USER, TEMPLATE, nonce, tag))
        return self.number

    def cancel(self, number: int | None = None) -> None:
        self.send(wire.cancel(self.nonce, self.number if number is None else number))

    def seen(self) -> int:
        return len(self.accepted) + len(self.endpoint.link.late)

    def receive(self, count: int = 1, seconds: float = SECONDS) -> list[wire.Frame]:
        """The next `count` frames (a late RESULT counts), or what came before the time ran out."""
        target = self.seen() + count
        first = len(self.accepted)
        deadline = time.monotonic() + seconds
        while self.seen() < target and time.monotonic() < deadline and not self.closed:
            try:
                data = self.near.recv(4096)
            except TimeoutError:
                continue
            if not data:
                self.closed = True
                break
            self.accepted.extend(self.endpoint.receive(data))
        return self.accepted[first:]

    def result(self, seconds: float = SECONDS) -> wire.Frame:
        frames = self.receive(1, seconds)
        assert len(frames) == 1 and frames[0].kind == wire.RESULT, frames
        return frames[0]

    def silent_for(self, seconds: float) -> bool:
        return not self.receive(1, seconds) and not self.closed and not self.endpoint.link.late

    def ended(self, seconds: float = SECONDS) -> bool:
        """The responder closed the stream."""
        deadline = time.monotonic() + seconds
        while not self.closed and time.monotonic() < deadline:
            try:
                data = self.near.recv(4096)
            except TimeoutError:
                continue
            except OSError:
                self.closed = True
                break
            if not data:
                self.closed = True
        return self.closed

    def close(self) -> None:
        for sock in (self.near, self.far):
            with contextlib.suppress(OSError):
                sock.close()


def wait_ended(phone: responder.Responder, seconds: float = SECONDS) -> str | None:
    """Why the phone's link ended, once it has."""
    deadline = time.monotonic() + seconds
    while phone.status()["ended"] is None and time.monotonic() < deadline:
        time.sleep(0.01)
    return phone.status()["ended"]


class Rig(unittest.TestCase):
    """A responder serving one end of a socket pair."""

    def setUp(self) -> None:
        self.responder = responder.Responder(secret=SECRET)
        self.sensor = Sensor()
        self.addCleanup(self.finish)
        self.responder.attach(self.sensor.far)

    def finish(self) -> None:
        self.responder.stop()
        self.sensor.close()

    def ready(self) -> None:
        self.sensor.hello()
        (frame,) = self.sensor.receive()
        self.assertEqual((frame.kind, frame.number), (wire.READY, 0))

    def scenario(self, default: str = "match", queue: tuple[str, ...] = ()) -> None:
        self.responder.set_scenario(responder.Scenario(default, queue))

    def tag_for(self, nonce: bytes = ENROLMENT_NONCE) -> bytes:
        return wire.derive_tag(SECRET, USER, TEMPLATE, nonce)

    def events(self, name: str) -> list[dict]:
        return [line for line in self.responder.log_lines() if line["ev"] == name]

    def wait_for(self, name: str, seconds: float = SECONDS, count: int = 1) -> list[dict]:
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            found = self.events(name)
            if len(found) >= count:
                return found
            time.sleep(0.01)
        self.fail(f"no {name!r} event in the log: {self.responder.log_lines()}")

    def ended_by(self, reason: str) -> None:
        """The sensor sees the stream closed and the phone names `reason`."""
        self.assertTrue(self.sensor.ended())
        self.assertEqual(wait_ended(self.responder), reason)


class Handshake(Rig):
    def test_hello_is_answered_with_ready_for_the_same_boot_nonce(self) -> None:
        self.sensor.hello()
        (frame,) = self.sensor.receive()
        self.assertEqual((frame.kind, frame.number, frame.nonce), (wire.READY, 0, BOOT_NONCE))
        self.assertTrue(self.responder.wait_ready(SECONDS))
        names = [line["ev"] for line in self.responder.log_lines()]
        self.assertEqual(names[:3], ["connect", "hello", "ready"])

    def test_nothing_is_sent_before_the_sensor_speaks(self) -> None:
        self.assertTrue(self.sensor.silent_for(0.3))
        self.assertFalse(self.responder.status()["ready"])

    def test_a_request_before_hello_ends_the_link(self) -> None:
        self.sensor.raw(wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE))
        self.ended_by("protocol-error")
        self.assertEqual(self.responder.status()["protocol_error"], "first-not-hello")

    def test_a_second_hello_ends_the_link(self) -> None:
        self.ready()
        self.sensor.raw(wire.hello(BOOT_NONCE))
        self.ended_by("protocol-error")
        self.assertEqual(self.responder.status()["protocol_error"], "duplicate-hello")

    def test_a_peer_that_closes_before_hello_is_a_forward_without_a_guest(self) -> None:
        self.sensor.near.close()
        self.assertEqual(wait_ended(self.responder), "closed-before-hello")
        self.assertFalse(self.responder.status()["ready"])

    def test_a_peer_that_closes_after_ready_ends_cleanly(self) -> None:
        self.ready()
        self.sensor.near.close()
        self.assertEqual(wait_ended(self.responder), "peer-closed")
        self.assertIsNone(self.responder.status()["protocol_error"])

    def test_a_stream_cut_inside_a_frame_is_a_protocol_error(self) -> None:
        self.ready()
        self.sensor.raw(wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE)[:30])
        self.sensor.near.shutdown(socket.SHUT_WR)
        self.assertEqual(wait_ended(self.responder), "protocol-error")
        self.assertEqual(self.responder.status()["protocol_error"], "truncated")

    def test_a_sensor_that_never_says_hello_is_given_up_on(self) -> None:
        quiet = responder.Responder(secret=SECRET, hello_seconds=0.2)
        near, far = socket.socketpair()
        self.addCleanup(near.close)
        self.addCleanup(quiet.stop)
        quiet.attach(far)
        self.assertEqual(wait_ended(quiet), "no-hello")

    def test_a_second_link_needs_the_first_to_be_over(self) -> None:
        self.ready()
        other, spare = socket.socketpair()
        self.addCleanup(other.close)
        self.addCleanup(spare.close)
        with self.assertRaises(RuntimeError):
            self.responder.attach(spare)


class Answers(Rig):
    def setUp(self) -> None:
        super().setUp()
        self.ready()

    def test_a_matching_enrol_returns_the_tag_of_the_secret(self) -> None:
        self.sensor.enrol()
        result = self.sensor.result()
        self.assertEqual((result.number, result.code), (1, wire.RESULT_MATCH))
        self.assertEqual(result.tag, self.tag_for())
        (entry,) = self.events("answer")
        self.assertEqual((entry["result"], entry["with_tag"]), ("match", True))

    def test_the_tag_follows_the_enrolment_nonce(self) -> None:
        self.sensor.enrol(bytes(range(0x40, 0x60)))
        result = self.sensor.result()
        self.assertEqual(result.tag, self.tag_for(bytes(range(0x40, 0x60))))
        self.assertNotEqual(result.tag, self.tag_for())

    def test_every_answer_but_a_match_carries_no_tag(self) -> None:
        self.scenario(queue=("miss", "cancel", "unavailable", "timeout"))
        for number, name in enumerate(("miss", "cancel", "unavailable", "timeout"), start=1):
            with self.subTest(name):
                self.assertEqual(self.sensor.enrol(), number)
                result = self.sensor.result()
                self.assertEqual((result.number, result.code), (number, wire.RESULT_CODES[name]))
                self.assertEqual(result.tag, b"")

    def test_an_auth_with_the_tag_of_the_enrolment_matches(self) -> None:
        self.sensor.enrol()
        tag = self.sensor.result().tag
        self.sensor.auth(tag)
        result = self.sensor.result()
        self.assertEqual((result.number, result.code, result.tag), (2, wire.RESULT_MATCH, b""))
        (_, second) = self.events("answer")
        self.assertTrue(second["tag_ok"])

    def test_an_auth_with_any_other_tag_is_a_miss_even_when_the_scenario_says_match(self) -> None:
        self.sensor.auth(bytes(32))
        self.assertEqual(self.sensor.result().code, wire.RESULT_MISS)
        (entry,) = self.events("answer")
        self.assertEqual((entry["result"], entry["tag_ok"]), ("miss", False))

    def test_an_auth_for_another_enrolment_nonce_is_a_miss(self) -> None:
        self.sensor.enrol()
        tag = self.sensor.result().tag
        self.sensor.auth(tag, nonce=bytes(range(0x50, 0x70)))
        self.assertEqual(self.sensor.result().code, wire.RESULT_MISS)

    def test_the_request_log_names_the_user_the_template_and_the_outcome(self) -> None:
        self.sensor.enrol()
        self.sensor.result()
        (entry,) = self.events("request")
        self.assertEqual(
            (entry["n"], entry["kind"], entry["user"], entry["template"], entry["outcome"]),
            (1, "enrol", USER, TEMPLATE, "match"),
        )
        self.assertEqual(self.responder.status()["last_request"], 1)


class Scenarios(Rig):
    def setUp(self) -> None:
        super().setUp()
        self.ready()

    def outcomes(self) -> list[str]:
        return [entry["outcome"] for entry in self.events("request")]

    def test_the_queue_is_taken_one_per_request_in_order_then_the_default(self) -> None:
        self.scenario(default="unavailable", queue=("miss", "timeout"))
        for _ in range(3):
            self.sensor.enrol()
            self.sensor.result()
        self.assertEqual(self.outcomes(), ["miss", "timeout", "unavailable"])
        self.assertEqual(self.responder.status()["queued"], 0)

    def test_a_scenario_is_the_default_of_a_match(self) -> None:
        for _ in range(2):
            self.sensor.enrol()
            self.assertEqual(self.sensor.result().code, wire.RESULT_MATCH)

    def test_the_sensors_retry_after_a_miss_is_held_when_the_default_is_hold(self) -> None:
        # The sensor asks again at once after a miss: with a default of match the retry would be answered and the
        # sensor would go on to a match nobody asked for.
        self.scenario(default="hold", queue=("miss",))
        self.sensor.auth(bytes(32))
        self.assertEqual(self.sensor.result().code, wire.RESULT_MISS)
        retry = self.sensor.auth(bytes(32))
        self.wait_for("request", count=2)
        self.assertEqual(self.responder.status()["held"], retry)
        self.assertTrue(self.sensor.silent_for(0.3))
        self.assertEqual(self.outcomes(), ["miss", "hold"])

    def test_an_unknown_outcome_is_refused_by_name(self) -> None:
        for default, queue in (("bogus", ()), ("match", ("miss", "match+300"))):
            with (
                self.subTest(default=default, queue=queue),
                self.assertRaises(responder.ScenarioError),
            ):
                responder.Scenario(default, queue)


class Holding(Rig):
    def setUp(self) -> None:
        super().setUp()
        self.ready()
        self.scenario(default="hold")

    def test_a_held_request_is_not_answered_and_a_cancel_ends_it(self) -> None:
        number = self.sensor.enrol()
        self.wait_for("request")
        self.assertEqual(self.responder.status()["held"], number)
        self.assertTrue(self.sensor.silent_for(0.3))
        self.sensor.cancel()
        (entry,) = self.wait_for("cancel")
        self.assertEqual((entry["n"], entry["after_answer"]), (number, False))
        self.assertIsNone(self.responder.status()["held"])
        self.assertTrue(self.sensor.silent_for(0.2))
        self.assertEqual(self.events("answer"), [])

    def test_a_cancel_that_crosses_the_answer_is_logged_after_the_answer(self) -> None:
        self.scenario(default="match")
        self.sensor.enrol()
        self.sensor.cancel()
        self.sensor.receive(1)
        (entry,) = self.wait_for("cancel")
        self.assertTrue(entry["after_answer"])

    def test_the_time_a_cancel_took_is_logged(self) -> None:
        self.sensor.enrol()
        self.wait_for("request")
        time.sleep(0.1)
        self.sensor.cancel()
        (entry,) = self.wait_for("cancel")
        self.assertGreaterEqual(entry["after_ms"], 90)

    def test_a_cancel_of_a_request_never_made_is_a_protocol_error(self) -> None:
        self.sensor.raw(wire.cancel(BOOT_NONCE, 5))
        self.ended_by("protocol-error")
        self.assertEqual(self.responder.status()["protocol_error"], "cancel-unknown")


class Faults(Rig):
    def setUp(self) -> None:
        super().setUp()
        self.ready()

    def test_a_drop_on_command_closes_the_link(self) -> None:
        self.responder.drop()
        self.ended_by("dropped")
        self.assertFalse(self.responder.status()["connected"])

    def test_a_drop_as_the_outcome_closes_the_link_at_the_request(self) -> None:
        self.scenario(default="drop")
        self.sensor.enrol()
        self.ended_by("scripted-drop")

    def test_a_request_while_another_is_open_is_a_protocol_error(self) -> None:
        self.scenario(default="hold")
        self.sensor.enrol()
        self.wait_for("request")
        self.sensor.raw(wire.enrol(BOOT_NONCE, 2, USER, TEMPLATE, ENROLMENT_NONCE))
        self.ended_by("protocol-error")
        self.assertEqual(self.responder.status()["protocol_error"], "overlap")

    def test_a_request_for_another_boot_is_a_protocol_error(self) -> None:
        self.sensor.raw(wire.enrol(SECOND_BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE))
        self.ended_by("protocol-error")
        self.assertEqual(self.responder.status()["protocol_error"], "wrong-nonce")

    def test_a_replayed_request_number_is_a_protocol_error(self) -> None:
        self.sensor.enrol()
        self.sensor.result()
        self.sensor.raw(wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE))
        self.ended_by("protocol-error")
        self.assertEqual(self.responder.status()["protocol_error"], "number-not-increasing")

    def test_a_frame_the_host_never_receives_is_a_protocol_error(self) -> None:
        self.sensor.raw(wire.ready(BOOT_NONCE))
        self.ended_by("protocol-error")
        self.assertEqual(self.responder.status()["protocol_error"], "wrong-direction")

    def test_a_protocol_error_is_logged_with_its_reason(self) -> None:
        self.sensor.raw(b"\x02" + bytes(40))
        (entry,) = self.wait_for("protocol-error")
        self.assertEqual(entry["reason"], "bad-version")
        self.assertEqual(self.wait_for("closed")[0]["reason"], "protocol-error")


class Log(Rig):
    def test_the_log_holds_no_nonce_tag_or_secret(self) -> None:
        self.ready()
        self.sensor.enrol()
        tag = self.sensor.result().tag
        self.sensor.auth(tag)
        self.sensor.result()
        self.scenario(default="hold")
        self.sensor.auth(tag)
        self.wait_for("request", count=3)
        self.sensor.cancel()
        self.wait_for("cancel")
        text = json.dumps(self.responder.log_lines())
        for name, value in (
            ("boot nonce", BOOT_NONCE),
            ("enrolment nonce", ENROLMENT_NONCE),
            ("tag", tag),
            ("secret", SECRET),
        ):
            with self.subTest(name):
                self.assertNotIn(value.hex(), text)
                self.assertNotIn(value.hex().upper(), text)

    def test_entries_are_numbered_and_timed_in_order(self) -> None:
        self.ready()
        lines = self.responder.log_lines()
        self.assertEqual([line["seq"] for line in lines], list(range(len(lines))))
        times = [line["t"] for line in lines]
        self.assertEqual(times, sorted(times))
        self.assertEqual(self.responder.log_lines(2), lines[2:])


class AcrossBoots(unittest.TestCase):
    def test_the_secret_outlives_a_link(self) -> None:
        phone = responder.Responder(secret=SECRET)
        self.addCleanup(phone.stop)
        tags = []
        for nonce in (BOOT_NONCE, SECOND_BOOT_NONCE):
            sensor = Sensor(nonce)
            self.addCleanup(sensor.close)
            phone.attach(sensor.far)
            sensor.hello()
            sensor.receive()
            if not tags:
                sensor.enrol()
                tags.append(sensor.result().tag)
            else:
                sensor.auth(tags[0])
                self.assertEqual(sensor.result().code, wire.RESULT_MATCH)
            sensor.near.close()
            self.assertEqual(wait_ended(phone), "peer-closed")
            thread = phone.thread
            if thread is not None:
                thread.join(SECONDS)
        self.assertEqual(phone.status()["links"], 2)


class Connecting(unittest.TestCase):
    def listener(self) -> socket.socket:
        server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.addCleanup(server.close)
        server.bind(("127.0.0.1", 0))
        server.listen(2)
        server.settimeout(SECONDS)
        return server

    def phone(self) -> responder.Responder:
        phone = responder.Responder(secret=SECRET)
        self.addCleanup(phone.stop)
        return phone

    def test_connect_waits_for_hello_and_ready(self) -> None:
        server = self.listener()
        guest: dict[str, object] = {}

        def serve() -> None:
            client, _ = server.accept()
            with client:
                client.settimeout(SECONDS)
                client.sendall(wire.hello(BOOT_NONCE))
                guest["ready"] = wire.decode(client.recv(wire.HEADER_SIZE), wire.HOST)
                time.sleep(0.2)

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        reply = self.phone().connect(server.getsockname()[1], "127.0.0.1", 10.0)
        thread.join(SECONDS)
        self.assertEqual(reply, {"ready": True, "ended": None, "error": None})
        self.assertEqual(guest["ready"].kind, wire.READY)

    def test_a_forward_without_a_guest_is_closed_before_hello(self) -> None:
        server = self.listener()

        def serve() -> None:
            client, _ = server.accept()
            client.close()

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        reply = self.phone().connect(server.getsockname()[1], "127.0.0.1", 10.0)
        thread.join(SECONDS)
        self.assertEqual(
            reply, {"ready": False, "ended": "closed-before-hello", "error": "closed-before-hello"}
        )

    def test_a_second_attempt_after_a_closed_one_reaches_the_guest(self) -> None:
        server = self.listener()
        accepted: list[int] = []

        def serve() -> None:
            first, _ = server.accept()
            first.close()
            accepted.append(1)
            second, _ = server.accept()
            with second:
                second.sendall(wire.hello(BOOT_NONCE))
                second.settimeout(SECONDS)
                second.recv(wire.HEADER_SIZE)
                accepted.append(2)
                time.sleep(0.2)

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        phone = self.phone()
        port = server.getsockname()[1]
        self.assertEqual(phone.connect(port, "127.0.0.1", 10.0)["ended"], "closed-before-hello")
        if phone.thread is not None:
            phone.thread.join(SECONDS)
        self.assertTrue(phone.connect(port, "127.0.0.1", 10.0)["ready"])
        thread.join(SECONDS)
        self.assertEqual(accepted, [1, 2])

    def test_a_port_nobody_listens_on_is_an_error_not_an_exception(self) -> None:
        probe = socket.socket()
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()
        phone = self.phone()
        reply = phone.connect(port, "127.0.0.1", 5.0)
        self.assertFalse(reply["ready"])
        self.assertIsNone(reply["ended"])
        self.assertTrue(reply["error"].startswith("connect: "))
        self.assertEqual([line["ev"] for line in phone.log_lines()], ["connect-failed"])

    def test_a_guest_that_says_nothing_is_not_ready_when_the_time_is_up(self) -> None:
        server = self.listener()
        held: list[socket.socket] = []

        def serve() -> None:
            client, _ = server.accept()
            held.append(client)

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        reply = self.phone().connect(server.getsockname()[1], "127.0.0.1", 0.5)
        thread.join(SECONDS)
        for client in held:
            client.close()
        self.assertEqual(reply, {"ready": False, "ended": None, "error": "timeout"})


if __name__ == "__main__":
    unittest.main()
