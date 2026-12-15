#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Bluetooth runner without a guest.

run_android_bluetooth.py boots a release, serves scripted peripherals over the guest's Bluetooth stream with
andarium-bluetooth-probe, drives the probe application and judges rows B1 to B13. This test runs everything of it that
does not need the guest: every parser on text in the layout the guest and the probe host print, each judgement on
records it must accept and on records that differ one way at a time, the model of the peripherals against the Swift
sources that serve them, the commands the runner sends against the commands the application and the probe host take,
and the rows themselves against a scripted guest.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import contextlib
import importlib.util
import io
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

TESTS = Path(__file__).resolve().parents[2]
REPOSITORY = TESTS.parent
INTEGRATION = TESTS / "integration/android"
SCRIPT = INTEGRATION / "run_android_bluetooth.py"
SPEC = importlib.util.spec_from_file_location("run_android_bluetooth", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
# Dataclasses resolve their annotations through sys.modules.
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)

PACKAGE = REPOSITORY / "Andarium/AndariumCore"
ACTIVITY = (
    INTEGRATION / "bluetooth/app/src/org/example/andarium/bluetoothprobe/BluetoothActivity.java"
)
MANIFEST = INTEGRATION / "bluetooth/app/AndroidManifest.xml"
PROBE_MAIN = PACKAGE / "Sources/andarium-bluetooth-probe/main.swift"
SCRIPTED_RADIO = PACKAGE / "Sources/AndariumCoreTestSupport/ScriptedRadio.swift"
RIG = PACKAGE / "Tests/AndariumCoreTests/BluetoothBridgeRig.swift"

STATUS_BLOCK = """\
connected
status commands 41 violations 0 unknown-opcodes 0 advertisements 120 att-requests 33 notifications 50 indications 2 pairing-refused 1 links 3 stream-opens 1
status opcodes 0x0c01 0x0c03 0x2001
status end
"""


def status_lines(extra: str = "") -> list[str]:
    return (STATUS_BLOCK + extra).splitlines()


class ParserTests(unittest.TestCase):
    def test_the_status_block(self) -> None:
        status = runner.parse_probe_status(status_lines())
        assert status is not None
        self.assertEqual((status.commands, status.violations, status.unknown_opcodes), (41, 0, 0))
        self.assertEqual(
            (status.notifications, status.indications, status.pairing_refused), (50, 2, 1)
        )
        self.assertEqual((status.links, status.stream_opens, status.att_requests), (3, 1, 33))
        self.assertEqual(status.opcodes, ["0x0c01", "0x0c03", "0x2001"])
        self.assertEqual(status.unknown_list, [])

    def test_unknown_opcodes_are_listed(self) -> None:
        lines = status_lines().copy()
        lines.insert(2, "status unknown-opcode 0x2123")
        status = runner.parse_probe_status(lines)
        assert status is not None
        self.assertEqual(status.unknown_list, ["0x2123"])

    def test_the_last_block_is_the_one_read_and_an_unfinished_one_is_nothing(self) -> None:
        first = status_lines()
        second = [line.replace("commands 41", "commands 50") for line in first]
        status = runner.parse_probe_status(first + ["radio scan on"] + second)
        assert status is not None
        self.assertEqual(status.commands, 50)
        self.assertIsNone(runner.parse_probe_status(first[:-1]))
        self.assertIsNone(runner.parse_probe_status(["connected"]))
        # A block that starts after `start` is the only one looked at.
        self.assertIsNone(runner.parse_probe_status(first, start=len(first)))

    def test_addresses(self) -> None:
        lines = [
            "peer Heart address C2:11:22:33:44:55",
            "peer Box address FF:00:01:02:03:04",
            "peer Bad address 1:2",
            "connected",
        ]
        self.assertEqual(
            runner.parse_probe_addresses(lines),
            {"Heart": "C2:11:22:33:44:55", "Box": "FF:00:01:02:03:04"},
        )

    def test_radio_writes(self) -> None:
        lines = [
            "radio write Box command 20 00000001aabbccddeeff00112233...",
            "radio write Box response 3 0a0b0c",
            "radio write Small command 1 ff",
            "radio notify Box on",
        ]
        writes = runner.parse_radio_writes(lines)
        self.assertEqual(
            [(w.peer, w.with_response, w.length) for w in writes],
            [("Box", False, 20), ("Box", True, 3), ("Small", False, 1)],
        )
        self.assertEqual(writes[0].prefix[:4], bytes([0, 0, 0, 1]))
        self.assertEqual(len(runner.parse_radio_writes(lines, "Box")), 2)

    def test_radio_calls_are_counted_per_peer(self) -> None:
        lines = [
            "radio read Small",
            "radio read Small",
            "radio read Box",
            "radio readrssi Box",
            "radio discover Box",
        ]
        self.assertEqual(runner.radio_calls(lines, "read", "Small"), 2)
        self.assertEqual(runner.radio_calls(lines, "discover"), 1)

    def test_guest_controls(self) -> None:
        self.assertEqual(
            runner.guest_controls(
                [
                    "guest control open",
                    "guest control closed",
                    "guest control open",
                    "guest control other",
                ]
            ),
            {"open": 2, "closed": 1},
        )

    def test_the_apps_state_file(self) -> None:
        state = runner.parse_probe_state(
            '{"nonce":"n","now":5,"failure":"","adapter":{},"scan":{},"peers":[],"discovery":{},"gatt":{},"burst":{},'
            '"events":[{"k":"read"},{"k":"write"},{"k":"read"}]}'
        )
        self.assertEqual(len(runner.events_of(state, "read")), 2)
        self.assertEqual(len(runner.events_of(state, "read", since=1)), 1)
        for bad in ("", "{", '{"nonce":"n"}', "[]"):
            with self.assertRaises(runner.Failure):
                runner.parse_probe_state(bad)

    def test_small_readers(self) -> None:
        self.assertEqual(runner.parse_pid("1234\n"), 1234)
        self.assertIsNone(runner.parse_pid(""))
        self.assertIsNone(runner.parse_pid("not a pid"))
        self.assertEqual(
            runner.parse_meminfo_pss("Foo\n TOTAL PSS:    41234    TOTAL RSS:    77000 TOTAL SWAP"),
            41234,
        )
        self.assertEqual(runner.parse_meminfo_rss("TOTAL PSS: 1 TOTAL RSS:   77000"), 77000)
        self.assertIsNone(runner.parse_meminfo_pss("No process found"))
        self.assertEqual(
            runner.parse_proc_meminfo(
                "MemTotal:  3999 kB\nMemAvailable:   1234 kB\nHugePages_Total: 0\n"
            ),
            {"MemTotal": 3999, "MemAvailable": 1234},
        )
        self.assertTrue(runner.parse_service_check("Service bluetooth_manager: found"))
        self.assertFalse(runner.parse_service_check("Service bluetooth_manager: not found"))
        self.assertEqual(
            runner.parse_focus(
                "  mCurrentFocus=Window{abc u0 org.example.andarium.bluetoothprobe/org.example.andarium.bluetoothprobe.BluetoothActivity}"
            ),
            "org.example.andarium.bluetoothprobe/org.example.andarium.bluetoothprobe.BluetoothActivity",
        )
        self.assertIsNone(runner.parse_focus("mCurrentFocus=null"))

    def test_the_managers_state(self) -> None:
        self.assertEqual(
            runner.parse_manager_state(
                "Bluetooth Status:\n  State:         ON\n  Address:       XX:XX\n"
            ),
            "ON",
        )
        self.assertEqual(runner.parse_manager_state("  State:         BLE_ON\n"), "BLE_ON")
        self.assertEqual(
            runner.parse_manager_state("  State:         TURNING_OFF\n"), "TURNING_OFF"
        )
        self.assertIsNone(runner.parse_manager_state("Can't find service: bluetooth_manager"))

    def test_the_pid_of_a_process_by_its_command(self) -> None:
        text = "  PID ARGS\n    1 init\n  812 /vendor/bin/hw/android.hardware.bluetooth-service.andarium\n  900 ps -A\n"
        self.assertEqual(runner.parse_ps_pid(text, runner.HAL_NAME), 812)
        self.assertIsNone(runner.parse_ps_pid(text, "nothing"))

    def test_fatals_of_the_log(self) -> None:
        log = "\n".join(
            [
                "11-26 00:00:01 100 100 I Bluetooth: fine",
                "11-26 00:00:02 100 100 E AndroidRuntime: FATAL EXCEPTION: main",
                "11-26 00:00:02 100 100 E AndroidRuntime: Process: com.android.bluetooth, PID: 100",
                "11-26 00:00:03 200 200 E AndroidRuntime: FATAL EXCEPTION: main",
                "11-26 00:00:03 200 200 E AndroidRuntime: Process: com.example.other, PID: 200",
                "11-26 00:00:04 300 300 F libc: Fatal signal 11 (SIGSEGV) in tid 300 (android.hardware.bluetooth-service.andarium)",
            ]
        )
        found = runner.bluetooth_fatals(log)
        self.assertEqual(len(found), 2)
        self.assertEqual(runner.new_fatals(found[:1], found), found[1:])
        self.assertEqual(runner.bluetooth_fatals("all well"), [])

    def test_selinux_denials_of_the_hal_domain(self) -> None:
        text = (
            "avc: denied { read } scontext=u:r:hal_bluetooth_default:s0 tcontext=u:object_r:x:s0\n"
            "avc: denied { read } scontext=u:r:other:s0 tcontext=u:object_r:x:s0\n"
        )
        self.assertEqual(len(runner.selinux_denials(text)), 1)


