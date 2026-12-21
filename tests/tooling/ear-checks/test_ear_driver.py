#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The driver enforces R1/R2/R3/R5/R8/R9/R12 strictly without touching a device."""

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
from ear_driver import ANDARIUM, KERNARIUM, SETTINGS, SPRINGBOARD, kit_step, pad_step, recorder_step  # noqa: E402

TEST_DEVICE = "00008110-SECRET-DEVICE-ID"


def b1_steps(language: str = "zh-Hans") -> list[ear_driver.Step]:
    return drive_b1.plan(language, "ear-guest", Path("/nonexistent/shots"))


def run_dry(
    steps: list[ear_driver.Step],
    transport_cls=None,
    recorder_cls=None,
    *,
    capture_device: str = TEST_DEVICE,
    events: Path | None = None,
):
    clock = ear_driver.VirtualClock()
    transport = (transport_cls or ear_driver.DryTransport)(clock)
    recorder = (recorder_cls or ear_driver.DryRecorder)(clock)
    runner = ear_driver.StepRunner(
        steps,
        transport,
        recorder,
        clock,
        events,
        "/nonexistent/rec",
        capture_device=capture_device,
    )
    return runner.run(), recorder, transport


def capture_from_probes(result: ear_driver.RunResult) -> list[dict]:
    first = result.records[0]["t_push_start_mono_ns"]
    last = result.records[-1]["t_reply_mono_ns"]
    records: list[dict] = [
        {
            "kind": "start",
            "host_ns": first,
            "audio_first_pts_ns": first,
            "sample_rate": 16000,
            "run_id": result.run_id,
        }
    ]
    opened = False
    for record in result.records:
        for sent in record["recorder"]:
            if sent.get("cmd") != "front":
                continue
            now = sent.get("bundle") in ear_driver.ALLOWED_FRONT
            if now != opened:
                rec = {
                    "kind": "gate",
                    "host_ns": sent.get("observed_ns", sent["t_mono_ns"]),
                    "open": now,
                }
                if not now:
                    rec["kept_segment"] = sent.get("reply", {}).get("ok", False)
                records.append(rec)
                opened = now
    if opened:
        records.append({"kind": "gate", "host_ns": last, "open": False, "kept_segment": False})
    records.append({"kind": "end", "host_ns": last, "reason": "stop", "incomplete": False})
    return records


class ValidationTests(unittest.TestCase):
    def problems(self, *steps: ear_driver.Step) -> list[str]:
        return ear_driver.validate_plan(list(steps))

    def test_both_b1_plans_are_valid(self) -> None:
        for language in drive_b1.EXPECTATIONS:
            self.assertEqual(ear_driver.validate_plan(b1_steps(language)), [])

    def test_settings_screenshots_trees_and_siri_are_refused(self) -> None:
        self.assertTrue(
            any(
                "Settings" in p
                for p in self.problems(kit_step("a", "activate", bundle=SETTINGS, front=SETTINGS))
            )
        )
        self.assertTrue(any("siri" in p for p in self.problems(kit_step("s", "siri", "hello"))))
        self.assertTrue(
            any(
                "screenshot" in p
                for p in self.problems(kit_step("sh", "screenshot", "-o", "x.png", bundle=ANDARIUM))
            )
        )
        self.assertTrue(
            any("tree" in p for p in self.problems(kit_step("t", "tree", bundle=SPRINGBOARD)))
        )
        self.assertTrue(
            any(
                "state" in p
                for p in self.problems(kit_step("st", "state", "--host", bundle=SPRINGBOARD))
            )
        )
        self.assertEqual(self.problems(kit_step("st2", "state", "--host", bundle=ANDARIUM)), [])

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
        self.assertTrue(self.problems(kit_step("a", "activate", bundle=ANDARIUM)))
        self.assertTrue(self.problems(kit_step("t", "terminate", bundle=ANDARIUM)))

    def test_the_kits_own_parser_has_the_last_word(self) -> None:
        self.assertTrue(self.problems(kit_step("x", "frobnicate")))
        self.assertTrue(self.problems(kit_step("x", "tap", "--bogus")))

    def test_ids_are_unique_requires_must_exist_and_pads_checked(self) -> None:
        self.assertTrue(self.problems(kit_step("a", "ping"), kit_step("a", "ping")))
        self.assertTrue(self.problems(pad_step("p", 0)))
        self.assertTrue(self.problems(recorder_step("r", "explode")))
        self.assertTrue(
            self.problems(
                kit_step(
                    "c",
                    "terminate",
                    bundle=ANDARIUM,
                    front=SPRINGBOARD,
                    cleanup=True,
                    requires="nope",
                )
            )
        )

    def test_resolve_wired_ipad_requires_exactly_one_match(self) -> None:
        def make(devices):
            return {"result": {"devices": devices}}

        wired_ipad = {
            "hardwareProperties": {"deviceType": "iPad", "udid": "UDID-1"},
            "connectionProperties": {"transportType": "wired", "tunnelState": "connected"},
        }
        wifi_ipad = {
            "hardwareProperties": {"deviceType": "iPad", "udid": "UDID-2"},
            "connectionProperties": {"transportType": "localNetwork", "tunnelState": "connected"},
        }
        self.assertEqual(
            ear_driver.resolve_wired_ipad(lambda: make([wired_ipad, wifi_ipad])), "UDID-1"
        )
        with self.assertRaises(ear_driver.PlanError):
            ear_driver.resolve_wired_ipad(lambda: make([]))
        with self.assertRaises(ear_driver.PlanError):
            ear_driver.resolve_wired_ipad(lambda: make([wired_ipad, wired_ipad]))


