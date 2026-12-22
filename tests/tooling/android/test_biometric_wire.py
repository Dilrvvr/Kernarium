#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The biometric wire codec of the proof's phone stand-in, without a guest.

biometric_wire.py is the host's end of the fingerprint sensor's vsock stream (port 706). The golden frames the guest's
own codec test reads (tests/unit/andarium/fixtures/biometric-golden-frames.txt) are the one shared format check: the
encoders produce the sensor's and the host's frames, the readers take the good ones and refuse the bad ones, and the
constants agree with overlay/biometric/biometric_wire.hpp. The contract's order rules are then tried one at a time, as
either end of a link sees them.
"""

from __future__ import annotations

import hashlib
import hmac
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


class GuestHeader(unittest.TestCase):
    def test_constants_match_the_guests_header(self) -> None:
        text = HEADER.read_text()
        for name, value in (
            ("port", wire.PORT),
            ("wire_version", wire.VERSION),
            ("header_size", wire.HEADER_SIZE),
            ("max_payload", wire.MAXIMUM_PAYLOAD),
            ("nonce_size", wire.NONCE_SIZE),
        ):
            found = re.search(rf"\b{name} = (\d+);", text)
            self.assertIsNotNone(found, name)
            self.assertEqual(int(found[1]), value, name)
        kinds = re.search(r"enum class Kind : uint8_t \{([^}]*)\}", text)
        self.assertEqual(
            {name: int(number) for name, number in re.findall(r"(\w+) = (\d+)", kinds[1])},
            {name.lower(): number for number, name in wire.KIND_NAMES.items()},
        )
        outcomes = re.search(r"enum class Outcome : uint8_t \{([^}]*)\}", text)
        self.assertEqual(
            {name: int(number) for name, number in re.findall(r"(\w+) = (\d+)", outcomes[1])},
            wire.RESULT_CODES,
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

    def test_the_sensor_ignores_one_late_result_and_refuses_a_second(self) -> None:
        sensor = self.handshake(wire.SENSOR)
        sensor.send(wire.auth(BOOT_NONCE, 1, USER, TEMPLATE, ENROLMENT_NONCE, TAG))
        sensor.send(wire.cancel(BOOT_NONCE, 1))
        self.assertEqual(sensor.receive(wire.result(BOOT_NONCE, 1, "miss")), [])
        self.assertEqual([frame.number for frame in sensor.link.late], [1])
        self.assertEqual(
            self.reason_of(lambda: sensor.receive(wire.result(BOOT_NONCE, 1, "miss"))),
            "duplicate-result",
        )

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

    def test_every_good_golden_frame_reads_the_same_in_any_pieces(self) -> None:
        for name, data in golden_frames().items():
            if name.startswith("reject-"):
                continue
            sender = wire.SENSOR if name.startswith("guest-") else wire.HOST
            with self.subTest(name):
                whole = wire.FrameReader(sender).feed(data)
                reader = wire.FrameReader(sender)
                pieces = []
                for index in range(len(data)):
                    pieces += reader.feed(data[index : index + 1])
                reader.finish()
                self.assertEqual(whole, pieces)
                self.assertEqual([wire.encode(frame) for frame in whole], [data])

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
        message = struct.pack(">BII", 1, USER, TEMPLATE) + ENROLMENT_NONCE
        self.assertEqual(base, hmac.new(secret, message, hashlib.sha256).digest())
        self.assertNotEqual(base, wire.derive_tag(secret, USER + 1, TEMPLATE, ENROLMENT_NONCE))
        self.assertNotEqual(base, wire.derive_tag(secret, USER, TEMPLATE + 1, ENROLMENT_NONCE))
        self.assertNotEqual(base, wire.derive_tag(secret, USER, TEMPLATE, bytes(32)))
        self.assertNotEqual(base, wire.derive_tag(bytes(32), USER, TEMPLATE, ENROLMENT_NONCE))
        self.assertNotEqual(
            base, wire.derive_tag(secret, USER, TEMPLATE, ENROLMENT_NONCE, version=2)
        )


if __name__ == "__main__":
    unittest.main()