def box_state_tree(
    peripheral, drop: str | None = None, change_properties: bool = False
) -> list[dict]:
    """The app's list of services for a peripheral, as the model says it must be (with one difference on request)."""
    tree = []
    for service in runner.expected_tree(peripheral):
        characteristics = []
        for uuid, properties, declaration, value, descriptors in service.characteristics:
            entry = {
                "uuid": uuid,
                "instance": declaration,
                "properties": properties,
                "descriptors": list(descriptors),
            }
            if drop == uuid:
                continue
            if change_properties and uuid == runner.box_uuid(2):
                entry["properties"] = 0x02
            characteristics.append(entry)
        tree.append(
            {"uuid": service.uuid, "instance": service.start, "characteristics": characteristics}
        )
    return tree


class ModelTests(unittest.TestCase):
    def test_the_box_handles_are_the_rigs(self) -> None:
        # The bridge's tests name the box's handles; the runner's model of the table must be the same table.
        rig = RIG.read_text()
        named = {
            name: int(value, 16)
            for name, value in re.findall(r"static let (\w+): UInt16 = 0x([0-9a-f]+)", rig)
        }
        tree = runner.expected_tree(runner.peripheral_named("Box"))
        values = [value for _, _, _, value, _ in tree[2].characteristics]
        self.assertEqual(
            values,
            [
                named["readable"],
                named["writable"],
                named["noResponse"],
                named["indicate"],
                named["described"],
                named["encrypted"],
            ],
        )
        self.assertEqual(tree[2].start, named["service"])
        indicate = tree[2].characteristics[3]
        self.assertEqual(indicate[3] + 1, named["indicateCCCD"])
        self.assertEqual(tree[2].characteristics[4][3] + 1, named["description"])

    def test_the_box_is_the_scripted_box(self) -> None:
        source = SCRIPTED_RADIO.read_text()
        body = source[
            source.index("public static func box(") : source.index("public static func beacon(")
        ]
        swift = [
            (int(number), int(properties, 16))
            for number, properties in re.findall(
                r"uuid: custom\((\d)\), properties: 0x([0-9a-f]+)", body
            )
        ]
        model = [
            (index + 1, item.properties) for index, item in enumerate(runner.BOX_CHARACTERISTICS)
        ]
        self.assertEqual(model, swift)
        self.assertIn("peripheral.writeBurst = 8", body)

    def test_the_peers_file_is_what_the_probe_loads(self) -> None:
        import json

        entries = json.loads(runner.peers_file_text())["peers"]
        main = PROBE_MAIN.read_text()
        for entry in entries:
            self.assertIn(f'case "{entry["kind"]}"', main)
        self.assertEqual(
            [entry["name"] for entry in entries], [item.name for item in runner.PERIPHERALS]
        )
        self.assertEqual(entries[2]["maxWrite"], 20)

    def test_the_heart_rate_notifier_counts_in_its_last_byte(self) -> None:
        source = SCRIPTED_RADIO.read_text()
        self.assertIn("value[value.count - 1] = stream.counter", source)
        self.assertIn(
            "uuid: BluetoothUUID(short: 0x2a37), properties: 0x10, value: [0x00, 60]", source
        )

    def test_every_command_the_runner_sends_exists(self) -> None:
        text = SCRIPT.read_text()
        app = ACTIVITY.read_text()
        for command in set(re.findall(r'\.(?:broadcast|act)\("(\w+)"', text)):
            self.assertIn(f'case "{command}"', app, command)
        probe = PROBE_MAIN.read_text()
        for command in set(re.findall(r'\.send\(f?"(\w+)', text)):
            self.assertTrue(f'"{command}"' in probe or f'case "{command}"' in probe, command)

    def test_every_extra_the_runner_sends_is_read_by_the_app(self) -> None:
        text = SCRIPT.read_text()
        app = ACTIVITY.read_text()
        extras = set()
        for call in re.findall(r"\.(?:broadcast|act)\(([^)]*)\)", text):
            extras |= set(re.findall(r"(\w+)=", call))
        for extra in extras:
            self.assertRegex(app, rf'(Extra|BooleanExtra|IntExtra|StringExtra)\("{extra}"', extra)

    def test_the_manifest_has_the_names_and_permissions_the_runner_uses(self) -> None:
        manifest = MANIFEST.read_text()
        self.assertIn(f'package="{runner.PROBE_PACKAGE}"', manifest)
        self.assertIn(".BluetoothActivity", manifest)
        for permission in runner.PROBE_PERMISSIONS:
            self.assertIn(f'<uses-permission android:name="{permission}"', manifest)
        self.assertIn(f'ACTION = "{runner.PROBE_ACTION}"', ACTIVITY.read_text())

    def test_the_hal_name_is_the_images(self) -> None:
        overlay = (REPOSITORY / "android/lineage-24/overlay/bluetooth").rglob("*")
        names = "\n".join(
            path.read_text(errors="ignore")
            for path in overlay
            if path.is_file() and path.suffix in {".rc", ".bp", ".xml", ".mk"}
        )
        self.assertIn(runner.HAL_NAME, names)


class RecordTests(unittest.TestCase):
    def peer(self, item, **changes) -> dict:
        record = runner.expected_scan_record(item)
        base = {
            "address": "C0:00:00:00:00:01",
            "localName": item.name,
            "connectable": item.connectable,
            "flags": item.flags,
            "serviceUuids": [item.service] if item.service else [],
            "serviceData": {},
            "manufacturer": {},
            "txPower": -2147483648,
            "raw": (record + bytes(62 - len(record))).hex(),
        }
        if item.kind == "beacon":
            base["serviceData"] = {"0000feaa" + runner.BASE_UUID_SUFFIX: "100001"}
            base["manufacturer"] = {"65535": "010203"}
            base["txPower"] = runner.BEACON_TX_POWER
        base.update(changes)
        return base

    def test_literal_records(self) -> None:
        # The bytes the bridge's advertising synthesis makes of each peripheral (flags, list, power, data, name).
        expected = {
            "Heart": "02010603030d1806094865617274",
            "Box": "020106050500786f6b0409426f78",
            "Beacon": "020104020af40616aafe10000106ffffff0102030709426561636f6e",
        }
        for name, hexed in expected.items():
            self.assertEqual(
                runner.expected_scan_record(runner.peripheral_named(name)).hex(),
                hexed.replace(" ", ""),
                name,
            )

    def test_every_peripheral_passes_and_each_difference_is_named(self) -> None:
        for item in runner.PERIPHERALS:
            self.assertEqual(runner.scan_record_problems(item, self.peer(item)), [], item.name)
        heart = runner.peripheral_named("Heart")
        beacon = runner.peripheral_named("Beacon")
        differences = [
            (heart, {"localName": "Hear"}, "name"),
            (heart, {"connectable": False}, "connectable"),
            (heart, {"flags": 4}, "flags"),
            (heart, {"serviceUuids": []}, "service UUIDs"),
            (heart, {"manufacturer": {"1": "00"}}, "service or manufacturer"),
            (beacon, {"serviceData": {}}, "service data"),
            (beacon, {"manufacturer": {}}, "manufacturer"),
            (beacon, {"txPower": -11}, "transmit power"),
            (beacon, {"raw": "00"}, "record"),
        ]
        for item, change, word in differences:
            problems = runner.scan_record_problems(item, self.peer(item, **change))
            self.assertTrue(
                any(word in problem for problem in problems), (item.name, change, problems)
            )

    def test_the_tree_of_each_peripheral_passes_and_a_difference_does_not(self) -> None:
        for item in runner.PERIPHERALS:
            self.assertEqual(runner.tree_problems(item, box_state_tree(item)), [], item.name)
        box = runner.peripheral_named("Box")
        self.assertTrue(runner.tree_problems(box, box_state_tree(box, drop=runner.box_uuid(6))))
        self.assertTrue(
            any(
                "properties" in text
                for text in runner.tree_problems(box, box_state_tree(box, change_properties=True))
            )
        )
        self.assertTrue(runner.tree_problems(box, box_state_tree(box)[:2]))

    def test_instance_numbers_may_be_value_handles_but_not_a_mixture(self) -> None:
        box = runner.peripheral_named("Box")
        tree = box_state_tree(box)
        for service, wanted in zip(tree, runner.expected_tree(box)):
            for entry, (_, _, _, value, _) in zip(
                service["characteristics"], wanted.characteristics
            ):
                entry["instance"] = value
        self.assertEqual(runner.tree_problems(box, tree), [])
        tree[2]["characteristics"][0]["instance"] = 99
        self.assertTrue(runner.tree_problems(box, tree))

    def test_the_cccd_is_added_for_a_characteristic_that_notifies_and_lists_none(self) -> None:
        heart = runner.expected_tree(runner.peripheral_named("Heart"))[2]
        self.assertEqual(heart.characteristics[0][4], [runner.CCCD])
        item = runner.Peripheral(
            "box",
            "X",
            True,
            6,
            runner.BOX_SERVICE,
            (runner.Characteristic(runner.box_uuid(9), 0x10),),
        )
        self.assertEqual(runner.expected_tree(item)[2].characteristics[0][4], [runner.CCCD])


