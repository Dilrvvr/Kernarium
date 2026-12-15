#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify an Android release's Bluetooth Low Energy support against the package's scripted peripherals.

The guest is the release on a fresh data disk, started with the macOS launcher and, for the ``on`` boots,
``androidboot.kernarium.bluetooth=1`` and ``--vsock-forward=127.0.0.1:0-5561``: the forward reaches the guest HAL's
stream, where the runner starts ``andarium-bluetooth-probe`` (the package's real HCI controller and bridge over a
scripted radio) with a peers file: a heart-rate notifier at 10 Hz, a box with a 300-byte readable value, a write, a
write without response with back-pressure every 8 writes, an indicating characteristic, a 0x2901 descriptor and an
encrypted characteristic, a second box whose MTU stays 23 (the long read), and a non-connectable beacon with service
data and manufacturer data. The stack is the guest's own: the probe application
(tests/integration/android/bluetooth, --probe-apk) uses its BluetoothLeScanner and BluetoothGatt.

The rows, each reported on its own so that one boot shows every difference (the numbers are the design's):

- B1 (``--mode absent``): a boot without the argument has no Bluetooth: no feature, no HAL process, no
  ``bluetooth_manager``, no adapter;
- B2 the adapter is STATE_ON within 60 s of boot completed, the stack logs no fatal, the probe saw no unknown opcode;
- B3 a scan sees every peripheral with its exact name, UUIDs, service data, manufacturer data and transmit power,
  at a static random address that is the same on a second scan;
- B4 GATT: connect, MTU, the discovered tree and its handle order, short and long reads, writes, 200 writes without
  response in order, a reliable write, descriptors, 50 notifications, indications, service changed and rediscovery,
  the remote RSSI;
- B5 createBond goes through BONDING to NONE, and the controller refused pairing;
- B6 a peripheral that goes away and returns is connected again by autoConnect;
- B7 classic discovery finishes within 20 s and lists the connectable peripherals, and a BR/EDR connect fails
  cleanly;
- B8 Bluetooth off and on ten times: the stream's CLOSED and OPEN are seen and nothing crashes;
- B9 the HAL killed (needs a userdebug image: not run on a user build);
- B10 the probe drops the stream: Bluetooth is back on after the reconnect;
- B11 Settings and the Quick Settings Bluetooth surfaces open on both boots (``on`` and ``absent``) without a
  crash, and the Settings pages of a guest with Bluetooth (the Bluetooth settings intent, Connected devices and
  Bluetooth) render and offer no "Pair new device" row: the controller refuses pairing, so the row has nothing to
  offer. Each page is judged on its ``uiautomator dump`` (an empty or missing dump is a failure) in English;
- B12 (``--mode memory``) the guest's cost: the property absent against present, three boots each, at boot completed
  plus 60 s idle with the adapter on and again during a 60 s scan;
- B13 the guest autosuspends (screen off, no wakelock) with a subscription held and resumes: values arrive after
  the resume and Bluetooth does not restart. A guest whose kernel does not count a suspend in that time is reported
  not run, never passed.

A reading that is missing or unreadable is never a success, a zero or an absence: the row fails (or, for B13, is not
run), and a selected row that gave no result fails the run.

Every wait has a deadline. The guest's launcher and the probe are stopped through their own processes on any exit, and
the guest is reached through the shared adb server, always named with ``-s``.

The runner is opt-in: it needs the macos-android17 executable, an installed release that carries the HAL, an adb client,
the probe APK and the probe executable (built with ``swift build --product andarium-bluetooth-probe`` in
Andarium/AndariumCore when --probe-binary is not given).
usage: run_android_bluetooth.py --emulator uml-darwin-android17 --release DIR --probe-apk AndariumBluetoothProbe.apk
       [--mode on|absent|memory] [--rows B2,B3] [--log-dir DIR]
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import contextlib
import importlib.util
import json
import os
import pathlib
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import uuid as uuid_module
import xml.etree.ElementTree as xml_tree
from collections.abc import Callable, Iterator
from dataclasses import dataclass, field

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
import slot_ports  # noqa: E402

SPEC = importlib.util.spec_from_file_location(
    "boot_android", REPOSITORY / "tools" / "boot_android.py"
)
assert SPEC is not None and SPEC.loader is not None
boot_android = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(boot_android)

DEFAULT_ADB_PORT = 5589
FORWARD = re.compile(r"vsock forward (\S+):(\d+) -> guest port (\d+)")
HAL_PORT = 5561
FORWARD_SECONDS = 60
COMMAND_SECONDS = 120
SETTLE_SECONDS = 20
PROBE_SECONDS = 30
ADAPTER_ON_SECONDS = 60
EVENT_SECONDS = 30
SCAN_SECONDS = 12
#: Android refuses an app a sixth scan start within 30 s (SCAN_FAILED_SCANNING_TOO_FREQUENTLY).
SCAN_STARTS = 5
SCAN_WINDOW_SECONDS = 30
NOTIFY_SECONDS = 40
DISCOVERY_SECONDS = 20
RECONNECT_SECONDS = 90
STATE_SECONDS = 60
BURST_SECONDS = 60
CLASSIC_SECONDS = 60
CYCLES = 10
BURST_COUNT = 200
NOTIFICATIONS = 50
IDLE_SECONDS = 60
MEMORY_SCAN_SECONDS = 60
SUSPEND_SECONDS = 45
#: The guest confirms an indication within this time, or the bridge ends the link (BluetoothLimits.indicationConfirmation).
INDICATION_CONFIRMATION_SECONDS = 30

PROBE_PACKAGE = "org.example.andarium.bluetoothprobe"
PROBE_ACTIVITY = f"{PROBE_PACKAGE}/.BluetoothActivity"
PROBE_FOCUS = f"{PROBE_PACKAGE}/{PROBE_PACKAGE}.BluetoothActivity"
PROBE_ACTION = f"{PROBE_PACKAGE}.COMMAND"
PROBE_PERMISSIONS = (
    "android.permission.BLUETOOTH_SCAN",
    "android.permission.BLUETOOTH_CONNECT",
    "android.permission.ACCESS_FINE_LOCATION",
)
SETTINGS_PACKAGE = "com.android.settings"
#: The title of the pairing row of Settings' Bluetooth page (the string `bluetooth_pairing_pref_title`) and of its
#: Connected devices page, in English. The runner has no way to read a string of the Settings package by its name from a
#: guest, so row B11 judges these words and requires an English guest.
PAIRING_ENTRY = "Pair new device"
#: The pages of the row, each started in a fresh Settings process: the intent the Bluetooth surfaces were opened by,
#: and the two components of the pages the boot with Bluetooth enables (the activities' names are the patch's).
SETTINGS_PAGES = (
    ("the Bluetooth settings intent", "-a android.settings.BLUETOOTH_SETTINGS"),
    (
        "Connected devices",
        f"-n '{SETTINGS_PACKAGE}/{SETTINGS_PACKAGE}.Settings$ConnectedDeviceDashboardActivity'",
    ),
    (
        "Bluetooth",
        f"-n '{SETTINGS_PACKAGE}/{SETTINGS_PACKAGE}.Settings$BluetoothDashboardActivity'",
    ),
)
UI_DUMP_PATH = "/data/local/tmp/bluetooth-surfaces.xml"
#: A dump is taken twice at most: the platform answers that it has no idle state while a page still animates.
UI_DUMP_ATTEMPTS = 2
UI_DUMP_GAP_SECONDS = 4
UI_DUMP_SECONDS = 60
PAGE_SETTLE_SECONDS = 3
#: A page of Settings that rendered shows more than its title.
PAGE_TEXTS = 3
HAL_NAME = "android.hardware.bluetooth-service.andarium"
BLUETOOTH_ARGUMENT = "androidboot.kernarium.bluetooth=1"
BLUETOOTH_PROCESS = "com.android.bluetooth"
BASE_UUID_SUFFIX = "-0000-1000-8000-00805f9b34fb"
STATE_OFF, STATE_TURNING_ON, STATE_ON, STATE_TURNING_OFF = 10, 11, 12, 13
BOND_NONE, BOND_BONDING = 10, 11
GATT_SERVICE = "1801"
SERVICE_CHANGED = "2a05"
STATE_CONNECTED = 2
GATT_SUCCESS = 0
# The classic address of a device that is not there, for the BR/EDR connect.
CLASSIC_ADDRESS = "11:22:33:44:55:66"


class Failure(RuntimeError):
    pass


class PageAbsent(Failure):
    """A Settings page the platform has nothing to start for."""


def long_uuid(short: str) -> str:
    """The text of a UUID given as four hexadecimal digits or in full."""
    return f"0000{short.lower()}{BASE_UUID_SUFFIX}" if len(short) == 4 else short.lower()


# ---- The peripherals of the run: what the probe is told to serve, and what a guest must see of each.


@dataclass(frozen=True)
class Characteristic:
    uuid: str
    properties: int
    value: bytes = b""
    descriptors: tuple[str, ...] = ()


@dataclass(frozen=True)
class Peripheral:
    kind: str
    name: str
    connectable: bool
    flags: int
    service: str
    characteristics: tuple[Characteristic, ...] = ()
    max_write: int | None = None


BOX_SERVICE = "6b6f7800" + BASE_UUID_SUFFIX


def box_uuid(number: int) -> str:
    return f"6b6f78{number:02x}" + BASE_UUID_SUFFIX


HEART_RATE = long_uuid("180d")
HEART_RATE_MEASUREMENT = long_uuid("2a37")
CCCD = long_uuid("2902")
USER_DESCRIPTION = long_uuid("2901")
BOX_CHARACTERISTICS = (
    Characteristic(box_uuid(1), 0x02, bytes(i & 0xFF for i in range(300))),
    Characteristic(box_uuid(2), 0x0A, bytes([1, 2, 3])),
    Characteristic(box_uuid(3), 0x04),
    Characteristic(box_uuid(4), 0x22, bytes([9]), (CCCD,)),
    Characteristic(box_uuid(5), 0x02, bytes([7]), (USER_DESCRIPTION,)),
    Characteristic(box_uuid(6), 0x0A, bytes([5])),
)
PERIPHERALS = (
    Peripheral(
        "heart-rate",
        "Heart",
        True,
        0x06,
        HEART_RATE,
        (Characteristic(HEART_RATE_MEASUREMENT, 0x10, bytes([0, 60]), (CCCD,)),),
    ),
    Peripheral("box", "Box", True, 0x06, BOX_SERVICE, BOX_CHARACTERISTICS),
    # The same box with a radio that writes 20 bytes at most: the guest's MTU is 23 and a 300-byte value is read in blobs.
    Peripheral("box", "Small", True, 0x06, BOX_SERVICE, BOX_CHARACTERISTICS, max_write=20),
    Peripheral("beacon", "Beacon", False, 0x04, ""),
)
BEACON_SERVICE_DATA = {long_uuid("feaa"): "100001"}
BEACON_MANUFACTURER = {"65535": "010203"}
BEACON_TX_POWER = -12


def peripheral_named(name: str) -> Peripheral:
    return next(item for item in PERIPHERALS if item.name == name)


def peers_file_text() -> str:
    entries = []
    for item in PERIPHERALS:
        entry: dict = {"kind": item.kind, "name": item.name}
        if item.max_write is not None:
            entry["maxWrite"] = item.max_write
        entries.append(entry)
    return json.dumps({"peers": entries}, indent=2) + "\n"


def expected_scan_record(item: Peripheral) -> bytes:
    """The advertising data the bridge makes of a peripheral's advertisement (design B5: flags, the service list, transmit
    power, service data, manufacturer data, the name), as bytes without the zero padding Android adds."""

    def field_of(kind: int, body: bytes) -> bytes:
        return bytes([len(body) + 1, kind]) + body

    data = field_of(0x01, bytes([item.flags]))
    if item.kind == "heart-rate":
        data += field_of(0x03, (0x180D).to_bytes(2, "little"))
    elif item.kind == "box":
        data += field_of(0x05, (0x6B6F7800).to_bytes(4, "little"))
    elif item.kind == "beacon":
        data += field_of(0x0A, bytes([BEACON_TX_POWER & 0xFF]))
        data += field_of(0x16, (0xFEAA).to_bytes(2, "little") + bytes.fromhex("100001"))
        data += field_of(0xFF, (0xFFFF).to_bytes(2, "little") + bytes.fromhex("010203"))
    return data + field_of(0x09, item.name.encode())


def scan_record_problems(item: Peripheral, peer: dict) -> list[str]:
    """What a scan result of the app says against what the peripheral advertises."""
    problems = []
    if peer.get("localName") != item.name:
        problems.append(f"name {peer.get('localName')!r}, not {item.name!r}")
    if bool(peer.get("connectable")) != item.connectable:
        problems.append(f"connectable {peer.get('connectable')}, not {item.connectable}")
    if peer.get("flags") != item.flags:
        problems.append(f"flags {peer.get('flags')}, not {item.flags}")
    wanted_uuids = [item.service] if item.service else []
    if [text.lower() for text in peer.get("serviceUuids", [])] != wanted_uuids:
        problems.append(f"service UUIDs {peer.get('serviceUuids')}, not {wanted_uuids}")
    if item.kind == "beacon":
        if {k.lower(): v for k, v in peer.get("serviceData", {}).items()} != BEACON_SERVICE_DATA:
            problems.append(f"service data {peer.get('serviceData')}")
        if peer.get("manufacturer") != BEACON_MANUFACTURER:
            problems.append(f"manufacturer data {peer.get('manufacturer')}")
        if peer.get("txPower") != BEACON_TX_POWER:
            problems.append(f"transmit power {peer.get('txPower')}, not {BEACON_TX_POWER}")
    elif peer.get("serviceData") or peer.get("manufacturer"):
        problems.append(
            f"service or manufacturer data {peer.get('serviceData')} {peer.get('manufacturer')}"
        )
    raw = bytes.fromhex(peer.get("raw", "")).rstrip(b"\0")
    if raw != expected_scan_record(item):
        problems.append(f"record {raw.hex()}, not {expected_scan_record(item).hex()}")
    return problems


# ---- The attribute table the bridge builds (design B9), as the guest's stack sees it.


@dataclass
class ExpectedService:
    uuid: str
    start: int
    characteristics: list[
        tuple[str, int, int, int, list[str]]
    ]  # uuid, properties, declaration, value, descriptors


def expected_tree(item: Peripheral) -> list[ExpectedService]:
    """The services of a peripheral with their handles: the two synthetic services first, then the peripheral's from
    0x0a; a characteristic that notifies or indicates has a Client Characteristic Configuration, listed or added."""
    services = [
        ExpectedService(
            long_uuid("1800"),
            0x01,
            [(long_uuid("2a00"), 0x02, 0x02, 0x03, []), (long_uuid("2a01"), 0x02, 0x04, 0x05, [])],
        ),
        ExpectedService(long_uuid("1801"), 0x06, [(long_uuid("2a05"), 0x20, 0x07, 0x08, [CCCD])]),
    ]
    if item.service:
        handle = 0x0A
        service = ExpectedService(item.service, handle, [])
        handle += 1
        for characteristic in item.characteristics:
            descriptors = list(characteristic.descriptors)
            if characteristic.properties & 0x30 and CCCD not in descriptors:
                descriptors.append(CCCD)
            service.characteristics.append(
                (characteristic.uuid, characteristic.properties, handle, handle + 1, descriptors)
            )
            handle += 2 + len(descriptors)
        services.append(service)
    return services


def tree_problems(item: Peripheral, tree: list[dict]) -> list[str]:
    """The app's list of services against the model: the services in order, their characteristics with properties,
    and the descriptors. The instance numbers must follow the model, either as the characteristic's declaration
    handle or as its value handle (one convention for all of them)."""
    problems = []
    wanted = expected_tree(item)
    if [service["uuid"].lower() for service in tree] != [service.uuid for service in wanted]:
        return [
            f"services {[service['uuid'] for service in tree]}, not {[service.uuid for service in wanted]}"
        ]
    conventions = {"declaration": True, "value": True}
    for have, want in zip(tree, wanted):
        if have["instance"] != want.start:
            problems.append(f"service {want.uuid} starts at {have['instance']}, not {want.start}")
        if [entry["uuid"].lower() for entry in have["characteristics"]] != [
            entry[0] for entry in want.characteristics
        ]:
            problems.append(
                f"service {want.uuid} has characteristics {[e['uuid'] for e in have['characteristics']]}"
            )
            continue
        for entry, (uuid, properties, declaration, value, descriptors) in zip(
            have["characteristics"], want.characteristics
        ):
            if entry["properties"] != properties:
                problems.append(f"{uuid} properties {entry['properties']:#x}, not {properties:#x}")
            if [d.lower() for d in entry["descriptors"]] != descriptors:
                problems.append(f"{uuid} descriptors {entry['descriptors']}, not {descriptors}")
            conventions["declaration"] &= entry["instance"] == declaration
            conventions["value"] &= entry["instance"] == value
    if not any(conventions.values()):
        problems.append(
            "the characteristics' instance numbers follow neither the declaration handles nor the value handles of the model"
        )
    return problems


# ---- Readers of what the guest and the probe print. The tooling test feeds them text in the same layout.


@dataclass
class ProbeStatus:
    commands: int = 0
    violations: int = 0
    unknown_opcodes: int = 0
    advertisements: int = 0
    att_requests: int = 0
    notifications: int = 0
    indications: int = 0
    pairing_refused: int = 0
    links: int = 0
    stream_opens: int = 0
    unknown_list: list[str] = field(default_factory=list)
    opcodes: list[str] = field(default_factory=list)


STATUS_FIELDS = {
    "commands": "commands",
    "violations": "violations",
    "unknown-opcodes": "unknown_opcodes",
    "advertisements": "advertisements",
    "att-requests": "att_requests",
    "notifications": "notifications",
    "indications": "indications",
    "pairing-refused": "pairing_refused",
    "links": "links",
    "stream-opens": "stream_opens",
}


def parse_probe_status(lines: list[str], start: int = 0) -> ProbeStatus | None:
    """The last complete `status` block of the probe's output at or after line `start`, or None."""
    end = None
    for index in range(len(lines) - 1, start - 1, -1):
        if lines[index].strip() == "status end":
            end = index
            break
    if end is None:
        return None
    first = end
    while first > start and not lines[first - 1].startswith("status commands "):
        first -= 1
    first = max(first - 1, start)
    status = ProbeStatus()
    seen: set[str] = set()
    for line in lines[first:end]:
        words = line.split()
        if words[:2] == ["status", "unknown-opcode"] and len(words) == 3:
            status.unknown_list.append(words[2])
        elif words[:2] == ["status", "opcodes"]:
            status.opcodes = words[2:]
        elif words[:2] == ["status", "commands"]:
            for name, value in zip(words[1::2], words[2::2]):
                if name in STATUS_FIELDS and value.isdecimal():
                    setattr(status, STATUS_FIELDS[name], int(value))
                    seen.add(name)
    # A terminator alone, or a block that lacks a counter, is no reading: its zeros would be the counters' own.
    return status if seen == set(STATUS_FIELDS) else None


def parse_probe_addresses(lines: list[str]) -> dict[str, str]:
    """`peer <name> address <text>` lines: the address the guest sees for each scripted peripheral."""
    found = {}
    for line in lines:
        match = re.fullmatch(r"peer (\S+) address ([0-9A-F]{2}(?::[0-9A-F]{2}){5})", line.strip())
        if match:
            found[match[1]] = match[2]
    return found


@dataclass
class RadioWrite:
    peer: str
    with_response: bool
    length: int
    prefix: bytes


def parse_radio_writes(lines: list[str], peer: str | None = None) -> list[RadioWrite]:
    """`radio write <peer> response|command <length> <hex of the first 16 bytes>` lines, in order."""
    writes = []
    for line in lines:
        match = re.fullmatch(
            r"radio write (\S+) (response|command) (\d+) ([0-9a-f]*)(?:\.\.\.)?", line.strip()
        )
        if match and (peer is None or match[1] == peer):
            writes.append(
                RadioWrite(match[1], match[2] == "response", int(match[3]), bytes.fromhex(match[4]))
            )
    return writes


def radio_calls(lines: list[str], kind: str, peer: str | None = None) -> int:
    """How many `radio <kind> <peer>` lines (connect, discover, read, notify on, ...) the probe printed."""
    return sum(
        1
        for line in lines
        if line.startswith(f"radio {kind}") and (peer is None or line.split()[2] == peer)
    )


def guest_controls(lines: list[str]) -> dict[str, int]:
    """`guest control open|closed` lines: how many of each the guest's HAL sent."""
    counts = {"open": 0, "closed": 0}
    for line in lines:
        match = re.fullmatch(r"guest control (open|closed)", line.strip())
        if match:
            counts[match[1]] += 1
    return counts


def parse_probe_state(text: str) -> dict:
    """The probe app's files/state.json."""
    try:
        root = json.loads(text)
        for key in (
            "nonce",
            "now",
            "adapter",
            "scan",
            "peers",
            "discovery",
            "gatt",
            "burst",
            "events",
        ):
            root[key]
        return root
    except (ValueError, KeyError, TypeError) as problem:
        raise Failure(
            f"the probe's state file does not parse: {problem}: {text[:200]!r}"
        ) from problem


def events_of(state: dict, kind: str, since: int = 0) -> list[dict]:
    """The events of one kind after the first `since` of the app's list."""
    return [event for event in state["events"][since:] if event["k"] == kind]


def parse_pid(text: str) -> int | None:
    words = text.split()
    return int(words[0]) if words and words[0].isdecimal() else None


def parse_meminfo_pss(text: str) -> int | None:
    """`dumpsys meminfo PID`: the total PSS in kB, or None when it prints none."""
    found = re.search(r"TOTAL PSS:\s+(\d+)", text)
    return int(found[1]) if found else None


def parse_meminfo_rss(text: str) -> int | None:
    found = re.search(r"TOTAL RSS:\s+(\d+)", text)
    return int(found[1]) if found else None


def parse_proc_meminfo(text: str) -> dict[str, int]:
    """/proc/meminfo: the kB fields by name."""
    return {
        match[1]: int(match[2]) for match in re.finditer(r"^(\w+):\s+(\d+) kB$", text, re.MULTILINE)
    }


def service_registered(text: str) -> bool | None:
    """`service check NAME`: whether the service is registered, or None when the output says neither."""
    if re.search(r"^Service \S+: not found\s*$", text, re.MULTILINE):
        return False
    if re.search(r"^Service \S+: found\s*$", text, re.MULTILINE):
        return True
    return None


def parse_service_check(text: str) -> bool:
    """`service check NAME`: whether the service is registered."""
    return service_registered(text) is True


FATAL = re.compile(r"FATAL EXCEPTION|F/libc|Fatal signal|\bF [^:]*:.*(?:bluetooth|Bluetooth)")
THREADTIME = re.compile(r"^\S+\s+\S+\s+(\d+)\s+\d+\s+[A-Z]\s")


def bluetooth_fatals(log: str) -> list[str]:
    """Lines of a log that say the Bluetooth stack, its HAL or the Settings and SystemUI surfaces ended abnormally: a
    fatal line, with the lines of the same process that follow it, names one of them."""
    lines = log.splitlines()
    found = []
    for index, line in enumerate(lines):
        if not FATAL.search(line):
            continue
        process = THREADTIME.match(line)
        same = [line]
        for follower in lines[index + 1 : index + 9]:
            match = THREADTIME.match(follower)
            if process and (not match or match[1] != process[1]):
                break
            same.append(follower)
        if re.search(
            r"bluetooth|Bluetooth|com\.android\.settings|systemui|andarium", " ".join(same)
        ):
            found.append(line.strip()[:200])
    return found


LOG_BUFFER_HEADER = re.compile(r"^-+ beginning of \w+", re.MULTILINE)


def require_log_buffers(log: str) -> str:
    """`logcat -d` prints a `--------- beginning of ...` line for each buffer it dumps, so a log without one was not read
    (an adb error, an unready logd): its having no fatal line says nothing."""
    if not LOG_BUFFER_HEADER.search(log):
        raise Failure(
            f"logcat printed no buffer header, so the log was not read: {log.strip()[-300:] or 'no output'}"
        )
    return log


def parse_focus(text: str) -> str | None:
    found = re.search(r"mCurrentFocus=Window\{\S+ \S+ ([^\s}]+)\}", text)
    return found[1] if found else None


@dataclass(frozen=True)
class UiNode:
    """What one node of a `uiautomator dump` says: its window's package, its text and its description."""

    package: str
    text: str
    description: str


def parse_ui_dump(output: str) -> list[UiNode]:
    """The nodes of `uiautomator dump` as the shell printed it (the command's own words and then the file). Output with
    no XML, or XML that is not a hierarchy, is a Failure: an empty or missing dump says nothing about a page."""
    start = output.find("<?xml")
    if start < 0:
        start = output.find("<hierarchy")
    if start < 0:
        raise Failure(
            f"uiautomator printed no interface dump: {output.strip()[-200:] or 'no output'}"
        )
    document = output[start:]
    end = document.rfind("</hierarchy>")
    if end >= 0:
        document = document[: end + len("</hierarchy>")]
    try:
        root = xml_tree.fromstring(document)
    except xml_tree.ParseError as error:
        raise Failure(f"the interface dump is not XML: {error}") from error
    if root.tag != "hierarchy":
        raise Failure(f"the interface dump is a <{root.tag}>, not a hierarchy")
    return [
        UiNode(node.get("package", ""), node.get("text", ""), node.get("content-desc", ""))
        for node in root.iter("node")
    ]


def normalized(text: str) -> str:
    return " ".join(text.split()).casefold()


def pairing_entries(nodes: list[UiNode]) -> list[UiNode]:
    """The nodes whose whole text or description is the pairing row's title (the English one)."""
    wanted = normalized(PAIRING_ENTRY)
    return [
        node for node in nodes if wanted in (normalized(node.text), normalized(node.description))
    ]


def render_problem(nodes: list[UiNode]) -> str | None:
    """None when the nodes are a rendered Settings page: a window of the Settings package with more than a title. A dump
    with no node, one of another window (the launcher, a crash dialog) or of a page with nothing on it is not."""
    if not nodes:
        return "the dump has no node"
    settings = [node for node in nodes if node.package == SETTINGS_PACKAGE]
    if not settings:
        shown = sorted({node.package for node in nodes if node.package})
        return f"no Settings window in the dump (it shows {', '.join(shown)[:120] or 'no package'})"
    texts = {
        normalized(value)
        for node in settings
        for value in (node.text, node.description)
        if value.strip()
    }
    if len(texts) < PAGE_TEXTS:
        return f"the Settings window shows {len(texts)} text(s), fewer than {PAGE_TEXTS}"
    return None


def page_texts(nodes: list[UiNode]) -> int:
    return len(
        {
            normalized(value)
            for node in nodes
            if node.package == SETTINGS_PACKAGE
            for value in (node.text, node.description)
            if value.strip()
        }
    )


def start_refusal(output: str) -> str | None:
    """What `am start` said when it did not start the activity (an intent nothing resolves, a class that does not
    exist), or None."""
    found = re.search(r"(?:unable to resolve|does not exist|\bError\b[^\n]*)", output)
    return output.strip()[-200:] if found else None


def selinux_denials(text: str, domain: str = "hal_bluetooth_default") -> list[str]:
    return [
        line.strip()[:240]
        for line in text.splitlines()
        if "avc: denied" in line
        and (f"scontext=u:r:{domain}:" in line or f"tcontext=u:r:{domain}:" in line)
    ]


def parse_manager_state(text: str) -> str | None:
    """`dumpsys bluetooth_manager`: the adapter state it prints first (ON, OFF, BLE_ON, ...), or None."""
    found = re.search(r"^\s*State:\s*([A-Z_]+)\s*$", text, re.MULTILINE)
    return found[1] if found else None


def parse_ps_pid(text: str, name: str) -> int | None:
    """`ps -A -o PID,ARGS`: the pid of the process whose command is `name`."""
    for line in text.splitlines():
        words = line.split()
        if (
            len(words) >= 2
            and words[0].isdecimal()
            and pathlib.PurePosixPath(words[1]).name == name
        ):
            return int(words[0])
    return None


def counter_problems(values: list[str], minimum: int) -> list[str]:
    """The heart-rate notifier's values (hex of two bytes): the last byte counts up by one, modulo 256, from one
    notification to the next, so a gap is a notification lost on the way."""
    problems = []
    if len(values) < minimum:
        problems.append(f"{len(values)} notifications, not {minimum}")
    previous: int | None = None
    for index, text in enumerate(values):
        raw = bytes.fromhex(text)
        if len(raw) != 2 or raw[0] != 0:
            problems.append(f"notification {index} is {text}")
            break
        if previous is not None and raw[1] != (previous + 1) & 0xFF:
            problems.append(f"notification {index} counts {raw[1]} after {previous}")
            break
        previous = raw[1]
    return problems


def counter_gaps(values: list[str]) -> int:
    """How many notifications of a run of the notifier's values never arrived (counted by the last byte)."""
    missing = 0
    previous: int | None = None
    for text in values:
        raw = bytes.fromhex(text)
        if len(raw) == 2:
            if previous is not None:
                missing += (raw[1] - previous - 1) & 0xFF
            previous = raw[1]
    return missing


def indication_problems(sent: list[str], values: list[str], connections: list[dict]) -> list[str]:
    """The indications the app saw (each once, in order) and the link standing through the time the bridge gives the
    guest to confirm the last of them: a confirmation that never came ends the link."""
    problems = []
    if values != sent:
        problems.append(f"the app saw the indications {values}, not {sent}")
    ended = [event for event in connections if event["state"] != STATE_CONNECTED]
    if ended:
        problems.append(f"the link ended: {ended}")
    return problems


def discovery_problems(discovery: dict) -> list[str]:
    """Classic discovery as the app timed it: a start, a finish after it, and no more than DISCOVERY_SECONDS between."""
    started, finished = discovery.get("startedMs"), discovery.get("finishedMs")
    if (
        not isinstance(started, int)
        or not isinstance(finished, int)
        or started <= 0
        or finished < started
    ):
        return [
            f"the app timed no discovery from its start to its finish (started {started}, finished {finished})"
        ]
    took = (finished - started) / 1000
    return (
        [f"discovery took {took:.1f} s, over {DISCOVERY_SECONDS} s"]
        if took > DISCOVERY_SECONDS
        else []
    )


def connect_failure_problem(outcome: str) -> str | None:
    """A BR/EDR connect to a device that is not there ends in the IOException the API documents for a failed connect."""
    if outcome == "connected":
        return "a BR/EDR connect succeeded"
    return (
        None
        if outcome == "IOException"
        else f"the BR/EDR connect ended with {outcome}, not an IOException"
    )


def stream_cycle_problem(lines: list[str]) -> str | None:
    """What the probe saw of one cycle of Bluetooth off and on: the guest's CLOSED and, after it, its OPEN."""
    events = [
        match[1]
        for line in lines
        if (match := re.fullmatch(r"guest control (open|closed)", line.strip()))
    ]
    if "closed" not in events:
        return f"no CLOSED (saw {events})"
    if "open" not in events[events.index("closed") :]:
        return f"no OPEN after its CLOSED (saw {events})"
    return None


def pid_problem(what: str, before: int | None, after: int | None) -> str | None:
    """A process that kept its pid: a pid that was never read is no pid to compare, and a changed one is a restart."""
    if before is None or after is None:
        return f"{what} has no pid to compare ({before} -> {after})"
    return None if before == after else f"{what} restarted ({before} -> {after})"


@dataclass
class SuspendView:
    """What the guest says of its power: its wakefulness, the suspends the kernel counted, and its uptime."""

    wakefulness: str | None
    suspends: int | None
    uptime: str | None

    def describe(self) -> str:
        return (
            f"wakefulness {self.wakefulness or '?'}, suspends {self.suspends if self.suspends is not None else 'n/a'}, "
            f"uptime {self.uptime or '?'}"
        )


def parse_suspend_view(power: str, stats: str, uptime: str) -> SuspendView:
    """`dumpsys power`, /sys/power/suspend_stats/success and /proc/uptime."""
    wakefulness = re.search(r"mWakefulness=(\w+)", power)
    count = stats.strip()
    words = uptime.split()
    return SuspendView(
        wakefulness[1] if wakefulness else None,
        int(count) if count.isdecimal() else None,
        words[0] if words else None,
    )


NO_AUTOSUSPEND = (
    "the guest cannot autosuspend while an adb host is attached (init holds a wakelock while "
    "sys.kernarium.adb.host_connected=1), and this run reaches the guest through adb"
)


def suspend_unmet(awake: SuspendView, asleep: SuspendView) -> str | None:
    """Why the guest did not suspend in the time its screen was off, or None when it did: its wakefulness fell to Asleep
    and the kernel counted a suspend more than before. Wakefulness alone is the screen, not the guest."""
    if asleep.wakefulness != "Asleep":
        return f"the guest never fell asleep (wakefulness {asleep.wakefulness})"
    if awake.suspends is None or asleep.suspends is None:
        return "the guest does not say how many times it suspended (no readable suspend_stats)"
    if asleep.suspends <= awake.suspends:
        return f"the guest suspended no time while its screen was off (suspends {awake.suspends} -> {asleep.suspends})"
    return None


def burst_problems(writes: list[RadioWrite], count: int, size: int) -> list[str]:
    """The writes without response of the app's burst as the radio received them: each carries its number in its first
    four bytes, big endian, and all `count` must arrive once, in order."""
    numbers = [
        int.from_bytes(item.prefix[:4], "big")
        for item in writes
        if not item.with_response and item.length == size
    ]
    if numbers == list(range(count)):
        return []
    wrong = next(
        (index for index, (have, want) in enumerate(zip(numbers, range(count))) if have != want),
        min(len(numbers), count),
    )
    return [
        f"{len(numbers)} of {count} writes without response reached the peripheral, in order up to number {wrong}"
    ]


def new_fatals(before: list[str], after: list[str]) -> list[str]:
    """The fatal lines of `after` that `before` did not have."""
    return [line for line in after if line not in before]


def service_characteristics(tree: list[dict], service: str) -> list[str]:
    """The characteristic UUIDs the app lists under a service."""
    for item in tree:
        if item["uuid"].lower() == service:
            return [entry["uuid"].lower() for entry in item["characteristics"]]
    return []


def mean(values: list[float]) -> float:
    return sum(values) / len(values) if values else 0.0


# ---- The guest and the probe on the host.


class Guest:
    def __init__(
        self,
        adb: str,
        serial: str,
        process: subprocess.Popen,
        log: pathlib.Path,
        forward_port: int,
        bluetooth: bool,
    ) -> None:
        self.adb = adb
        self.serial = serial
        self.process = process
        self.log = log
        self.forward_port = forward_port
        self.bluetooth = bluetooth
        self._debuggable: bool | None = None
        self.launched_at = time.monotonic()
        self.booted_at = 0.0

    def adb_run(
        self, *arguments: str, timeout: float = COMMAND_SECONDS
    ) -> subprocess.CompletedProcess:
        return subprocess.run(
            [self.adb, "-s", self.serial, *arguments],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout,
            check=False,
        )

    def shell(self, command: str, timeout: float = COMMAND_SECONDS) -> str:
        result = self.adb_run("shell", command, timeout=timeout)
        if result.returncode != 0:
            raise Failure(f"'{command}' exited {result.returncode}: {result.stdout.strip()[-500:]}")
        return result.stdout

    def try_shell(self, command: str, timeout: float = COMMAND_SECONDS) -> str:
        """The output of a command whose exit status does not matter (a probe for something that may be absent)."""
        return self.adb_run("shell", command, timeout=timeout).stdout

    def debuggable(self) -> bool:
        """Only a debuggable build has `su`. A user build (what the product ships) is reached through the shell alone."""
        if self._debuggable is None:
            self._debuggable = self.shell("getprop ro.debuggable").strip() == "1"
        return self._debuggable

    def alive(self) -> None:
        if self.process.poll() is not None:
            raise Failure(
                f"the guest exited with status {self.process.returncode}:\n"
                + self.log.read_text(errors="replace")[-3000:]
            )

    def pid_of(self, name: str) -> int | None:
        result = self.adb_run("shell", f"pidof {shlex.quote(name)}")
        return parse_pid(result.stdout) if result.returncode == 0 else None

    def pss_kb(self, pid: int) -> int | None:
        """The process's PSS from `dumpsys meminfo PID` (None when it prints none)."""
        return parse_meminfo_pss(self.try_shell(f"dumpsys meminfo {pid}"))

    def broadcast(self, cmd: str, **extras: object) -> None:
        arguments = ["am", "broadcast", "-a", PROBE_ACTION, "-p", PROBE_PACKAGE, "--es", "cmd", cmd]
        for name, value in extras.items():
            if isinstance(value, bool):
                flag, text = "--ez", "true" if value else "false"
            elif isinstance(value, int):
                flag, text = "--ei", str(value)
            else:
                flag, text = "--es", str(value)
            arguments += [flag, name, text]
        self.shell(" ".join(shlex.quote(item) for item in arguments))

    def state(self) -> dict:
        """Asks the probe app to write its state and reads it, after its nonce comes back."""
        nonce = uuid_module.uuid4().hex
        self.broadcast("dump", nonce=nonce)
        deadline = time.monotonic() + PROBE_SECONDS
        text = ""
        asked = time.monotonic()
        while time.monotonic() < deadline:
            result = self.adb_run("exec-out", f"run-as {PROBE_PACKAGE} cat files/state.json")
            text = result.stdout
            if result.returncode == 0 and f'"nonce":"{nonce}"' in text.replace(" ", ""):
                return parse_probe_state(text)
            if time.monotonic() - asked > 4:
                # The activity is recreated when the system changes its resources, which unregisters its receivers:
                # a command that arrived then is asked again.
                self.broadcast("dump", nonce=nonce)
                asked = time.monotonic()
            time.sleep(0.3)
        raise Failure(
            f"the probe wrote no state with its nonce in {PROBE_SECONDS} s: {text[:200]!r}"
        )

    def wait_state(
        self, description: str, seconds: float, check: Callable[[dict], str | None]
    ) -> dict:
        """The app's state once `check` of it returns None; its last message is the failure."""
        deadline = time.monotonic() + seconds
        message: str | None = "not checked"
        while True:
            self.alive()
            state = self.state()
            message = check(state)
            if message is None:
                return state
            if time.monotonic() > deadline:
                raise Failure(f"{description}: {message} (after {seconds:.0f} s)")
            time.sleep(0.5)


def wait_until(
    description: str,
    seconds: float,
    check: Callable[[], str | None],
    guest: Guest | None = None,
    interval: float = 1.0,
) -> None:
    """Calls `check` until it returns None (done); its last message is the failure."""
    deadline = time.monotonic() + seconds
    message: str | None = "not checked"
    while time.monotonic() < deadline:
        if guest is not None:
            guest.alive()
        message = check()
        if message is None:
            return
        time.sleep(interval)
    raise Failure(f"{description}: {message} (after {seconds:.0f} s)")


def vsock_forward_port(log: pathlib.Path, process: subprocess.Popen, guest_port: int) -> int:
    """The host port the launcher chose for the forward to a guest vsock port."""
    deadline = time.monotonic() + FORWARD_SECONDS
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise Failure(
                f"the guest exited with status {process.returncode}:\n"
                + log.read_text(errors="replace")[-3000:]
            )
        for _, port, found in FORWARD.findall(log.read_text(errors="replace")):
            if int(found) == guest_port:
                return int(port)
        time.sleep(0.2)
    raise Failure(f"the launcher reported no vsock forward to guest port {guest_port}")


class PeerHost:
    """`andarium-bluetooth-probe` on the forwarded port: the package's controller and bridge over scripted peripherals,
    reached through its standard input and read from its output file.

    The launcher's forward accepts a connection before it knows whether the guest listens, and closes it when the guest
    does not (the HAL starts listening some way into the boot): a probe that ends before the guest has spoken is started
    again, for `supervise_seconds`. Each start has its own random salt and so its own addresses; the live one is read."""

    def __init__(
        self,
        binary: pathlib.Path,
        port: int,
        private: pathlib.Path,
        seconds: int,
        name: str = "peers",
        supervise_seconds: float = 0.0,
    ) -> None:
        self.binary = binary
        self.port = port
        self.private = private
        self.seconds = seconds
        self.name = name
        self.peers_file = private / f"{name}.json"
        self.peers_file.write_text(peers_file_text())
        self.generation = 0
        self.stopping = False
        self.addresses: dict[str, str] = {}
        self.log = private / f"{name}-1.log"
        self.process: subprocess.Popen
        self.stream = None
        self.launch()
        self.thread: threading.Thread | None = None
        if supervise_seconds > 0:
            self.until = time.monotonic() + supervise_seconds
            self.thread = threading.Thread(target=self.supervise, daemon=True)
            self.thread.start()

    def launch(self) -> None:
        self.generation += 1
        self.log = self.private / f"{self.name}-{self.generation}.log"
        self.stream = self.log.open("wb")
        self.process = subprocess.Popen(
            [
                str(self.binary),
                "--port",
                str(self.port),
                "--seconds",
                str(self.seconds),
                "--peers",
                str(self.peers_file),
                "--commands",
            ],
            stdin=subprocess.PIPE,
            stdout=self.stream,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )

    def release(self) -> None:
        """Lets go of the files of a probe that has ended."""
        with contextlib.suppress(OSError):
            if self.process.stdin is not None:
                self.process.stdin.close()
        if self.stream is not None:
            self.stream.close()

    def spoke(self) -> bool:
        """Whether the guest has said anything of its own: it opened its side of the stream."""
        return any(line.startswith("guest control") for line in self.lines())

    def supervise(self) -> None:
        while not self.stopping and time.monotonic() < self.until:
            time.sleep(0.25)
            if self.stopping:
                return
            if self.process.poll() is None:
                if self.spoke():
                    return
                continue
            if self.spoke():
                return
            self.release()
            self.launch()

    def lines(self) -> list[str]:
        return self.log.read_text(errors="replace").splitlines()

    def alive(self) -> bool:
        return self.process.poll() is None

    def send(self, command: str) -> None:
        if not self.alive() or self.process.stdin is None:
            raise Failure(
                f"the probe exited (status {self.process.poll()}): " + "; ".join(self.lines()[-5:])
            )
        try:
            self.process.stdin.write((command + "\n").encode())
            self.process.stdin.flush()
        except OSError as problem:
            raise Failure(f"the probe's commands are closed: {problem}") from problem

    def wait_line(
        self, description: str, seconds: float, accept: Callable[[str], bool], since: int = 0
    ) -> int:
        """The index of the first output line at or after `since` that `accept` takes."""
        deadline = time.monotonic() + seconds
        while True:
            lines = self.lines()
            for index in range(since, len(lines)):
                if accept(lines[index]):
                    return index
            if time.monotonic() > deadline:
                raise Failure(
                    f"{description}: no such line from the probe in {seconds:.0f} s "
                    f"(last: {lines[-3:]})"
                )
            if not self.alive() and len(self.lines()) == len(lines) and self.thread is None:
                raise Failure(
                    f"{description}: the probe exited (status {self.process.poll()}): {lines[-3:]}"
                )
            time.sleep(0.2)

    def wait_addresses(self, seconds: float = EVENT_SECONDS) -> dict[str, str]:
        """The addresses the guest sees, from a probe that is connected and still running."""
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            lines = self.lines()
            if self.alive() and "connected" in lines:
                found = parse_probe_addresses(lines)
                if sorted(found) == sorted(item.name for item in PERIPHERALS):
                    self.addresses = found
                    return found
            time.sleep(0.2)
        raise Failure(
            f"no probe stayed connected with the peripherals' addresses in {seconds:.0f} s "
            f"(last: {self.lines()[-3:]})"
        )

    def status(self) -> ProbeStatus:
        """The counters of the probe now: asks for them and reads the block that follows."""
        before = len(self.lines())
        self.send("status")
        self.wait_line(
            "the probe's status", EVENT_SECONDS, lambda line: line == "status end", before
        )
        status = parse_probe_status(self.lines(), before)
        if status is None:
            raise Failure("the probe's status block does not parse")
        return status

    def stop(self) -> None:
        """Ends the probe (its own process only)."""
        self.stopping = True
        if self.thread is not None and self.thread is not threading.current_thread():
            self.thread.join(timeout=5)
        if self.process.poll() is None:
            with contextlib.suppress(OSError):
                if self.process.stdin is not None:
                    self.process.stdin.close()
            self.process.terminate()
            try:
                self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=10)
        self.release()


