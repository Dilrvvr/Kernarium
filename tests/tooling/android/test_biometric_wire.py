#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The biometric wire codec of the proof's phone stand-in, without a guest.

biometric_wire.py is the host's end of the fingerprint sensor's vsock stream (port 706). This test checks the codec
against the shared vectors checked in beside it (which must be exactly what the codec produces), against the golden
frames and the constants of the guest's own sensor (tests/unit/andarium/fixtures and overlay/biometric/biometric_wire.hpp),
and against the contract's rules one at a time: frames alone, streams cut at awkward places, the order of a link seen
from either end, and the tag the host returns.
"""

from __future__ import annotations

import hashlib
import hmac
import json
import re
import struct
import sys
import unittest
from pathlib import Path

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
TESTS = Path(__file__).resolve().parents[2]
REPOSITORY = TESTS.parent
KIT = TESTS / "integration/android/biometric"
sys.path.insert(0, str(KIT / "host"))
import biometric_wire as wire  # noqa: E402

GOLDEN = TESTS / "unit/andarium/fixtures/biometric-golden-frames.txt"
HEADER = REPOSITORY / "android/lineage-24/overlay/biometric/biometric_wire.hpp"

BOOT_NONCE = bytes(range(16))
ENROLMENT_NONCE = bytes(range(0x20, 0x40))
TAG = bytes(range(0x40, 0x60))
USER = 10
TEMPLATE = 0x01020304


def golden_frames() -> dict[str, bytes]:
    frames = {}
    for line in GOLDEN.read_text().splitlines():
        if line and not line.startswith("#"):
            name, _, text = line.partition(":")
            frames[name.strip()] = bytes.fromhex(text.replace(" ", ""))
    return frames


class VectorFile(unittest.TestCase):
    def setUp(self) -> None:
        self.vectors = json.loads(wire.VECTORS_FILE.read_text())

    def test_the_file_is_what_the_codec_produces(self) -> None:
        self.assertEqual(wire.VECTORS_FILE.read_text(), wire.vectors_text())

    def test_constants_match_the_codec_and_the_guest_header(self) -> None:
        constants = self.vectors["constants"]
        self.assertEqual(constants["port"], 706)
        self.assertEqual(constants["header_size"], 28)
        self.assertEqual(constants["maximum_payload"], 128)
        self.assertEqual(
            constants["kinds"],
            {"HELLO": 1, "READY": 2, "ENROL": 3, "AUTH": 4, "CANCEL": 5, "RESULT": 6},
        )
        self.assertEqual(
            constants["results"],
            {"match": 1, "miss": 2, "cancel": 3, "unavailable": 4, "timeout": 5},
        )
        text = HEADER.read_text()
        for name, value in (
            ("port", 706),
            ("wire_version", 1),
            ("header_size", 28),
            ("max_payload", 128),
            ("nonce_size", 16),
        ):
            found = re.search(rf"\b{name} = (\d+);", text)
            self.assertIsNotNone(found, name)
            self.assertEqual(int(found[1]), value, name)
        kinds = re.search(r"enum class Kind : uint8_t \{([^}]*)\}", text)
        self.assertEqual(
            {name: int(number) for name, number in re.findall(r"(\w+) = (\d+)", kinds[1])},
            {"hello": 1, "ready": 2, "enrol": 3, "auth": 4, "cancel": 5, "result": 6},
        )
        outcomes = re.search(r"enum class Outcome : uint8_t \{([^}]*)\}", text)
        self.assertEqual(
            {name: int(number) for name, number in re.findall(r"(\w+) = (\d+)", outcomes[1])},
            {"match": 1, "miss": 2, "cancel": 3, "unavailable": 4, "timeout": 5},
        )

    def test_headers_parse(self) -> None:
        for case in self.vectors["headers"]:
            with self.subTest(case["name"]):
                kind, length, nonce, number = wire.parse_header(
                    bytes.fromhex(case["hex"]), case["from"]
                )
                self.assertEqual(kind, case["kind"])
                self.assertEqual(length, case["payload_length"])
                self.assertEqual(nonce.hex(), case["boot_nonce"])
                self.assertEqual(number, case["number"])

    def test_frames_decode_and_encode_back(self) -> None:
        for case in self.vectors["frames"]:
            with self.subTest(case["name"]):
                data = bytes.fromhex(case["hex"])
                frame = wire.decode(data, case["from"])
                self.assertEqual(frame.kind, case["kind"])
                self.assertEqual(frame.nonce.hex(), case["boot_nonce"])
                self.assertEqual(frame.number, case["number"])
                self.assertEqual(frame.payload.hex(), case["payload"])
                self.assertEqual(wire.encode(frame), data)

    def test_malformed_frames_are_rejected_for_the_named_reason(self) -> None:
        for case in self.vectors["malformed"]:
            with self.subTest(case["name"]):
                with self.assertRaises(wire.WireError) as caught:
                    wire.decode(bytes.fromhex(case["hex"]), case["from"])
                self.assertEqual(caught.exception.reason, case["reason"])

    def test_streams_come_out_as_the_vectors_say(self) -> None:
        for case in self.vectors["streams"]:
            with self.subTest(case["name"]):
                self.assertEqual(wire.run_stream(case), (case["frames"], case["reason"]))

    def test_every_valid_stream_is_the_same_byte_by_byte(self) -> None:
        for case in self.vectors["streams"]:
            if case["reason"] is not None:
                continue
            with self.subTest(case["name"]):
                data = b"".join(bytes.fromhex(chunk) for chunk in case["chunks"])
                single = {**case, "chunks": [data.hex()]}
                bytewise = {**case, "chunks": [data[i : i + 1].hex() for i in range(len(data))]}
                self.assertEqual(wire.run_stream(single), wire.run_stream(bytewise))
                self.assertEqual(wire.run_stream(single), (case["frames"], None))

    def test_sequences_are_accepted_or_rejected_as_the_vectors_say(self) -> None:
        reasons = set()
        for case in self.vectors["sequences"]:
            with self.subTest(case["name"], perspective=case["perspective"]):
                accepted, late, reason = wire.run_sequence(case)
                self.assertEqual(
                    (accepted, late, reason), (case["accepted"], case["late"], case["reason"])
                )
                if reason:
                    reasons.add(reason)
        # Every order rule has a case that trips it.
        order_rules = {
            reason
            for reason in wire.REASONS
            if reason
            in (
                "first-not-hello",
                "duplicate-hello",
                "ready-before-hello",
                "duplicate-ready",
                "wrong-nonce",
                "request-before-ready",
                "number-not-increasing",
                "overlap",
                "cancel-unknown",
                "cancel-duplicate",
                "result-unknown",
                "duplicate-result",
            )
        }
        self.assertEqual(order_rules - reasons, set())

    def test_every_reason_is_exercised(self) -> None:
        seen = {case["reason"] for case in self.vectors["malformed"]}
        seen |= {case["reason"] for case in self.vectors["sequences"] if case["reason"]}
        seen |= {case["reason"] for case in self.vectors["streams"] if case["reason"]}
        # link-closed is a reader that already failed; number-not-consecutive is the strict mode's (see Rules).
        self.assertEqual(
            set(wire.REASONS) - seen - {"link-closed", "number-not-consecutive"}, set()
        )

    def test_tag_vector(self) -> None:
        tag = self.vectors["tag"]
        message = struct.pack(">BII", tag["version"], tag["user"], tag["template"]) + bytes.fromhex(
            tag["enrolment_nonce"]
        )
        self.assertEqual(message.hex(), tag["message"])
        expected = hmac.new(bytes.fromhex(tag["secret"]), message, hashlib.sha256).hexdigest()
        self.assertEqual(expected, tag["tag"])
        self.assertEqual(
            wire.derive_tag(
                bytes.fromhex(tag["secret"]),
                tag["user"],
                tag["template"],
                bytes.fromhex(tag["enrolment_nonce"]),
            ).hex(),
            tag["tag"],
        )


class GuestGoldenFrames(unittest.TestCase):
    """The frames the guest's own tests treat as the contract."""

    def setUp(self) -> None:
        self.golden = golden_frames()

    def test_encoders_produce_the_sensors_frames(self) -> None:
        n = BOOT_NONCE
        self.assertEqual(wire.hello(n), self.golden["guest-hello"])
        self.assertEqual(
            wire.enrol(n, 1, USER, TEMPLATE, ENROLMENT_NONCE), self.golden["guest-enrol"]
        )
        self.assertEqual(
            wire.auth(n, 2, USER, TEMPLATE, ENROLMENT_NONCE, TAG), self.golden["guest-auth"]
        )
        self.assertEqual(wire.cancel(n, 2), self.golden["guest-cancel"])
        self.assertEqual(wire.ready(n), self.golden["host-ready"])
        for name, code, number in (
            ("match", "match", 2),
            ("miss", "miss", 2),
            ("cancel", "cancel", 3),
            ("unavailable", "unavailable", 3),
            ("timeout", "timeout", 3),
        ):
            self.assertEqual(wire.result(n, number, code), self.golden[f"host-result-{name}"], name)
        self.assertEqual(
            wire.result(n, 1, "match", TAG), self.golden["host-result-enrol-match-with-tag"]
        )

    def test_the_sensors_frames_are_read(self) -> None:
        for name, data in self.golden.items():
            if name.startswith("guest-"):
                with self.subTest(name):
                    wire.decode(data, wire.SENSOR)
            elif name.startswith("host-"):
                with self.subTest(name):
                    wire.decode(data, wire.HOST)

    def test_frames_the_sensor_must_refuse_are_refused_by_the_hosts_own_reader_of_the_sensor(
        self,
    ) -> None:
        for name, data in self.golden.items():
            if not name.startswith("reject-guest-"):
                continue
            with self.subTest(name):
                self.assertTrue(self.refused_by_host(data), name)

    def test_frames_the_host_stream_must_not_carry_are_refused_by_the_hosts_check_of_its_own_sends(
        self,
    ) -> None:
        for name, data in self.golden.items():
            if not name.startswith("reject-host-"):
                continue
            with self.subTest(name):
                self.assertTrue(self.refused_from_host(data), name)

    @staticmethod
    def refused_by_host(data: bytes) -> bool:
        """Whether the host's reader of the sensor's stream refuses the frame, alone or after a good opening."""
        try:
            wire.decode(data, wire.SENSOR)
        except wire.WireError:
            return True
        endpoint = wire.Endpoint(wire.HOST)
        endpoint.receive(wire.hello(BOOT_NONCE))
        endpoint.send(wire.ready(BOOT_NONCE))
        try:
            endpoint.receive(data)
        except wire.WireError:
            return True
        return False

    @staticmethod
    def refused_from_host(data: bytes) -> bool:
        """Whether a frame no host may send is refused by the codec: alone as a host frame, or by the order rules of
        the sensor's end after the sensor's own HELLO."""
        try:
            wire.decode(data, wire.HOST)
        except wire.WireError:
            return True
        endpoint = wire.Endpoint(wire.SENSOR)
        endpoint.send(wire.hello(BOOT_NONCE))
        try:
            endpoint.receive(data)
        except wire.WireError:
            return True
        return False