class RunnerTests(unittest.TestCase):
    def test_transmitted_start_payload_allows_only_our_apps_and_carries_required_fields(
        self,
    ) -> None:
        """R12 + R2 + R8: assert directly on the sent start command, not on constants."""
        result, recorder, _ = run_dry(b1_steps())
        self.assertTrue(result.ok)
        starts = [m for m in recorder.sent if m.get("cmd") == "start"]
        self.assertEqual(len(starts), 1)
        start = starts[0]
        self.assertEqual(start["allow"], sorted([ANDARIUM, KERNARIUM]))
        self.assertNotIn(SETTINGS, start["allow"])
        self.assertNotIn(SPRINGBOARD, start["allow"])
        self.assertEqual(start["device"], TEST_DEVICE)
        self.assertEqual(start["run_id"], result.run_id)
        self.assertGreater(start["max_duration_s"], 0)
        self.assertGreater(start["lease_s"], 0)

    def test_events_file_is_0600_and_never_logs_raw_capture_device(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            events_path = Path(scratch) / "events.jsonl"
            result, _, _ = run_dry(b1_steps(), events=events_path)
            self.assertTrue(result.ok)
            self.assertEqual(events_path.stat().st_mode & 0o777, 0o600)
            self.assertNotIn(TEST_DEVICE, events_path.read_text(encoding="utf-8"))

    def test_the_b1_plan_runs_with_zero_settings_zero_screenshots_and_proven_gates(self) -> None:
        result, recorder, transport = run_dry(b1_steps())
        self.assertTrue(result.ok)
        self.assertEqual(sum("screenshot" in a for a in transport.pushed), 0)
        self.assertEqual(sum(SETTINGS in a for a in transport.pushed), 0)
        self.assertEqual(sum("tree" in a for a in transport.pushed), 0)
        self.assertFalse(recorder.open)
        capture = capture_from_probes(result)
        self.assertEqual(
            ear_clock.verify_gate(capture, result.records, set(ear_driver.ALLOWED_FRONT)), []
        )

    def test_front_tell_failure_or_app_crash_in_pad_aborts_and_closes_gate(self) -> None:
        # Case 7: every front call fails -> run must fail, NOT pass!
        class NoFront(ear_driver.DryRecorder):
            def command(self, message: dict) -> dict:
                if message.get("cmd") == "front":
                    raise TimeoutError("lost front")
                return super().command(message)

        result, _, _ = run_dry(b1_steps(), None, NoFront)
        self.assertFalse(result.ok)
        self.assertEqual(result.failed, "launch")

        # Case 3/4: app crashes 1 s into hand-over-pad -> state --host returns 3 -> aborts!
        class CrashInLastPad(ear_driver.DryTransport):
            def __init__(self, clock):
                super().__init__(clock)
                self.probes = 0

            def push(self, step: ear_driver.Step) -> ear_driver.Reply:
                if step.argv == ("state", "--host"):
                    self.probes += 1
                    if self.probes >= 8:
                        return ear_driver.Reply(True, json.dumps({"ok": True, "state": 1}))
                return super().push(step)

        result2, recorder2, _ = run_dry(b1_steps(), CrashInLastPad)
        self.assertFalse(result2.ok)
        self.assertEqual(result2.failed, "hand-over-pad")
        self.assertFalse(recorder2.open)

    def test_lost_start_reconciles_by_run_id_without_retrying_or_cleaning_unacquired(self) -> None:
        class LostStart(ear_driver.DryRecorder):
            def command(self, message: dict) -> dict:
                if message.get("cmd") == "start":
                    self.sent.append(message)
                    self.recording = True
                    self.run_id = message["run_id"]
                    raise TimeoutError("lost ack")
                return super().command(message)

        result, recorder, transport = run_dry(b1_steps(), None, LostStart)
        self.assertFalse(result.ok)
        self.assertEqual(result.failed, "recorder-start")
        # Exactly one start attempted, reconciled via status, then stopped with matching run_id.
        self.assertEqual(sum(m["cmd"] == "start" for m in recorder.sent), 1)
        self.assertEqual(sum(m["cmd"] == "status" for m in recorder.sent), 1)
        self.assertEqual(sum(m["cmd"] == "stop" for m in recorder.sent), 1)
        stop_msg = next(m for m in recorder.sent if m["cmd"] == "stop")
        self.assertEqual(stop_msg["run_id"], result.run_id)
        # No cleanup steps ran on the device (guest was never launched!).
        self.assertEqual(sum(r["cleanup"] for r in result.records), 0)
        self.assertEqual(sum("ANDARIUM_ERASE=1" in a for a in transport.pushed), 0)
        self.assertEqual(sum("screenshot" in a for a in transport.pushed), 0)
        self.assertEqual(sum(m.get("bundle") in ear_driver.ALLOWED_FRONT for m in recorder.sent), 0)

    def test_refused_start_runs_no_stop_and_no_device_cleanup(self) -> None:
        class Refuses(ear_driver.DryRecorder):
            def command(self, message: dict) -> dict:
                self.sent.append(message)
                if message.get("cmd") == "start":
                    return {"ok": False, "error": "permission missing"}
                return super().command(message)

        result, recorder, transport = run_dry(b1_steps(), None, Refuses)
        self.assertFalse(result.ok)
        self.assertEqual(result.failed, "recorder-start")
        self.assertEqual(sum(m["cmd"] == "stop" for m in recorder.sent), 0)
        self.assertEqual(sum(r["cleanup"] for r in result.records), 0)
        self.assertEqual(sum("ANDARIUM_ERASE=1" in a for a in transport.pushed), 0)
        self.assertEqual(sum("screenshot" in a for a in transport.pushed), 0)
        self.assertEqual(sum(m.get("bundle") in ear_driver.ALLOWED_FRONT for m in recorder.sent), 0)

    def test_bad_stop_with_warning_or_zero_audio_fails_run(self) -> None:
        class BadStop(ear_driver.DryRecorder):
            def command(self, message: dict) -> dict:
                ans = super().command(message)
                if message.get("cmd") == "stop":
                    return {"ok": True, "audio_seconds": 0, "warning": "format changed"}
                return ans

        result, _, _ = run_dry(b1_steps(), None, BadStop)
        self.assertFalse(result.ok)
        self.assertEqual(result.failed, "recorder-stop")

    def test_a_failed_step_after_launch_stops_recorder_and_cleans_up_guest_only(self) -> None:
        class FailsAtCard(ear_driver.DryTransport):
            def push(self, step: ear_driver.Step) -> ear_driver.Reply:
                if step.argv == ("state", "--host"):
                    return super().push(step)
                super().push(step)
                return ear_driver.Reply(step.id != "wait-card", "no card")

        result, recorder, _ = run_dry(b1_steps(), FailsAtCard)
        self.assertFalse(result.ok)
        self.assertEqual(result.failed, "wait-card")
        ids = [r["step"] for r in result.records]
        self.assertNotIn("card-focus", ids)
        self.assertIn("recorder-stop-after-failure", ids)
        self.assertLess(ids.index("recorder-stop-after-failure"), ids.index("end-andarium"))
        for cleanup in ("end-andarium", "erase-guest", "end-andarium-again"):
            self.assertIn(cleanup, ids)
        # No front tell is sent after stop during cleanup.
        stop_idx = max(i for i, m in enumerate(recorder.sent) if m["cmd"] == "stop")
        self.assertFalse(any(m["cmd"] == "front" for m in recorder.sent[stop_idx + 1 :]))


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
        self.assertGreaterEqual(limits["start"], 20.0)
        self.assertGreaterEqual(limits["stop"], 20.0)
        self.assertGreaterEqual(limits["authorize"], 240.0)
        self.assertNotIn("status", limits)
        self.assertNotIn("front", limits)
        self.assertNotIn("mark", limits)

    def test_the_control_tool_requires_device_and_builds_each_command(self) -> None:
        def message(*argv: str) -> dict:
            return recorder_ctl.build_message(
                recorder_ctl.parse_arguments(["--socket", "s", *argv])
            )

        self.assertEqual(message("status"), {"cmd": "status"})
        self.assertEqual(message("authorize"), {"cmd": "authorize"})
        self.assertEqual(
            message("front", "none", "--ttl", "9"), {"cmd": "front", "bundle": None, "ttl_s": 9.0}
        )
        front = message("front", ANDARIUM, "--observed-ns", "123", "--run-id", "r1")
        self.assertEqual(
            (front["bundle"], front["observed_ns"], front["run_id"]), (ANDARIUM, 123, "r1")
        )
        self.assertEqual(
            message("heartbeat", "--run-id", "r1"), {"cmd": "heartbeat", "run_id": "r1"}
        )
        self.assertEqual(message("mark", "card")["label"], "card")
        start = message("start", "--dir", "/x", "--device", "abc", "--run-id", "r1")
        self.assertEqual(start["allow"], sorted(ear_driver.ALLOWED_FRONT))
        self.assertEqual((start["dir"], start["device"], start["run_id"]), ("/x", "abc", "r1"))
        self.assertGreater(start["max_duration_s"], 0)
        # Missing --device is a usage error.
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
            recorder_ctl.parse_arguments(["--socket", "s", "start", "--dir", "/x"])
        self.assertEqual(caught.exception.code, 2)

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
