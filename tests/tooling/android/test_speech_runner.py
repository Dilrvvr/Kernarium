#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise speech proof verdicts without an Android guest."""

import array
from pathlib import Path
from contextlib import contextmanager
import hashlib
import io
import socket
import struct
import sys
import tempfile
import types
import unittest
from unittest.mock import Mock, call, patch
from xml.sax.saxutils import quoteattr
import zipfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "integration/android"))
import run_android_speech as runner
import speech_stub_host as wire

# Build 56, speech-first-logcat.log:13849 and speech-policy-logcat.log:15421.
# The framework logs this at the client process. PID and TID are fixture values.
DIRECT_BIND = (
    "12-07 03:56:33.057  3020  612 I TextToSpeech: Sucessfully bound to com.reecedunn.espeak\n"
)
WRAPPER_BIND = (
    "12-07 03:59:12.451  3020  612 I TextToSpeech: Sucessfully bound to android.kernarium.speech\n"
)


def golden_body(code: int, fields: dict[str, str]) -> tuple[bytes, tuple]:
    def number(key: str) -> int:
        return int(fields.pop(key))

    def number_or_label(key: str, *names: str) -> int:
        return names.index(fields.pop(key))

    def packed(layout: str, *values) -> tuple[bytes, tuple]:
        return struct.pack("<" + layout, *values), values

    if code in (wire.Kind.HELLO_G, wire.Kind.HELLO_H):
        major, minor = number("major"), number("minor")
        if major != 1:
            rest = bytes.fromhex(fields.pop("rest"))
            return struct.pack("<HH", major, minor) + rest, (major, minor, rest)
        if code == wire.Kind.HELLO_G:
            return packed("HHI", major, minor, number("window"))
        return packed(
            "HHIBBH", major, minor, number("sample-rate"), number("channels"), number("encoding"), 0
        )
    if code == wire.Kind.SPEAK:
        rate, pitch = number("rate"), number("pitch")
        tag = fields.pop("tag").encode("ascii")
        text = bytes.fromhex(fields.pop("text"))
        return struct.pack("<HHB", rate, pitch, len(tag)) + tag + struct.pack(
            "<H", len(text)
        ) + text, (rate, pitch, tag, text)
    if code == wire.Kind.STOP:
        return b"", ()
    if code == wire.Kind.CREDIT:
        return packed("Q", number("consumed"))
    if code in (wire.Kind.PREWARM, wire.Kind.VOICES):
        tags = fields.pop("tags")
        values = () if tags == "-" else tuple(tags.split(","))
        return wire.encode_tags(values), (values,)
    if code == wire.Kind.READER:
        return packed("B", number("on"))
    if code == wire.Kind.AVAIL:
        return packed(
            "BB",
            number_or_label("state", "off", "on"),
            number_or_label("reason", "none", "memory", "recording", "version"),
        )
    if code == wire.Kind.ACK:
        result = number_or_label("result", "accepted", "refused")
        detail = (
            number_or_label("class", "warm", "cold", "after-stop", "cold-after-stop")
            if result == 0
            else number_or_label("reason", "", "novoice", "busy", "limit", "bounds", "unavailable")
        )
        return packed("BB", result, detail)
    if code == wire.Kind.PCM:
        samples = bytes.fromhex(fields.pop("samples"))
        return samples, (samples,)
    if code == wire.Kind.RANGE:
        return packed("III", number("text-start"), number("text-end"), number("start-sample"))
    if code == wire.Kind.DONE:
        return packed(
            "BI",
            number_or_label("outcome", "complete", "stopped", "truncated", "failed"),
            number("sent-samples"),
        )
    raise AssertionError(f"unknown golden kind {code}")


def check_frame(name: str, stream: io.BytesIO, from_host: bool, expected: str) -> None:
    start = stream.tell()
    decoded = wire.read_frame(stream, from_host=from_host)
    assert decoded is not None, name
    if expected == "skip":
        assert wire.body_fields(decoded) is None, name
        return
    kind, *pairs = expected.split()
    fields = dict(pair.split("=", 1) for pair in pairs)
    code = wire.Kind[kind]
    ids = tuple(int(fields.pop(key)) for key in ("generation", "request", "chunk"))
    body, values = golden_body(code, fields)
    assert not fields, name
    assert (decoded.code, decoded.generation, decoded.request, decoded.chunk) == (code, *ids), name
    assert wire.body_fields(decoded) == values, name
    assert (
        wire.Frame(code, *ids, body).encode()
        == decoded.encode()
        == stream.getvalue()[start : stream.tell()]
    ), name


def check_vectors(fixture: Path) -> tuple[int, int, int, int]:
    frames: dict[str, bytes] = {}
    streams: dict[str, tuple[bytes, bool]] = {}
    count = rejected = refused = stream_count = 0
    for line in fixture.read_text().splitlines():
        if line.startswith("frame "):
            name, data = line[6:].split(": ", 1)
            frames[name] = bytes.fromhex(data)
        elif line.startswith("expect "):
            name, expected = line[7:].split(": ", 1)
            original = frames.pop(name)
            from_host = bool(original[9] & 0x80)
            stream = io.BytesIO(original)
            check_frame(name, stream, from_host, expected)
            assert stream.read() == b"", name
            count += 1
        elif line.startswith("reject "):
            label, data = line.split(": ", 1)
            _, name, direction, reason = label.split()
            try:
                wire.read_frame(io.BytesIO(bytes.fromhex(data)), from_host=direction == "by=guest")
            except wire.ProtocolError as problem:
                assert reason == f"reason={problem}", name
            except EOFError:
                assert reason == "reason=deadline", name
            else:
                raise AssertionError(f"accepted invalid vector {name}")
            rejected += 1
        elif line.startswith("refuse "):
            label, data = line.split(": ", 1)
            _, name, reason = label.split()
            frame = wire.read_frame(io.BytesIO(bytes.fromhex(data)), from_host=False)
            assert frame is not None and frame.code == wire.Kind.SPEAK, name
            assert reason == "reason=bounds" and not wire.speak_in_bounds(frame.body), name
            refused += 1
        elif line.startswith("stream "):
            label, data = line.split(": ", 1)
            _, name, direction = label.split()
            streams[name] = bytes.fromhex(data), direction == "by=guest"
        elif line.startswith("expect-stream "):
            name, expected = line[len("expect-stream ") :].split(": ", 1)
            payload, from_host = streams.pop(name)
            stream = io.BytesIO(payload)
            for item in expected.split(" | "):
                check_frame(name, stream, from_host, item)
            assert stream.read() == b"", name
            stream_count += 1
    assert (
        not frames
        and not streams
        and count >= 84
        and rejected >= 57
        and refused >= 18
        and stream_count >= 2
    )
    return count, rejected, refused, stream_count


PARAGRAPH = "Uses your Apple device's voices, and eSpeak NG for languages they don't cover."


def view(
    kind: str,
    *children: str,
    text: str = "",
    resource: str = "",
    description: str = "",
    package: str = runner.ENGINE,
    bounds: str = "[0,0][1080,2400]",
    **flags: str,
) -> str:
    states = {"checkable": "false", "clickable": "false", "long-clickable": "false", **flags}
    attributes = {
        "class": kind,
        "text": text,
        "resource-id": resource,
        "content-desc": description,
        "package": package,
        "bounds": bounds,
        **states,
    }
    opening = " ".join(f"{key}={quoteattr(value)}" for key, value in attributes.items())
    return f"<node {opening}>{''.join(children)}</node>"