def start_guest(
    options: argparse.Namespace,
    adb: str,
    private: pathlib.Path,
    bluetooth: bool,
    instance: pathlib.Path | None = None,
    name: str = "guest",
    on_forward: Callable[[int], None] | None = None,
) -> Guest:
    """Boots the release (with the Bluetooth argument for `bluetooth`) and returns it once boot has completed.
    `on_forward` is called with the host port of the HAL's stream as soon as the launcher reports it: the peripherals'
    host starts there, so that the HAL finds it while the guest boots.
    The launcher is this function's until it returns the guest: a failure or an interrupt before it stops the launcher."""
    instance = instance or options.instance or private / f"instance-{name}"
    boot_options = boot_android.parse_arguments(
        [
            *(["--release", str(options.release)] if options.release else []),
            *(["--emulator", str(options.emulator)] if options.emulator else []),
            "--instance",
            str(instance),
            "--adb-port",
            str(options.adb_port),
            "--cpus",
            str(options.cpus),
            "--memory",
            options.memory,
            "--display",
            "offscreen",
            "--audio-output",
            "null",
            "--engine",
            "gadgets",
        ]
    )
    emulator = boot_android.resolve_executable(boot_options.emulator)
    release = boot_android.release_path(boot_options.release)
    identity = boot_android.android_instance.read_release(release)
    decision = boot_android.plan_start(boot_options, identity, instance)
    boot_android.android_instance.apply(instance, identity, decision)
    command = [
        *boot_android.emulator_command(
            boot_options,
            release,
            instance / boot_android.android_instance.DATA_DISK,
            emulator,
            boot_android.data_capacity(boot_options, identity),
        ),
        f"--vsock-forward=127.0.0.1:0-{HAL_PORT}",
        *([BLUETOOTH_ARGUMENT] if bluetooth else []),
    ]
    log = private / f"{name}-launcher.log"
    with log.open("wb") as stream:
        process = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=stream,
            stderr=stream,
            start_new_session=True,
            env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
        )
    serial = f"127.0.0.1:{options.adb_port}"
    try:
        guest = Guest(
            adb, serial, process, log, vsock_forward_port(log, process, HAL_PORT), bluetooth
        )
        if on_forward is not None:
            on_forward(guest.forward_port)
        boot_android.wait_for_adb(adb, serial, process, options.boot_timeout)
        if not boot_android.wait_for_boot_completed(adb, serial, process, options.boot_timeout):
            raise Failure("Android did not reach sys.boot_completed")
        guest.booted_at = time.monotonic()
        boot_android.android_instance.booted(instance, identity)
        if not options.instance and not (instance / ".provisioned").exists():
            boot_android.provision_guest(adb, serial)
            (instance / ".provisioned").write_text("1\n")
    except BaseException:
        boot_android.disconnect_adb(adb, serial)
        boot_android.stop_guest(process)
        raise
    return guest


