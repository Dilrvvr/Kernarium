#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The driver validates a plan against the kit, times its steps, and keeps the recorder's rule.

Nothing here touches a device: the kit's script is only asked to parse the
planned commands, and the transport and recorder are stand-ins.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

TOOLS = Path(__file__).resolve().parents[3] / "tools" / "ear-checks"
sys.path.insert(0, str(TOOLS))
import drive_b1  # noqa: E402
import ear_clock  # noqa: E402
import ear_driver  # noqa: E402
import recorder_ctl  # noqa: E402
from ear_driver import ANDARIUM, SETTINGS, kit_step, pad_step, recorder_step  # noqa: E402


def b1_steps(language: str = "zh-Hans") -> list[ear_driver.Step]:
    return drive_b1.plan(language, "ear-guest", Path("/nonexistent/shots"))


def run_dry(steps: list[ear_driver.Step], transport_cls=None, recorder_cls=None):
    clock = ear_driver.VirtualClock()
    transport = (transport_cls or ear_driver.DryTransport)(clock)
    recorder = (recorder_cls or ear_driver.DryRecorder)(clock)
    runner = ear_driver.StepRunner(steps, transport, recorder, clock, None, "/nonexistent/rec")
    return runner.run(), recorder, transport


def capture_from(result: ear_driver.RunResult, recorder: ear_driver.DryRecorder) -> list[dict]:
    """The capture log a recorder that obeyed the driver would have written."""
    first = result.records[0]["t_push_start_mono_ns"]
    last = result.records[-1]["t_reply_mono_ns"]
    records: list[dict] = [
        {"kind": "start", "host_ns": first, "audio_first_pts_ns": first, "sample_rate": 16000}
    ]
    opened = False
    for record in result.records:
        for sent in record["recorder"]:
            now = sent["bundle"] in ear_driver.ALLOWED_FRONT
            if now != opened:
                records.append({"kind": "gate", "host_ns": sent["t_mono_ns"], "open": now})
                opened = now
    if opened:
        records.append({"kind": "gate", "host_ns": last, "open": False})
    records.append({"kind": "end", "host_ns": last})
    return records


class ValidationTests(unittest.TestCase):
    def test_only_our_own_applications_may_be_recorded(self) -> None:
        self.assertEqual(ear_driver.ALLOWED_FRONT, {ANDARIUM, ear_driver.KERNARIUM})
        for bundle in (SETTINGS, ear_driver.SPRINGBOARD):
            self.assertNotIn(bundle, ear_driver.ALLOWED_FRONT)

    def problems(self, *steps: ear_driver.Step) -> list[str]:
        return ear_driver.validate_plan(list(steps))

    def test_both_b1_plans_are_valid(self) -> None:
        for language in drive_b1.LABELS:
            self.assertEqual(ear_driver.validate_plan(b1_steps(language)), [])

    def test_siri_is_refused(self) -> None:
        self.assertTrue(any("siri" in p for p in self.problems(kit_step("s", "siri", "hello"))))

    def test_an_andarium_launch_must_name_a_test_guest(self) -> None:
        bare = kit_step("l", "launch", bundle=ANDARIUM, front=ANDARIUM)
        self.assertTrue(self.problems(bare))
        ordinary = kit_step("l", "launch", "--ordinary-vm", bundle=ANDARIUM, front=ANDARIUM)
        self.assertTrue(self.problems(ordinary))
        bad = kit_step(
            "l", "launch", "--env", "ANDARIUM_GUEST_INSTANCE=a b", bundle=ANDARIUM, front=ANDARIUM
        )
        self.assertTrue(self.problems(bad))
        good = kit_step(
            "l", "launch", "--env", "ANDARIUM_GUEST_INSTANCE=g-1", bundle=ANDARIUM, front=ANDARIUM
        )
        self.assertEqual(self.problems(good), [])

    def test_a_step_that_changes_the_front_must_say_which(self) -> None:
        self.assertTrue(self.problems(kit_step("a", "activate", bundle=SETTINGS)))
        self.assertTrue(self.problems(kit_step("t", "terminate", bundle=ANDARIUM)))

    def test_the_kits_own_parser_has_the_last_word(self) -> None:
        self.assertTrue(self.problems(kit_step("x", "frobnicate")))
        self.assertTrue(self.problems(kit_step("x", "tap", "--bogus")))

    def test_ids_are_unique_and_pads_and_recorder_commands_are_checked(self) -> None:
        self.assertTrue(self.problems(kit_step("a", "ping"), kit_step("a", "ping")))
        self.assertTrue(self.problems(pad_step("p", 0)))
        self.assertTrue(self.problems(recorder_step("r", "explode")))