class JudgementTests(unittest.TestCase):
    def test_notification_counter(self) -> None:
        good = [f"00{(10 + i) & 0xFF:02x}" for i in range(60)]
        self.assertEqual(runner.counter_problems(good, 50), [])
        wrapped = [f"00{(250 + i) & 0xFF:02x}" for i in range(20)]
        self.assertEqual(runner.counter_problems(wrapped, 20), [])
        self.assertTrue(runner.counter_problems(good[:10], 50))
        self.assertTrue(runner.counter_problems(good[:5] + good[7:], 50))
        self.assertTrue(runner.counter_problems(["01ff"], 1))

    def test_gaps_are_counted(self) -> None:
        self.assertEqual(runner.counter_gaps(["0001", "0002", "0005", "0006"]), 2)
        self.assertEqual(runner.counter_gaps(["00fe", "0001"]), 2)
        self.assertEqual(runner.counter_gaps([]), 0)

    def burst(self, numbers: list[int], size: int = 20, response: bool = False) -> list:
        return [
            runner.RadioWrite(
                "Box", response, size, number.to_bytes(4, "big") + bytes([number & 0xFF]) * 12
            )
            for number in numbers
        ]

    def test_a_burst_in_order_passes_and_any_difference_is_named(self) -> None:
        self.assertEqual(runner.burst_problems(self.burst(list(range(200))), 200, 20), [])
        self.assertTrue(runner.burst_problems(self.burst(list(range(199))), 200, 20))
        self.assertTrue(
            runner.burst_problems(self.burst([0, 1, 3, 2] + list(range(4, 200))), 200, 20)
        )
        self.assertTrue(
            runner.burst_problems(self.burst(list(range(100)) + list(range(99, 200))), 200, 20)
        )
        # Writes of another size or with a response are not the burst's.
        mixed = (
            self.burst(list(range(200))) + self.burst([7], size=3) + self.burst([8], response=True)
        )
        self.assertEqual(runner.burst_problems(mixed, 200, 20), [])

    def test_service_characteristics(self) -> None:
        tree = box_state_tree(runner.peripheral_named("Box"))
        self.assertEqual(len(runner.service_characteristics(tree, runner.BOX_SERVICE)), 6)
        self.assertEqual(runner.service_characteristics(tree, "nothing"), [])

    def test_the_memory_summary(self) -> None:
        def make(
            server: int,
            available: int,
            bluetooth: int | None = None,
            hal: int | None = None,
            boot: float = 100.0,
        ):
            return runner.Measure(boot, bluetooth, hal, None, server, available)

        runs = {
            "absent": [
                (make(100_000, 2_000_000, boot=100), None),
                (make(110_000, 1_900_000, boot=110), None),
            ],
            "present": [
                (
                    make(120_000, 1_800_000, 30_000, 4000, boot=120),
                    make(125_000, 1_790_000, 31_000, 4100, boot=120),
                )
            ],
        }
        text = "\n".join(runner.memory_summary(runs))
        self.assertIn("mean absent (2 boots)", text)
        self.assertIn("idle system_server PSS kB 105000", text)
        self.assertIn("present - absent", text)
        self.assertIn("idle system_server PSS kB +15000", text)
        self.assertIn("idle com.android.bluetooth PSS kB +30000", text)
        self.assertEqual(runner.mean([]), 0.0)


FAKE_PROBE = """#!{python}
import pathlib, sys, time
counter = pathlib.Path(sys.argv[0] + ".count")
number = int(counter.read_text()) + 1 if counter.exists() else 1
counter.write_text(str(number))
mode = pathlib.Path(sys.argv[0] + ".mode").read_text().strip()
print("connected", flush=True)
if number <= int(mode.split()[0]):
    print("guest closed the stream", flush=True)
    sys.exit(0)
for index, name in enumerate({names}):
    print(f"peer {{name}} address C{{index}}:00:00:00:00:{{index:02X}}", flush=True)
if "speak" in mode:
    print("guest control open", flush=True)
if "exit" in mode:
    sys.exit(0)
time.sleep(40)
"""


class PeerHostTests(unittest.TestCase):
    def fake(self, directory: Path, mode: str) -> Path:
        binary = directory / "probe"
        binary.write_text(
            FAKE_PROBE.format(
                python=sys.executable, names=[item.name for item in runner.PERIPHERALS]
            )
        )
        binary.chmod(binary.stat().st_mode | stat.S_IXUSR)
        (directory / "probe.mode").write_text(mode)
        return binary

    def counted(self, binary: Path) -> int:
        return int(Path(str(binary) + ".count").read_text())

    def test_a_probe_the_forward_closed_is_started_again_until_the_guest_answers(self) -> None:
        with tempfile.TemporaryDirectory() as name:
            directory = Path(name)
            binary = self.fake(directory, "2")
            peers = runner.PeerHost(binary, 1, directory, 60, supervise_seconds=20)
            try:
                addresses = peers.wait_addresses(15)
                self.assertEqual(
                    sorted(addresses), sorted(item.name for item in runner.PERIPHERALS)
                )
                self.assertEqual(peers.generation, 3)
                self.assertTrue(peers.alive())
                self.assertEqual(peers.log.name, "peers-3.log")
            finally:
                peers.stop()
            self.assertFalse(peers.alive())

    def test_a_probe_that_ends_after_the_guest_spoke_is_not_started_again(self) -> None:
        with tempfile.TemporaryDirectory() as name:
            directory = Path(name)
            binary = self.fake(directory, "0 speak exit")
            peers = runner.PeerHost(binary, 1, directory, 60, supervise_seconds=20)
            try:
                deadline = time.monotonic() + 10
                while peers.alive() and time.monotonic() < deadline:
                    time.sleep(0.1)
                time.sleep(1.0)
                self.assertEqual(peers.generation, 1)
                self.assertTrue(peers.spoke())
                with self.assertRaises(runner.Failure):
                    peers.send("status")
            finally:
                peers.stop()

    def test_without_supervision_a_closed_probe_stays_closed(self) -> None:
        with tempfile.TemporaryDirectory() as name:
            directory = Path(name)
            binary = self.fake(directory, "1")
            peers = runner.PeerHost(binary, 1, directory, 60)
            try:
                time.sleep(1.5)
                self.assertEqual(peers.generation, 1)
                with self.assertRaises(runner.Failure):
                    peers.wait_addresses(1)
            finally:
                peers.stop()


class FakePeers:
    def __init__(self, status=None) -> None:
        self.addresses = {
            item.name: f"C{index}:00:00:00:00:{index:02X}"
            for index, item in enumerate(runner.PERIPHERALS)
        }
        self._status = status or runner.ProbeStatus(
            commands=40, opcodes=["0x0c01"], pairing_refused=1
        )
        self.sent: list[str] = []

    def status(self):
        return self._status

    def lines(self) -> list[str]:
        return []

    def send(self, command: str) -> None:
        self.sent.append(command)


LOG_HEADER = "--------- beginning of main\n"