def stop_guest(adb: str, guest: Guest | None) -> None:
    if guest is not None:
        boot_android.disconnect_adb(adb, guest.serial)
        boot_android.stop_guest(guest.process)


def install_and_start_probe(guest: Guest, apk: pathlib.Path) -> None:
    """Installs the probe application, grants its permissions, wakes the screen and starts it in the foreground."""
    result = guest.adb_run("install", "-r", str(apk), timeout=COMMAND_SECONDS)
    if result.returncode != 0 or "Success" not in result.stdout:
        raise Failure(f"installing the probe failed: {result.stdout.strip()[-300:]}")
    for permission in PROBE_PERMISSIONS:
        guest.shell(f"pm grant {PROBE_PACKAGE} {permission}")
    guest.shell("svc power stayon true")
    guest.shell("input keyevent KEYCODE_WAKEUP")
    guest.shell("wm dismiss-keyguard")
    guest.shell(f"am start -n {PROBE_ACTIVITY}")

    def focused() -> str | None:
        found = parse_focus(guest.shell("dumpsys window"))
        return None if found == PROBE_FOCUS else f"the focus is {found}"

    wait_until("the probe taking the focus", PROBE_SECONDS, focused, guest)
    # The system recreates the activity a few times while the guest settles after its provisioning.
    time.sleep(SETTLE_SECONDS)
    guest.shell(f"am start -n {PROBE_ACTIVITY}")
    wait_until("the probe keeping the focus", PROBE_SECONDS, focused, guest)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--emulator",
        type=pathlib.Path,
        help="the macos-android17 uml-darwin-android17 (the launcher's default)",
    )
    parser.add_argument(
        "--release", type=pathlib.Path, help="installed Android release (default: accepted)"
    )
    parser.add_argument(
        "--instance",
        type=pathlib.Path,
        help="an existing instance to boot; the default is a fresh one that is removed at the end",
    )
    parser.add_argument(
        "--probe-apk",
        type=pathlib.Path,
        help="AndariumBluetoothProbe.apk (tests/integration/android/bluetooth/build-apk.sh); required",
    )
    parser.add_argument(
        "--probe-binary",
        type=pathlib.Path,
        help="andarium-bluetooth-probe (default: built with swift build in Andarium/AndariumCore)",
    )
    parser.add_argument(
        "--mode",
        choices=("on", "absent", "memory"),
        default="on",
        help="on: boot with Bluetooth and judge B2-B13; absent: boot without and judge B1; "
        "memory: B12, the guest's cost with and without",
    )
    parser.add_argument("--adb", default="adb", help="adb client to use")
    parser.add_argument(
        "--adb-port",
        type=int,
        default=slot_ports.slot_port(slot_ports.ADB_OFFSET, DEFAULT_ADB_PORT),
        help="loopback port the launcher forwards adbd to (default: the guest slot's first port "
        f"when GUEST_SLOT_PORT_BASE is set, else {DEFAULT_ADB_PORT})",
    )
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--memory", default="4G")
    parser.add_argument(
        "--boot-timeout",
        type=int,
        default=900,
        help="seconds to wait for adbd and for boot_completed",
    )
    parser.add_argument(
        "--boots", type=int, default=3, help="boots of each kind of the memory mode"
    )
    parser.add_argument(
        "--rows", help="only these rows, for example B2,B4 (the default is every row of the mode)"
    )
    parser.add_argument(
        "--log-dir",
        type=pathlib.Path,
        help="keep the launcher, the probe host and the guest log below this directory",
    )
    return parser