def paragraph(text: str = PARAGRAPH, bounds: str = "[0,300][1080,420]", **flags: str) -> str:
    return view("android.widget.TextView", text=text, bounds=bounds, **flags)


def page(*content: str, title: str = "iOS voices", bar: tuple[str, ...] = ()) -> str:
    """The tree of the page under a platform theme: the action bar's title and the content view."""
    action_bar = view(
        "android.widget.FrameLayout",
        view(
            "android.view.ViewGroup",
            view("android.widget.TextView", text=title, bounds="[40,150][600,220]"),
            *bar,
            resource="android:id/action_bar",
        ),
        resource="android:id/action_bar_container",
    )
    body = view("android.widget.FrameLayout", *content, resource="android:id/content")
    overlay = view(
        "android.view.ViewGroup", action_bar, body, resource="android:id/decor_content_parent"
    )
    return f'<?xml version="1.0"?><hierarchy rotation="0">{view("android.widget.FrameLayout", overlay)}</hierarchy>'


def scroll(*children: str) -> str:
    return view("android.widget.ScrollView", *children)


def window(appearance: str, title: str = runner.ENGINE_PAGE, number: int = 3) -> str:
    """One window of `dumpsys window windows`, in the shape the pinned release prints."""
    apr = f"      apr={appearance}\n" if appearance else ""
    return (
        f"  Window #{number} Window{{1a2b3c{number} u0 {title}}}:\n"
        "    mDisplayId=0 taskId=12 mSession=Session{5d6e7f8 900:u0a10100}\n"
        "    mAttrs={(0,0)(fillxfill) sim={adjust=resize} ty=BASE_APPLICATION\n"
        "      fl=LAYOUT_IN_SCREEN DRAWS_SYSTEM_BAR_BACKGROUNDS\n"
        f"{apr}"
        "      bhv=DEFAULT}\n"
        "    Requested w=1080 h=2400 mLayoutSeq=7\n"
    )


def windows(*shown: str) -> str:
    return "WINDOW MANAGER WINDOWS (dumpsys window windows)\n" + "".join(shown)


class ThemedGuest:
    """The shell of a guest whose engine page takes these appearance flags in each night mode."""

    def __init__(self, theme: dict[str, str], tree: str, mode: str = "auto", stuck: bool = False):
        self.theme, self.tree, self.mode, self.stuck = theme, tree, mode, stuck
        self.commands: list[str] = []

    def shell(self, guest, command: str, timeout: int = 15) -> str:
        self.commands.append(command)
        if command.startswith("cmd uimode night"):
            value = command.removeprefix("cmd uimode night").strip()
            if value and not self.stuck:
                self.mode = value
            return f"Night mode: {self.mode}\n"
        if command == "dumpsys window windows":
            return windows(window(self.theme.get(self.mode, "")))
        return f"UI hierchary dumped\n{self.tree}"


# Theme.DeviceDefault.Settings: dark icons over the light bar, light icons in night mode.
SETTINGS_THEME = {"no": "LIGHT_STATUS_BARS LIGHT_NAVIGATION_BARS", "yes": ""}


def once(description: str, seconds: float, poll):
    result = poll()
    if result is None:
        raise runner.Failure(f"timed out waiting for {description}")
    return result