class FakeGuest:
    def __init__(
        self, features: str = "", states: list[dict] | None = None, debuggable: bool = False
    ) -> None:
        self.features = features
        self.states = states or []
        self._debuggable = debuggable
        self.process = mock.Mock()
        self.process.poll.return_value = None
        self.broadcasts: list[tuple] = []
        self.services = "Service bluetooth_manager: not found"
        self.pids: dict[str, int] = {}
        self.processes = "  PID ARGS\n    1 init\n  500 system_server\n"
        self.log = LOG_HEADER

    def shell(self, command: str, timeout: float = 0) -> str:
        if command == "ps -A -o PID,ARGS":
            return self.processes
        if command.startswith("logcat"):
            if self.log is None:
                raise runner.Failure(f"'{command}' exited 1: adb: device offline")
            return self.log
        return self.features if command == "pm list features" else ""

    def try_shell(self, command: str, timeout: float = 0) -> str:
        if command.startswith("service check"):
            return self.services
        return ""

    def pid_of(self, name: str):
        return self.pids.get(name)

    def debuggable(self) -> bool:
        return self._debuggable

    def broadcast(self, cmd: str, **extras) -> None:
        self.broadcasts.append((cmd, extras))

    def state(self) -> dict:
        return (
            self.states[min(len(self.broadcasts), len(self.states) - 1)]
            if len(self.states) > 1
            else self.states[0]
        )

    def wait_state(self, description: str, seconds: float, check) -> dict:
        for state in self.states:
            message = check(state)
            if message is None:
                return state
        raise runner.Failure(f"{description}: {message}")

    def alive(self) -> None:
        return None


def make_session(guest: FakeGuest, peers: FakePeers | None = None):
    options = argparse.Namespace(boot_timeout=60)
    session = runner.Session(options, "adb", Path("/nonexistent"), None)
    session.guest = guest  # type: ignore[assignment]
    session.peers = peers  # type: ignore[assignment]
    return session


def app_state(**adapter) -> dict:
    base = {
        "manager": True,
        "present": True,
        "featureBluetooth": True,
        "featureBluetoothLe": True,
        "state": runner.STATE_ON,
        "scanner": True,
        "advertiser": True,
        "multipleAdvertisement": False,
        "offloadedFiltering": False,
    }
    base.update(adapter)
    return {
        "nonce": "n",
        "now": 1,
        "adapter": base,
        "scan": {},
        "peers": [],
        "discovery": {},
        "gatt": {},
        "burst": {},
        "events": [],
    }


class RowTests(unittest.TestCase):
    def test_b1_passes_on_a_guest_without_bluetooth(self) -> None:
        guest = FakeGuest(
            features="feature:android.hardware.wifi\n",
            states=[app_state(present=False, featureBluetooth=False, featureBluetoothLe=False)],
        )
        self.assertIn("no Bluetooth feature", runner.row_b1(make_session(guest)))

    def test_b1_takes_no_missing_reading_for_an_absence(self) -> None:
        absent = app_state(present=False, featureBluetooth=False, featureBluetoothLe=False)
        wifi = "feature:android.hardware.wifi\n"
        silent = FakeGuest(features="", states=[absent])
        unreadable = FakeGuest(features=wifi, states=[absent])
        unreadable.processes = ""
        unsure = FakeGuest(features=wifi, states=[absent])
        unsure.services = ""
        unsaid = FakeGuest(features=wifi, states=[app_state()])
        unsaid.states[0]["adapter"] = {}
        for guest, word in (
            (silent, "feature list is unreadable"),
            (unreadable, "process list is unreadable"),
            (unsure, "neither found nor not found"),
            (unsaid, "does not say"),
        ):
            with self.assertRaisesRegex(runner.Failure, word):
                runner.row_b1(make_session(guest))

    def test_b1_names_each_way_a_guest_has_bluetooth(self) -> None:
        absent = app_state(present=False, featureBluetooth=False, featureBluetoothLe=False)
        wifi = "feature:android.hardware.wifi\n"
        cases = [
            (
                FakeGuest(features="feature:android.hardware.bluetooth_le\n", states=[absent]),
                "features",
            ),
            (FakeGuest(features=wifi, states=[app_state()]), "adapter"),
        ]
        guest = FakeGuest(features=wifi, states=[absent])
        guest.services = "Service bluetooth_manager: found"
        cases.append((guest, "bluetooth_manager"))
        hal = FakeGuest(features=wifi, states=[absent])
        hal.pids[runner.HAL_NAME] = 5
        cases.append((hal, "HAL"))
        for guest, word in cases:
            with self.assertRaisesRegex(runner.Failure, word):
                runner.row_b1(make_session(guest))

    def test_b2_judges_the_time_the_state_the_log_and_the_opcodes(self) -> None:
        guest = FakeGuest(states=[app_state()])
        session = make_session(guest, FakePeers())
        session.adapter_on_seconds = 12.0
        with mock.patch.object(runner.Session, "new_fatals", return_value=[]):
            detail = runner.row_b2(session)
            self.assertIn("adapter ON 12 s", detail)
            self.assertIn("isMultipleAdvertisementSupported False", detail)
            session.adapter_on_seconds = None
            with self.assertRaisesRegex(runner.Failure, "within 60 s"):
                runner.row_b2(session)
            session.adapter_on_seconds = 61.0
            session.adapter_on_seconds = 12.0
            session.peers = FakePeers(
                runner.ProbeStatus(commands=40, unknown_opcodes=1, unknown_list=["0x2123"])
            )  # type: ignore[assignment]
            with self.assertRaisesRegex(runner.Failure, "unknown opcodes"):
                runner.row_b2(session)
            session.peers = FakePeers(runner.ProbeStatus())  # type: ignore[assignment]
            with self.assertRaisesRegex(runner.Failure, "no command"):
                runner.row_b2(session)
        session.peers = FakePeers()  # type: ignore[assignment]
        with mock.patch.object(runner.Session, "new_fatals", return_value=["F libc: Fatal signal"]):
            with self.assertRaisesRegex(runner.Failure, "fatal"):
                runner.row_b2(session)
        guest.states = [app_state(state=runner.STATE_OFF)]
        with mock.patch.object(runner.Session, "new_fatals", return_value=[]):
            with self.assertRaisesRegex(runner.Failure, "sees the adapter"):
                runner.row_b2(session)

    def test_b2_fails_on_a_fatal_the_boot_logged_before_the_adapter_came_on(self) -> None:
        guest = FakeGuest(states=[app_state()])
        guest.log = LOG_HEADER + "\n".join(
            [
                "11-26 00:00:01 100 100 I Bluetooth: starting",
                "11-26 00:00:02 100 100 E AndroidRuntime: FATAL EXCEPTION: main",
                "11-26 00:00:02 100 100 E AndroidRuntime: Process: com.android.bluetooth, PID: 100",
                "11-26 00:00:09 100 100 I Bluetooth: STATE_ON",
            ]
        )
        session = make_session(guest, FakePeers())
        session.adapter_on_seconds = 12.0
        # The adapter came on, and the rows that follow judge what is new after the boot's log: B2 judges the boot's own.
        session.take_baseline()
        self.assertEqual(len(session.fatals_at_start), 1)
        self.assertEqual(session.new_fatals(), [])
        with self.assertRaisesRegex(runner.Failure, "fatal"):
            runner.row_b2(session)
        guest.log = LOG_HEADER + "11-26 00:00:09 100 100 I Bluetooth: STATE_ON"
        session.take_baseline()
        self.assertIn("adapter ON", runner.row_b2(session))

    def test_a_log_that_was_not_read_is_never_a_clean_one(self) -> None:
        guest = FakeGuest(states=[app_state()])
        session = make_session(guest, FakePeers())
        # A dump that prints its buffer header and nothing else is a log with nothing fatal in it.
        self.assertEqual(session.fatals(), [])
        # An empty result, or text with no buffer header, is a log nobody read: it is not judged clean.
        for unread in (
            "",
            "\n",
            "adb: device offline\n",
            "11-26 00:00:09 100 100 I Bluetooth: STATE_ON\n",
        ):
            guest.log = unread
            with self.assertRaisesRegex(runner.Failure, "buffer header"):
                session.fatals()
            with self.assertRaisesRegex(runner.Failure, "buffer header"):
                session.take_baseline()
            with self.assertRaisesRegex(runner.Failure, "buffer header"):
                session.new_fatals()
        # A command that fails is a failure too, and so is one that prints a header only after the first line.
        guest.log = None  # type: ignore[assignment]
        with self.assertRaisesRegex(runner.Failure, "device offline"):
            session.fatals()
        guest.log = "--------- beginning of system\n--------- beginning of main\n"
        self.assertEqual(session.fatals(), [])
        guest.log = "11-26 00:00:09 100 100 I x: y\n--------- beginning of crash\n"
        self.assertEqual(session.fatals(), [])

    def test_b2_does_not_pass_on_a_log_that_was_not_read(self) -> None:
        guest = FakeGuest(states=[app_state()])
        session = make_session(guest, FakePeers())
        session.adapter_on_seconds = 12.0
        guest.log = ""
        with self.assertRaisesRegex(runner.Failure, "buffer header"):
            runner.row_b2(session)

    def test_b9_is_not_run_on_a_user_build(self) -> None:
        with self.assertRaises(runner.NotRun):
            runner.row_b9(make_session(FakeGuest(debuggable=False)))

    def test_rows_are_reported_each_on_its_own(self) -> None:
        def passes(session) -> str:
            return "fine"

        def fails(session) -> str:
            raise runner.Failure("broken")

        def skipped(session) -> str:
            raise runner.NotRun("a user build")

        session = make_session(FakeGuest(states=[app_state()]))
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            rows = runner.run_rows(session, (("B2", passes), ("B3", fails), ("B9", skipped)), None)
        self.assertEqual(
            [(row.name, row.status) for row in rows],
            [("B2", "passed"), ("B3", "failed"), ("B9", "not run")],
        )
        self.assertIn("B3 failed: broken", output.getvalue())
        with contextlib.redirect_stdout(io.StringIO()):
            only = runner.run_rows(session, (("B2", passes), ("B3", fails)), {"B2"})
        self.assertEqual([row.name for row in only], ["B2"])

    def test_a_step_says_which_part_failed(self) -> None:
        def broken() -> None:
            raise runner.Failure("no reply")

        with self.assertRaisesRegex(runner.Failure, "service changed: no reply"):
            runner.step("service changed", broken)
        self.assertEqual(runner.step("fine", lambda: 5), 5)

    def test_the_rows_of_each_mode(self) -> None:
        self.assertEqual([name for name, _ in runner.ABSENT_ROWS], ["B1", "B11"])
        names = [name for name, _ in runner.ON_ROWS]
        self.assertEqual(
            sorted(names, key=lambda text: int(text[1:])), [f"B{n}" for n in range(2, 12)] + ["B13"]
        )
        # B10 replaces the probe host, so it runs after every row that reads the peripherals' addresses.
        self.assertGreater(names.index("B10"), names.index("B13"))

    def test_the_command_line(self) -> None:
        parser = runner.build_parser()
        options = parser.parse_args(["--probe-apk", "x.apk", "--mode", "absent", "--rows", "B1"])
        self.assertEqual((options.mode, options.rows, options.boots), ("absent", "B1", 3))
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(runner.main(["--mode", "absent"]), 2)
            with self.assertRaises(SystemExit):
                parser.parse_args(["--mode", "other"])

    def test_the_boot_argument_and_the_forward_are_the_halls(self) -> None:
        self.assertEqual(runner.BLUETOOTH_ARGUMENT, "androidboot.kernarium.bluetooth=1")
        self.assertEqual(runner.HAL_PORT, 5561)
        text = (REPOSITORY / "android/lineage-24/overlay/bluetooth").rglob("*")
        sources = "\n".join(path.read_text(errors="ignore") for path in text if path.is_file())
        self.assertIn("5561", sources)