# ---- The rows.


class NotRun(Exception):
    """A row that was not run, with the reason."""


@dataclass
class Row:
    name: str
    status: str  # passed, failed, not run
    detail: str


class Session:
    """What the rows share: the guest, the peripherals' host and the app."""

    def __init__(
        self,
        options: argparse.Namespace,
        adb: str,
        private: pathlib.Path,
        binary: pathlib.Path | None,
    ) -> None:
        self.options = options
        self.adb = adb
        self.private = private
        self.binary = binary
        self.guest: Guest | None = None
        self.peers: PeerHost | None = None
        self.peer_runs = 0
        self.adapter_on_seconds: float | None = None
        self.fatals_at_start: list[str] = []
        self.scan_starts: list[float] = []

    # -- what the rows use
    @property
    def g(self) -> Guest:
        assert self.guest is not None
        return self.guest

    @property
    def p(self) -> PeerHost:
        assert self.peers is not None
        return self.peers

    def address(self, name: str) -> str:
        return self.p.addresses[name]

    def start_peers(self, port: int) -> PeerHost:
        assert self.binary is not None
        self.peer_runs += 1
        seconds = int(self.options.boot_timeout + 3600)
        peers = PeerHost(
            self.binary,
            port,
            self.private,
            seconds,
            name=f"peers{self.peer_runs}",
            supervise_seconds=float(self.options.boot_timeout + 120),
        )
        self.peers = peers
        return peers

    def wait_event(
        self,
        description: str,
        seconds: float,
        kind: str,
        where: Callable[[dict], bool] = lambda event: True,
    ) -> tuple[dict, dict]:
        """The first event of a kind the app has recorded (that `where` takes), with the state it was read from."""
        found: dict = {}

        def check(state: dict) -> str | None:
            for event in events_of(state, kind):
                if where(event):
                    found.update(event)
                    return None
            return f"no {kind} event yet"

        state = self.g.wait_state(description, seconds, check)
        return found, state

    def count_events(
        self, state: dict, kind: str, where: Callable[[dict], bool] = lambda event: True
    ) -> int:
        return sum(1 for event in events_of(state, kind) if where(event))

    def act(self, cmd: str, **extras: object) -> None:
        """A command of the app after forgetting the events of the ones before, so that what is waited for is the answer to
        this one (the connection and what was discovered stay)."""
        self.g.broadcast("reset")
        self.g.broadcast(cmd, **extras)

    def start_scan(self, mode: str = "low-latency") -> None:
        """The app's scan, after the wait that Android's own limit on scan starts asks for."""
        now = time.monotonic()
        self.scan_starts = [
            moment for moment in self.scan_starts if now - moment < SCAN_WINDOW_SECONDS + 1
        ]
        if len(self.scan_starts) >= SCAN_STARTS:
            time.sleep(self.scan_starts[0] + SCAN_WINDOW_SECONDS + 1 - now)
        self.scan_starts.append(time.monotonic())
        self.g.broadcast("scan", mode=mode)

    def see(self, name: str) -> None:
        """A scan until the peripheral is heard, as an app has one before it connects: the addresses are static random,
        and the stack takes an address it has not heard for a public one."""
        address = self.address(name)
        self.g.broadcast("reset")
        self.start_scan()
        try:
            self.g.wait_state(
                f"the scan hearing {name}",
                SCAN_SECONDS * 2,
                lambda state: (
                    None
                    if any(peer["address"] == address for peer in state["peers"])
                    else "not heard yet"
                ),
            )
        finally:
            self.g.broadcast("stopscan")

    def connect(self, name: str, auto: bool = False, scan: bool = True) -> None:
        """connectGatt to a peripheral (after a scan that hears it) and wait for the connected state."""
        if scan:
            # A connected peripheral is not heard: the connection the app still holds goes first.
            self.g.broadcast("close")
            self.see(name)
        self.g.broadcast("reset")
        self.g.broadcast("connect", address=self.address(name), auto=auto)
        self.wait_event(
            f"connecting to {name}",
            EVENT_SECONDS,
            "connection",
            lambda event: event["state"] == STATE_CONNECTED and event["status"] == GATT_SUCCESS,
        )

    def discover(self, name: str) -> dict:
        """discoverServices of the connection and the app's list of services, checked against the model."""
        self.act("discover")
        _, state = self.wait_event(
            f"discovering the services of {name}",
            EVENT_SECONDS,
            "services",
            lambda event: event["status"] == GATT_SUCCESS,
        )
        problems = tree_problems(peripheral_named(name), state["gatt"]["services"])
        if problems:
            raise Failure(f"the services of {name}: " + "; ".join(problems))
        return state

    def read(self, service: str, uuid: str, seconds: float = EVENT_SECONDS) -> str:
        self.act("read", svc=service, chr=uuid)
        event, _ = self.wait_event(
            f"reading {uuid}",
            seconds,
            "read",
            lambda item: item["chr"].lower() == uuid and item["status"] == GATT_SUCCESS,
        )
        return event["value"]

    def hal_pid(self) -> int | None:
        return self.g.pid_of(HAL_NAME) or parse_ps_pid(
            self.g.try_shell("ps -A -o PID,ARGS"), HAL_NAME
        )

    def adapter_state(self) -> str | None:
        return parse_manager_state(self.g.try_shell("dumpsys bluetooth_manager | head -8"))

    def logcat(self) -> str:
        """The log as the guest has it. A command that fails, or a dump with no buffer header, read nothing: it raises,
        so an empty result is never taken for a clean log."""
        return require_log_buffers(self.g.shell("logcat -d -v threadtime", timeout=COMMAND_SECONDS))

    def fatals(self) -> list[str]:
        return bluetooth_fatals(self.logcat())

    def new_fatals(self) -> list[str]:
        return new_fatals(self.fatals_at_start, self.fatals())

    def take_baseline(self) -> None:
        """The fatal lines the log has now are the boot's: rows after B2 judge what is new, and B2 judges these."""
        self.fatals_at_start = self.fatals()