class Rules(unittest.TestCase):
    """The contract's rules, one at a time, on frames built here."""

    def handshake(self, perspective: str) -> wire.Endpoint:
        endpoint = wire.Endpoint(perspective)
        if perspective == wire.HOST:
            endpoint.receive(wire.hello(BOOT_NONCE))
            endpoint.send(wire.ready(BOOT_NONCE))
        else:
            endpoint.send(wire.hello(BOOT_NONCE))
            endpoint.receive(wire.ready(BOOT_NONCE))
        return endpoint

    def reason_of(self, call) -> str:
        with self.assertRaises(wire.WireError) as caught:
            call()
        return caught.exception.reason

    def test_a_request_is_answered_and_the_next_one_follows(self) -> None:
        host = self.handshake(wire.HOST)
        host.receive(wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE))
        host.send(wire.result(BOOT_NONCE, 1, "match", TAG))
        host.receive(wire.auth(BOOT_NONCE, 2, USER, TEMPLATE, ENROLMENT_NONCE, TAG))
        host.send(wire.result(BOOT_NONCE, 2, "miss"))

    def test_one_request_at_a_time(self) -> None:
        host = self.handshake(wire.HOST)
        host.receive(wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE))
        self.assertEqual(
            self.reason_of(
                lambda: host.receive(wire.auth(BOOT_NONCE, 2, USER, TEMPLATE, ENROLMENT_NONCE, TAG))
            ),
            "overlap",
        )

    def test_numbers_rise_and_a_replayed_request_is_refused(self) -> None:
        host = self.handshake(wire.HOST)
        host.receive(wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE))
        host.send(wire.result(BOOT_NONCE, 1, "miss"))
        self.assertEqual(
            self.reason_of(
                lambda: host.receive(wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE))
            ),
            "number-not-increasing",
        )

    def test_the_strict_mode_wants_consecutive_numbers(self) -> None:
        host = wire.Endpoint(wire.HOST, consecutive=True)
        host.receive(wire.hello(BOOT_NONCE))
        host.send(wire.ready(BOOT_NONCE))
        host.receive(wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE))
        host.send(wire.result(BOOT_NONCE, 1, "miss"))
        self.assertEqual(
            self.reason_of(
                lambda: host.receive(wire.enrol(BOOT_NONCE, 3, USER, TEMPLATE, ENROLMENT_NONCE))
            ),
            "number-not-consecutive",
        )

    def test_a_crossed_boot_nonce_is_refused(self) -> None:
        host = self.handshake(wire.HOST)
        other = bytes(reversed(BOOT_NONCE))
        self.assertEqual(
            self.reason_of(
                lambda: host.receive(wire.enrol(other, 1, USER, TEMPLATE, ENROLMENT_NONCE))
            ),
            "wrong-nonce",
        )

    def test_a_cancel_names_the_request_and_a_late_result_is_ignored(self) -> None:
        host = self.handshake(wire.HOST)
        host.receive(wire.auth(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE, TAG))
        host.receive(wire.cancel(BOOT_NONCE, 1))
        host.send(wire.result(BOOT_NONCE, 1, "cancel"))
        self.assertEqual([frame.number for frame in host.link.late], [1])

    def test_a_cancel_of_nothing_is_refused(self) -> None:
        host = self.handshake(wire.HOST)
        self.assertEqual(
            self.reason_of(lambda: host.receive(wire.cancel(BOOT_NONCE, 1))), "cancel-unknown"
        )

    def test_the_sensor_refuses_a_second_result_and_a_result_for_nothing(self) -> None:
        sensor = self.handshake(wire.SENSOR)
        sensor.send(wire.auth(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE, TAG))
        sensor.receive(wire.result(BOOT_NONCE, 1, "miss"))
        self.assertEqual(
            self.reason_of(lambda: sensor.receive(wire.result(BOOT_NONCE, 1, "miss"))),
            "duplicate-result",
        )

    def test_only_a_matching_enrol_carries_a_tag(self) -> None:
        sensor = self.handshake(wire.SENSOR)
        sensor.send(wire.auth(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE, TAG))
        self.assertEqual(
            self.reason_of(lambda: sensor.receive(wire.result(BOOT_NONCE, 1, "match", TAG))),
            "tag-unexpected",
        )

    def test_a_split_frame_is_one_frame(self) -> None:
        data = wire.enrol(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE)
        reader = wire.FrameReader(wire.SENSOR)
        frames = []
        for index in range(len(data)):
            frames += reader.feed(data[index : index + 1])
        reader.finish()
        self.assertEqual([frame.kind for frame in frames], [wire.ENROL])

    def test_a_stream_that_ends_inside_a_frame_is_truncated(self) -> None:
        reader = wire.FrameReader(wire.SENSOR)
        reader.feed(wire.hello(BOOT_NONCE)[:10])
        self.assertEqual(self.reason_of(reader.finish), "truncated")

    def test_a_reader_stays_failed_after_a_fault(self) -> None:
        reader = wire.FrameReader(wire.SENSOR)
        self.assertEqual(self.reason_of(lambda: reader.feed(b"\x02" + bytes(27))), "bad-version")
        self.assertEqual(self.reason_of(lambda: reader.feed(wire.hello(BOOT_NONCE))), "link-closed")

    def test_the_tag_depends_on_every_field(self) -> None:
        secret = bytes(range(32))
        base = wire.derive_tag(secret, USER, TEMPLATE, ENROLMENT_NONCE)
        self.assertEqual(len(base), 32)
        self.assertNotEqual(base, wire.derive_tag(secret, USER + 1, TEMPLATE, ENROLMENT_NONCE))
        self.assertNotEqual(base, wire.derive_tag(secret, USER, TEMPLATE + 1, ENROLMENT_NONCE))
        self.assertNotEqual(base, wire.derive_tag(secret, USER, TEMPLATE, bytes(32)))
        self.assertNotEqual(base, wire.derive_tag(bytes(32), USER, TEMPLATE, ENROLMENT_NONCE))
        self.assertNotEqual(
            base, wire.derive_tag(secret, USER, TEMPLATE, ENROLMENT_NONCE, version=2)
        )


if __name__ == "__main__":
    unittest.main()
