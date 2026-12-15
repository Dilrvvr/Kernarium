#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The media bridge guest runner without a guest.

run_android_media_bridge.py drives the image's `kernarium_media` over adb and judges the frames it writes with its own
decoder (media_bridge_wire.py). Here:

- the decoder and the host's encoders are held to every vector of the golden file the tool's JVM test and the host read,
  and the bounds the decoder keeps are the ones the golden header states;
- a stream's order, serials, pictures and rates are judged on hand-made sequences;
- the music files the runner writes (ID3 tag, picture, MPEG frames) are read back by a reader written here;
- the runner's steps run against a stand-in for the tool: a Python process that speaks the protocol over real pipes the
  way the tool does (the runner's own Tool class and its threads are the code under test), with one rule removed at a
  time, where the step that checks the rule must fail; and the player steps run against a stand-in session.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import io
import json
import pathlib
import struct
import sys
import tempfile
import time
import unittest
import zlib
from unittest import mock

HERE = pathlib.Path(__file__).resolve().parent
INTEGRATION = HERE.parents[1] / "integration" / "android"
sys.path.insert(0, str(INTEGRATION))
import media_bridge_tones as tones  # noqa: E402
import media_bridge_wire as wire  # noqa: E402
import run_android_media_bridge as runner  # noqa: E402
from media_bridge_fixture_state import write_state  # noqa: E402

GOLDEN = runner.GOLDEN
Failure = runner.Failure
PLAYER = runner.PLAYER

# A process that speaks the tool's protocol, as the tool's header describes it, with no session or (with `player`) one that
# the test's guest changes through a state file. `flags` name the rules it breaks.
FAKE_TOOL = r"""
import json, os, select, sys, time
from pathlib import Path
sys.path.insert(0, sys.argv[1])
sys.path.insert(0, sys.argv[4])
import media_bridge_wire as wire
from media_bridge_fixture_state import write_state
flags = set(filter(None, sys.argv[2].split(",")))
state_path = sys.argv[3] if len(sys.argv) > 3 else ""
out = sys.stdout.buffer
serial = [0 if "serial-gap" not in flags else 5]
facts = [None]
times = []
buffer = bytearray()
picture_sent = [False]
started = time.monotonic()

def write(data):
    out.write(data); out.flush()

def refuse(message):
    sys.stderr.write("kernarium_media: " + message + "\n"); sys.stderr.flush()
    if "late-write" in flags:
        write(wire.encode(wire.Result(1, 1)))
    sys.exit(2)

def session():
    if not state_path:
        return None
    with open(state_path) as handle:
        data = json.load(handle)
    return None if data["gone"] else data

def position(data):
    moved = 0 if data["state"] != 3 else int((time.time() - data["stamp"]) * 1000)
    return data["position"] + moved

def snapshot(data):
    return wire.Now(0, True, data["package"], data["state"], position(data), 1.0 if data["state"] == 3 else 0.0,
                    data["actions"], 1, 2, 1, data["title"], "Probe Artist", "Probe Album", 60000, data["artwork"])

def emit(force=False):
    data = session()
    key = None if data is None else (data["state"], data["title"], data["artwork"], data["version"])
    if key == facts[0] and not force:
        return
    facts[0] = key
    if data is None:
        write(wire.encode(wire.Now(serial[0], False)))
    else:
        if data["artwork"] and not picture_sent[0]:
            write(wire.encode(wire.Picture(data["artwork"], 4, 4, bytes((200, 48, 48, 255)) * 16)))
            picture_sent[0] = True
        now = snapshot(data)
        write(wire.encode(wire.Now(serial[0], True, now.package, now.state, now.position, now.speed, now.actions, 1, 2,
                                   1, now.title, now.artist, now.album, 60000, now.artwork)))
    serial[0] = (serial[0] + 1) & 0xFFFFFFFF

def save(data):
    data["version"] += 1
    write_state(Path(state_path), data)

REQUIRED = {1: 4 | 512, 2: 2 | 512, 4: 32, 5: 16, 6: 256, 7: 64, 8: 8, 9: 1}

def execute(ident, op, argument, package):
    now = time.monotonic()
    while times and times[0] + 1 <= now:
        times.pop(0)
    if len(times) >= 8 and "no-rate" not in flags:
        return 3
    times.append(now)
    if not 1 <= op <= 9:
        return 2
    if op == 6 and not 0 <= argument <= 10**12:
        return 3
    if not wire.is_package_name(package):
        return 1
    data = session()
    if data is None or data["package"] != package:
        return 1
    if op == 3:
        op = 2 if data["state"] == 3 else 1
    if not data["actions"] & REQUIRED[op]:
        return 2
    current = position(data)
    data["position"], data["stamp"] = current, time.time()
    if op == 1: data["state"] = 3
    elif op == 2: data["state"] = 2
    elif op == 6: data["position"] = argument
    elif op == 4: data["title"] = "Probe Tone Two"; data["position"] = 0
    elif op == 5: data["title"] = "Probe Tone One"; data["position"] = 0
    elif op == 7: data["position"] = current + 15000
    elif op == 8: data["position"] = max(0, current - 10000)
    elif op == 9: data["state"] = 1
    save(data)
    return 0

def handle(kind, payload):
    if kind != 0x81:
        return
    if len(payload) < 15:
        refuse("a command that is too short")
    ident, op, argument = struct.unpack("<IBq", payload[:13])
    (length,) = struct.unpack("<H", payload[13:15])
    if length > 255 or 15 + length != len(payload):
        refuse("a command with a package of the wrong size")
    try:
        package = payload[15:].decode("utf-8")
    except UnicodeDecodeError:
        refuse("a package that is not UTF-8")
    status = execute(ident, op, argument, package)
    write(wire.encode(wire.Result(ident, status)))
    if status == 0:
        emit(force=True)

import struct
version = 2 if "bad-hello" in flags else 1
write(wire.encode(wire.Hello(version, 512, 0)))
if "noisy" in flags:
    sys.stderr.write("kernarium_media: a diagnostic\n"); sys.stderr.flush()
emit(force=True)
while True:
    ready = select.select([0], [], [], 0.05)[0]
    if ready:
        data = os.read(0, 65536)
        if not data:
            if buffer:
                refuse("the stream ends inside a frame")
            if "stay" in flags:
                while True:
                    time.sleep(1)
            sys.exit(1 if "exit-1" in flags else 0)
        buffer += data
        while len(buffer) >= 8:
            magic, kind, reserved, length = struct.unpack("<2sBBI", bytes(buffer[:8]))
            if magic != b"KM" or reserved != 0 or length > 16384:
                if "lenient" in flags:
                    del buffer[:1]
                    continue
                refuse("a header that breaks the bounds")
            if len(buffer) < 8 + length:
                break
            payload = bytes(buffer[8:8 + length])
            del buffer[:8 + length]
            handle(kind, payload)
    emit()
"""


def fields_of(text: str) -> dict[str, str]:
    return {key: value for key, _, value in (item.partition("=") for item in text.split())}


def text_of(value: str) -> str:
    return "" if value == "-" else bytes.fromhex(value).decode("utf-8")


class Golden(unittest.TestCase):
    """The decoder and the encoders against the file that the tool's own test and the host read."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.vectors = wire.load_golden(GOLDEN)

    def of_kind(self, prefix: str) -> dict[str, tuple[str, bytes]]:
        found = {name: value for name, value in self.vectors.items() if name.startswith(prefix)}
        self.assertTrue(found, prefix)
        return found

    @staticmethod
    def only(data: bytes):
        splitter = wire.Splitter()
        frames = splitter.feed(data)
        assert len(frames) == 1 and not splitter.pending, (len(frames), splitter.pending)
        return wire.decode(*frames[0])

    def test_the_tools_frames_decode_to_their_fields_and_encode_to_their_bytes(self) -> None:
        seen = 0
        for name, (text, data) in self.vectors.items():
            fields = fields_of(text)
            if name.startswith("hello"):
                expected = wire.Hello(
                    int(fields["version"]), int(fields["side"]), int(fields["flags"])
                )
            elif name.startswith("result"):
                expected = wire.Result(int(fields["id"]), int(fields["status"]))
            elif name.startswith("artwork"):
                value = self.only(data)
                self.assertEqual(
                    (value.id, value.width, value.height),
                    (int(fields["id"]), int(fields["width"]), int(fields["height"])),
                    name,
                )
                self.assertEqual(wire.encode(value), data, name)
                seen += 1
                continue
            elif name.startswith("now"):
                if fields["present"] == "0":
                    expected = wire.Now(int(fields["serial"]), False)
                else:
                    expected = wire.Now(
                        int(fields["serial"]),
                        True,
                        fields["package"],
                        int(fields["state"]),
                        int(fields["position"]),
                        float(fields["speed"]),
                        int(fields["actions"]),
                        int(fields["usage"]),
                        int(fields["content"]),
                        int(fields["type"]),
                        text_of(fields["title"]),
                        text_of(fields["artist"]),
                        text_of(fields["album"]),
                        int(fields["duration"]),
                        int(fields["artwork"]),
                    )
            else:
                continue
            self.assertEqual(self.only(data), expected, name)
            self.assertEqual(wire.encode(expected), data, name)
            seen += 1
        self.assertGreaterEqual(seen, 15)

    def test_the_hosts_commands_encode_to_their_bytes(self) -> None:
        for name, (text, data) in self.of_kind("command-").items():
            fields = fields_of(text)
            self.assertEqual(
                wire.command(
                    int(fields["id"]), int(fields["op"]), int(fields["arg"]), fields["package"]
                ),
                data,
                name,
            )

    def test_every_frame_the_host_must_refuse_is_refused(self) -> None:
        for name, (_, data) in self.of_kind("refuse-host-").items():
            with self.assertRaises(wire.FrameError, msg=name):
                splitter = wire.Splitter()
                for kind, payload in splitter.feed(data):
                    wire.decode(kind, payload)
                if (
                    splitter.pending
                ):  # a header that promises more than the file holds is refused when it is complete
                    raise wire.FrameError("incomplete")

    def test_a_frame_of_an_unknown_type_is_returned_to_be_skipped(self) -> None:
        value = self.only(self.vectors["skip-unknown-type"][1])
        self.assertEqual(value, wire.Unknown(0x7E, b"abc"))
        with self.assertRaises(wire.FrameError):
            wire.StreamJudge().accept(0.0, value)

    def test_the_largest_frames_are_inside_the_bounds(self) -> None:
        data = self.vectors["now-longest"][1]
        self.assertLessEqual(len(data) - 8, wire.MAX_PAYLOAD)
        self.assertEqual(
            wire.parse_header(bytes.fromhex(self.vectors["prefix-artwork-max"][1].hex())[:8]),
            (wire.ARTWORK, wire.MAX_ARTWORK_PAYLOAD),
        )

    def test_the_bounds_are_the_headers(self) -> None:
        header = "\n".join(line for line in GOLDEN.read_text().splitlines() if line.startswith("#"))
        for bound in (
            wire.MAX_PAYLOAD,
            wire.MAX_ARTWORK_PAYLOAD,
            wire.MAX_ARTWORK_SIDE,
            wire.MAX_STRING,
            wire.MAX_PACKAGE,
            wire.ARTWORK_BYTES_PER_MINUTE,
            wire.COMMANDS_PER_SECOND,
            wire.NOW_INTERVAL_MS,
            wire.ARTWORK_INTERVAL_MS,
        ):
            self.assertIn(str(bound), header)
        self.assertIn(f"0 to {wire.MAX_STATE}", header)
        self.assertIn(f"-{int(wire.MAX_SPEED)} to {int(wire.MAX_SPEED)}", header)
        self.assertIn("10^12", header)
        self.assertEqual(wire.MAX_MS, 10**12)


class Judging(unittest.TestCase):
    def feed(self, *frames, at=None):
        judge = wire.StreamJudge()
        for number, frame in enumerate(frames):
            judge.accept(number * 2.0 if at is None else at[number], frame)
        return judge

    def test_a_stream_in_order_is_accepted(self) -> None:
        picture = wire.Picture(9, 1, 1, bytes(4))
        self.feed(
            wire.Hello(1, 512, 0),
            wire.Now(0, False),
            wire.Picture(9, 1, 1, bytes(4)),
            wire.Now(1, True, "a.b", artwork=9),
            wire.Now(2, True, "a.b", artwork=9),
            wire.Result(5, 1),
            wire.Now(3, False),
        ).check_rates()
        self.assertEqual(picture.id, 9)

    def test_what_breaks_the_order_is_refused(self) -> None:
        hello = wire.Hello(1, 512, 0)
        present = wire.Now(0, True, "a.b")
        cases = {
            "no HELLO first": (wire.Now(0, False),),
            "a second HELLO": (hello, hello),
            "a serial that does not count": (hello, wire.Now(1, False)),
            "a serial that repeats": (hello, wire.Now(0, False), wire.Now(0, False)),
            "a picture with no NOW": (hello, wire.Picture(1, 1, 1, bytes(4)), wire.Result(1, 0)),
            "a NOW that names another picture": (
                hello,
                wire.Picture(1, 1, 1, bytes(4)),
                wire.Now(0, True, "a.b", artwork=2),
            ),
            "a NOW that names a picture never sent": (hello, wire.Now(0, True, "a.b", artwork=3)),
            "a picture named with no session": (
                hello,
                wire.Picture(1, 1, 1, bytes(4)),
                wire.Now(0, False, artwork=1),
            ),
            "an unknown type": (hello, wire.Unknown(0x7E, b"")),
        }
        for name, frames in cases.items():
            with self.assertRaises(wire.FrameError, msg=name):
                self.feed(*frames)
        self.assertEqual(present.serial, 0)

    def test_rates(self) -> None:
        hello = wire.Hello(1, 512, 0)
        flood = [wire.Now(number, False) for number in range(8)]
        with self.assertRaises(wire.FrameError):
            self.feed(
                hello, *flood, at=[0.0] + [0.1 * number for number in range(1, 9)]
            ).check_rates()
        self.feed(hello, *flood, at=[0.0] + [0.25 * number for number in range(1, 9)]).check_rates()
        pictures = [
            wire.Picture(1, 1, 1, bytes(4)),
            wire.Now(0, True, "a.b", artwork=1),
            wire.Picture(2, 1, 1, bytes(4)),
            wire.Now(1, True, "a.b", artwork=2),
        ]
        with self.assertRaises(wire.FrameError):
            self.feed(hello, *pictures, at=[0, 1, 1.1, 1.2, 1.3]).check_rates()
        self.feed(hello, *pictures, at=[0, 1, 1.1, 2.5, 2.6]).check_rates()
        big = bytes(4 * 512 * 512)
        bulk = [hello]
        times = [0.0]
        for number in range(5):
            bulk += [
                wire.Picture(number + 1, 512, 512, big),
                wire.Now(number, True, "a.b", artwork=number + 1),
            ]
            times += [number * 2.0 + 1, number * 2.0 + 1.1]
        with self.assertRaises(wire.FrameError):
            self.feed(*bulk, at=times).check_rates()

    def test_package_names(self) -> None:
        for good in ("a", "a.b0._c", "org.lineageos.twelve", "_x", "A.B"):
            self.assertTrue(wire.is_package_name(good), good)
        for bad in ("", ".a", "a.", "a..b", "1a", "a.1b", "not-a-package", "a b", "é", "a" * 256):
            self.assertFalse(wire.is_package_name(bad), bad)


def id3_frames(data: bytes) -> dict[str, bytes]:
    """The frames of an ID3v2.4 tag, read the way the format says (synchsafe sizes), independently of the writer."""
    assert data[:5] == b"ID3\x04\x00" and data[5] == 0
    total = sum((data[6 + index] & 0x7F) << (21 - 7 * index) for index in range(4))
    frames, at = {}, 10
    while at < 10 + total:
        name = data[at : at + 4].decode("ascii")
        size = sum((data[at + 4 + index] & 0x7F) << (21 - 7 * index) for index in range(4))
        assert data[at + 8 : at + 10] == b"\0\0"
        frames[name] = data[at + 10 : at + 10 + size]
        at += 10 + size
    assert at == 10 + total
    return frames


class Tones(unittest.TestCase):
    def test_the_tags_and_the_picture_read_back(self) -> None:
        tone = tones.TONES[2]
        data = tones.mp3(tone)
        frames = id3_frames(data)
        for name, text in (("TIT2", tone.title), ("TPE1", tone.artist), ("TALB", tone.album)):
            self.assertEqual(frames[name], b"\x03" + text.encode("utf-8"), name)
        encoding, rest = frames["APIC"][0], frames["APIC"][1:]
        mime, rest = rest.split(b"\0", 1)
        self.assertEqual((encoding, mime, rest[0], rest[1]), (0, b"image/png", 3, 0))
        image = rest[2:]
        self.assertEqual(image[:8], b"\x89PNG\r\n\x1a\n")
        at, pixels, size = 8, b"", None
        while at < len(image):
            (length,) = struct.unpack(">I", image[at : at + 4])
            kind, body = image[at + 4 : at + 8], image[at + 8 : at + 8 + length]
            (crc,) = struct.unpack(">I", image[at + 8 + length : at + 12 + length])
            self.assertEqual(crc, zlib.crc32(kind + body) & 0xFFFFFFFF, kind)
            if kind == b"IHDR":
                size = struct.unpack(">IIBBBBB", body)
            elif kind == b"IDAT":
                pixels += body
            at += 12 + length
        self.assertEqual(size, (tones.PICTURE_SIDE, tones.PICTURE_SIDE, 8, 2, 0, 0, 0))
        raw = zlib.decompress(pixels)
        row = b"\0" + bytes(tone.color) * tones.PICTURE_SIDE
        self.assertEqual(raw, row * tones.PICTURE_SIDE)

    def test_the_audio_is_whole_frames_of_one_kind(self) -> None:
        data = tones.mp3(tones.TONES[0], 10)
        tag = 10 + sum((data[6 + index] & 0x7F) << (21 - 7 * index) for index in range(4))
        body = data[tag:]
        self.assertEqual(len(body) % tones.FRAME_BYTES, 0)
        for at in range(0, len(body), tones.FRAME_BYTES):
            self.assertEqual(body[at : at + 4], tones.FRAME_HEADER)
            self.assertEqual(body[at + 4 : at + tones.FRAME_BYTES], bytes(tones.FRAME_BYTES - 4))
        # MPEG-1, layer III, no CRC; 128 kbit/s, 44.1 kHz, no padding; mono: the frame is 144 * 128000 // 44100 bytes.
        header = int.from_bytes(tones.FRAME_HEADER, "big")
        self.assertEqual(header >> 21, 0x7FF)
        self.assertEqual((header >> 19) & 3, 3)
        self.assertEqual((header >> 17) & 3, 1)
        self.assertEqual((header >> 16) & 1, 1)
        self.assertEqual((header >> 12) & 0xF, 9)
        self.assertEqual((header >> 10) & 3, 0)
        self.assertEqual((header >> 9) & 1, 0)
        self.assertEqual((header >> 6) & 3, 3)
        self.assertEqual(144 * 128000 // 44100, tones.FRAME_BYTES)
        self.assertAlmostEqual(tones.audio_seconds(tones.mp3(tones.TONES[0])), 60.0, delta=0.05)

    def test_the_tracks_differ_and_the_title_with_a_comma_is_there(self) -> None:
        titles = [tone.title for tone in tones.TONES]
        self.assertEqual(len(set(titles)), 3)
        self.assertEqual(len({tone.color for tone in tones.TONES}), 3)
        self.assertIn("Tone, Three", titles)


UI = """<?xml version='1.0' encoding='UTF-8' standalone='yes' ?>
<hierarchy rotation="0">
  <node text="" resource-id="" content-desc="" clickable="false" bounds="[0,0][1080,2400]">
    <node text="Probe Tone One" resource-id="org.lineageos.twelve:id/title" content-desc="" clickable="false"
          bounds="[40,500][600,560]" />
    <node text="" resource-id="" content-desc="Library" clickable="true" bounds="[540,2200][700,2360]" />
    <node text="Hidden" resource-id="" content-desc="" clickable="true" bounds="[0,0][0,0]" />
  </node>
</hierarchy>"""

DENIED = (
    '11-15 17:00:01.000   591   591 I auditd  : type=1400 audit(0.0:1): avc:  denied  {{ call }} for  comm="{comm}" '
    "scontext={context} tcontext=u:r:system_server:s0 tclass=binder permissive=0"
)


class Helpers(unittest.TestCase):
    def test_the_screen_is_read_for_labels_and_taps(self) -> None:
        nodes = runner.parse_ui(UI)
        track = runner.labelled(nodes, "Probe Tone One")
        self.assertEqual(track.center, (320, 530))
        self.assertEqual(runner.labelled(nodes, "Library").center, (620, 2280))
        self.assertIsNone(runner.labelled(nodes, "Hidden"))
        self.assertIsNone(runner.labelled(nodes, "Missing"))
        self.assertEqual(runner.parse_ui("not xml"), [])
        self.assertIn("Library", runner.visible_labels(nodes))

    def test_denials_are_the_tools_only_when_they_can_be(self) -> None:
        shell = "u:r:shell:s0"
        lines = [
            DENIED.format(comm="app_process64", context=shell),
            DENIED.format(comm="kernarium_media", context=shell),
            DENIED.format(comm="dumpsys", context=shell),
            DENIED.format(comm="app_process64", context="u:r:system_app:s0"),
            DENIED.format(comm="Binder:1_2", context=shell),
        ]
        blocking, other = runner.judge_denials(lines)
        self.assertEqual(blocking, [lines[0], lines[1], lines[4]])
        self.assertEqual(other, [lines[2], lines[3]])

    def test_the_playing_now_is_judged_field_by_field(self) -> None:
        tone = tones.TONES[0]
        good = wire.Now(
            1,
            True,
            PLAYER,
            wire.STATE_PLAYING,
            1000,
            1.0,
            wire.ACTION_PAUSE | wire.ACTION_SEEK_TO,
            1,
            2,
            1,
            tone.title,
            tone.artist,
            tone.album,
            60000,
            0,
        )
        self.assertEqual(runner.judge_player_now(good, tone, PLAYER), [])
        for field, value in (
            ("package", "org.example.x"),
            ("state", 2),
            ("speed", 0.0),
            ("usage", 14),
            ("content", 4),
            ("playback_type", 2),
            ("title", "x"),
            ("artist", ""),
            ("album", "Album"),
            ("duration", 5000),
            ("position", 70000),
            ("actions", wire.ACTION_SEEK_TO),
        ):
            bad = wire.Now(**{**good.__dict__, field: value})
            self.assertTrue(runner.judge_player_now(bad, tone, PLAYER), field)
        self.assertTrue(runner.judge_player_now(wire.Now(1, False), tone, PLAYER))

    def test_what_a_session_offers_decides_the_status(self) -> None:
        now = wire.Now(
            1,
            True,
            PLAYER,
            wire.STATE_PLAYING,
            actions=wire.ACTION_PAUSE | wire.ACTION_SKIP_TO_NEXT,
        )
        self.assertEqual(runner.expected_status(wire.OP_PAUSE, now), wire.STATUS_SENT)
        self.assertEqual(runner.expected_status(wire.OP_TOGGLE, now), wire.STATUS_SENT)
        self.assertEqual(runner.expected_status(wire.OP_PLAY, now), wire.STATUS_NOT_SUPPORTED)
        self.assertEqual(runner.expected_status(wire.OP_NEXT, now), wire.STATUS_SENT)
        self.assertEqual(runner.expected_status(wire.OP_PREVIOUS, now), wire.STATUS_NOT_SUPPORTED)
        self.assertEqual(runner.expected_status(wire.OP_SEEK, now), wire.STATUS_NOT_SUPPORTED)

    def test_no_session_cases_cover_every_operation_and_every_refusal(self) -> None:
        cases = runner.no_session_cases()
        self.assertEqual({op for _, op, _, _, _ in cases} & set(range(1, 10)), set(range(1, 10)))
        self.assertEqual(
            {status for *_, status in cases},
            {wire.STATUS_NO_SESSION, wire.STATUS_NOT_SUPPORTED, wire.STATUS_FAILED},
        )


class StandIn:
    """A guest for the steps: `open_tool` starts the stand-in tool over real pipes, the rest is scripted."""

    def __init__(self, directory: pathlib.Path, flags: str = "", player: bool = False) -> None:
        self.directory, self.flags = directory, flags
        self.script = directory / "fake_tool.py"
        self.script.write_text(FAKE_TOOL)
        self.state = directory / "state.json"
        self.player = player
        self.mode, self.prop, self.shell_context = "-rwxr-xr-x", "1", "u:r:shell:s0:"
        self.tools: list[runner.Tool] = []
        self.sessions = ""
        #: When set, the guest has one tool process with this wrapper, this Java heap reserved (MiB), this private dirty memory
        #: (kB) and this growth limit property: (wrapper text, reserved, private dirty, growth limit).
        self.memory: tuple[str, int, int, str] | None = None
        self.listed = False
        if player:
            self.write_state(
                {
                    "package": PLAYER,
                    "state": 3,
                    "position": 5000,
                    "stamp": time.time(),
                    "version": 0,
                    "title": tones.TONES[0].title,
                    "artwork": 77,
                    "gone": False,
                    "actions": 2 | 4 | 8 | 16 | 32 | 64 | 256 | 512 | 1,
                }
            )

    def write_state(self, data: dict) -> None:
        write_state(self.state, data)

    def open_tool(self, arguments: str = "serve 1") -> runner.Tool:
        tool = runner.Tool(
            [
                sys.executable,
                "-I",
                "-B",
                str(self.script),
                str(INTEGRATION),
                self.flags,
                str(self.state) if self.player else "",
                str(HERE),
            ]
        )
        self.tools.append(tool)
        return tool

    def run(self, command: str, timeout: float = 60) -> runner.Row:
        if command.startswith(f"{runner.COMMAND} "):
            arguments = command.split(" ", 1)[1]
            for expected_arguments, status in runner.USAGE_CASES:
                if arguments == expected_arguments:
                    return runner.Row(status, "", "usage: kernarium_media serve VERSION\n")
        if command.startswith("am force-stop") and self.player:
            self.write_state({**json.loads(self.state.read_text()), "gone": True, "version": 99})
        if self.memory is not None:
            wrapper, reserved, dirty, growth = self.memory
            if command.startswith("ps -A") and not self.listed:
                self.listed = (
                    True  # the process is there for the first look, and gone when the stream ends
                )
                return runner.Row(
                    0,
                    "  PID ARGS\n  321 app_process /system_ext/bin com.kernarium.media.Main serve 1\n",
                    "",
                )
            if command == "cat /proc/321/smaps_rollup":
                return runner.Row(
                    0,
                    f"Rss:              135000 kB\nPss:               45000 kB\nPrivate_Dirty:  {dirty} kB\n",
                    "",
                )
            if command.startswith("grep") and "/proc/321/smaps" in command:
                end = 0x7A00000000 + (reserved << 20)
                return runner.Row(
                    0, f"7a00000000-{end:x} rw-p 00000000 00:00 0   [anon:dalvik-main space]\n", ""
                )
            if command == f"cat {runner.WRAPPER_PATH}":
                return runner.Row(0, wrapper, "")
            if command == "getprop dalvik.vm.heapgrowthlimit":
                return runner.Row(0, growth + "\n", "")
        if command.startswith("ps -A"):
            return runner.Row(0, "  PID ARGS\n  123 ps -A\n", "")
        return runner.Row(0, "", "")

    def shell(self, command: str, timeout: float = 60) -> str:
        if command.startswith("ls -lZ"):
            return (
                f"{self.mode} 1 root shell u:object_r:system_file:s0 {runner.WRAPPER_PATH}\n"
                f"-rw-r--r-- 1 root shell u:object_r:system_file:s0 {runner.JAR_PATH}\n"
            )
        if command.startswith("command -v"):
            return runner.WRAPPER_PATH + "\n"
        if command.startswith("getprop"):
            return self.prop + "\n"
        if command == "id -Z":
            return self.shell_context + "\n"
        if command == "cmd media_session list-sessions":
            return self.sessions
        if command == "dumpsys media_session":
            data = json.loads(self.state.read_text()) if self.player else None
            if data is None or data["gone"]:
                return "Sessions Stack - have 0 sessions:\n"
            names = {1: "STOPPED", 2: "PAUSED", 3: "PLAYING"}
            return (
                f"Sessions Stack - have 1 sessions:\n    state=PlaybackState {{state={names[data['state']]}"
                f"({data['state']}), position=0}}\n"
            )
        return ""

    def close(self) -> None:
        for tool in self.tools:
            tool.stop()


class Steps(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="uml-mediabridge-test-")
        self.addCleanup(scratch.cleanup)
        self.directory = pathlib.Path(scratch.name)
        self.saved = {
            name: getattr(runner, name)
            for name in (
                "EXIT_SECONDS",
                "IDLE_SECONDS",
                "START_SECONDS",
                "FRAME_SECONDS",
                "QUIET_SECONDS",
                "SETTLE_QUIET_SECONDS",
                "RESULT_SECONDS",
                "EFFECT_SECONDS",
            )
        }
        runner.EXIT_SECONDS, runner.IDLE_SECONDS, runner.START_SECONDS, runner.FRAME_SECONDS = (
            3,
            0.6,
            20,
            10,
        )
        (
            runner.QUIET_SECONDS,
            runner.SETTLE_QUIET_SECONDS,
            runner.RESULT_SECONDS,
            runner.EFFECT_SECONDS,
        ) = 1, 1, 5, 8
        self.golden = wire.load_golden(GOLDEN)
        self.guests: list[StandIn] = []

    def tearDown(self) -> None:
        for guest in self.guests:
            guest.close()
        for name, value in self.saved.items():
            setattr(runner, name, value)

    def guest(self, flags: str = "", player: bool = False) -> StandIn:
        guest = StandIn(self.directory, flags, player)
        self.guests.append(guest)
        return guest

    def fails(self, step, *arguments, text: str = "") -> None:
        with self.assertRaises(Failure) as caught:
            step(*arguments)
        if text:
            self.assertIn(text, str(caught.exception))

    def test_the_tool_memory_is_read_from_the_process_files(self) -> None:
        rollup = (
            "Rss:              135000 kB\nPss:               45000 kB\nPrivate_Clean:      1000 kB\n"
            "Private_Dirty:      36000 kB\n"
        )
        regions = "7a00000000-7a04000000 rw-p 00000000 00:00 0   [anon:dalvik-main space (region space)]\n"
        costs, heap = runner.tool_memory(rollup, regions)
        self.assertEqual({"Rss": 135000, "Pss": 45000, "Private_Dirty": 36000}, costs)
        self.assertEqual(64, heap)
        self.assertEqual(({}, None), runner.tool_memory("", ""))

    def test_the_tool_memory_step_notes_what_it_cannot_measure_and_what_the_cap_does_not_hold(
        self,
    ) -> None:
        guest = self.guest()
        report = runner.Report()
        runner.MEMORY_SETTLE_SECONDS = 0
        runner.check_tool_memory(guest, report)
        self.assertEqual("NOTE", report.rows[-1][1])
        self.assertIn("no process of the tool", report.rows[-1][2])

    def test_the_tool_memory_is_held_to_the_cap_that_the_wrapper_claims(self) -> None:
        runner.MEMORY_SETTLE_SECONDS = 0
        plain = 'base=/system_ext\nexec app_process $base/bin com.kernarium.media.Main "$@"\n'
        capped = (
            'base=/system_ext\nexec app_process -Xmx64m $base/bin com.kernarium.media.Main "$@"\n'
        )
        # (wrapper, reserved MiB, private dirty kB, growth limit) -> the row's status and a word of its detail
        cases = (
            (
                capped,
                512,
                35_000,
                "192m",
                "FAIL",
                "not in force",
            ),  # the runtime's own options win: the cap holds nothing
            (capped, 64, 35_000, "192m", "PASS", "under the wrapper's cap"),
            (
                capped,
                512,
                35_000,
                "48m",
                "PASS",
                "under the wrapper's cap",
            ),  # the platform's growth limit is the ceiling
            (plain, 512, 35_000, "192m", "PASS", "no cap of its own"),
            (
                plain,
                512,
                400_000,
                "192m",
                "FAIL",
                "private dirty",
            ),  # a start that costs far more than it did
        )
        for wrapper, reserved, dirty, growth, status, word in cases:
            guest = self.guest()
            guest.memory = (wrapper, reserved, dirty, growth)
            report = runner.Report()
            runner.check_tool_memory(guest, report)
            self.assertEqual(
                status, report.rows[-1][1], (wrapper, reserved, dirty, growth, report.rows[-1])
            )
            self.assertIn(word, report.rows[-1][2])

    def test_the_image_and_the_command_line(self) -> None:
        guest = self.guest()
        self.assertIn("ro.kernarium.media_bridge=1", runner.check_image(guest))
        self.assertIn("answered", runner.check_usage(guest))
        guest.mode = "-rwxrwxrwx"
        self.fails(runner.check_image, guest, text="mode 755")
        guest.mode, guest.prop = "-rwxr-xr-x", "0"
        self.fails(runner.check_image, guest, text="not 1")
        guest.prop, guest.shell_context = "1", "u:r:su:s0"
        self.fails(runner.check_image, guest, text="not u:r:shell:s0")

    def test_an_idle_stream(self) -> None:
        self.assertIn("status 0", runner.check_idle_stream(self.guest()))

    def test_the_host_bytes_the_tool_refuses_and_the_frames_it_skips(self) -> None:
        guest = self.guest()
        self.assertIn("refusals", runner.check_hostile_host(guest, self.golden))
        self.assertIn("three writes", runner.check_skips_and_splits(guest, self.golden))

    def test_commands_with_no_session_and_the_rate(self) -> None:
        self.assertIn("burst of 40", runner.check_commands_without_session(self.guest()))

    def test_a_session_that_exists_before_the_test_stops_it(self) -> None:
        guest = self.guest()
        guest.sessions = "Sessions:\n  tag=x, package=org.example.player\n"
        self.fails(runner.check_idle_stream, guest, text="org.example.player")

    def test_each_rule_removed_fails_its_step(self) -> None:
        refused = ("refuse-tool-magic", self.golden["refuse-tool-magic"][1])
        cases = (
            ("bad-hello", lambda guest: runner.check_idle_stream(guest), "HELLO"),
            ("serial-gap", lambda guest: runner.check_idle_stream(guest), "serial"),
            ("stay", lambda guest: runner.check_idle_stream(guest), "did not end"),
            ("exit-1", lambda guest: runner.check_idle_stream(guest), "status 1"),
            ("noisy", lambda guest: runner.check_idle_stream(guest), "diagnostic"),
            ("lenient", lambda guest: runner.refuses(guest, *refused), "did not end"),
            ("late-write", lambda guest: runner.refuses(guest, *refused), "after the bytes"),
            (
                "no-rate",
                lambda guest: runner.check_commands_without_session(guest),
                "rate is not kept",
            ),
        )
        for flag, step, text in cases:
            with self.subTest(flag):
                guest = self.guest(flag)
                self.fails(step, guest, text=text)

    def test_read_during_state_write_sees_the_previous_session(self) -> None:
        guest = self.guest(player=True)
        ended = {**json.loads(guest.state.read_text()), "gone": True}

        def read_mid_write(data, handle):
            handle.write("{")
            handle.flush()
            self.assertIn(
                "state=PlaybackState {state=PLAYING", guest.shell("dumpsys media_session")
            )
            handle.write(json.dumps(data)[1:])

        with mock.patch("media_bridge_fixture_state.json.dump", side_effect=read_mid_write):
            guest.write_state(ended)
        self.assertIn("have 0 sessions", guest.shell("dumpsys media_session"))

    def test_the_player_steps_follow_a_session(self) -> None:
        guest = self.guest(player=True)
        report = runner.Report()
        with contextlib.redirect_stdout(io.StringIO()):
            player = runner.Player(guest, PLAYER, tones.TONES[0], report)
            try:
                for name, step in (
                    ("first", player.first_now),
                    ("settle", player.settle),
                    ("picture", player.picture),
                    ("quiet", player.quiet),
                    ("toggle", player.pause_play_toggle),
                    ("seek", player.seek),
                    ("skip", player.skip),
                    ("others", player.other_package),
                    ("stop", player.stop_command),
                    ("ends", player.session_ends),
                ):
                    report.run(name, step)
            finally:
                player.stop()
        failed = [(name, detail) for name, status, detail in report.rows if status == "FAIL"]
        self.assertEqual(failed, [])
        self.assertEqual(
            [name for name, status, _ in report.rows if status == "PASS"],
            [
                "first",
                "settle",
                "the session's picture",
                "picture",
                "quiet",
                "toggle",
                "seek",
                "skip",
                "others",
                "stop",
                "ends",
            ],
        )

    def test_the_player_steps_notice_a_session_that_differs(self) -> None:
        for field, value in (("state", 2), ("title", "Other"), ("package", "org.example.x")):
            with self.subTest(field):
                guest = self.guest(player=True)
                guest.write_state({**json.loads(guest.state.read_text()), field: value})
                player = runner.Player(guest, PLAYER, tones.TONES[0], runner.Report())
                saved, runner.PLAY_SECONDS = runner.PLAY_SECONDS, 2
                try:
                    with self.assertRaises(Failure):
                        player.first_now()
                finally:
                    runner.PLAY_SECONDS = saved
                    player.stop()


if __name__ == "__main__":
    unittest.main()