class SpeechRunnerTest(unittest.TestCase):
    def test_voice_catalog_checks_all_selections_in_bounded_replies(self):
        catalog = {"voices": "139", "selections": "126"}
        probe = Mock(spec=runner.Probe)

        def reply(mode):
            return catalog if mode == "voices" else {"selections": mode.rsplit(":", 1)[-1]}

        probe.run.side_effect = reply

        self.assertEqual(runner.check_voices(probe), catalog)
        self.assertEqual(
            probe.run.call_args_list,
            [
                call("voices"),
                call("voice-selections:0:16"),
                call("voice-selections:16:16"),
                call("voice-selections:32:16"),
                call("voice-selections:48:16"),
                call("voice-selections:64:16"),
                call("voice-selections:80:16"),
                call("voice-selections:96:16"),
                call("voice-selections:112:14"),
            ],
        )

    def test_voice_catalog_rejects_an_incomplete_selection_batch(self):
        probe = Mock(spec=runner.Probe)
        probe.run.side_effect = [
            {"voices": "139", "selections": "17"},
            {"selections": "16"},
            {"selections": "0"},
        ]

        with self.assertRaisesRegex(runner.Failure, "incomplete voice selections at offset 16"):
            runner.check_voices(probe)

    def test_engine_page_is_the_title_and_one_paragraph(self):
        runner.check_engine_page(page(scroll(paragraph())), PARAGRAPH)

    def test_engine_page_rejects_a_second_widget(self):
        for extra in (paragraph("More"), view("android.widget.ImageView")):
            with self.assertRaisesRegex(runner.Failure, "not its one paragraph"):
                runner.check_engine_page(page(scroll(paragraph()), extra), PARAGRAPH)

    def test_engine_page_rejects_a_missing_paragraph(self):
        with self.assertRaisesRegex(runner.Failure, "not its one paragraph"):
            runner.check_engine_page(page(scroll()), PARAGRAPH)

    def test_engine_page_rejects_a_different_string(self):
        with self.assertRaisesRegex(runner.Failure, "not its one paragraph"):
            runner.check_engine_page(page(scroll(paragraph("Another paragraph."))), PARAGRAPH)
        with self.assertRaisesRegex(runner.Failure, "exactly its two strings"):
            runner.check_engine_page(page(scroll(paragraph()), title="Speech"), PARAGRAPH)
        up = view("android.widget.ImageButton", description="Navigate up")
        with self.assertRaisesRegex(runner.Failure, "exactly its two strings"):
            runner.check_engine_page(page(scroll(paragraph()), bar=(up,)), PARAGRAPH)

    def test_engine_page_rejects_a_paragraph_behind_the_title(self):
        with self.assertRaisesRegex(runner.Failure, "not below its title"):
            runner.check_engine_page(page(scroll(paragraph(bounds="[0,100][1080,220]"))), PARAGRAPH)

    def test_engine_page_rejects_controls_and_other_windows(self):
        for flag in ("checkable", "clickable", "long-clickable"):
            with self.assertRaisesRegex(runner.Failure, "has controls"):
                runner.check_engine_page(page(scroll(paragraph(**{flag: "true"}))), PARAGRAPH)
        dialog = view("android.widget.FrameLayout", package="android")
        with self.assertRaisesRegex(runner.Failure, "only the engine page"):
            runner.check_engine_page(
                page(scroll(paragraph())).replace("</hierarchy>", f"{dialog}</hierarchy>"),
                PARAGRAPH,
            )

    def test_page_description_is_the_resource_as_shown(self):
        with tempfile.TemporaryDirectory() as directory:
            strings = Path(directory) / "strings.xml"
            strings.write_text(
                "<resources><string name='speech_about_description'>"
                "This device\\'s voices.</string></resources>"
            )
            with patch.object(runner, "PAGE_STRINGS", strings):
                self.assertEqual(runner.page_description(), "This device's voices.")
        self.assertNotIn("\\", runner.page_description())

    def engine_page_run(self, themed: ThemedGuest, component: str = "SpeechAboutActivity") -> Mock:
        probe = Mock()
        probe.run.return_value = {"component": f"{runner.ENGINE}/{runner.ENGINE}.{component}"}
        with (
            patch.object(runner, "shell", themed.shell),
            patch.object(runner, "until", once),
            patch("builtins.print"),
        ):
            runner.engine_page_row(Mock(), probe)
        return probe

    def test_engine_page_row_opens_what_the_settings_intent_names(self):
        tree = page(scroll(paragraph(runner.page_description())))
        themed = ThemedGuest(SETTINGS_THEME, tree)
        self.engine_page_run(themed).run.assert_called_once_with("settings-page")
        self.assertEqual(themed.commands[-1], "input keyevent KEYCODE_HOME")
        with self.assertRaisesRegex(runner.Failure, "would open"):
            self.engine_page_run(ThemedGuest(SETTINGS_THEME, tree), "Other")

    def test_engine_page_row_requires_status_bars_that_follow_night_mode(self):
        tree = page(scroll(paragraph(runner.page_description())))
        themed = ThemedGuest(SETTINGS_THEME, tree)
        self.engine_page_run(themed)
        self.assertEqual(
            [command for command in themed.commands if command.startswith("cmd uimode")],
            [
                "cmd uimode night",
                "cmd uimode night no",
                "cmd uimode night yes",
                "cmd uimode night auto",
            ],
        )
        # The plain day-night theme leaves white icons on the light bar; a light-only one leaves dark on dark.
        for theme, problem in (
            ({}, "timed out waiting for light status bars.*night mode off"),
            (
                {"no": "LIGHT_STATUS_BARS", "yes": "LIGHT_STATUS_BARS"},
                "timed out waiting for no light status bars.*night mode on",
            ),
        ):
            themed = ThemedGuest(theme, tree, mode="yes")
            with self.assertRaisesRegex(runner.Failure, problem):
                self.engine_page_run(themed)
            self.assertEqual(themed.mode, "yes")
        with self.assertRaisesRegex(runner.Failure, "night mode is not no"):
            self.engine_page_run(ThemedGuest(SETTINGS_THEME, tree, mode="yes", stuck=True))

    def test_light_status_bars_are_the_engine_page_windows_own(self):
        other = window("LIGHT_STATUS_BARS", title="StatusBar", number=1)
        light = "LIGHT_STATUS_BARS LIGHT_NAVIGATION_BARS"
        self.assertIs(runner.light_status_bars(windows(window(light))), True)
        for appearance in ("", "LIGHT_NAVIGATION_BARS FORCE_LIGHT_NAVIGATION_BARS"):
            self.assertIs(
                runner.light_status_bars(windows(other, window(appearance), other)), False
            )
        # Absent, leaving, unread, or two windows that disagree: no verdict yet.
        for report in (
            windows(other),
            windows(window(light, title=f"{runner.ENGINE_PAGE} EXITING")),
            windows(window(light).replace("mAttrs=", "mOther=")),
            windows(window(light), window("", number=4)),
        ):
            self.assertIsNone(runner.light_status_bars(report))

    def test_wire_matches_frozen_fixture(self):
        fixture = (
            Path(__file__).resolve().parents[2] / "unit/andarium/fixtures/speech-golden-frames.txt"
        )
        frames, rejects, refusals, streams = check_vectors(fixture)
        print(
            f"PASS speech stub wire: {frames} frames, {rejects} rejects, {refusals} refusals, {streams} streams"
        )

    def test_hold_uses_the_original_connection(self):
        host, peer = socket.socketpair()
        with host, peer:
            self.assertGreaterEqual(wire.idle_hold(host, 0.01), 0.01)
            peer.sendall(b"unexpected engine hello")
            with self.assertRaisesRegex(wire.ProtocolError, "unexpectedly readable or closed"):
                wire.idle_hold(host, 0.01)
            host.recv(1024)
            peer.close()
            with self.assertRaisesRegex(wire.ProtocolError, "unexpectedly readable or closed"):
                wire.idle_hold(host, 0.01)

    def test_tones_identify_requests_and_continue_across_frames(self):
        first, second = map(wire.tone_frequency, (1, 2))
        self.assertNotEqual(first, second)
        a, b = (wire.tone(request, 0, 1024) for request in (1, 2))
        self.assertNotEqual(a, b)
        self.assertEqual(len(a), 2048)
        self.assertEqual(a, wire.tone(1, 0, 123) + wire.tone(1, 123, 901))
        self.assertNotEqual(a, bytes(len(a)))

    def test_stub_sends_the_correlated_pcm_and_stops_before_the_next_ack(self):
        connection, peer = socket.socketpair()
        peer.settimeout(5)
        stub = wire.StubHost(0, connection=connection)
        try:
            with peer.makefile("rb") as stream:

                def send(kind, generation, request, chunk, body):
                    peer.sendall(wire.Frame(kind, generation, request, chunk, body).encode())

                def receive(kind):
                    frame = wire.read_frame(stream, from_host=True)
                    self.assertEqual(frame.code, kind)
                    return frame

                send(wire.Kind.HELLO_G, 0, 0, 0, struct.pack("<HHI", 1, 0, 32768))
                receive(wire.Kind.HELLO_H)
                receive(wire.Kind.VOICES)
                receive(wire.Kind.AVAIL)
                stopped = stub.plan("flush-before-ack")
                speak = (
                    struct.pack("<HHB", 100, 100, 5) + b"en-US" + struct.pack("<H", 6) + b"Hello."
                )
                send(wire.Kind.SPEAK, 1, 1, 1, speak)
                runner.phase_reached(stub, stopped, "speak")
                send(wire.Kind.STOP, 1, 1, 0, b"")
                self.assertEqual(receive(wire.Kind.ACK).request, 1)
                self.assertEqual(wire.body_fields(receive(wire.Kind.DONE)), (1, 0))
                trial = stub.plan("normal")
                send(wire.Kind.SPEAK, 1, 2, 1, speak)
                self.assertEqual(receive(wire.Kind.ACK).request, 2)
                receive(wire.Kind.RANGE)
                pcm = b"".join(receive(wire.Kind.PCM).body for _ in range(3))
                self.assertEqual(wire.body_fields(receive(wire.Kind.DONE)), (0, len(pcm) // 2))
                self.assertEqual(hashlib.sha256(pcm).hexdigest(), trial.pcm_sha256)
                self.assertTrue(stopped.stopped)
        finally:
            stub.close()
            peer.close()

    def test_sink_requires_independent_tone_and_rejects_stopped_tone(self):
        rate = wire.SAMPLE_RATE
        stopped = [(1, 2, 0, 180)]
        good = array.array("h", wire.tone(2, 0, 4096))
        runner.verify_sink(good, rate, 0, 0, stopped)
        stale = array.array("h", wire.tone(1, 0, 2048) + wire.tone(2, 0, 2048))
        with self.assertRaisesRegex(runner.Failure, "stopped request's tone followed"):
            runner.verify_sink(stale, rate, 0, 0, stopped)
        with self.assertRaisesRegex(runner.Failure, "missed the independent caller"):
            runner.verify_sink(array.array("h", [0] * 4096), rate, 0, 0, stopped)

    def test_stub_aborts_tcp_before_done_after_consumption_credit(self):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            stub = wire.StubHost(listener.getsockname()[1])
            try:
                listener.settimeout(5)
                trial = stub.plan("kill-before-done")
                peer, _ = listener.accept()
                with peer, peer.makefile("rb") as stream:
                    peer.settimeout(5)
                    hello = wire.Frame(wire.Kind.HELLO_G, 0, 0, 0, struct.pack("<HHI", 1, 0, 32768))
                    peer.sendall(hello.encode())
                    for kind in (wire.Kind.HELLO_H, wire.Kind.VOICES, wire.Kind.AVAIL):
                        self.assertEqual(wire.read_frame(stream, from_host=True).code, kind)
                    speak = (
                        struct.pack("<HHB", 100, 100, 5)
                        + b"en-US"
                        + struct.pack("<H", 6)
                        + b"Hello."
                    )
                    peer.sendall(wire.Frame(wire.Kind.SPEAK, 1, 1, 1, speak).encode())
                    for kind in (wire.Kind.ACK, wire.Kind.RANGE, *([wire.Kind.PCM] * 3)):
                        self.assertEqual(wire.read_frame(stream, from_host=True).code, kind)
                    runner.phase_reached(stub, trial, "pcm")
                    consumed = 2 * wire.STUB_PCM_BYTES
                    credit = wire.Frame(wire.Kind.CREDIT, 1, 0, 0, struct.pack("<Q", consumed))
                    peer.sendall(credit.encode())
                    with self.assertRaises(ConnectionResetError):
                        wire.read_frame(stream, from_host=True)
                    self.assertEqual(trial.phase, "killed")
                    self.assertEqual(trial.confirmed_bytes, consumed)
            finally:
                stub.close()

    def test_recovery_requires_its_exact_prefix_and_independent_suffix(self):
        prefix = wire.tone(1, 0, 2048)
        wanted = wire.tone(2, 0, 2048) * 2 + bytes(4096)
        drifted = wanted[:-20]
        trial = wire.Trial(
            "kill-after-pcm", byte_count=len(prefix), pcm_sha256=hashlib.sha256(prefix).hexdigest()
        )
        self.assertEqual(
            runner.verify_recovery_pcm(prefix + drifted, trial, wanted), (len(prefix), 20)
        )
        with self.assertRaisesRegex(runner.Failure, "exact host prefix"):
            runner.verify_recovery_pcm(bytes(len(prefix)) + drifted, trial, wanted)
        with self.assertRaisesRegex(runner.Failure, "does not match"):
            runner.verify_recovery_pcm(
                prefix + bytes(4096) + wire.tone(2, 0, 2048) * 2, trial, wanted
            )
        with self.assertRaisesRegex(runner.Failure, "suffix duration"):
            try:
                runner.verify_recovery_pcm(prefix + wanted + bytes(224), trial, wanted)
            except runner.Failure as failed:
                self.assertIn("suffix duration", str(failed))
                raise

    def test_recovery_requires_credited_pcm_before_fallback(self):
        frame = wire.STUB_PCM_BYTES
        full = wire.tone(1, 0, frame) + wire.tone(1, frame, frame // 2)
        confirmed = full[: 2 * frame]
        suffix = wire.tone(2, 0, 4096)
        trial = wire.Trial(
            "kill-before-done",
            request=1,
            byte_count=len(full),
            confirmed_bytes=len(confirmed),
            pcm_sha256=hashlib.sha256(full).hexdigest(),
        )
        for prefix in (confirmed, full):
            try:
                recovery = runner.verify_recovery_pcm(prefix + suffix, trial, suffix)
            except runner.Failure as error:
                self.fail(str(error))
            self.assertEqual(recovery, (len(prefix), 0))
        for bad in (full[:frame], full[frame : 2 * frame] + full[:frame]):
            with self.assertRaisesRegex(runner.Failure, "exact host prefix"):
                runner.verify_recovery_pcm(bad + suffix, trial, suffix)
        with self.assertRaisesRegex(runner.Failure, "partial host PCM frame"):
            runner.verify_recovery_pcm(full[: 2 * frame + 32] + suffix, trial, suffix)
        trial.confirmed_bytes = len(full)
        with self.assertRaisesRegex(runner.Failure, "exact host prefix"):
            runner.verify_recovery_pcm(confirmed + suffix, trial, suffix)

    def test_flush_requires_each_callers_own_pcm(self):
        trials = [
            wire.Trial(
                "normal",
                text_sha256=hashlib.sha256(text).hexdigest(),
                byte_count=8192,
                pcm_sha256=str(index),
            )
            for index, text in enumerate((runner.INDEPENDENT_SAMPLE, runner.REPLACEMENT_SAMPLE))
        ]
        result = {
            "independent_bytes": "8192",
            "replacement_bytes": "8192",
            "independent_pcm_sha256": "0",
            "replacement_pcm_sha256": "1",
        }
        runner.verify_later_callers(result, trials)
        for caller in ("independent", "replacement"):
            with self.assertRaisesRegex(runner.Failure, f"{caller} caller did not receive"):
                runner.verify_later_callers(
                    {**result, f"{caller}_pcm_sha256": "old-request"}, trials
                )

    def test_unshown_sink_does_not_fail_successful_rows(self):
        @contextmanager
        def boot(_options, _adb, _private, _attempt, *, speech_forward):
            self.assertTrue(speech_forward)
            yield Mock(), Mock()

        probe = Mock()
        probe.await_reply.return_value = {"verdict": "READY"}
        with tempfile.TemporaryDirectory() as directory:
            options = types.SimpleNamespace(work_dir=Path(directory), probe_apk=Path("probe.apk"))
            with (
                patch.object(runner, "boot", boot),
                patch.object(runner, "install_probe"),
                patch.object(runner, "Probe", return_value=probe),
                patch.object(runner, "host_profile_rows", return_value=(False, "espeak")),
                patch.object(runner, "check_logs") as audit,
                patch.object(runner.guest_tools, "check_color_crashes"),
                patch("sys.stdout", new=io.StringIO()),
            ):
                try:
                    self.assertFalse(runner.run_host_profile(options, Path("adb")))
                except runner.Failure as failed:
                    self.fail(str(failed))
                audit.assert_called_once()
                probe.close.assert_called_once()

    def test_han_expectation_uses_the_reported_guest_locale(self):
        for locale, tag in (
            ("en-US", "zh-CN"),
            ("ja-JP", "ja"),
            ("zh-Hant", "zh-TW"),
            ("zh-Hant-MO", "zh-HK"),
            ("zh-Hant-HK", "zh-HK"),
            ("zh-Hans-CN", "zh-CN"),
        ):
            self.assertEqual(runner.expected_han(locale), tag)

    def test_wire_unknown_kind_preserves_alignment(self):
        unknown = wire.Frame(0x90, 19, 0, 0, b"\x00KSPH")
        known = wire.Frame(wire.Kind.VOICES, 19, 0, 0, wire.encode_tags(("en-US",)))
        data = io.BytesIO(unknown.encode() + known.encode())
        self.assertEqual(wire.read_frame(data, from_host=True), unknown)
        self.assertEqual(wire.read_frame(data, from_host=True), known)
        self.assertIsNone(wire.read_frame(data, from_host=True))
        with self.assertRaises(EOFError):
            wire.read_frame(io.BytesIO(known.encode()[:-1]), from_host=True)

    def test_shell_peer_requires_eacces_and_cleans_up(self):
        for reply in ("connect: errno=13 EACCES\n", "connect: ok\n", "connect: errno=2 ENOENT\n"):
            with patch.object(runner, "adb_text") as adb, patch.object(runner, "shell") as commands:
                commands.side_effect = (reply, "")
                guest = Mock()
                if "EACCES" in reply:
                    runner.check_shell_peer(guest, Path("probe.dex"))
                else:
                    with self.assertRaisesRegex(runner.Failure, "did not get EACCES"):
                        runner.check_shell_peer(guest, Path("probe.dex"))
                adb.assert_called_once_with(
                    guest, "push", "probe.dex", "/data/local/tmp/speech-vsockprobe.dex", timeout=60
                )
                commands.assert_called_with(guest, "rm -f /data/local/tmp/speech-vsockprobe.dex")

    def test_forced_idle_requires_actual_idle_and_unforces_on_failure(self):
        for state in ("ACTIVE", "IDLE"):
            with patch.object(runner, "shell", side_effect=("", state + "\n", "")) as commands:
                guest = Mock()
                expected = "guest did not enter" if state == "ACTIVE" else "synthetic row failure"
                with self.assertRaisesRegex(runner.Failure, expected):
                    with runner.forced_idle(guest):
                        raise runner.Failure("synthetic row failure")
                commands.assert_called_with(guest, "dumpsys deviceidle unforce")

    def test_absence_uses_root_only_in_disposable_enforcing_guest(self):
        guest = Mock()
        rooted = Mock()
        rooted.su.return_value = "Success"
        probe = Mock()
        probe.await_reply.return_value = {"verdict": "READY"}
        visited = []

        @contextmanager
        def boot(options, adb, private, attempt, *, root):
            self.assertTrue(root)
            self.assertEqual(attempt, "absent")
            self.assertTrue(private.is_dir())
            visited.append(private)
            yield guest, None

        with tempfile.TemporaryDirectory() as directory:
            options = types.SimpleNamespace(work_dir=Path(directory), probe_apk=Path("probe.apk"))
            with (
                patch.object(runner, "boot", boot),
                patch.object(runner, "shell") as shell,
                patch.object(runner.root_tools, "Launch", return_value=rooted),
                patch.object(runner.root_tools, "set_up_magisk_app"),
                patch.object(
                    runner.root_tools, "grant_shell_su", return_value="uid=0(root)"
                ) as grant,
                patch.object(runner, "install_probe"),
                patch.object(runner, "select_engine"),
                patch.object(runner, "Probe", return_value=probe),
                patch.object(runner, "stats", return_value={"nested": 0, "engineIdentity": 0}),
                patch.object(runner.guest_tools, "check_color_crashes"),
                patch.object(runner, "check_logs") as check_policy,
                patch("sys.stdout", new=io.StringIO()),
            ):
                permissive_after_grant = False

                def shell_reply(_guest, command):
                    if command == "getenforce":
                        return (
                            "Permissive" if permissive_after_grant and grant.called else "Enforcing"
                        )
                    self.assertEqual(command, f"pm list packages --user 0 {runner.ESPEAK}")
                    return ""

                shell.side_effect = shell_reply
                runner.check_absent_package(options, Path("adb"))
                rooted.su.assert_called_once_with(f"pm uninstall --user 0 {runner.ESPEAK}")
                probe.run.assert_any_call("unusable")
                check_policy.assert_not_called()
                self.assertFalse(visited[0].exists())

                rooted.su.reset_mock()
                grant.reset_mock()
                permissive_after_grant = True
                with self.assertRaisesRegex(runner.Failure, "test root must preserve"):
                    runner.check_absent_package(options, Path("adb"))
                rooted.su.assert_not_called()
                self.assertFalse(visited[1].exists())

    def test_probe_replies_require_completed_status_records(self):
        ready = "INSTRUMENTATION_STATUS: verdict=READY\nINSTRUMENTATION_STATUS_CODE: 0\n"
        ok = (
            "INSTRUMENTATION_STATUS: token=1\n"
            "INSTRUMENTATION_STATUS: bytes=784\n"
            "INSTRUMENTATION_STATUS: verdict=PASS\n"
        )
        fail = (
            "INSTRUMENTATION_STATUS: verdict=FAIL\n"
            "INSTRUMENTATION_STATUS: diagnostic=WAV differs\n"
            "INSTRUMENTATION_STATUS: token=2\n"
            "INSTRUMENTATION_STATUS_CODE: 0\n"
        )
        self.assertEqual(runner.read_replies(ready + ok), {0: {"verdict": "READY"}})
        reports = runner.read_replies(ready + ok + "INSTRUMENTATION_STATUS_CODE: 0\n" + fail)
        self.assertEqual(reports[1]["bytes"], "784")
        self.assertEqual(reports[2]["diagnostic"], "WAV differs")
        with self.assertRaises(runner.Failure):
            runner.read_replies(ready + ready)

    def test_counters_require_numeric_complete_dump(self):
        dump = "\n" + "\n".join(f"{key}=0" for key in sorted(runner.COUNTERS))
        self.assertEqual(runner.read_counters("ACTIVITY MANAGER\n" + dump).keys(), runner.COUNTERS)
        self.assertEqual(runner.read_counters("requests=1"), {})
        with self.assertRaises(runner.Failure):
            runner.read_counters(dump + "\nrequests=3")
        with self.assertRaises(runner.Failure):
            runner.read_counters("nested=bad")

    def test_loss_paths_check_identity_and_deadline(self):
        prior = dict.fromkeys(runner.COUNTERS, 0)
        submitted = {"lastSubmissionMillis": 1000, "lastDeadlineMillis": 21000}
        result = prior | {"lastDeadlineAtMillis": 22000}
        for reason in ("clientReport", "deadline"):
            after = result | {reason: 1, "engineIdentity": 1}
            end_at = 1500 if reason == "clientReport" else 22500
            self.assertEqual(
                runner.loss_path(prior, after, submitted, end_at, 1480, 1550, 98, False), reason
            )
            with self.assertRaises(runner.Failure):
                runner.loss_path(prior, after, submitted, 22501, 1480, 1550, 98, False)
        for reason in ("packageChange", "innerError"):
            after = result | {reason: 1}
            self.assertEqual(
                runner.loss_path(prior, after, submitted, 1305, 1300, 4400, 98, True), reason
            )
            with self.assertRaises(runner.Failure):
                runner.loss_path(prior, after, submitted, 6401, 1300, 4400, 98, True)
        for unexpected in (
            {"engineIdentity": 2},
            {"nested": 1},
            {"innerError": 1},
            {"clientReport": 2},
        ):
            after = result | {"clientReport": 1} | unexpected
            with self.assertRaises(runner.Failure):
                runner.loss_path(prior, after, submitted, 2000, 1400, 1500, 98, False)
        for disable, reason in ((True, "packageChange"), (False, "clientReport")):
            with self.assertRaisesRegex(runner.Failure, "predates the loss command"):
                runner.loss_path(
                    prior, result | {reason: 1}, submitted, 1399, 1400, 1500, 98, disable
                )
        with self.assertRaisesRegex(runner.Failure, "at the chunk deadline"):
            runner.loss_path(
                prior, result | {"deadline": 1}, submitted, 21999, 1400, 1500, 98, False
            )
        with self.assertRaisesRegex(runner.Failure, "unexpected duration"):
            runner.loss_path(
                prior,
                result | {"deadline": 1},
                submitted | {"lastDeadlineMillis": 20500},
                22000,
                1400,
                1500,
                98,
                False,
            )

    def test_clock_mapping_and_pipelined_verdict(self):
        clock = runner.ClockMap(-500, -490, 0)
        clock.verify(runner.ClockMap(-499, -491, 0))
        with self.assertRaises(runner.ClockDiscontinuity):
            clock.verify(runner.ClockMap(-560, -550, 0))
        with self.assertRaises(runner.ClockDiscontinuity):
            clock.verify(runner.ClockMap(-500, -490, 20))
        before = {"chunks": 55, "deadline": 2}
        after = {
            "chunks": 57,
            "deadline": 3,
            "lastSubmissionMillis": 1000,
            "lastDeadlineMillis": 8572,
            "lastDeadlineAtMillis": 9572,
        }
        runner.pipeline_outcome(before, after, 40, 1000, 9650, 20000)
        with self.assertRaisesRegex(runner.Failure, "deadline window"):
            runner.pipeline_outcome(before, after, 40, 1000, 9571, 20000)
        with self.assertRaisesRegex(runner.Failure, "five seconds left"):
            runner.pipeline_outcome(before, after, 40, 1000, 9650, 13000)

    def test_bracket_requires_original_process_to_disappear(self):
        before = "before_pid=8 9\nbefore_time=48.91 390.55\nafter_time=50.21 400.05\n"
        self.assertEqual(runner.loss_bracket(before + "after_pid=\n"), (48910, 50210))
        self.assertEqual(runner.loss_bracket(before + "after_pid=10\n"), (48910, 50210))
        for bad in (before + "after_pid=8\n", before.replace("8 9", "") + "after_pid=\n", before):
            with self.assertRaises(runner.Failure):
                runner.loss_bracket(bad)

    def test_talkback_event_identifies_the_caller_and_engine(self):
        good = "12-07 03:56:40.704 522 612 I tts_speak_success: [android.kernarium.speech,10225,3020,7,eng,100,100,0,0,0]"
        self.assertTrue(runner.talkback_spoke(good, 10225, {3020}))
        self.assertFalse(runner.talkback_spoke(good, 10226, {3020}))
        self.assertFalse(runner.talkback_spoke(good, 10225, {3021}))
        self.assertFalse(
            runner.talkback_spoke(
                good.replace("android.kernarium.speech", "com.reecedunn.espeak"), 10225, {3020}
            )
        )
        self.assertFalse(runner.talkback_spoke(good.replace(",7,", ",0,"), 10225, {3020}))
        self.assertTrue(runner.talkback_failed_over(DIRECT_BIND, {3020}))
        self.assertFalse(runner.talkback_failed_over(DIRECT_BIND, {3021}))
        self.assertFalse(runner.talkback_failed_over(WRAPPER_BIND, {3020}))

    def locked_wake(self, shown_after_polls: int | None):
        shown = (
            "12-10 13:47:02.824   870   870 I KeyguardTransitionRepository: FINISHED transition: "
            "TransitionStep(from=OFF, to=LOCKSCREEN, value=1.0, transitionState=FINISHED)\n"
        )
        spoke = "12-10 13:47:04.000 522 612 I tts_speak_success: [android.kernarium.speech,10083,990,11,eng,100,100,0,0,0]\n"
        state = {"events": "", "polls": 0}
        commands = []

        def since(start, end=None):
            state["polls"] += 1
            if shown_after_polls is not None and state["polls"] == shown_after_polls:
                state["events"] += shown
            return state["events"][start:end]

        def shell(guest, command, timeout=15):
            commands.append(command)
            if command.startswith("dumpsys -t 3 activity -a services"):
                return "requested=true received=true hasBound=true"
            if command.startswith("pm list packages"):
                return f"package:{runner.TALKBACK} uid:10083"
            if command.startswith("pidof"):
                return "990"
            if command == "input keyevent KEYCODE_SLEEP":
                state["shown_at_sleep"] = shown in state["events"]
            if command == "input keyevent KEYCODE_WAKEUP":
                state["events"] += spoke
            return ""

        log = Mock()
        log.since.side_effect = since
        log.mark.side_effect = lambda _: len(state["events"])
        clock = iter(range(0, 10_000))
        with (
            patch.object(runner, "shell", side_effect=shell),
            patch.object(runner.time, "sleep"),
            patch.object(runner.time, "monotonic", side_effect=lambda: next(clock)),
        ):
            result = runner.speech_from_talkback(Mock(), log, locked=True)
        return result, commands, state

    def test_locked_wake_waits_for_the_lock_screen(self):
        pids, commands, state = self.locked_wake(shown_after_polls=3)
        self.assertEqual(pids, {990})
        self.assertEqual(
            commands[-2:], ["input keyevent KEYCODE_SLEEP", "input keyevent KEYCODE_WAKEUP"]
        )
        self.assertTrue(state["shown_at_sleep"])

    def test_locked_wake_requires_the_lock_screen(self):
        with self.assertRaisesRegex(runner.Failure, "lock screen shown"):
            self.locked_wake(shown_after_polls=None)

    def test_talkback_checks_switch_after_playback_until_disabled(self):
        events = WRAPPER_BIND
        log = Mock()
        log.mark.side_effect = lambda _: len(events) if log.mark.call_count > 1 else 0
        log.since.side_effect = lambda start, end: events[start:end]

        def set_enabled(guest, enabled):
            nonlocal events
            if not enabled:
                events += DIRECT_BIND

        with (
            patch.object(runner, "shell"),
            patch.object(runner, "talkback", side_effect=set_enabled),
            patch.object(runner, "speech_from_talkback", return_value={3020}),
        ):
            with self.assertRaisesRegex(runner.Failure, "TalkBack switched away"):
                runner.talkback_cycle(Mock(), log)
        log.mark.assert_called_with("talkback-disabled")

    def test_uptime_selection_and_policy(self):
        self.assertEqual(runner.guest_millis("48.91 390.55\n"), 48910)
        self.assertEqual(
            runner.node_center(
                '<hierarchy><node text="iOS voices" enabled="true" bounds="[20,40][60,80]"/></hierarchy>',
                "text",
                "iOS voices",
            ),
            (40, 60),
        )
        self.assertIsNone(runner.node_center("<hierarchy/>", "text", "iOS voices"))
        bad = (
            "avc: denied { find } scontext=u:r:kernarium_speech:s0:c14,c15 tcontext=u:r:other:s0 permissive=0",
            "avc: denied { write } scontext=u:r:untrusted_app_36:s0:c42,c56 tcontext=u:r:other:s0 permissive=0",
            "avc: denied { use } scontext=u:r:system_server:s0 tcontext=u:object_r:kernarium_speech:s0:c14,c15 permissive=0",
        )
        benign = (
            "avc: granted { find } scontext=u:r:kernarium_speech:s0:c14,c15 tcontext=u:r:other:s0 permissive=0",
            "avc: denied { find } scontext=u:r:isolated_app:s0:c14,c15 tcontext=u:r:other:s0 permissive=0",
            "avc: denied { find } scontext=u:r:kernarium_speech:s0:c14,c15 tcontext=u:r:other:s0 permissive=1",
            "avc: denied { write } scontext=u:r:untrusted_app_36:s0:c43,c56 tcontext=u:r:other:s0 permissive=0",
        )
        self.assertEqual(
            runner.policy_denials("\n".join(bad + benign), "u:r:untrusted_app_36:s0:c42,c56"),
            list(bad),
        )

    def test_enforcing_audit_from_first_image(self):
        # The four observed denials, with numeric process identities replaced by fixture values.
        audit = [
            f"12-07 03:56:{stamp}   262   262 I auditd  : avc:  denied  {{ find }} for pid={pid} "
            "uid=10014 name=activity scontext=u:r:kernarium_speech:s0:c14,c256,c512,c768 "
            "tcontext=u:object_r:activity_service:s0 tclass=service_manager permissive=0"
            for stamp, pid in (("40.704", 101), ("40.707", 101), ("51.133", 102), ("51.136", 102))
        ]
        self.assertEqual(
            runner.policy_denials("\n".join(audit), "u:r:untrusted_app_36:s0:c42,c56"), audit
        )

    def test_relay_audit_is_included(self):
        relay = "avc: denied { write } scontext=u:r:kernarium_speech_relay:s0 permissive=0"
        other = "avc: denied { write } scontext=u:r:kernarium_speech_test:s0 permissive=0"
        self.assertEqual(runner.policy_denials(f"{relay}\n{other}", ""), [relay])

    def test_canary_checks_every_dump_and_bugreport_member(self):
        with tempfile.TemporaryDirectory() as directory:
            logs = Path(directory)
            captures = {name: logs / name for name in ("logcat", "dumpsys", "crash")}
            canary = b"synthetic speech privacy marker"
            split = b"_" * (65536 - 10) + canary
            report = logs / "bugreport.zip"
            for path in captures.values():
                path.write_bytes(b"no speech text")
            with zipfile.ZipFile(report, "w") as archive:
                archive.writestr("report.txt", b"no speech text")
                archive.writestr("FS/other.txt", b"no speech text")
            runner.check_canary(canary, captures, report)
            for name, path in captures.items():
                path.write_bytes(split)
                with self.assertRaisesRegex(runner.Failure, f"leaked into {name}"):
                    runner.check_canary(canary, captures, report)
                path.write_bytes(b"no speech text")
            with zipfile.ZipFile(report, "w") as archive:
                archive.writestr("report.txt", b"no speech text")
                archive.writestr("FS/other.txt", split)
            with self.assertRaisesRegex(runner.Failure, "leaked into the bugreport"):
                runner.check_canary(canary, captures, report)

    def test_policy_rejects_denial_during_shutdown(self):
        marker = "12-07 08:09:33.915  101  101 I TtsProof: first-rows-end-62\n"
        # Build 58's denial arrived after the row marker, with fixture identities.
        denial = (
            "12-07 08:09:34.170  102  102 I auditd  : avc:  denied  { find } for pid=103 "
            "uid=10014 name=app_function scontext=u:r:kernarium_speech:s0:c14,c256,c512,c768 "
            "tcontext=u:object_r:app_function_service:s0 tclass=service_manager permissive=0\n"
        )
        with tempfile.TemporaryDirectory() as directory:
            private = Path(directory)
            options = types.SimpleNamespace(
                release=private, emulator=private, adb_port=1, memory="4G", boot_timeout=1
            )
            emulator, capture = Mock(), Mock()
            emulator.pid = 104
            emulator.poll.return_value = capture.poll.return_value = None

            def stop(process):
                self.assertIs(process, emulator)
                self.assertIsNone(capture.poll())
                emulator.poll.return_value = 0

            def drain(*, timeout):
                self.assertGreater(timeout, 0)
                self.assertEqual(emulator.poll(), 0)
                with (private / "first-logcat.log").open("a") as stream:
                    stream.write(denial)
                capture.poll.return_value = 0

            capture.wait.side_effect = drain
            with (
                patch.object(runner.subprocess, "Popen", side_effect=(emulator, capture)),
                patch.object(runner.boot_android, "parse_arguments", return_value=options),
                patch.object(runner.boot_android, "resolve_executable"),
                patch.object(runner.boot_android, "release_path"),
                patch.object(runner.boot_android, "emulator_command"),
                patch.object(runner.boot_android, "wait_for_adb"),
                patch.object(runner.boot_android, "wait_for_boot_completed", return_value=True),
                patch.object(runner.boot_android, "provision_guest"),
                patch.object(runner.boot_android, "stop_guest", side_effect=stop),
                patch.object(runner.boot_android, "disconnect_adb"),
                patch.object(runner.guest_tools, "check_color_crashes"),
            ):
                with runner.boot(options, Path("adb"), private, "first") as (_, log):
                    log.path.write_text(marker)
                    with self.assertRaisesRegex(runner.Failure, "still running"):
                        runner.check_logs(log, "")
                capture.terminate.assert_not_called()
                with self.assertRaisesRegex(runner.Failure, "SELinux denied.*app_function"):
                    runner.check_logs(log, "")


def mutants() -> None:
    global runner
    canonical = runner
    source = Path(canonical.__file__).read_text()
    cases = (
        (
            "check voice selections in one reply",
            "batch_size = 16",
            "batch_size = selections",
            "test_voice_catalog_checks_all_selections_in_bounded_replies",
        ),
        (
            "accept incomplete voice selections",
            'batch.get("selections") == str(count)',
            "True",
            "test_voice_catalog_rejects_an_incomplete_selection_batch",
        ),
        (
            "accept a control on the engine page",
            "require(not controls,",
            "require(True,",
            "test_engine_page_rejects_controls_and_other_windows",
        ),
        (
            "accept another window over the engine page",
            '{node.get("package") for node in nodes} == {ENGINE}',
            "True",
            "test_engine_page_rejects_controls_and_other_windows",
        ),
        (
            "accept more than the paragraph",
            'below == [("android.widget.ScrollView", ""), ("android.widget.TextView", description)]',
            "True",
            "test_engine_page_rejects_a_second_widget",
        ),
        (
            "accept a third string",
            "sorted(shown) == sorted([ENGINE_LABEL, description])",
            "True",
            "test_engine_page_rejects_a_different_string",
        ),
        (
            "accept a paragraph behind the title",
            "title is not None and body is not None and int(title[2]) <= int(body[1])",
            "True",
            "test_engine_page_rejects_a_paragraph_behind_the_title",
        ),
        (
            "open any settings activity",
            "require(component == ENGINE_PAGE,",
            "require(True,",
            "test_engine_page_row_opens_what_the_settings_intent_names",
        ),
        (
            "accept any status bar appearance",
            'shell(guest, "dumpsys window windows")) is light else None',
            'shell(guest, "dumpsys window windows")) is not None else None',
            "test_engine_page_row_requires_status_bars_that_follow_night_mode",
        ),
        (
            "skip the night mode appearance",
            "        expect_status_bars(guest, light=False)\n",
            "",
            "test_engine_page_row_requires_status_bars_that_follow_night_mode",
        ),
        (
            "read another window's appearance",
            "{re.escape(ENGINE_PAGE)}",
            "[^}}]+",
            "test_light_status_bars_are_the_engine_page_windows_own",
        ),
        (
            "accept an inexact recovery prefix",
            "hashlib.sha256(actual[:prefix_bytes]).hexdigest() != trial.pcm_sha256",
            "False",
            "test_recovery_requires_its_exact_prefix_and_independent_suffix",
        ),
        (
            "require all PCM written before abort",
            'trial.mode == "kill-before-done"',
            "False",
            "test_recovery_requires_credited_pcm_before_fallback",
        ),
        (
            "ignore consumption credit for the last frame",
            "confirmed = trial.confirmed_bytes",
            "confirmed = 2 * STUB_PCM_BYTES",
            "test_recovery_requires_credited_pcm_before_fallback",
        ),
        (
            "accept a partial uncredited PCM frame",
            "not actual.startswith(tone(trial.request, prefix_bytes // 2, 16), prefix_bytes)",
            "True",
            "test_recovery_requires_credited_pcm_before_fallback",
        ),
        (
            "accept the wrong recovery words",
            "min(errors) <= total * 0.15",
            "True",
            "test_recovery_requires_its_exact_prefix_and_independent_suffix",
        ),
        (
            "accept the wrong recovery duration",
            "difference * 1000 <= PCM_TOLERANCE_MS * SAMPLE_RATE * 2",
            "True",
            "test_recovery_requires_its_exact_prefix_and_independent_suffix",
        ),
        (
            "accept PCM for the wrong caller",
            'result[f"{caller}_pcm_sha256"] == trial.pcm_sha256',
            "True",
            "test_flush_requires_each_callers_own_pcm",
        ),
        (
            "fail completed rows when sink is unshown",
            "return shown",
            'require(shown, "stage 2b row 4 has no sink verdict"); return shown',
            "test_unshown_sink_does_not_fail_successful_rows",
        ),
        (
            "sink accepts an old tone",
            "not tone_is_present(window, sample_rate, prior)",
            "True",
            "test_sink_requires_independent_tone_and_rejects_stopped_tone",
        ),
        (
            "sink accepts a silent capture",
            "tone_is_present(window, sample_rate, later)",
            "True",
            "test_sink_requires_independent_tone_and_rejects_stopped_tone",
        ),
        (
            "accept unauthorized speech socket connection",
            'result == "connect: errno=13 EACCES"',
            "True",
            "test_shell_peer_requires_eacces_and_cleans_up",
        ),
        (
            "omit speech relay audit",
            "kernarium_speech(?:_relay)?:",
            "kernarium_speech:",
            "test_relay_audit_is_included",
        ),
        (
            "canary split across reads",
            "block = tail + part",
            "block = part + tail",
            "test_canary_checks_every_dump_and_bugreport_member",
        ),
        (
            "end audit at the row marker",
            'log.path.read_text(errors="replace"), espeak_context',
            'log.path.read_text(errors="replace").split("first-rows-end", 1)[0], espeak_context',
            "test_policy_rejects_denial_during_shutdown",
        ),
        (
            "accept permissive test root",
            'shell(guest, "getenforce").strip() == "Enforcing",\n'
            '                    "test root must preserve SELinux enforcing"',
            'True,\n                    "test root must preserve SELinux enforcing"',
            "test_absence_uses_root_only_in_disposable_enforcing_guest",
        ),
        (
            "process loss not required",
            "bool(prior) and not prior.intersection(later)",
            "True",
            "test_bracket_requires_original_process_to_disappear",
        ),
        (
            "pre-command error allowed",
            "command_start <= error_at",
            "True",
            "test_loss_paths_check_identity_and_deadline",
        ),
        (
            "trust engine-reported duration",
            'submitted["lastDeadlineMillis"] == duration and ',
            "",
            "test_loss_paths_check_identity_and_deadline",
        ),
        (
            "early deadline accepted",
            "expected <= error_at <= expected + 500",
            "error_at <= expected + 500",
            "test_loss_paths_check_identity_and_deadline",
        ),
        (
            "ignore guest clock discontinuity",
            "self.paused != later.paused or ",
            "",
            "test_clock_mapping_and_pipelined_verdict",
        ),
        (
            "ignore older PCM duration",
            "error <= start + first_audio - 5000",
            "True",
            "test_clock_mapping_and_pipelined_verdict",
        ),
        (
            "ignore TalkBack identity",
            "int(caller) == uid and int(pid) in pids and ",
            "",
            "test_talkback_event_identifies_the_caller_and_engine",
        ),
        (
            "miss the real TTS binding line",
            "Sucessfully bound to",
            "Switched to TTS engine:",
            "test_talkback_event_identifies_the_caller_and_engine",
        ),
        (
            "ignore the saved TalkBack switch PID",
            "int(switch[1]) in pids and ",
            "",
            "test_talkback_event_identifies_the_caller_and_engine",
        ),
        (
            "stop checking switches before TalkBack is disabled",
            '    talkback(guest, False)\n    shell(guest, f"am force-stop --user 0 {TALKBACK}")\n'
            '    check_talkback_switches(log, start, log.mark("talkback-disabled"), pids)',
            '    check_talkback_switches(log, start, log.mark("talkback-disabled"), pids)\n'
            '    talkback(guest, False)\n    shell(guest, f"am force-stop --user 0 {TALKBACK}")',
            "test_talkback_checks_switch_after_playback_until_disabled",
        ),
        (
            "wake before the lock screen is shown",
            "until(\n"
            '            "lock screen shown",\n'
            "            20,\n"
            "            lambda: True if LOCK_SCREEN_SHOWN.search(log.since(0)) else None,\n"
            "        )",
            "pass",
            "test_locked_wake_waits_for_the_lock_screen",
        ),
        (
            "exactly one space in audit denial",
            r"\bavc:\s+denied\b",
            r"\bavc: denied\b",
            "test_enforcing_audit_from_first_image",
        ),
        (
            "accept permissive audit",
            r'and re.search(r"\bpermissive=0\b", line)',
            "",
            "test_uptime_selection_and_policy",
        ),
    )
    for label, original, replacement, test in cases:
        if source.count(original) != 1:
            raise AssertionError(f"cannot apply runner mutant {label!r} exactly once")
        name = "speech_runner_mutant"
        runner = types.ModuleType(name)
        runner.__file__ = canonical.__file__
        sys.modules[name] = runner
        try:
            exec(
                compile(source.replace(original, replacement), canonical.__file__, "exec"),
                runner.__dict__,
            )
            result = unittest.TextTestRunner(stream=io.StringIO()).run(SpeechRunnerTest(test))
            if len(result.failures) != 1 or result.errors:
                raise AssertionError(
                    f"runner mutant {label!r} was not rejected by the verdict: {result.errors}"
                )
            print(f"PASS rejected runner mutant: {label}")
        finally:
            runner = canonical
            del sys.modules[name]


if __name__ == "__main__":
    program = unittest.main(exit=False)
    if not program.result.wasSuccessful():
        sys.exit(1)
    mutants()