class ReadingTests(unittest.TestCase):
    """A reading that is missing or unreadable is never a success, a zero or an absence."""

    def test_a_status_block_is_a_reading_only_when_it_gives_every_counter(self) -> None:
        self.assertIsNone(runner.parse_probe_status(["status end"]))
        self.assertIsNone(runner.parse_probe_status(["status opcodes 0x0c01", "status end"]))
        self.assertIsNone(
            runner.parse_probe_status(["status commands 4 violations 0", "status end"])
        )
        full = runner.parse_probe_status(STATUS_BLOCK.splitlines()[1:])
        self.assertIsNotNone(full)
        self.assertEqual(full.commands, 41)

    def test_a_service_check_says_found_or_not_found_or_nothing(self) -> None:
        self.assertIs(runner.service_registered("Service bluetooth_manager: found"), True)
        self.assertIs(runner.service_registered("Service bluetooth_manager: not found\n"), False)
        self.assertIsNone(runner.service_registered(""))
        self.assertIsNone(runner.service_registered("cmd: Can't find service"))

    def test_the_manager_leaving_on_is_a_state_that_is_not_on(self) -> None:
        self.assertEqual(runner.adapter_left_on(None), "the manager says no state")
        self.assertEqual(runner.adapter_left_on("ON"), "still ON")
        self.assertIsNone(runner.adapter_left_on("OFF"))
        self.assertIsNone(runner.adapter_left_on("TURNING_OFF"))

    def test_pids_are_compared_only_when_both_were_read(self) -> None:
        self.assertIsNone(runner.pid_problem("the HAL", 5, 5))
        self.assertIn("restarted (5 -> 6)", runner.pid_problem("the HAL", 5, 6))
        for before, after in ((None, None), (5, None), (None, 5)):
            self.assertIn("no pid to compare", runner.pid_problem("the HAL", before, after))

    def test_each_cycle_of_the_stream_has_its_own_closed_and_open(self) -> None:
        self.assertIsNone(
            runner.stream_cycle_problem(["x", "guest control closed", "guest control open"])
        )
        self.assertIn("no CLOSED", runner.stream_cycle_problem(["guest control open"]))
        self.assertIn(
            "no OPEN after",
            runner.stream_cycle_problem(["guest control open", "guest control closed"]),
        )
        self.assertIn("no OPEN after", runner.stream_cycle_problem(["guest control closed"]))

    def test_a_row_that_was_to_run_and_gave_no_result_is_named(self) -> None:
        rows = (("B2", None), ("B3", None), ("B9", None))
        done = [runner.Row("B2", "passed", "")]
        self.assertEqual(runner.missing_rows(rows, None, done), ["B3", "B9"])
        self.assertEqual(runner.missing_rows(rows, {"B2", "B9"}, done), ["B9"])
        self.assertEqual(runner.missing_rows(rows, {"B2", "B99"}, done), ["B99"])
        self.assertEqual(runner.missing_rows(rows, {"B2"}, done), [])

    def test_a_guest_that_ends_after_a_row_leaves_the_rest_without_a_result(self) -> None:
        guest = FakeGuest(states=[app_state()])
        session = make_session(guest)
        rows = (("B2", lambda session: "fine"), ("B3", lambda session: "fine"))

        def ends(session) -> str:
            guest.process.poll.return_value = 1
            return "fine"

        table = (("B2", ends), rows[1])
        with contextlib.redirect_stdout(io.StringIO()):
            results = runner.run_rows(session, table, None)
        self.assertEqual([row.name for row in results], ["B2"])
        self.assertEqual(runner.missing_rows(table, None, results), ["B3"])

    def test_the_memory_readings_of_a_boot_are_all_there(self) -> None:
        whole = runner.Measure(30.0, 28_000, 1_000, 6_000, 200_000, 3_000_000)
        self.assertEqual(runner.measure_problems(whole, True), [])
        gone = runner.Measure(30.0, None, 0, None, None, 0)
        self.assertEqual(len(runner.measure_problems(gone, True)), 5)
        self.assertEqual(
            runner.measure_problems(
                runner.Measure(30.0, None, None, None, 200_000, 3_000_000), False
            ),
            [],
        )
        self.assertEqual(
            len(runner.measure_problems(runner.Measure(30.0, None, None, None, None, 0), False)), 2
        )

    def test_a_scan_of_a_minute_ran_heard_something_and_did_not_fail(self) -> None:
        self.assertEqual(runner.scan_problems({"running": True, "results": 40, "failures": []}), [])
        self.assertTrue(runner.scan_problems({"running": True, "results": 40, "failures": [2]}))
        self.assertTrue(runner.scan_problems({"running": False, "results": 40, "failures": []}))
        self.assertTrue(runner.scan_problems({"running": True, "results": 0, "failures": []}))
        self.assertEqual(len(runner.scan_problems({})), 2)

    def test_a_memory_run_without_a_boot_measures_nothing_and_fails(self) -> None:
        options = argparse.Namespace(boots=0)
        session = runner.Session(options, "adb", Path("/nonexistent"), None)
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(runner.memory_mode(session), 2)