class RunnerTests(unittest.TestCase):
    def test_the_b1_plan_runs_in_order_with_ordered_times(self) -> None:
        result, _, transport = run_dry(b1_steps())
        self.assertTrue(result.ok)
        self.assertEqual(len(result.records), len(b1_steps()))
        previous = 0
        for record in result.records:
            self.assertGreaterEqual(record["t_push_start_mono_ns"], previous)
            self.assertGreaterEqual(record["t_push_done_mono_ns"], record["t_push_start_mono_ns"])
            previous = record["t_reply_mono_ns"]
        ids = [r["step"] for r in result.records]
        self.assertLess(ids.index("launch"), ids.index("wait-card"))
        self.assertLess(ids.index("wait-card"), ids.index("card-activate"))
        self.assertLess(ids.index("recorder-stop"), ids.index("end-andarium"))
        self.assertEqual(len(transport.pushed), sum(r["kind"] == "kit" for r in result.records))

    def test_a_pad_takes_its_time_and_the_next_step_follows_it(self) -> None:
        result, _, _ = run_dry(b1_steps())
        pad = next(r for r in result.records if r["step"] == "card-read-pad")
        span = (pad["t_push_done_mono_ns"] - pad["t_push_start_mono_ns"]) / 1e9
        self.assertAlmostEqual(span, drive_b1.CARD_READ_S, places=3)

    def test_the_recorder_is_told_before_anything_leaves_the_allowed_applications(self) -> None:
        result, recorder, _ = run_dry(b1_steps())
        for record in result.records:
            addressed = record["front"] or record["bundle"]
            leaves = (
                record["kind"] == "kit"
                and addressed is not None
                and addressed not in ear_driver.ALLOWED_FRONT
            )
            if not leaves:
                continue
            before = [
                s for s in record["recorder"] if s["t_mono_ns"] <= record["t_push_start_mono_ns"]
            ]
            self.assertTrue(before, record["step"])
            self.assertNotIn(before[0]["bundle"], ear_driver.ALLOWED_FRONT)
        self.assertFalse(recorder.open)

    def test_a_run_that_obeys_leaves_a_capture_the_checker_accepts(self) -> None:
        result, recorder, _ = run_dry(b1_steps())
        capture = capture_from(result, recorder)
        self.assertTrue(any(r["kind"] == "gate" and r["open"] for r in capture))
        self.assertEqual(
            ear_clock.verify_gate(capture, result.records, set(ear_driver.ALLOWED_FRONT)), []
        )

    def test_a_recorder_that_ignored_the_close_would_be_caught(self) -> None:
        """Mutant: the gate stays open when Settings comes to the front."""
        result, recorder, _ = run_dry(b1_steps())
        capture = capture_from(result, recorder)
        closes = [r for r in capture if r["kind"] == "gate" and not r["open"]]
        capture.remove(closes[0])
        capture.sort(key=lambda r: r["host_ns"])
        self.assertNotEqual(
            ear_clock.verify_gate(capture, result.records, set(ear_driver.ALLOWED_FRONT)), []
        )

    def test_the_recorder_is_reminded_while_andarium_is_in_front_and_never_in_settings(
        self,
    ) -> None:
        result, _, _ = run_dry(b1_steps())
        beats = [
            sent["bundle"]
            for record in result.records
            if record["step"] == "card-read-pad"
            for sent in record["recorder"]
        ]
        self.assertGreaterEqual(len(beats), 3)
        self.assertEqual(set(beats), {ANDARIUM})
        for record in result.records:
            if record["bundle"] == SETTINGS:
                self.assertEqual({s["bundle"] for s in record["recorder"]} - {SETTINGS}, set())

    def test_a_failed_step_ends_the_main_steps_but_not_the_cleanup(self) -> None:
        class FailsAtCard(ear_driver.DryTransport):
            def push(self, step: ear_driver.Step) -> ear_driver.Reply:
                super().push(step)
                return ear_driver.Reply(step.id != "wait-card", "no card")

        result, recorder, _ = run_dry(b1_steps(), FailsAtCard)
        self.assertFalse(result.ok)
        self.assertEqual(result.failed, "wait-card")
        ids = [r["step"] for r in result.records]
        self.assertNotIn("card-focus", ids)
        self.assertIn("recorder-stop-after-failure", ids)
        self.assertLess(ids.index("recorder-stop-after-failure"), ids.index("end-andarium"))
        for cleanup in ("end-andarium", "erase-guest", "voiceover-off-read-back"):
            self.assertIn(cleanup, ids)
        self.assertEqual(recorder.sent[-1]["cmd"], "front")
        self.assertIn("stop", [m["cmd"] for m in recorder.sent])

    def test_a_recorder_that_refuses_to_start_stops_the_run_before_the_device_is_touched(
        self,
    ) -> None:
        class Refuses(ear_driver.DryRecorder):
            def command(self, message: dict) -> dict:
                super().command(message)
                return {"ok": message.get("cmd") != "start"}

        result, _, transport = run_dry(b1_steps(), None, Refuses)
        self.assertEqual(result.failed, "recorder-start")
        main_pushes = [a for a in transport.pushed if "activate" in a and SETTINGS in a]
        self.assertEqual(len(main_pushes), 1)  # only the cleanup's Settings visit

    def test_a_recorder_that_cannot_be_reached_does_not_crash_the_runner(self) -> None:
        class Unreachable(ear_driver.DryRecorder):
            def command(self, message: dict) -> dict:
                raise ConnectionRefusedError("no socket")

        result, _, _ = run_dry(b1_steps(), None, Unreachable)
        self.assertFalse(result.ok)
        self.assertEqual(result.failed, "recorder-start")