def step(name: str, function: Callable[[], object]) -> object:
    """One part of a row: its failure says which part."""
    try:
        return function()
    except Failure as failure:
        raise Failure(f"{name}: {failure}") from failure


def wait_adapter_state(session: Session, wanted: str, seconds: float, description: str) -> float:
    """Seconds until `dumpsys bluetooth_manager` says the adapter is in a state."""
    started = time.monotonic()
    wait_until(
        description,
        seconds,
        lambda: (
            None
            if session.adapter_state() == wanted
            else f"the adapter is {session.adapter_state()}"
        ),
        session.g,
        interval=1.0,
    )
    return time.monotonic() - started


def row_b1(session: Session) -> str:
    """No Bluetooth without the argument."""
    guest = session.g
    # Each absence is told by a reading that could have said otherwise: output that is empty or unreadable is no
    # evidence that nothing is there.
    features = guest.shell("pm list features")
    if "feature:" not in features:
        raise Failure(f"the feature list is unreadable: {features.strip()[:200]!r}")
    found = [line for line in features.splitlines() if "bluetooth" in line.lower()]
    if found:
        raise Failure(f"the guest lists Bluetooth features: {found}")
    processes = guest.shell("ps -A -o PID,ARGS")
    if parse_ps_pid(processes, "system_server") is None:
        raise Failure("the process list is unreadable: it does not show system_server")
    if session.hal_pid() is not None:
        raise Failure(f"the Bluetooth HAL runs ({HAL_NAME})")
    registered = service_registered(guest.try_shell("service check bluetooth_manager"))
    if registered is None:
        raise Failure("the service check of bluetooth_manager says neither found nor not found")
    if registered:
        raise Failure("the bluetooth_manager service exists")
    state = guest.state()
    adapter = state["adapter"]
    unsaid = [
        key
        for key in ("present", "featureBluetooth", "featureBluetoothLe")
        if adapter.get(key) is not False
    ]
    if unsaid:
        raise Failure(
            f"the app does not say it finds no adapter or Bluetooth feature ({unsaid}): {adapter}"
        )
    return "no Bluetooth feature, no HAL process, no bluetooth_manager, no adapter"


def row_b2(session: Session) -> str:
    """The adapter is on within a minute of boot completed, and nothing fatal."""
    seconds = session.adapter_on_seconds
    if seconds is None:
        raise Failure(
            f"the adapter was not STATE_ON within {ADAPTER_ON_SECONDS} s of boot completed"
        )
    state = session.g.state()
    adapter = state["adapter"]
    if adapter.get("state") != STATE_ON or not adapter.get("scanner"):
        raise Failure(f"the app sees the adapter as {adapter}")
    # The boot's own fatal lines are the baseline of the rows that follow, and B2's to judge.
    fatals = session.fatals_at_start + session.new_fatals()
    if fatals:
        raise Failure("the log has fatal lines: " + " | ".join(fatals[:3]))
    status = session.p.status()
    if status.commands == 0:
        raise Failure("the controller saw no command from the stack")
    if status.unknown_opcodes or status.unknown_list or status.violations:
        raise Failure(
            f"the controller saw {status.unknown_opcodes} unknown opcodes {status.unknown_list} "
            f"and {status.violations} violations"
        )
    return (
        f"adapter ON {seconds:.0f} s after boot completed, scanner {bool(adapter.get('scanner'))}, "
        f"advertiser {bool(adapter.get('advertiser'))}, isMultipleAdvertisementSupported "
        f"{adapter.get('multipleAdvertisement')}, offloaded filtering {adapter.get('offloadedFiltering')}; "
        f"{status.commands} commands, {len(status.opcodes)} distinct opcodes, zero unknown"
    )


def scan_once(session: Session) -> dict[str, dict]:
    """One scan until every peripheral is seen: the app's result for each address."""
    guest = session.g
    guest.broadcast("reset")
    session.start_scan()
    wanted = {session.address(item.name) for item in PERIPHERALS}

    def seen(state: dict) -> str | None:
        have = {peer["address"] for peer in state["peers"]}
        return None if wanted <= have else f"seen {len(wanted & have)} of {len(wanted)}"

    try:
        state = guest.wait_state("the scan seeing every peripheral", SCAN_SECONDS * 2, seen)
    finally:
        guest.broadcast("stopscan")
    return {peer["address"]: peer for peer in state["peers"]}


def row_b3(session: Session) -> str:
    """What a scan shows of each peripheral, at a stable static random address."""
    first = scan_once(session)
    second = scan_once(session)
    problems = []
    for item in PERIPHERALS:
        address = session.address(item.name)
        peer = first[address]
        problems += [f"{item.name}: {text}" for text in scan_record_problems(item, peer)]
        if int(address.split(":")[0], 16) & 0xC0 != 0xC0:
            problems.append(f"{item.name}: address {address} is not static random")
        if address not in second:
            problems.append(f"{item.name}: not at {address} on the second scan")
        elif second[address].get("raw") != peer.get("raw"):
            problems.append(f"{item.name}: another record on the second scan")
    if problems:
        raise Failure("; ".join(problems))
    return f"{len(PERIPHERALS)} peripherals, records exact, the same addresses on two scans"


def b4_connect(session: Session, notes: list[str]) -> None:
    """connectGatt to Box, the MTU the guest asks for and the tree the bridge shows."""
    step("connect", lambda: session.connect("Box"))
    session.act("mtu", size=517)
    event, _ = session.wait_event(
        "the MTU", EVENT_SECONDS, "mtu", lambda item: item["status"] == GATT_SUCCESS
    )
    if event["mtu"] != 515:
        raise Failure(f"the MTU is {event['mtu']}, not 515")
    notes.append(f"MTU {event['mtu']}")
    step("discovery", lambda: session.discover("Box"))
    notes.append("tree and handle order as modelled")


def b4_reads(session: Session, notes: list[str]) -> None:
    value = step("short read", lambda: session.read(BOX_SERVICE, box_uuid(5)))
    if value != "07":
        raise Failure(f"short read: {value}")
    long_value = step(
        "a 300-byte read in one response", lambda: session.read(BOX_SERVICE, box_uuid(1))
    )
    if long_value != bytes(i & 0xFF for i in range(300)).hex():
        raise Failure("the 300-byte value differs")
    notes.append("short and 300-byte reads")