class OneRowTests(unittest.TestCase):
    """What B4, B5, B7 and B13 judge, against what the app and the guest report."""

    def test_the_indications_arrive_once_in_order_and_the_link_stands(self) -> None:
        sent = ["aabbcc", "dd", "ee"]
        self.assertEqual(
            runner.indication_problems(sent, sent, [{"state": runner.STATE_CONNECTED}]), []
        )
        self.assertTrue(runner.indication_problems(sent, ["aabbcc", "dd"], []))
        self.assertTrue(runner.indication_problems(sent, ["aabbcc", "dd", "ee", "ee"], []))
        ended = runner.indication_problems(sent, sent, [{"state": 0, "status": 8}])
        self.assertTrue(any("link ended" in text for text in ended))

    def test_the_confirmation_window_is_the_bridges(self) -> None:
        limits = (PACKAGE / "Sources/AndariumCore/Bluetooth/BluetoothLimits.swift").read_text()
        match = re.search(r"indicationConfirmation: UInt64 = (\d+) \* nanosecondsPerSecond", limits)
        self.assertIsNotNone(match)
        self.assertEqual(int(match[1]), runner.INDICATION_CONFIRMATION_SECONDS)

    def test_discovery_is_judged_on_the_apps_own_times(self) -> None:
        self.assertEqual(runner.discovery_problems({"startedMs": 1_000, "finishedMs": 14_000}), [])
        self.assertEqual(runner.discovery_problems({"startedMs": 1_000, "finishedMs": 21_000}), [])
        self.assertIn(
            "over 20 s", runner.discovery_problems({"startedMs": 1_000, "finishedMs": 21_001})[0]
        )
        # A finish that is before the start is an earlier discovery's, and none finished: no time is told.
        for record in (
            {"startedMs": 5_000, "finishedMs": 2_000},
            {"startedMs": 0, "finishedMs": 0},
            {},
        ):
            self.assertIn("timed no discovery", runner.discovery_problems(record)[0])

    def test_a_classic_connect_fails_cleanly_only_as_an_io_exception(self) -> None:
        self.assertIsNone(runner.connect_failure_problem("IOException"))
        self.assertIn("succeeded", runner.connect_failure_problem("connected"))
        self.assertIn("SecurityException", runner.connect_failure_problem("SecurityException"))

    def test_b5_takes_only_the_bond_events_of_its_own_peripheral(self) -> None:
        guest = FakeGuest(states=[app_state()])
        session = make_session(guest, FakePeers())
        box = session.address("Box")

        def events(address: str) -> dict:
            state = app_state()
            state["events"] = [
                {
                    "k": "bond",
                    "address": address,
                    "state": runner.BOND_BONDING,
                    "previous": runner.BOND_NONE,
                },
                {
                    "k": "bond",
                    "address": address,
                    "state": runner.BOND_NONE,
                    "previous": runner.BOND_BONDING,
                },
            ]
            return state

        guest.states = [events("AA:BB:CC:DD:EE:01")]
        with self.assertRaisesRegex(runner.Failure, "bonding"):
            runner.row_b5(session)
        guest.states = [events(box.lower())]
        statuses = [
            runner.ProbeStatus(commands=1),
            runner.ProbeStatus(commands=1, pairing_refused=1),
        ]
        session.peers.status = lambda: statuses.pop(0)  # type: ignore[union-attr]
        with mock.patch.object(runner.Session, "adapter_state", return_value="ON"):
            self.assertIn("BONDING then NONE", runner.row_b5(session))


class B13Guest(FakeGuest):
    """A guest whose screen goes off and on, with the notifications of a heart-rate notifier arriving as it says."""

    def __init__(self, suspends: tuple[str, str], while_off: int, after_resume: bool) -> None:
        super().__init__(states=[app_state()])
        self.suspend_texts = list(suspends)
        self.while_off = while_off
        self.after_resume = after_resume
        self.asleep = False
        self.woke = False
        self.count = 0
        self.events: list[dict] = []
        self.pids = {runner.BLUETOOTH_PROCESS: 5}
        self.arrive(25)

    def arrive(self, number: int) -> None:
        for _ in range(number):
            self.events.append(
                {
                    "k": "changed",
                    "chr": runner.HEART_RATE_MEASUREMENT,
                    "value": f"00{self.count & 0xFF:02x}",
                }
            )
            self.count += 1

    def shell(self, command: str, timeout: float = 0) -> str:
        if "KEYCODE_SLEEP" in command:
            self.asleep = True
            self.arrive(self.while_off)
        if "KEYCODE_WAKEUP" in command:
            self.asleep = False
            self.woke = True
        return ""

    def try_shell(self, command: str, timeout: float = 0) -> str:
        if command == "dumpsys power":
            return f"  mWakefulness={'Asleep' if self.asleep else 'Awake'}\n"
        if "suspend_stats" in command:
            return self.suspend_texts[1 if self.asleep or self.woke else 0]
        if command == "cat /proc/uptime":
            return "100.0 90.0\n"
        return super().try_shell(command, timeout)

    def state(self) -> dict:
        if self.woke and self.after_resume:
            self.arrive(10)
        state = app_state()
        state["events"] = list(self.events)
        return state

    def wait_state(self, description: str, seconds: float, check) -> dict:
        for _ in range(4):
            state = self.state()
            message = check(state)
            if message is None:
                return state
        raise runner.Failure(f"{description}: {message}")


class B13Tests(unittest.TestCase):
    def run_row(self, guest: B13Guest) -> str:
        session = make_session(guest, FakePeers())
        with (
            mock.patch.object(runner.Session, "connect"),
            mock.patch.object(runner.Session, "discover"),
            mock.patch.object(runner.Session, "wait_event"),
            mock.patch.object(runner.Session, "hal_pid", return_value=7),
            mock.patch.object(runner.time, "sleep"),
        ):
            return runner.row_b13(session)

    def test_the_view_of_the_guests_power(self) -> None:
        view = runner.parse_suspend_view("  mWakefulness=Asleep\n", "3\n", "100.5 90.0\n")
        self.assertEqual((view.wakefulness, view.suspends, view.uptime), ("Asleep", 3, "100.5"))
        nothing = runner.parse_suspend_view("", "", "")
        self.assertEqual(
            (nothing.wakefulness, nothing.suspends, nothing.uptime), (None, None, None)
        )
        self.assertIn("suspends n/a", nothing.describe())

    def test_a_suspend_is_a_counted_one_while_the_guest_was_asleep(self) -> None:
        awake = runner.SuspendView("Awake", 2, "1")
        self.assertIsNone(runner.suspend_unmet(awake, runner.SuspendView("Asleep", 3, "2")))
        self.assertIn("no time", runner.suspend_unmet(awake, runner.SuspendView("Asleep", 2, "2")))
        self.assertIn(
            "never fell asleep", runner.suspend_unmet(awake, runner.SuspendView("Awake", 3, "2"))
        )
        self.assertIn(
            "suspend_stats",
            runner.suspend_unmet(
                runner.SuspendView("Awake", None, "1"), runner.SuspendView("Asleep", None, "2")
            ),
        )

    def test_values_that_arrived_with_the_screen_off_do_not_pass_the_row(self) -> None:
        # The guest took thirty values while its screen was off and none after it came back.
        guest = B13Guest(("2", "3"), while_off=30, after_resume=False)
        with self.assertRaisesRegex(runner.Failure, "notifications after the screen came back"):
            self.run_row(guest)

    def test_a_guest_that_does_not_suspend_is_not_run_whatever_else_holds(self) -> None:
        for texts in (("", ""), ("2", "2")):
            guest = B13Guest(texts, while_off=30, after_resume=True)
            with self.assertRaises(runner.NotRun) as raised:
                self.run_row(guest)
            self.assertIn("suspend", str(raised.exception))
            # The reason says why the guest cannot suspend in this run, and what else was seen.
            self.assertIn("cannot autosuspend while an adb host is attached", str(raised.exception))
            self.assertIn("sys.kernarium.adb.host_connected=1", str(raised.exception))
            self.assertIn("notifications after the screen came back", str(raised.exception))

    def test_a_suspend_and_values_after_the_resume_pass(self) -> None:
        guest = B13Guest(("2", "3"), while_off=30, after_resume=True)
        detail = self.run_row(guest)
        self.assertIn("notifications after the screen came back", detail)
        self.assertIn("suspends 3", detail)

    def test_missing_pids_do_not_compare_equal(self) -> None:
        guest = B13Guest(("2", "3"), while_off=30, after_resume=True)
        guest.pids = {}
        with self.assertRaisesRegex(runner.Failure, "no pid to compare"):
            self.run_row(guest)


# What `uiautomator dump` writes of a screen (the shell prints the command's own line first, then the file).
SETTINGS = "com.android.settings"
DUMP_HEADER = "UI hierchary dumped to: /data/local/tmp/bluetooth-surfaces.xml\n"