class KitTransportTests(unittest.TestCase):
    def test_the_command_names_the_script_the_bundle_and_no_invented_device(self) -> None:
        step = kit_step("t", "tap", "--id", "x", bundle=ANDARIUM)
        command = ear_driver.KitTransport().command(step)
        self.assertEqual(command[1:3], ["-B", str(ear_driver.KIT_SCRIPT)])
        self.assertNotIn("--device", command)
        self.assertEqual(command[3:], ["--bundle", ANDARIUM, "tap", "--id", "x"])
        named = ear_driver.KitTransport("DEVICE").command(step)
        self.assertEqual(named[3:5], ["--device", "DEVICE"])

    def test_the_status_of_the_script_is_the_verdict_of_the_step(self) -> None:
        step = kit_step("p", "ping")
        for code, expected in ((0, True), (3, False)):
            done = subprocess.CompletedProcess([], code, "out", "")
            with mock.patch.object(subprocess, "run", return_value=done) as run:
                self.assertEqual(ear_driver.KitTransport().push(step).ok, expected)
            self.assertEqual(run.call_args.kwargs["stdin"], subprocess.DEVNULL)
        timeout = subprocess.TimeoutExpired("x", 1)
        with mock.patch.object(subprocess, "run", side_effect=timeout):
            self.assertFalse(ear_driver.KitTransport().push(step).ok)


class SocketRecorderTests(unittest.TestCase):
    def test_a_command_is_one_json_line_and_the_reply_is_one_json_line(self) -> None:
        folder = tempfile.mkdtemp(prefix="ec", dir="/tmp")
        self.addCleanup(shutil.rmtree, folder, ignore_errors=True)
        path = os.path.join(folder, "r.sock")
        received: list[dict] = []
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.bind(path)
        server.listen(1)
        server.settimeout(10)

        def serve() -> None:
            connection, _ = server.accept()
            with connection:
                data = b""
                while not data.endswith(b"\n"):
                    data += connection.recv(4096)
                received.append(json.loads(data))
                connection.sendall(b'{"ok": true, "open": false}\n')

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        reply = ear_driver.SocketRecorder(path).command({"cmd": "front", "bundle": None})
        thread.join(10)
        server.close()
        self.assertEqual(reply, {"ok": True, "open": False})
        self.assertEqual(received, [{"cmd": "front", "bundle": None}])

    def test_a_missing_socket_is_an_error_the_runner_can_catch(self) -> None:
        with self.assertRaises(OSError):
            ear_driver.SocketRecorder("/tmp/ear-no-such-socket").command({"cmd": "status"})