def b4_write(session: Session, notes: list[str]) -> None:
    def write_and_read() -> None:
        session.act("write", svc=BOX_SERVICE, chr=box_uuid(2), hex="0a0b0c", type="response")
        session.wait_event(
            "the write",
            EVENT_SECONDS,
            "write",
            lambda item: item["chr"].lower() == box_uuid(2) and item["status"] == GATT_SUCCESS,
        )
        if session.read(BOX_SERVICE, box_uuid(2)) != "0a0b0c":
            raise Failure("the value read back is not the one written")

    step("write with response", write_and_read)
    notes.append("write with response read back")


def b4_burst(session: Session, notes: list[str]) -> None:
    def burst() -> None:
        before = len(session.p.lines())
        session.act("burst", svc=BOX_SERVICE, chr=box_uuid(3), count=BURST_COUNT, size=20)
        state = session.g.wait_state(
            "the burst of writes without response",
            BURST_SECONDS,
            lambda item: (
                None
                if item["burst"]["completed"] >= BURST_COUNT
                else f"{item['burst']['completed']} of {BURST_COUNT} completed"
            ),
        )
        if state["burst"]["failed"]:
            raise Failure(f"{state['burst']['failed']} writes failed")
        time.sleep(1.0)
        problems = burst_problems(
            parse_radio_writes(session.p.lines()[before:], "Box"), BURST_COUNT, 20
        )
        if problems:
            raise Failure("; ".join(problems))
        notes.append(
            f"{BURST_COUNT} writes without response in order ({state['burst']['busy']} busy retries)"
        )

    step("200 writes without response", burst)


def b4_reliable(session: Session, notes: list[str]) -> None:
    def reliable() -> None:
        session.act("rwrite", svc=BOX_SERVICE, chr=box_uuid(2), hex="0102")
        session.wait_event(
            "the reliable write",
            EVENT_SECONDS,
            "reliable",
            lambda item: item["status"] == GATT_SUCCESS,
        )
        if session.read(BOX_SERVICE, box_uuid(2)) != "0102":
            raise Failure("the value read back is not the one written")

    step("reliable write", reliable)
    notes.append("reliable write read back")


def b4_descriptors(session: Session, notes: list[str]) -> None:
    def descriptors() -> None:
        session.act("readdesc", svc=BOX_SERVICE, chr=box_uuid(5), desc="2901")
        event, _ = session.wait_event(
            "the descriptor read",
            EVENT_SECONDS,
            "descRead",
            lambda item: item["status"] == GATT_SUCCESS,
        )
        if event["value"] != b"Label".hex():
            raise Failure(f"the user description reads {event['value']}")
        session.act("writedesc", svc=BOX_SERVICE, chr=box_uuid(5), desc="2901", hex=b"New".hex())
        session.wait_event(
            "the descriptor write",
            EVENT_SECONDS,
            "descWrite",
            lambda item: item["status"] == GATT_SUCCESS,
        )
        session.act("readdesc", svc=BOX_SERVICE, chr=box_uuid(5), desc="2901")
        session.wait_event(
            "the descriptor read back",
            EVENT_SECONDS,
            "descRead",
            lambda item: item["status"] == GATT_SUCCESS and item["value"] == b"New".hex(),
        )

    step("descriptors", descriptors)
    notes.append("descriptor read, write and read back")


def b4_indications(session: Session, notes: list[str]) -> None:
    def indications() -> None:
        session.act("notify", svc=BOX_SERVICE, chr=box_uuid(4), mode="indicate")
        session.wait_event(
            "the indication subscription",
            EVENT_SECONDS,
            "descWrite",
            lambda item: item["status"] == GATT_SUCCESS,
        )
        values = ("aabbcc", "dd", "ee")
        for text in values:
            session.p.send(f"push Box 0 3 {text}")
            session.wait_event(
                f"the indication {text}",
                EVENT_SECONDS,
                "changed",
                lambda item, text=text: (
                    item["chr"].lower() == box_uuid(4) and item["value"] == text
                ),
            )
        # The bridge sends an indication only once the guest confirmed the one before, so the second and third arriving
        # say the first and second were confirmed. The third is confirmed when the link still stands after the time the
        # bridge gives the guest to confirm it: a confirmation that never came ends the link.
        wait = INDICATION_CONFIRMATION_SECONDS + 3
        deadline = time.monotonic() + wait
        while time.monotonic() < deadline:
            session.g.alive()
            time.sleep(1.0)
        state = session.g.state()
        shown = [
            event["value"]
            for event in events_of(state, "changed")
            if event["chr"].lower() == box_uuid(4)
        ]
        problems = indication_problems(list(values), shown, events_of(state, "connection"))
        if problems:
            raise Failure("; ".join(problems))
        sent = session.p.status().indications
        if sent < len(values):
            raise Failure(f"the bridge counted {sent} indications taken by the guest")
        notes.append(
            f"{len(values)} indications delivered, the last confirmed (the link stood {wait} s after it; {sent} counted)"
        )

    step("indications", indications)


def b4_service_changed(session: Session, notes: list[str]) -> None:
    def service_changed() -> None:
        # Android's stack enables Service Changed itself only for a bonded device: the application does it here.
        session.act("readdesc", svc=GATT_SERVICE, chr=SERVICE_CHANGED, desc="2902")
        event, _ = session.wait_event(
            "the Service Changed configuration",
            EVENT_SECONDS,
            "descRead",
            lambda item: item["status"] == GATT_SUCCESS,
        )
        notes.append(f"the stack left Service Changed at {event['value']} for an unbonded peer")
        session.act("notify", svc=GATT_SERVICE, chr=SERVICE_CHANGED, mode="indicate")
        session.wait_event(
            "the Service Changed subscription",
            EVENT_SECONDS,
            "descWrite",
            lambda item: item["status"] == GATT_SUCCESS,
        )
        for round_number, has_extra in enumerate((True, False), start=1):
            session.g.broadcast("reset")
            session.p.send("change Box")
            session.wait_event(f"service changed {round_number}", EVENT_SECONDS, "serviceChanged")

            def tree_is_changed(item: dict, extra: bool = has_extra) -> str | None:
                have = service_characteristics(item["gatt"]["services"], BOX_SERVICE)
                return (
                    None
                    if (long_uuid("2a99") in have) == extra and box_uuid(1) in have
                    else "the tree is not the changed one yet"
                )

            state = session.g.wait_state(
                f"the services after change {round_number}", EVENT_SECONDS, tree_is_changed
            )
            problems = (
                []
                if has_extra
                else tree_problems(peripheral_named("Box"), state["gatt"]["services"])
            )
            if problems:
                raise Failure("; ".join(problems))
        notes.append("service changed twice, rediscovered each time")

    step("service changed", service_changed)


def b4_rssi(session: Session, notes: list[str]) -> None:
    def rssi() -> None:
        session.act("rssi")
        session.wait_event(
            "the remote RSSI", EVENT_SECONDS, "rssi", lambda item: item["status"] == GATT_SUCCESS
        )

    step("remote RSSI", rssi)
    notes.append("remote RSSI read")


def b4_box(session: Session) -> list[str]:
    notes: list[str] = []
    for part in (
        b4_connect,
        b4_reads,
        b4_write,
        b4_burst,
        b4_reliable,
        b4_descriptors,
        b4_indications,
        b4_service_changed,
        b4_rssi,
    ):
        part(session, notes)
    return notes


def b4_heart(session: Session) -> list[str]:
    guest = session.g
    step("connect to Heart", lambda: session.connect("Heart"))
    step("discovery of Heart", lambda: session.discover("Heart"))
    guest.broadcast("reset")
    session.act("notify", svc=HEART_RATE, chr=HEART_RATE_MEASUREMENT, mode="notify")
    session.wait_event(
        "the notification subscription",
        EVENT_SECONDS,
        "descWrite",
        lambda item: item["status"] == GATT_SUCCESS,
    )

    def values(state: dict) -> list[str]:
        return [
            event["value"]
            for event in events_of(state, "changed")
            if event["chr"].lower() == HEART_RATE_MEASUREMENT
        ]

    state = guest.wait_state(
        "fifty notifications",
        NOTIFY_SECONDS,
        lambda item: None if len(values(item)) >= NOTIFICATIONS else f"{len(values(item))} so far",
    )
    problems = counter_problems(values(state), NOTIFICATIONS)
    if problems:
        raise Failure("notifications: " + "; ".join(problems))
    session.act("notify", svc=HEART_RATE, chr=HEART_RATE_MEASUREMENT, mode="off")
    return [f"{len(values(state))} notifications in sequence"]


def b4_small(session: Session) -> list[str]:
    guest = session.g
    step("connect to Small", lambda: session.connect("Small"))
    state = step("discovery of Small", lambda: session.discover("Small"))
    if state["gatt"]["mtu"] != 23:
        raise Failure(f"the MTU is {state['gatt']['mtu']}, not 23")
    before = len(session.p.lines())
    value = step(
        "a 300-byte read in blobs",
        lambda: session.read(BOX_SERVICE, box_uuid(1), seconds=EVENT_SECONDS * 2),
    )
    if value != bytes(i & 0xFF for i in range(300)).hex():
        raise Failure("the long value differs")
    reads = radio_calls(session.p.lines()[before:], "read", "Small")
    if reads > 2:
        raise Failure(f"{reads} radio reads for one long read")
    guest.broadcast("close")
    return [f"long read in blobs at MTU 23 from {reads} radio read"]


def row_b4(session: Session) -> str:
    notes = b4_box(session) + b4_heart(session) + b4_small(session)
    session.g.broadcast("close")
    return "; ".join(notes)


def row_b5(session: Session) -> str:
    """createBond: BONDING, then NONE once the controller refused pairing."""
    guest = session.g
    guest.broadcast("reset")
    before = session.p.status().pairing_refused
    box = session.address("Box").upper()
    guest.broadcast("bond", address=box)
    # The app records the device each bond change is for: another peripheral's change is not Box's.
    session.wait_event(
        "bonding",
        EVENT_SECONDS,
        "bond",
        lambda item: item["address"].upper() == box and item["state"] == BOND_BONDING,
    )
    session.wait_event(
        "the bond failing",
        EVENT_SECONDS * 2,
        "bond",
        lambda item: (
            item["address"].upper() == box
            and item["state"] == BOND_NONE
            and item["previous"] == BOND_BONDING
        ),
    )
    refused = session.p.status().pairing_refused - before
    if refused < 1:
        raise Failure("the bridge refused no pairing")
    if session.adapter_state() != "ON":
        raise Failure(f"the adapter is {session.adapter_state()} after the failed bond")
    return f"BONDING then NONE, {refused} pairing request refused"


def row_b6(session: Session) -> str:
    """A peripheral that goes away and comes back is connected again by autoConnect."""
    guest = session.g
    session.connect("Box", auto=True)
    guest.broadcast("reset")
    session.p.send("lose Box")
    event, _ = session.wait_event(
        "the link ending", EVENT_SECONDS, "connection", lambda item: item["state"] == 0
    )
    guest.broadcast("reset")
    session.p.send("appear Box")
    session.wait_event(
        "the reconnect",
        RECONNECT_SECONDS,
        "connection",
        lambda item: item["state"] == STATE_CONNECTED,
    )
    guest.broadcast("close")
    return f"link ended (status {event['status']}), connected again after the peripheral reappeared"


def row_b7(session: Session) -> str:
    """Classic discovery finishes and lists the connectable peripherals; a BR/EDR connect fails cleanly."""
    guest = session.g
    guest.broadcast("reset")
    guest.broadcast("discovery")
    state = guest.wait_state(
        "discovery finishing",
        DISCOVERY_SECONDS,
        lambda item: None if item["discovery"]["finished"] >= 1 else "still running",
    )
    # The app's own clock says how long it took: a state read can itself take a while.
    problems = discovery_problems(state["discovery"])
    if problems:
        raise Failure("; ".join(problems))
    took = (state["discovery"]["finishedMs"] - state["discovery"]["startedMs"]) / 1000
    listed = {entry["address"] for entry in state["discovery"]["found"]}
    wanted = {session.address(item.name) for item in PERIPHERALS if item.connectable}
    if not wanted <= listed:
        raise Failure(
            f"discovery listed {len(wanted & listed)} of the {len(wanted)} connectable peripherals"
        )
    bluetooth_pid, hal_pid = guest.pid_of(BLUETOOTH_PROCESS), session.hal_pid()
    guest.broadcast("reset")
    guest.broadcast("rfcomm", address=CLASSIC_ADDRESS)
    event, _ = session.wait_event("the BR/EDR connect", CLASSIC_SECONDS, "rfcomm")
    problem = connect_failure_problem(event["outcome"])
    if problem:
        raise Failure(problem)
    # Cleanly: the stack and the HAL stay as they were, nothing fatal is logged and the adapter is on.
    for what, before, after in (
        ("the Bluetooth process", bluetooth_pid, guest.pid_of(BLUETOOTH_PROCESS)),
        ("the HAL", hal_pid, session.hal_pid()),
    ):
        problem = pid_problem(what, before, after)
        if problem:
            raise Failure(f"after the BR/EDR connect {problem}")
    fatals = session.new_fatals()
    if fatals:
        raise Failure("the log has fatal lines: " + " | ".join(fatals[:3]))
    if session.adapter_state() != "ON":
        raise Failure(f"the adapter is {session.adapter_state()} after the BR/EDR connect")
    return (
        f"discovery finished in {took:.1f} s with {len(listed)} devices; "
        f"the BR/EDR connect failed with {event['outcome']}"
    )