def dump_of(
    texts: list[str], package: str = SETTINGS, descriptions: list[str] | None = None
) -> str:
    """A dump of one window: a frame, then a node for each text and each description."""
    nodes = "".join(
        f'<node index="{index}" text="{text}" resource-id="android:id/title" class="android.widget.TextView" '
        f'package="{package}" content-desc="" checkable="false" clickable="false" bounds="[0,0][10,10]" />'
        for index, text in enumerate(texts)
    )
    nodes += "".join(
        f'<node index="{index}" text="" resource-id="" class="android.view.View" package="{package}" '
        f'content-desc="{text}" clickable="true" bounds="[0,0][10,10]" />'
        for index, text in enumerate(descriptions or [])
    )
    return (
        DUMP_HEADER
        + "<?xml version='1.0' encoding='UTF-8' standalone='yes' ?><hierarchy rotation=\"0\">"
        f'<node index="0" text="" resource-id="" class="android.widget.FrameLayout" package="{package}" '
        f'content-desc="" bounds="[0,0][1080,2400]">{nodes}</node></hierarchy>'
    )


# Connected devices as a guest with Bluetooth that omits the row shows it, and as one that still offers the row does.
CONNECTED_DEVICES = [
    "Connected devices",
    "Connection preferences",
    "Bluetooth, Android Auto",
    "Cast",
]
CONNECTED_DEVICES_WITH_ROW = [
    "Connected devices",
    "Pair new device",
    "Connection preferences",
    "Bluetooth, Android Auto",
]
BLUETOOTH_PAGE = ["Bluetooth", "Use Bluetooth", "Device name", "Bluetooth is on"]
BLUETOOTH_PAGE_WITH_ROW = ["Bluetooth", "Use Bluetooth", "Pair new device", "Device name"]
LAUNCHER = ["Phone", "Messages", "Chrome", "Camera"]
CRASH_DIALOG = ["Settings keeps stopping", "App info", "Close app"]


class UiDumpTests(unittest.TestCase):
    def test_the_nodes_of_a_dump_with_the_shells_own_line_before_it(self) -> None:
        nodes = runner.parse_ui_dump(
            dump_of(["Connected devices", "Cast"], descriptions=["Navigate up"])
        )
        self.assertEqual(
            [
                (node.package, node.text, node.description)
                for node in nodes
                if node.text or node.description
            ],
            [
                (SETTINGS, "Connected devices", ""),
                (SETTINGS, "Cast", ""),
                (SETTINGS, "", "Navigate up"),
            ],
        )

    def test_output_that_is_not_a_dump_is_a_failure_and_never_an_empty_page(self) -> None:
        for output in (
            "",
            "ERROR: could not get idle state.\n",
            "uiautomator: not found\n",
            '<?xml version=\'1.0\' ?><hierarchy rotation="0"><node text="x"',
            "<?xml version='1.0' ?><html></html>",
        ):
            with self.assertRaises(runner.Failure, msg=output):
                runner.parse_ui_dump(output)

    def test_a_page_that_offers_the_pairing_row_is_found_in_text_or_description(self) -> None:
        for texts, descriptions in (
            (CONNECTED_DEVICES_WITH_ROW, None),
            (BLUETOOTH_PAGE_WITH_ROW, None),
            (CONNECTED_DEVICES, ["Pair new device"]),
            (["  pair   NEW device "], None),
        ):
            nodes = runner.parse_ui_dump(dump_of(texts, descriptions=descriptions))
            self.assertTrue(runner.pairing_entries(nodes), msg=(texts, descriptions))

    def test_a_page_without_the_row_offers_none_whatever_else_it_says_of_pairing(self) -> None:
        for texts in (
            CONNECTED_DEVICES,
            BLUETOOTH_PAGE,
            [
                "Bluetooth is off. Turn it on to pair new devices",
                "Pair new devices",
                "New device pairing",
                "Pair",
            ],
        ):
            self.assertEqual(
                runner.pairing_entries(runner.parse_ui_dump(dump_of(texts))), [], msg=texts
            )

    def test_a_page_rendered_when_settings_shows_more_than_a_title(self) -> None:
        for texts in (CONNECTED_DEVICES, BLUETOOTH_PAGE, CONNECTED_DEVICES_WITH_ROW):
            self.assertIsNone(runner.render_problem(runner.parse_ui_dump(dump_of(texts))))
        nodes = runner.parse_ui_dump(
            dump_of(["Bluetooth", "Use Bluetooth", "  "], descriptions=["Navigate up"])
        )
        self.assertIsNone(runner.render_problem(nodes))

    def test_a_dump_that_is_not_a_rendered_settings_page_is_named(self) -> None:
        empty = runner.parse_ui_dump("<?xml version='1.0' ?><hierarchy rotation=\"0\" />")
        self.assertEqual(empty, [])
        self.assertIn("no node", runner.render_problem(empty))
        self.assertIn(
            "1 text", runner.render_problem(runner.parse_ui_dump(dump_of(["Connected devices"])))
        )
        self.assertIn("0 text", runner.render_problem(runner.parse_ui_dump(dump_of(["", " "]))))
        self.assertIn(
            "com.google.android.apps.nexuslauncher",
            runner.render_problem(
                runner.parse_ui_dump(dump_of(LAUNCHER, "com.google.android.apps.nexuslauncher"))
            ),
        )
        self.assertIn(
            "android", runner.render_problem(runner.parse_ui_dump(dump_of(CRASH_DIALOG, "android")))
        )
        # The same words twice are one text.
        self.assertIn(
            "1 text",
            runner.render_problem(
                runner.parse_ui_dump(dump_of(["Bluetooth", "Bluetooth", "bluetooth"]))
            ),
        )

    def test_the_start_of_an_activity_that_did_not_start_is_a_refusal(self) -> None:
        self.assertIn(
            "unable to resolve",
            runner.start_refusal(
                "Error: Activity not started, unable to resolve Intent { act=android.settings.BLUETOOTH_SETTINGS }"
            ),
        )
        self.assertIn(
            "does not exist",
            runner.start_refusal(
                "Starting: Intent { cmp=com.android.settings/.X }\nError type 3\nError: Activity class {com.android.settings/X} does not exist."
            ),
        )
        self.assertIsNone(
            runner.start_refusal("Starting: Intent { act=android.settings.BLUETOOTH_SETTINGS }\n")
        )
        self.assertIsNone(
            runner.start_refusal(
                "Starting: Intent { cmp=com.android.settings/.Settings$ErrorReportActivity }\n"
                "Warning: Activity not started, its current task has been brought to the front\n"
            )
        )

    def test_the_pages_of_the_row_are_the_patchs_and_the_title_is_the_stock_english_one(
        self,
    ) -> None:
        patch = (
            REPOSITORY / "android/lineage-24/patches/projects/p0009/series/"
            "Settings-omit-unavailable-Bluetooth-controls.patch"
        ).read_text()
        for page, start in runner.SETTINGS_PAGES:
            for name in re.findall(r"Settings\$\w+", start):
                self.assertIn(name, patch, msg=page)
        self.assertEqual(runner.PAIRING_ENTRY, "Pair new device")
        self.assertIn(
            '"Pair new device" rows',
            (REPOSITORY / "android/lineage-24/README.md").read_text().replace("\n", " "),
        )
        # The three pages are what a boot with Bluetooth enables, and the intent is the first page's.
        self.assertEqual(
            [page for page, _ in runner.SETTINGS_PAGES][1:], ["Connected devices", "Bluetooth"]
        )
        self.assertIn("android.settings.BLUETOOTH_SETTINGS", runner.SETTINGS_PAGES[0][1])


class SurfaceGuest(FakeGuest):
    """A guest whose Settings starts the pages of a table: each page's dumps are those the platform would give, in turn
    (a string is a dump, an `Exception` is a command that failed)."""

    def __init__(
        self,
        bluetooth: bool,
        pages: dict[str, list[str]],
        locale: str = "en-US",
        absent: tuple[str, ...] = (),
    ) -> None:
        super().__init__(states=[app_state()])
        self.bluetooth = bluetooth
        self.pages = {key: list(value) for key, value in pages.items()}
        self.locale = locale
        self.absent = absent
        self.current = ""
        self.commands: list[str] = []
        self.pids = {"com.android.systemui": 700}
        self.dumps_taken: dict[str, int] = {}

    def adb_run(self, *arguments: str, timeout: float = 0):
        command = arguments[-1]
        self.commands.append(command)
        if command.startswith("am start -a "):
            key = "intent"
        elif command.startswith("am start -n 'com.android.settings/"):
            key = (
                "Connected devices"
                if "ConnectedDeviceDashboardActivity" in command
                else "Bluetooth"
            )
        else:
            return subprocess.CompletedProcess(arguments, 0, "Starting: Intent { }\n", "")
        if key in self.absent or (key == "intent" and "intent" not in self.pages):
            text = (
                "Error: Activity not started, unable to resolve Intent { act=android.settings.BLUETOOTH_SETTINGS }"
                if key == "intent"
                else "Error type 3\nError: Activity class {x} does not exist."
            )
            return subprocess.CompletedProcess(arguments, 0, text, "")
        self.current = key
        return subprocess.CompletedProcess(arguments, 0, "Starting: Intent { }\n", "")

    def shell(self, command: str, timeout: float = 0) -> str:
        self.commands.append(command)
        if command == "dumpsys window":
            return f"  mCurrentFocus=Window{{abc u0 {SETTINGS}/{SETTINGS}.Settings$Page}}\n"
        return super().shell(command, timeout)

    def try_shell(self, command: str, timeout: float = 0) -> str:
        self.commands.append(command)
        if command.startswith("getprop persist.sys.locale"):
            return self.locale + "\n"
        if command.startswith("getprop"):
            return ""
        if "uiautomator dump" in command:
            taken = self.dumps_taken.get(self.current, 0)
            self.dumps_taken[self.current] = taken + 1
            queue = self.pages[self.current]
            item = queue[min(taken, len(queue) - 1)]
            if isinstance(item, Exception):
                raise item
            return item
        return super().try_shell(command, timeout)