def serve_once(path: str, reply: bytes, delay_s: float = 0.0):
    """A one-connection stand-in for the recorder; returns (thread, received requests)."""
    received: list[dict] = []
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(path)
    server.listen(1)
    server.settimeout(10)

    def serve() -> None:
        try:
            connection, _ = server.accept()
        except OSError:
            return
        with connection:
            data = b""
            while not data.endswith(b"\n"):
                data += connection.recv(4096)
            received.append(json.loads(data))
            if delay_s:
                threading.Event().wait(delay_s)
            try:
                connection.sendall(reply)
            except OSError:
                pass

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    return thread, received, server


class RecorderControlTests(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.mkdtemp(prefix="ec", dir="/tmp")
        self.addCleanup(shutil.rmtree, folder, ignore_errors=True)
        self.path = os.path.join(folder, "r.sock")

    def test_start_waits_longer_than_the_other_commands(self) -> None:
        # `start` is answered once sound arrives: it gets its own, longer limit.
        thread, received, server = serve_once(self.path, b'{"ok": true}\n', delay_s=0.4)
        recorder = ear_driver.SocketRecorder(self.path, timeout_s=0.1)
        with mock.patch.dict(ear_driver.RECORDER_SLOW_COMMAND_TIMEOUT_S, {"start": 5.0}):
            self.assertEqual(recorder.command({"cmd": "start", "dir": "x"}), {"ok": True})
        thread.join(10)
        server.close()
        self.assertEqual(received[0]["cmd"], "start")

    def test_another_command_keeps_the_short_limit(self) -> None:
        thread, _, server = serve_once(self.path, b'{"ok": true}\n', delay_s=0.4)
        recorder = ear_driver.SocketRecorder(self.path, timeout_s=0.1)
        with mock.patch.dict(ear_driver.RECORDER_SLOW_COMMAND_TIMEOUT_S, {"start": 5.0}):
            with self.assertRaises(OSError):
                recorder.command({"cmd": "status"})
        thread.join(10)
        server.close()

    def test_the_slow_commands_outlast_what_the_recorder_waits_for(self) -> None:
        limits = ear_driver.RECORDER_SLOW_COMMAND_TIMEOUT_S
        # The recorder waits up to 10 s for the first sound and 10 s for a movie to finish.
        self.assertGreaterEqual(limits["start"], 20.0)
        self.assertGreaterEqual(limits["stop"], 20.0)
        # Two prompts, each answered within two minutes.
        self.assertGreaterEqual(limits["authorize"], 240.0)
        self.assertNotIn("status", limits)
        self.assertNotIn("front", limits)
        self.assertNotIn("mark", limits)

    def test_the_control_tool_builds_each_command(self) -> None:
        def message(*argv: str) -> dict:
            return recorder_ctl.build_message(
                recorder_ctl.parse_arguments(["--socket", "s", *argv])
            )

        self.assertEqual(message("status"), {"cmd": "status"})
        self.assertEqual(message("authorize"), {"cmd": "authorize"})
        self.assertEqual(
            message("front", "none", "--ttl", "9"), {"cmd": "front", "bundle": None, "ttl_s": 9.0}
        )
        self.assertEqual(message("front", ANDARIUM)["bundle"], ANDARIUM)
        self.assertEqual(message("mark", "card")["label"], "card")
        start = message("start", "--dir", "/x", "--device", "abc")
        self.assertEqual(start["allow"], sorted(ear_driver.ALLOWED_FRONT))
        self.assertEqual((start["dir"], start["device"]), ("/x", "abc"))
        self.assertNotIn("device", message("start", "--dir", "/x"))

    def test_the_control_tool_reports_the_recorders_answer_in_its_status(self) -> None:
        for reply, code in ((b'{"ok": true}\n', 0), (b'{"ok": false, "error": "no"}\n', 1)):
            thread, received, server = serve_once(self.path, reply)
            with contextlib.redirect_stdout(io.StringIO()) as out:
                status = recorder_ctl.main(["--socket", self.path, "status"])
            thread.join(10)
            server.close()
            os.unlink(self.path)
            self.assertEqual(status, code)
            self.assertEqual(received, [{"cmd": "status"}])
            self.assertEqual(json.loads(out.getvalue())["ok"], code == 0)

    def test_an_absent_socket_is_status_two(self) -> None:
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(recorder_ctl.main(["--socket", self.path, "status"]), 2)


if __name__ == "__main__":
    unittest.main()