def set_bluetooth(guest: Guest, on: bool) -> None:
    word = "enable" if on else "disable"
    result = guest.adb_run("shell", f"cmd bluetooth_manager {word}")
    if result.returncode != 0 or "xception" in result.stdout or "nknown" in result.stdout:
        result = guest.adb_run("shell", f"svc bluetooth {word}")
        if result.returncode != 0 or "xception" in result.stdout:
            raise Failure(
                f"Bluetooth could not be turned {'on' if on else 'off'}: {result.stdout.strip()[-200:]}"
            )


def row_b8(session: Session) -> str:
    """Bluetooth off and on, ten times."""
    before = guest_controls(session.p.lines())
    pid = session.hal_pid()
    for cycle in range(CYCLES):
        mark = len(session.p.lines())
        set_bluetooth(session.g, False)
        wait_adapter_state(session, "OFF", STATE_SECONDS, f"cycle {cycle + 1}: Bluetooth going off")
        set_bluetooth(session.g, True)
        wait_adapter_state(session, "ON", STATE_SECONDS, f"cycle {cycle + 1}: Bluetooth coming on")
        # Each cycle's own pair: a pair missing from one cycle is not made up by a second pair in another.
        problem = stream_cycle_problem(session.p.lines()[mark:])
        if problem:
            raise Failure(f"cycle {cycle + 1}: {problem}")
    after = guest_controls(session.p.lines())
    opened, closed = after["open"] - before["open"], after["closed"] - before["closed"]
    problem = pid_problem("the HAL", pid, session.hal_pid())
    if problem:
        raise Failure(f"in {CYCLES} cycles of Bluetooth off and on {problem}")
    fatals = session.new_fatals()
    if fatals:
        raise Failure("the log has fatal lines: " + " | ".join(fatals[:3]))
    return f"{CYCLES} cycles: {opened} OPEN, {closed} CLOSED seen; the HAL pid {pid} -> {session.hal_pid()}"


def row_b9(session: Session) -> str:
    """The HAL killed: Bluetooth comes back (needs a debuggable image)."""
    if not session.g.debuggable():
        raise NotRun("a user build: there is no root to kill the HAL with")
    pid = session.hal_pid()
    if pid is None:
        raise Failure("no HAL process to kill")
    opened = guest_controls(session.p.lines())["open"]
    session.g.shell(f"su 0 kill -9 {pid}")
    wait_until(
        "a new HAL process",
        STATE_SECONDS,
        lambda: None if session.hal_pid() not in (None, pid) else "not yet",
        session.g,
    )
    # The new HAL is seen opening the stream: a manager that still says ON, or a pid that changed, is not that.
    wait_until(
        "the new HAL opening the stream",
        STATE_SECONDS * 2,
        lambda: None if guest_controls(session.p.lines())["open"] > opened else "no OPEN yet",
        session.g,
    )
    seconds = wait_adapter_state(session, "ON", STATE_SECONDS * 2, "Bluetooth coming back")
    return f"HAL {pid} killed, new HAL {session.hal_pid()}, adapter ON again after {seconds:.0f} s"


def guest_locale(guest: Guest) -> str:
    """The language the guest shows: the persisted locale, else the product's."""
    for name in ("persist.sys.locale", "ro.product.locale"):
        value = guest.try_shell(f"getprop {name}").strip()
        if value:
            return value
    return ""


def settings_page(guest: Guest, page: str, start: str) -> str:
    """Starts one Settings page in a fresh Settings process and judges what it shows by its `uiautomator dump`: a
    window of Settings with more than its title, and no pairing row. PageAbsent when the platform has nothing to start;
    a Failure for a page that rendered nothing or offers the row. The dump is taken twice at most, and a dump that has
    the row fails at once."""
    guest.shell(f"am force-stop {SETTINGS_PACKAGE}")
    opened = guest.adb_run("shell", f"am start {start}")
    refusal = start_refusal(opened.stdout)
    if opened.returncode != 0 or refusal:
        raise PageAbsent(refusal or f"am start exited {opened.returncode}")
    wait_until(
        f"{page} opening",
        PROBE_SECONDS,
        lambda: (
            None
            if (parse_focus(guest.shell("dumpsys window")) or "").startswith(f"{SETTINGS_PACKAGE}/")
            else f"the focus is {parse_focus(guest.shell('dumpsys window'))}"
        ),
        guest,
    )
    focus = parse_focus(guest.shell("dumpsys window"))
    time.sleep(PAGE_SETTLE_SECONDS)
    problem: str | None = "no dump taken"
    nodes: list[UiNode] = []
    for attempt in range(UI_DUMP_ATTEMPTS):
        if attempt:
            time.sleep(UI_DUMP_GAP_SECONDS)
        try:
            nodes = parse_ui_dump(
                guest.try_shell(
                    f"rm -f {UI_DUMP_PATH}; uiautomator dump {UI_DUMP_PATH} 2>&1; cat {UI_DUMP_PATH} 2>/dev/null; "
                    f"rm -f {UI_DUMP_PATH}",
                    timeout=UI_DUMP_SECONDS,
                )
            )
        except Failure as failure:
            nodes, problem = [], str(failure)
            continue
        if pairing_entries(nodes):
            raise Failure(
                f"{page} offers the row '{PAIRING_ENTRY}' ({page_texts(nodes)} texts, focus {focus})"
            )
        problem = render_problem(nodes)
        if problem is None:
            break
    if problem is not None:
        raise Failure(f"{page} did not render ({focus}): {problem}")
    return f"{page} ({focus}) shows {page_texts(nodes)} texts and no '{PAIRING_ENTRY}' row"


def surfaces(session: Session) -> str:
    """Settings' Bluetooth pages and the Quick Settings panel open without a crash. A guest without Bluetooth has no
    Bluetooth page: the intent resolves to nothing there, and that is the page's absence. On a guest with Bluetooth the
    Bluetooth settings intent, the Connected devices page and the Bluetooth page each render, and none offers a
    'Pair new device' row, which the controller (Low Energy, central only, pairing refused) has nothing to offer. The
    pages are judged by their English title: the guest's language is read first and must be English."""
    guest = session.g
    systemui = guest.pid_of("com.android.systemui")
    judged: list[str] = []
    opened_any = False
    if guest.bluetooth:
        locale = guest_locale(guest)
        if not locale.lower().startswith("en"):
            raise Failure(
                f"the row judges the English title '{PAIRING_ENTRY}', and the guest's language is "
                f"{locale or 'unreadable'}"
            )
        judged.append(f"English guest ({locale})")
    for index, (page, start) in enumerate(SETTINGS_PAGES):
        if index and not guest.bluetooth:
            break
        try:
            judged.append(settings_page(guest, page, start))
            opened_any = True
        except PageAbsent as absent:
            if guest.bluetooth:
                raise Failure(f"Settings has no {page} page: {absent}") from absent
    guest.shell("cmd statusbar expand-settings")
    time.sleep(3)
    guest.shell("cmd statusbar collapse")
    guest.shell("input keyevent KEYCODE_HOME")
    guest.shell(f"am start -n {PROBE_ACTIVITY}")
    after = guest.pid_of("com.android.systemui")
    fatals = session.new_fatals()
    if fatals:
        raise Failure("the log has fatal lines: " + " | ".join(fatals[:3]))
    if systemui is not None and after != systemui:
        raise Failure(f"System UI restarted ({systemui} -> {after})")
    page = "; ".join(judged) if opened_any else "no Bluetooth page in Settings"
    return f"{page}, quick settings expanded, System UI pid {after}"


def row_b11(session: Session) -> str:
    return surfaces(session)


def adapter_left_on(state: str | None) -> str | None:
    """None when a reading of the manager says the adapter is in a state other than ON; a reading that says nothing is
    no departure."""
    if state is None:
        return "the manager says no state"
    return "still ON" if state == "ON" else None


def row_b10(session: Session) -> str:
    """The probe drops the stream and starts again: Bluetooth is back on after the reconnect."""
    guest = session.g
    session.p.stop()
    wait_until(
        "the adapter leaving ON",
        STATE_SECONDS * 2,
        lambda: adapter_left_on(session.adapter_state()),
        guest,
        interval=1.0,
    )
    peers = session.start_peers(guest.forward_port)
    peers.wait_addresses(EVENT_SECONDS * 4)
    seconds = wait_adapter_state(session, "ON", STATE_SECONDS * 2, "Bluetooth after the reconnect")
    controls = guest_controls(peers.lines())
    if controls["open"] < 1:
        raise Failure("the new stream saw no OPEN from the guest")
    return f"Bluetooth ON {seconds:.0f} s after the new stream, {controls['open']} OPEN seen"


def screen_off(guest: Guest) -> None:
    guest.shell("svc power stayon false")
    guest.shell("input keyevent KEYCODE_SLEEP")


def screen_on(guest: Guest) -> None:
    guest.shell("svc power stayon true")
    guest.shell("input keyevent KEYCODE_WAKEUP")
    guest.shell("wm dismiss-keyguard")
    guest.shell(f"am start -n {PROBE_ACTIVITY}")


def suspend_view(guest: Guest) -> SuspendView:
    return parse_suspend_view(
        guest.try_shell("dumpsys power"),
        guest.try_shell("cat /sys/power/suspend_stats/success 2>/dev/null"),
        guest.try_shell("cat /proc/uptime"),
    )


def heart_values(state: dict, since: int = 0) -> list[str]:
    """The heart-rate notifications among the app's events after the first `since` of them."""
    return [
        event["value"]
        for event in events_of(state, "changed", since)
        if event["chr"].lower() == HEART_RATE_MEASUREMENT
    ]


def row_b13(session: Session) -> str:
    """The guest's screen goes off for 45 s with a subscription held, and comes back. A guest that does not suspend in
    that time is not what the row names: it is reported not run, never passed, once everything else was judged. The
    guest this row reaches through adb cannot autosuspend, so the row is not run until a guest is measured without one."""
    guest = session.g
    notes: list[str] = []
    step("connect to Heart", lambda: session.connect("Heart"))
    step("discovery of Heart", lambda: session.discover("Heart"))
    guest.broadcast("notify", svc=HEART_RATE, chr=HEART_RATE_MEASUREMENT, mode="notify")
    session.wait_event(
        "the subscription", EVENT_SECONDS, "descWrite", lambda item: item["status"] == GATT_SUCCESS
    )
    guest.wait_state(
        "notifications flowing",
        NOTIFY_SECONDS,
        lambda item: None if len(heart_values(item)) >= 20 else "not yet",
    )
    bluetooth_pid = guest.pid_of(BLUETOOTH_PROCESS)
    hal_pid = session.hal_pid()
    states_before = len(events_of(guest.state(), "adapterState"))
    awake = suspend_view(guest)
    notes.append("awake: " + awake.describe())
    guest.broadcast("reset")
    screen_off(guest)
    time.sleep(SUSPEND_SECONDS)
    asleep = suspend_view(guest)
    notes.append("screen off 45 s: " + asleep.describe())
    screen_on(guest)
    # What counts as arriving after the resume is what the app records after this mark: values it took while the
    # screen was off are not.
    mark = len(guest.state()["events"])
    state = guest.wait_state(
        "notifications after the screen came back",
        NOTIFY_SECONDS,
        lambda item: None if len(heart_values(item, mark)) >= 20 else "not yet",
    )
    values = heart_values(state)
    resumed = heart_values(state, mark)
    gaps = counter_gaps(values)
    restarted = events_of(state, "adapterState")
    for what, before, after in (
        ("the Bluetooth process", bluetooth_pid, guest.pid_of(BLUETOOTH_PROCESS)),
        ("the HAL", hal_pid, session.hal_pid()),
    ):
        problem = pid_problem(what, before, after)
        if problem:
            raise Failure(f"Bluetooth: {problem}, adapter events {restarted}")
    if restarted:
        raise Failure(f"Bluetooth restarted: adapter events {restarted}")
    after_link = events_of(state, "connection")
    if any(event["state"] != STATE_CONNECTED for event in after_link):
        raise Failure(f"the link ended: {after_link}")
    notes.append(
        f"{len(resumed)} notifications after the screen came back ({len(values)} since it went off), "
        f"{gaps} missing in the run, link kept, no Bluetooth restart ({states_before} adapter events before)"
    )
    # An indication the guest cannot confirm while it is away: reported, not judged.
    session.connect("Box")
    session.discover("Box")
    guest.broadcast("notify", svc=BOX_SERVICE, chr=box_uuid(4), mode="indicate")
    session.wait_event(
        "the indication subscription",
        EVENT_SECONDS,
        "descWrite",
        lambda item: item["status"] == GATT_SUCCESS,
    )
    guest.broadcast("reset")
    screen_off(guest)
    session.p.send("push Box 0 3 e1")
    time.sleep(SUSPEND_SECONDS)
    notes.append(
        "indication pushed as the screen went off, 45 s later: " + suspend_view(guest).describe()
    )
    screen_on(guest)
    time.sleep(5)
    state = guest.state()
    delivered = [
        event for event in events_of(state, "changed") if event["chr"].lower() == box_uuid(4)
    ]
    links = [(event["state"], event["status"]) for event in events_of(state, "connection")]
    notes.append(
        f"indication delivered {len(delivered)} times; connection events {links}; "
        f"unconfirmed-indication counters indications={session.p.status().indications}"
    )
    guest.broadcast("close")
    unmet = suspend_unmet(awake, asleep)
    if unmet:
        raise NotRun(f"{unmet}; {NO_AUTOSUSPEND}; seen: " + "; ".join(notes))
    return "; ".join(notes)