def surface_row(guest: SurfaceGuest) -> str:
    session = make_session(guest)
    with mock.patch.object(runner.time, "sleep", lambda seconds: None):
        return runner.surfaces(session)


GOOD_PAGES = {
    "intent": [dump_of(CONNECTED_DEVICES)],
    "Connected devices": [dump_of(CONNECTED_DEVICES)],
    "Bluetooth": [dump_of(BLUETOOTH_PAGE)],
}


class SurfaceRowTests(unittest.TestCase):
    def test_the_pages_of_a_guest_with_bluetooth_render_and_offer_no_pairing_row(self) -> None:
        guest = SurfaceGuest(True, GOOD_PAGES)
        detail = surface_row(guest)
        for words in (
            "English guest (en-US)",
            "the Bluetooth settings intent",
            "Connected devices (",
            "Bluetooth (",
            "shows 4 texts and no 'Pair new device' row",
            "quick settings expanded",
            "System UI pid 700",
        ):
            self.assertIn(words, detail)
        # Each page is opened in a Settings process of its own, and each is dumped once when the dump is good.
        self.assertEqual(
            sum(
                command.startswith("am force-stop com.android.settings")
                for command in guest.commands
            ),
            3,
        )
        self.assertEqual(guest.dumps_taken, {"intent": 1, "Connected devices": 1, "Bluetooth": 1})

    def test_the_row_fails_where_the_controller_offers_the_pairing_row(self) -> None:
        # What a guest with Bluetooth shows when the Settings change is not in its image: the row is on the page.
        for page, with_row in (
            ("Connected devices", CONNECTED_DEVICES_WITH_ROW),
            ("Bluetooth", BLUETOOTH_PAGE_WITH_ROW),
            ("intent", CONNECTED_DEVICES_WITH_ROW),
        ):
            pages = {**GOOD_PAGES, page: [dump_of(with_row)]}
            name = "the Bluetooth settings intent" if page == "intent" else page
            with self.assertRaisesRegex(
                runner.Failure, rf"{name} offers the row 'Pair new device'"
            ):
                surface_row(SurfaceGuest(True, pages))

    def test_a_row_seen_in_the_first_dump_is_not_cured_by_a_second(self) -> None:
        pages = {
            **GOOD_PAGES,
            "Connected devices": [dump_of(CONNECTED_DEVICES_WITH_ROW), dump_of(CONNECTED_DEVICES)],
        }
        guest = SurfaceGuest(True, pages)
        with self.assertRaisesRegex(runner.Failure, "offers the row"):
            surface_row(guest)
        self.assertEqual(guest.dumps_taken["Connected devices"], 1)

    def test_a_missing_or_empty_dump_is_a_failure_after_one_retry(self) -> None:
        for bad in (
            DUMP_HEADER,
            "ERROR: could not get idle state.\n",
            "",
            "<?xml version='1.0' ?><hierarchy rotation=\"0\" />",
            dump_of(["Connected devices"]),
            dump_of(LAUNCHER, "com.google.android.apps.nexuslauncher"),
            dump_of(CRASH_DIALOG, "android"),
        ):
            guest = SurfaceGuest(True, {**GOOD_PAGES, "Connected devices": [bad]})
            with self.assertRaisesRegex(runner.Failure, "Connected devices did not render"):
                surface_row(guest)
            self.assertEqual(
                guest.dumps_taken["Connected devices"], runner.UI_DUMP_ATTEMPTS, msg=bad
            )
        self.assertEqual(runner.UI_DUMP_ATTEMPTS, 2)

    def test_a_dump_the_platform_refused_once_is_taken_again(self) -> None:
        for first in ("ERROR: could not get idle state.\n", dump_of(["Connected devices"])):
            pages = {**GOOD_PAGES, "Connected devices": [first, dump_of(CONNECTED_DEVICES)]}
            guest = SurfaceGuest(True, pages)
            self.assertIn("Connected devices (", surface_row(guest))
            self.assertEqual(guest.dumps_taken["Connected devices"], 2)

    def test_a_dump_that_never_ends_is_a_failure_of_the_row(self) -> None:
        pages = {**GOOD_PAGES, "Bluetooth": [subprocess.TimeoutExpired("uiautomator", 60)]}
        with self.assertRaises(subprocess.TimeoutExpired):
            surface_row(SurfaceGuest(True, pages))
        output = io.StringIO()
        with (
            contextlib.redirect_stdout(output),
            mock.patch.object(runner.time, "sleep", lambda seconds: None),
        ):
            rows = runner.run_rows(
                make_session(SurfaceGuest(True, pages)), (("B11", runner.row_b11),), None
            )
        self.assertEqual([(row.name, row.status) for row in rows], [("B11", "failed")])

    def test_a_page_the_platform_has_nothing_to_start_fails_on_a_guest_with_bluetooth(self) -> None:
        for page, name in (
            ("Connected devices", "Connected devices"),
            ("Bluetooth", "Bluetooth"),
            ("intent", "the Bluetooth"),
        ):
            guest = SurfaceGuest(True, GOOD_PAGES, absent=(page,))
            with self.assertRaisesRegex(runner.Failure, rf"Settings has no {name}"):
                surface_row(guest)

    def test_a_guest_that_does_not_speak_english_cannot_be_judged(self) -> None:
        for locale in ("de-DE", "zh-CN", ""):
            with self.assertRaisesRegex(runner.Failure, "English title"):
                surface_row(SurfaceGuest(True, GOOD_PAGES, locale=locale))
        self.assertIn(
            "English guest (en-GB)", surface_row(SurfaceGuest(True, GOOD_PAGES, locale="en-GB"))
        )

    def test_a_guest_without_bluetooth_has_no_page_and_nothing_is_dumped(self) -> None:
        guest = SurfaceGuest(False, {"Connected devices": [], "Bluetooth": []})
        detail = surface_row(guest)
        self.assertIn("no Bluetooth page in Settings", detail)
        self.assertEqual(guest.dumps_taken, {})
        self.assertFalse(any("Settings$" in command for command in guest.commands))
        # The same guest says nothing of the language: there is no title to judge.
        self.assertFalse(any(command.startswith("getprop") for command in guest.commands))

    def test_a_guest_without_bluetooth_whose_page_opens_is_judged_for_the_row_too(self) -> None:
        guest = SurfaceGuest(False, {"intent": [dump_of(CONNECTED_DEVICES)]})
        self.assertIn("shows 4 texts and no 'Pair new device' row", surface_row(guest))
        with self.assertRaisesRegex(runner.Failure, "offers the row"):
            surface_row(SurfaceGuest(False, {"intent": [dump_of(CONNECTED_DEVICES_WITH_ROW)]}))

    def test_the_old_checks_still_hold(self) -> None:
        fatal = SurfaceGuest(True, GOOD_PAGES)
        fatal.log = (
            LOG_HEADER + "11-27 20:00:00.000  500  500 E AndroidRuntime: FATAL EXCEPTION: main\n"
            "11-27 20:00:00.001  500  500 E AndroidRuntime: Process: com.android.settings, PID: 500\n"
        )
        with self.assertRaisesRegex(runner.Failure, "fatal lines"):
            surface_row(fatal)
        restarted = SurfaceGuest(True, GOOD_PAGES)
        seen = iter([700, 701])
        restarted.pid_of = lambda name: next(seen)  # type: ignore[method-assign]
        with self.assertRaisesRegex(runner.Failure, "System UI restarted"):
            surface_row(restarted)


if __name__ == "__main__":
    unittest.main()
