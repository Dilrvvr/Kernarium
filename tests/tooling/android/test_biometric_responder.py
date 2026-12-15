#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The proof's phone stand-in without a guest.

responder.py plays the host's end of the fingerprint sensor's vsock stream. This test plays the sensor's end over a
socket pair (and, for the connection logic, over a loopback listener), with the contract's own order rules judging
every frame the responder sends: the handshake, the tag a match returns and the tag an AUTH must carry, each scripted
outcome, a held request and the CANCEL that ends it, a late answer, the faults the responder injects and the faults it
must survive, the log (which holds no nonce, tag or secret), the control socket, and the script's own start and stop.
"""

from __future__ import annotations

import contextlib
import json
import os
import socket
import stat
import subprocess
import sys
import tempfile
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

    def tag_for(self, nonce: bytes = ENROLMENT_NONCE, secret: bytes = SECRET) -> bytes:
        return wire.derive_tag(secret, USER, TEMPLATE, nonce)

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
        self.assertTrue(self.sensor.ended())
        self.assertEqual(self.responder.status()["protocol_error"], "first-not-hello")
        self.assertEqual(self.responder.wait_ended(SECONDS), "protocol-error")

    def test_a_second_hello_ends_the_link(self) -> None:
        self.ready()
        self.sensor.raw(wire.hello(BOOT_NONCE))
        self.assertTrue(self.sensor.ended())
        self.assertEqual(self.responder.status()["protocol_error"], "duplicate-hello")

    def test_a_peer_that_closes_before_hello_is_a_forward_without_a_guest(self) -> None:
        self.sensor.near.close()
        self.assertEqual(self.responder.wait_ended(SECONDS), "closed-before-hello")
        self.assertFalse(self.responder.status()["ready"])

    def test_a_peer_that_closes_after_ready_ends_cleanly(self) -> None:
        self.ready()
        self.sensor.near.close()
        self.assertEqual(self.responder.wait_ended(SECONDS), "peer-closed")
        self.assertIsNone(self.responder.status()["protocol_error"])

    def test_a_stream_cut_inside_a_frame_is_a_protocol_error(self) -> None:
        self.ready()
        self.sensor.raw(wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE)[:30])
        self.sensor.near.shutdown(socket.SHUT_WR)
        self.assertEqual(self.responder.wait_ended(SECONDS), "protocol-error")
        self.assertEqual(self.responder.status()["protocol_error"], "truncated")

    def test_a_sensor_that_never_says_hello_is_given_up_on(self) -> None:
        quiet = responder.Responder(secret=SECRET, hello_seconds=0.2)
        near, far = socket.socketpair()
        self.addCleanup(near.close)
        self.addCleanup(quiet.stop)
        quiet.attach(far)
        self.assertEqual(quiet.wait_ended(SECONDS), "no-hello")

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
        self.assertEqual(
            (entry["result"], entry["with_tag"], entry["late"]), ("match", True, False)
        )

    def test_the_tag_follows_user_template_and_enrolment_nonce(self) -> None:
        self.sensor.enrol(bytes(range(0x40, 0x60)))
        result = self.sensor.result()
        self.assertEqual(result.tag, self.tag_for(bytes(range(0x40, 0x60))))
        self.assertNotEqual(result.tag, self.tag_for())

    def test_every_answer_but_a_match_carries_no_tag(self) -> None:
        for number, name in enumerate(("miss", "cancel", "unavailable", "timeout"), start=1):
            with self.subTest(name):
                self.responder.push(name)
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

    def test_an_auth_with_any_other_tag_is_a_miss_even_when_the_script_says_match(self) -> None:
        self.sensor.auth(bytes(32))
        self.assertEqual(self.sensor.result().code, wire.RESULT_MISS)
        (entry,) = self.events("answer")
        self.assertEqual((entry["result"], entry["tag_ok"]), ("miss", False))

    def test_an_auth_for_another_enrolment_nonce_is_a_miss(self) -> None:
        self.sensor.enrol()
        tag = self.sensor.result().tag
        self.sensor.auth(tag, nonce=bytes(range(0x50, 0x70)))
        self.assertEqual(self.sensor.result().code, wire.RESULT_MISS)

    def test_a_rotated_secret_no_longer_accepts_the_old_tag(self) -> None:
        self.sensor.enrol()
        tag = self.sensor.result().tag
        self.responder.rotate_secret()
        self.sensor.auth(tag)
        self.assertEqual(self.sensor.result().code, wire.RESULT_MISS)
        self.sensor.enrol()
        fresh = self.sensor.result().tag
        self.assertNotEqual(fresh, tag)
        self.sensor.auth(fresh)
        self.assertEqual(self.sensor.result().code, wire.RESULT_MATCH)
        self.assertEqual(self.responder.status()["generation"], 2)
        self.assertEqual(len(self.events("secret-rotated")), 1)

    def test_a_scripted_miss_for_auth_is_a_miss_with_the_right_tag_too(self) -> None:
        self.sensor.enrol()
        tag = self.sensor.result().tag
        self.responder.push({"action": "miss", "for": "auth"})
        self.sensor.auth(tag)
        self.assertEqual(self.sensor.result().code, wire.RESULT_MISS)

    def test_an_answer_waits_for_its_delay(self) -> None:
        self.responder.push("miss+300")
        start = time.monotonic()
        self.sensor.enrol()
        self.assertTrue(self.sensor.silent_for(0.1))
        self.assertEqual(self.sensor.result().code, wire.RESULT_MISS)
        self.assertGreaterEqual(time.monotonic() - start, 0.28)
        (entry,) = self.events("answer")
        self.assertGreaterEqual(entry["latency_ms"], 280)

    def test_requests_are_counted(self) -> None:
        self.sensor.enrol()
        self.sensor.result()
        self.sensor.auth(bytes(32))
        self.sensor.result()
        status = self.responder.status()
        self.assertEqual((status["requests"], status["answers"], status["last_request"]), (2, 2, 2))
        self.assertTrue(status["connected"])

    def test_the_request_log_names_the_user_and_the_template(self) -> None:
        self.sensor.enrol()
        self.sensor.result()
        (entry,) = self.events("request")
        self.assertEqual(
            (entry["n"], entry["kind"], entry["user"], entry["template"], entry["outcome"]),
            (1, "enrol", USER, TEMPLATE, "match"),
        )


class Holding(Rig):
    def setUp(self) -> None:
        super().setUp()
        self.ready()

    def test_a_held_request_is_not_answered_and_a_cancel_ends_it(self) -> None:
        self.responder.push("hold")
        number = self.sensor.enrol()
        self.wait_for("request")
        self.assertEqual(self.responder.status()["held"], number)
        self.assertTrue(self.sensor.silent_for(0.3))
        self.sensor.cancel()
        (entry,) = self.wait_for("cancel")
        self.assertEqual((entry["n"], entry["after_answer"]), (number, False))
        self.assertIsNone(self.responder.status()["held"])
        self.responder.release("match")
        self.wait_for("answer-skipped")
        self.assertTrue(self.sensor.silent_for(0.2))
        self.assertEqual(self.events("answer"), [])

    def test_a_held_request_is_answered_on_release(self) -> None:
        self.responder.push("hold")
        self.sensor.auth(self.tag_for())
        self.wait_for("request")
        self.responder.release("match")
        result = self.sensor.result()
        self.assertEqual((result.number, result.code), (1, wire.RESULT_MATCH))
        self.assertIsNone(self.responder.status()["held"])

    def test_a_release_with_nothing_held_is_logged_and_does_nothing(self) -> None:
        self.responder.release("match")
        self.wait_for("release-nothing")
        self.assertTrue(self.sensor.silent_for(0.1))

    def test_a_hold_ends_by_itself_with_the_answer_it_names(self) -> None:
        self.responder.push({"action": "hold", "hold_ms": 200, "then": "timeout"})
        self.sensor.enrol()
        self.assertTrue(self.sensor.silent_for(0.05))
        self.assertEqual(self.sensor.result().code, wire.RESULT_TIMEOUT)

    def test_a_hold_that_is_cancelled_does_not_answer_when_its_time_comes(self) -> None:
        self.responder.push({"action": "hold", "hold_ms": 300, "then": "miss"})
        self.sensor.enrol()
        self.wait_for("request")
        self.sensor.cancel()
        self.wait_for("cancel")
        self.wait_for("answer-skipped")
        self.assertTrue(self.sensor.silent_for(0.1))

    def test_a_late_answer_after_a_cancel_is_sent_when_the_script_says_so(self) -> None:
        self.responder.push({"action": "hold", "after_cancel": True})
        self.sensor.enrol()
        self.wait_for("request")
        self.sensor.cancel()
        self.wait_for("cancel")
        self.responder.release("miss")
        self.sensor.receive(1)
        (late,) = self.sensor.endpoint.link.late
        self.assertEqual((late.number, late.code), (1, wire.RESULT_MISS))
        self.assertEqual(len(self.sensor.accepted), 1)
        self.assertEqual(self.responder.status()["late"], 1)
        (entry,) = self.events("answer")
        self.assertTrue(entry["late"])

    def test_a_cancel_that_crosses_the_answer_is_logged_after_the_answer(self) -> None:
        self.sensor.enrol()
        self.sensor.cancel()
        self.sensor.receive(2)
        (entry,) = self.wait_for("cancel")
        self.assertTrue(entry["after_answer"])
        (late,) = self.sensor.endpoint.link.late
        self.assertEqual(late.number, 1)

    def test_the_time_a_cancel_took_is_logged(self) -> None:
        self.responder.push("hold")
        self.sensor.enrol()
        self.wait_for("request")
        time.sleep(0.1)
        self.sensor.cancel()
        (entry,) = self.wait_for("cancel")
        self.assertGreaterEqual(entry["after_ms"], 90)

    def test_a_cancel_of_a_request_never_made_is_a_protocol_error(self) -> None:
        self.sensor.raw(wire.cancel(BOOT_NONCE, 5))
        self.assertTrue(self.sensor.ended())
        self.assertEqual(self.responder.status()["protocol_error"], "cancel-unknown")


class Faults(Rig):
    def setUp(self) -> None:
        super().setUp()
        self.ready()

    def test_a_wrong_nonce_is_refused_by_the_sensors_rules(self) -> None:
        self.responder.push("wrong-nonce")
        self.sensor.enrol()
        with self.assertRaises(wire.WireError) as caught:
            self.sensor.receive(1)
        self.assertEqual(caught.exception.reason, "wrong-nonce")
        self.assertEqual(self.wait_for("corrupt")[0]["what"], "wrong-nonce")

    def test_a_wrong_number_is_refused_by_the_sensors_rules(self) -> None:
        self.responder.push("wrong-number")
        self.sensor.enrol()
        with self.assertRaises(wire.WireError) as caught:
            self.sensor.receive(1)
        self.assertEqual(caught.exception.reason, "result-unknown")

    def test_a_wrong_number_can_name_the_number_it_carries(self) -> None:
        self.responder.push({"action": "wrong-number", "number": 7, "result": "timeout"})
        self.sensor.enrol()
        with self.assertRaises(wire.WireError) as caught:
            self.sensor.receive(1)
        self.assertEqual(caught.exception.reason, "result-unknown")
        self.assertIn("7", str(caught.exception))

    def test_junk_is_no_frame(self) -> None:
        self.responder.push("junk")
        self.sensor.enrol()
        with self.assertRaises(wire.WireError) as caught:
            self.sensor.receive(1)
        self.assertEqual(caught.exception.reason, "bad-version")
        self.assertEqual(self.wait_for("junk")[0]["length"], len(responder.DEFAULT_JUNK))

    def test_junk_can_be_given_as_hex(self) -> None:
        outcome = responder.Outcome.parse({"action": "junk", "junk": "ff00"})
        self.assertEqual(outcome.junk, b"\xff\x00")

    def test_a_drop_closes_the_link(self) -> None:
        self.responder.push("drop")
        self.sensor.enrol()
        self.assertTrue(self.sensor.ended())
        self.assertEqual(self.responder.wait_ended(SECONDS), "scripted-drop")
        self.assertFalse(self.responder.status()["connected"])

    def test_a_drop_on_command_closes_the_link(self) -> None:
        self.responder.drop()
        self.assertTrue(self.sensor.ended())
        self.assertEqual(self.responder.wait_ended(SECONDS), "dropped")

    def test_a_request_while_another_is_open_is_a_protocol_error(self) -> None:
        self.responder.push("hold")
        self.sensor.enrol()
        self.wait_for("request")
        self.sensor.raw(wire.enrol(BOOT_NONCE, 2, USER, TEMPLATE, ENROLMENT_NONCE))
        self.assertTrue(self.sensor.ended())
        self.assertEqual(self.responder.status()["protocol_error"], "overlap")

    def test_a_request_for_another_boot_is_a_protocol_error(self) -> None:
        self.sensor.raw(wire.enrol(SECOND_BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE))
        self.assertTrue(self.sensor.ended())
        self.assertEqual(self.responder.status()["protocol_error"], "wrong-nonce")

    def test_a_replayed_request_number_is_a_protocol_error(self) -> None:
        self.sensor.enrol()
        self.sensor.result()
        self.sensor.raw(wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE))
        self.assertTrue(self.sensor.ended())
        self.assertEqual(self.responder.status()["protocol_error"], "number-not-increasing")

    def test_a_frame_the_host_never_receives_is_a_protocol_error(self) -> None:
        self.sensor.raw(wire.ready(BOOT_NONCE))
        self.assertTrue(self.sensor.ended())
        self.assertEqual(self.responder.status()["protocol_error"], "wrong-direction")

    def test_a_protocol_error_is_logged(self) -> None:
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
        self.responder.rotate_secret()
        self.responder.push({"action": "hold", "after_cancel": True})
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

    def test_a_sink_gets_every_entry_and_its_failure_is_not_the_links(self) -> None:
        entries: list[dict] = []
        sunk = responder.Responder(secret=SECRET, sink=entries.append)
        sunk._log("one")
        sunk.stop()
        self.assertEqual([entry["ev"] for entry in entries], ["one"])

        def refuse(entry: dict) -> None:
            raise OSError("disk full")

        refusing = responder.Responder(secret=SECRET, sink=refuse)
        refusing._log("one")
        refusing.stop()
        self.assertEqual(len(refusing.log_lines()), 1)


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
            self.assertEqual(phone.wait_ended(SECONDS), "peer-closed")
            deadline = time.monotonic() + SECONDS
            while (
                phone.thread is not None and phone.thread.is_alive() and time.monotonic() < deadline
            ):
                time.sleep(0.01)
        status = phone.status()
        self.assertEqual((status["links"], status["requests"]), (2, 2))


class Scripts(unittest.TestCase):
    def test_a_string_names_an_outcome_and_a_delay(self) -> None:
        self.assertEqual(responder.Outcome.parse("match"), responder.Outcome("match"))
        self.assertEqual(responder.Outcome.parse("miss+800"), responder.Outcome("miss", 800))
        self.assertEqual(responder.Outcome.parse("hold").describe(), "hold")
        self.assertEqual(responder.Outcome.parse("miss+800").describe(), "miss+800")

    def test_an_object_has_the_fields_of_an_outcome(self) -> None:
        outcome = responder.Outcome.parse(
            {"action": "hold", "hold_ms": 5000, "then": "timeout", "for": "auth"}
        )
        self.assertEqual(
            (outcome.action, outcome.hold_ms, outcome.then, outcome.for_kind),
            ("hold", 5000, "timeout", "auth"),
        )

    def test_a_bad_script_is_named(self) -> None:
        for spec in (
            "bogus",
            "match+x",
            "match+",
            {"action": "miss", "for": "both"},
            {"action": "hold", "then": "hold"},
            {"action": "wrong-nonce", "result": "bogus"},
            {"action": "match", "delay_ms": -1},
            {"action": "match", "speed": 1},
            {"for": "auth"},
            7,
            None,
        ):
            with self.subTest(spec=spec), self.assertRaises(responder.ScenarioError):
                responder.Outcome.parse(spec)

    def test_the_queue_is_taken_in_order_and_for_the_kind_it_names(self) -> None:
        scenario = responder.Scenario.from_command(
            {"queue": ["miss", {"action": "timeout", "for": "auth"}, "unavailable"]}
        )
        self.assertEqual(scenario.take("enrol").action, "miss")
        self.assertEqual(scenario.take("enrol").action, "unavailable")
        self.assertEqual(scenario.take("auth").action, "timeout")
        self.assertEqual(scenario.take("auth").action, "match")
        self.assertEqual(len(scenario.queue), 0)

    def test_defaults_come_by_kind_and_then_for_all(self) -> None:
        scenario = responder.Scenario.from_command({"default": "miss", "auth": "timeout"})
        self.assertEqual(scenario.take("enrol").action, "miss")
        self.assertEqual(scenario.take("auth").action, "timeout")
        with self.assertRaises(responder.ScenarioError):
            responder.Scenario("match", both="miss")

    def test_the_defaults_are_a_match(self) -> None:
        scenario = responder.Scenario()
        actions = [scenario.take("enrol").action, scenario.take("auth").action]
        self.assertEqual(actions, ["match", "match"])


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
        phone = self.phone()
        reply = phone.connect(server.getsockname()[1], "127.0.0.1", 10.0)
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
        deadline = time.monotonic() + SECONDS
        while phone.thread is not None and phone.thread.is_alive() and time.monotonic() < deadline:
            time.sleep(0.01)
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


class Control(unittest.TestCase):
    def setUp(self) -> None:
        # A Unix socket path is short: the temporary directory of a build host is not.
        self.directory = Path(tempfile.mkdtemp(prefix="bio", dir="/tmp"))
        self.addCleanup(self.remove_directory)
        self.path = self.directory / "c"
        self.phone = responder.Responder(secret=SECRET)
        self.server = responder.ControlServer(self.phone, self.path)
        self.thread = threading.Thread(target=self.server.serve, args=(60.0,), daemon=True)
        self.thread.start()
        self.addCleanup(self.stop_server)
        self.client = responder.ControlClient(self.path, timeout=SECONDS)

    def remove_directory(self) -> None:
        for entry in self.directory.iterdir():
            entry.unlink()
        self.directory.rmdir()

    def stop_server(self) -> None:
        self.server.finished.set()
        self.thread.join(SECONDS)

    def test_the_socket_is_private(self) -> None:
        self.assertEqual(stat.S_IMODE(os.stat(self.path).st_mode), 0o600)

    def test_status_and_log_are_served(self) -> None:
        status = self.client.status()
        self.assertEqual((status["links"], status["ready"], status["queued"]), (0, False, 0))
        self.phone.rotate_secret()
        self.assertEqual([line["ev"] for line in self.client.log()], ["secret-rotated"])
        self.assertEqual(self.client.log(since=1), [])

    def test_scenario_push_and_clear_shape_the_queue(self) -> None:
        self.client.call("scenario", default="miss", queue=["timeout", "unavailable"])
        self.assertEqual(self.client.status()["queued"], 2)
        self.client.call("push", outcome={"action": "hold", "for": "auth"})
        self.assertEqual(self.client.status()["queued"], 3)
        self.client.call("clear")
        self.assertEqual(self.client.status()["queued"], 0)
        self.assertEqual(self.phone.scenario.default.action, "miss")

    def test_a_bad_command_is_a_control_error_with_the_words(self) -> None:
        with self.assertRaises(responder.ControlError) as caught:
            self.client.call("nothing")
        self.assertIn("no command 'nothing'", str(caught.exception))
        with self.assertRaises(responder.ControlError) as caught:
            self.client.call("push", outcome="bogus")
        self.assertIn("bogus", str(caught.exception))
        with self.assertRaises(responder.ControlError):
            self.client.call("connect")

    def test_a_line_that_is_no_command_is_answered_not_fatal(self) -> None:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(SECONDS)
            sock.connect(str(self.path))
            sock.sendall(b"not json\n[1]\n")
            data = b""
            while data.count(b"\n") < 2:
                data += sock.recv(4096)
        replies = [json.loads(line) for line in data.splitlines()]
        self.assertEqual([reply["ok"] for reply in replies], [False, False])
        self.assertEqual(self.client.status()["links"], 0)

    def test_release_drop_and_rotate_reach_the_link(self) -> None:
        sensor = Sensor()
        self.addCleanup(sensor.close)
        self.phone.attach(sensor.far)
        sensor.hello()
        sensor.receive()
        self.client.call("push", outcome="hold")
        sensor.enrol()
        deadline = time.monotonic() + SECONDS
        while self.client.status()["held"] is None and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertEqual(self.client.status()["held"], 1)
        self.client.call("release", result="miss")
        self.assertEqual(sensor.result().code, wire.RESULT_MISS)
        self.client.call("rotate-secret")
        self.assertEqual(self.client.status()["generation"], 2)
        self.client.call("drop")
        self.assertTrue(sensor.ended())

    def test_connect_is_a_command(self) -> None:
        probe = socket.socket()
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()
        reply = self.client.call("connect", port=port, seconds=2.0)
        self.assertFalse(reply["ready"])
        self.assertTrue(reply["error"].startswith("connect: "))

    def test_stop_ends_the_server_and_removes_the_socket(self) -> None:
        self.client.call("stop")
        self.thread.join(SECONDS)
        self.assertFalse(self.thread.is_alive())
        self.assertFalse(self.path.exists())

    def test_a_client_without_a_server_fails_with_an_os_error(self) -> None:
        with self.assertRaises(OSError):
            responder.ControlClient(self.directory / "none", timeout=1.0).status()


class Secret(unittest.TestCase):
    def test_a_secret_file_is_created_private_and_read_back(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            path = Path(directory) / "secret"
            first = responder.load_secret(path)
            self.assertEqual(len(first), responder.SECRET_SIZE)
            self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)
            self.assertEqual(responder.load_secret(path), first)
            self.assertEqual(bytes.fromhex(path.read_text().strip()), first)

    def test_a_file_of_the_wrong_size_is_refused(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            path = Path(directory) / "secret"
            path.write_text("00ff\n")
            with self.assertRaises(ValueError):
                responder.load_secret(path)
            path.write_text("not hex\n")
            with self.assertRaises(ValueError):
                responder.load_secret(path)


class Script(unittest.TestCase):
    """responder.py as the runner starts it."""

    def test_it_serves_its_control_socket_logs_and_stops(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio", dir="/tmp") as directory:
            root = Path(directory)
            control = root / "c"
            log = root / "log"
            secret = root / "secret"
            process = subprocess.Popen(
                [
                    sys.executable,
                    "-B",
                    str(HOST_DIRECTORY / "responder.py"),
                    "--control",
                    str(control),
                    "--log",
                    str(log),
                    "--secret-file",
                    str(secret),
                    "--bound",
                    "60",
                ],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                client = responder.ControlClient(control, timeout=SECONDS)
                deadline = time.monotonic() + 15
                while True:
                    self.assertIsNone(process.poll(), "the responder exited at start")
                    try:
                        client.status()
                        break
                    except OSError:
                        self.assertLess(time.monotonic(), deadline, "no control socket")
                        time.sleep(0.05)
                client.call("rotate-secret")
                self.assertEqual(client.status()["generation"], 2)
                client.call("stop")
                output, errors = process.communicate(timeout=15)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.communicate(timeout=15)
            self.assertEqual((process.returncode, errors), (0, ""))
            self.assertIn("control socket", output)
            entries = [json.loads(line) for line in log.read_text().splitlines()]
            self.assertEqual([entry["ev"] for entry in entries], ["secret-rotated"])
            self.assertEqual(stat.S_IMODE(os.stat(secret).st_mode), 0o600)
            self.assertFalse(control.exists())


if __name__ == "__main__":
    unittest.main()