ON_ROWS = (
    ("B2", row_b2),
    ("B3", row_b3),
    ("B4", row_b4),
    ("B5", row_b5),
    ("B6", row_b6),
    ("B7", row_b7),
    ("B8", row_b8),
    ("B11", row_b11),
    ("B13", row_b13),
    ("B10", row_b10),
    ("B9", row_b9),
)
ABSENT_ROWS = (("B1", row_b1), ("B11", row_b11))


def run_rows(session: Session, rows: tuple, selected: set[str] | None) -> list[Row]:
    results: list[Row] = []
    for name, function in rows:
        if selected is not None and name not in selected:
            continue
        started = time.monotonic()
        try:
            detail = function(session)
            row = Row(name, "passed", detail)
        except NotRun as reason:
            row = Row(name, "not run", str(reason))
        except Failure as failure:
            row = Row(name, "failed", str(failure))
        except subprocess.TimeoutExpired as timeout:
            row = Row(name, "failed", f"a command exceeded its time: {timeout}")
        print(f"{name} {row.status}: {row.detail} [{time.monotonic() - started:.0f} s]", flush=True)
        results.append(row)
        if session.guest is not None and session.guest.process.poll() is not None:
            print("the guest exited: no further rows", flush=True)
            break
    return results


def missing_rows(rows: tuple, selected: set[str] | None, results: list[Row]) -> list[str]:
    """The rows that were to run and gave no result: a guest that ended after a row ran, or a name no row has."""
    wanted = [name for name, _ in rows if selected is None or name in selected]
    if selected is not None:
        wanted += sorted(selected - {name for name, _ in rows})
    have = {row.name for row in results}
    return [name for name in wanted if name not in have]


# ---- The memory row (D9).


@dataclass
class Measure:
    boot_seconds: float
    bluetooth_pss: int | None
    hal_pss: int | None
    hal_rss: int | None
    system_server_pss: int | None
    mem_available: int


def measure_problems(measure_: Measure, bluetooth: bool) -> list[str]:
    """The readings a boot of this kind has to give: a reading that is missing is not a zero. A guest without Bluetooth
    has no Bluetooth process or HAL to read."""
    wanted = {
        "system_server PSS": measure_.system_server_pss,
        "MemAvailable": measure_.mem_available,
    }
    if bluetooth:
        wanted.update(
            {
                "com.android.bluetooth PSS": measure_.bluetooth_pss,
                "HAL PSS": measure_.hal_pss,
                "HAL RSS": measure_.hal_rss,
            }
        )
    return [f"no {name} reading" for name, value in wanted.items() if not value]


def measure(session: Session) -> Measure:
    guest = session.g
    server = guest.pid_of("system_server")
    bluetooth = guest.pid_of(BLUETOOTH_PROCESS)
    hal = session.hal_pid() if guest.bluetooth else None
    hal_text = guest.try_shell(f"dumpsys meminfo {hal}") if hal else ""
    meminfo = parse_proc_meminfo(guest.shell("cat /proc/meminfo"))
    taken = Measure(
        guest.booted_at - guest.launched_at,
        guest.pss_kb(bluetooth) if bluetooth else None,
        parse_meminfo_pss(hal_text),
        parse_meminfo_rss(hal_text),
        guest.pss_kb(server) if server else None,
        meminfo.get("MemAvailable", 0),
    )
    problems = measure_problems(taken, guest.bluetooth)
    if problems:
        raise Failure("the memory readings are incomplete: " + "; ".join(problems))
    return taken


def scan_problems(scan: dict) -> list[str]:
    """The app's scan record after a scan that was to run for a minute: still running, with results, and no failure."""
    problems = []
    if scan.get("failures"):
        problems.append(f"the scan failed ({scan['failures']})")
    if not scan.get("running"):
        problems.append("the scan is not running")
    if not scan.get("results"):
        problems.append("the scan heard nothing")
    return problems


def format_measure(measure_: Measure) -> str:
    return (
        f"boot {measure_.boot_seconds:.0f} s, com.android.bluetooth PSS {measure_.bluetooth_pss} kB, HAL PSS "
        f"{measure_.hal_pss} kB RSS {measure_.hal_rss} kB, system_server PSS {measure_.system_server_pss} kB, "
        f"MemAvailable {measure_.mem_available} kB"
    )


def memory_summary(runs: dict[str, list[tuple[Measure, Measure | None]]]) -> list[str]:
    """Means over the boots of each kind, and the difference present - absent."""
    lines = []
    means: dict[str, dict[str, float]] = {}
    for kind, items in runs.items():
        for stage, picks in (
            ("idle", [item[0] for item in items]),
            ("scan", [item[1] for item in items if item[1]]),
        ):
            if not picks:
                continue
            means.setdefault(kind, {})[f"{stage} MemAvailable kB"] = mean(
                [float(item.mem_available) for item in picks]
            )
            means[kind][f"{stage} system_server PSS kB"] = mean(
                [float(item.system_server_pss or 0) for item in picks]
            )
            means[kind][f"{stage} com.android.bluetooth PSS kB"] = mean(
                [float(item.bluetooth_pss or 0) for item in picks]
            )
            means[kind][f"{stage} HAL PSS kB"] = mean([float(item.hal_pss or 0) for item in picks])
        means.setdefault(kind, {})["boot seconds"] = mean([item[0].boot_seconds for item in items])
    for kind, values in means.items():
        lines.append(
            f"mean {kind} ({len(runs[kind])} boots): "
            + ", ".join(f"{name} {value:.0f}" for name, value in values.items())
        )
    if "absent" in means and "present" in means:
        lines.append(
            "present - absent: "
            + ", ".join(
                f"{name} {means['present'][name] - means['absent'].get(name, 0.0):+.0f}"
                for name in means["present"]
            )
        )
    return lines


# ---- Running.


def default_probe_binary() -> pathlib.Path:
    package = REPOSITORY / "Andarium" / "AndariumCore"
    subprocess.run(
        ["swift", "build", "--product", "andarium-bluetooth-probe", "--package-path", str(package)],
        stdin=subprocess.DEVNULL,
        check=True,
        timeout=1500,
    )
    shown = subprocess.run(
        ["swift", "build", "--show-bin-path", "--package-path", str(package)],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        text=True,
        check=True,
        timeout=120,
    ).stdout.strip()
    return pathlib.Path(shown) / "andarium-bluetooth-probe"


def boot_for_rows(session: Session, bluetooth: bool, name: str = "guest") -> None:
    """Boots the guest for a row set: with Bluetooth the probe's host starts as soon as the stream is known, the app is
    installed and the time to STATE_ON is taken from boot completed."""
    options = session.options
    session.fatals_at_start = []
    session.scan_starts = []

    def forward(port: int) -> None:
        if bluetooth:
            session.start_peers(port)

    session.guest = start_guest(
        options, session.adb, session.private, bluetooth, name=name, on_forward=forward
    )
    guest = session.g
    if bluetooth:
        session.p.wait_addresses(EVENT_SECONDS * 4)
        try:
            session.adapter_on_seconds = wait_adapter_state(
                session, "ON", ADAPTER_ON_SECONDS, "the adapter after boot"
            )
        except Failure as failure:
            print(f"the adapter: {failure}", flush=True)
            session.adapter_on_seconds = None
    install_and_start_probe(guest, options.probe_apk)
    session.take_baseline()


def stop_everything(session: Session) -> None:
    if session.peers is not None:
        session.peers.stop()
        session.peers = None
    if session.guest is not None:
        stop_guest(session.adb, session.guest)
        session.guest = None


def memory_mode(session: Session) -> int:
    options = session.options
    runs: dict[str, list[tuple[Measure, Measure | None]]] = {"absent": [], "present": []}
    if options.boots < 1:
        print(
            "run_android_bluetooth.py: --boots must be at least 1: a memory run with no boot measures nothing",
            file=sys.stderr,
        )
        return 2
    for number in range(1, options.boots + 1):
        for kind in ("absent", "present"):
            bluetooth = kind == "present"
            try:
                boot_for_rows(session, bluetooth, name=f"{kind}{number}")
                if bluetooth and session.adapter_on_seconds is None:
                    raise Failure(
                        f"the adapter was not STATE_ON within {ADAPTER_ON_SECONDS} s of boot completed"
                    )
                time.sleep(IDLE_SECONDS)
                idle = measure(session)
                print(f"memory {kind} boot {number} idle: {format_measure(idle)}", flush=True)
                scan: Measure | None = None
                if bluetooth:
                    session.start_scan()
                    time.sleep(MEMORY_SCAN_SECONDS)
                    scan = measure(session)
                    problems = scan_problems(session.g.state()["scan"])
                    session.g.broadcast("stopscan")
                    if problems:
                        raise Failure("; ".join(problems))
                    print(f"memory {kind} boot {number} scan: {format_measure(scan)}", flush=True)
                runs[kind].append((idle, scan))
            finally:
                stop_everything(session)
    for line in memory_summary(runs):
        print(line, flush=True)
    return 0


def main(argv: list[str] | None = None) -> int:
    options = build_parser().parse_args(argv)
    if not options.probe_apk or not options.probe_apk.is_file():
        print(
            "run_android_bluetooth.py: --probe-apk is required and must be the built application",
            file=sys.stderr,
        )
        return 2
    adb = shutil.which(options.adb) or options.adb
    selected = {name.strip().upper() for name in options.rows.split(",")} if options.rows else None
    if options.log_dir:
        options.log_dir.mkdir(parents=True, exist_ok=True)
        private = pathlib.Path(tempfile.mkdtemp(prefix="android-bluetooth-", dir=options.log_dir))
    else:
        private = pathlib.Path(tempfile.mkdtemp(prefix="android-bluetooth-"))
    binary = None
    if options.mode != "absent":
        binary = options.probe_binary or default_probe_binary()
    session = Session(options, adb, private, binary)
    previous = signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    try:
        if options.mode == "memory":
            return memory_mode(session)
        boot_for_rows(session, options.mode == "on")
        table = ON_ROWS if options.mode == "on" else ABSENT_ROWS
        rows = run_rows(session, table, selected)
        lacking = missing_rows(table, selected, rows)
    except Failure as failure:
        print(f"setup failed: {failure}", file=sys.stderr)
        return 1
    finally:
        signal.signal(signal.SIGTERM, previous)
        if session.guest is not None:
            with contextlib.suppress(Exception):
                (private / "logcat.txt").write_text(session.logcat())
        stop_everything(session)
        if not options.log_dir:
            shutil.rmtree(private, ignore_errors=True)
    failed = [row.name for row in rows if row.status == "failed"]
    skipped = [row.name for row in rows if row.status == "not run"]
    print(
        f"rows: {sum(1 for row in rows if row.status == 'passed')} passed, {len(failed)} failed {failed}, "
        f"{len(skipped)} not run {skipped}",
        flush=True,
    )
    if lacking:
        print(f"rows with no result: {lacking}", flush=True)
    return 1 if failed or lacking else 0


if __name__ == "__main__":
    sys.exit(main())
