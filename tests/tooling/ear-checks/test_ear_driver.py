#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The sound-only driver enforces R2/R3/R6/R8/R9/R13 without touching a device."""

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
import ear_driver  # noqa: E402
import ear_files  # noqa: E402
import recorder_ctl  # noqa: E402
from ear_driver import ANDARIUM, SETTINGS, SPRINGBOARD, kit_step, pad_step, recorder_step  # noqa: E402

TEST_DEVICE = "00008110-SECRET-DEVICE-ID"


def b1_steps(language: str = "zh-Hans") -> list[ear_driver.Step]:
    return drive_b1.plan(language, "ear-guest", Path("/nonexistent/shots"))


def run_dry(
    steps: list[ear_driver.Step],
    transport_cls=None,
    recorder_cls=None,
    *,
    capture_device: str = TEST_DEVICE,
    folder: ear_files.RunFolder | None = None,
):
    clock = ear_driver.VirtualClock()
    transport = (transport_cls or ear_driver.DryTransport)(clock)
    recorder = (recorder_cls or ear_driver.DryRecorder)(clock)
    runner = ear_driver.StepRunner(
        steps,
        transport,
        recorder,
        clock,
        folder,
        "/nonexistent/rec",
        capture_device=capture_device,
    )
    return runner.run(), recorder, transport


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
        self.assertTrue(self.problems(kit_step("l", "launch", bundle=ANDARIUM, front=ANDARIUM)))
        self.assertTrue(
            self.problems(kit_step("l", "launch", "--ordinary-vm", bundle=ANDARIUM, front=ANDARIUM))
        )
        self.assertTrue(
            self.problems(
                kit_step(
                    "l",
                    "launch",
                    "--env",
                    "ANDARIUM_GUEST_INSTANCE=a b",
                    bundle=ANDARIUM,
                    front=ANDARIUM,
                )
            )
        )
        self.assertEqual(
            self.problems(
                kit_step(
                    "l",
                    "launch",
                    "--env",
                    "ANDARIUM_GUEST_INSTANCE=g-1",
                    bundle=ANDARIUM,
                    front=ANDARIUM,
                )
            ),
            [],
        )

    def test_a_step_that_changes_the_front_must_say_which(self) -> None:
        self.assertTrue(self.problems(kit_step("a", "activate", bundle=ANDARIUM)))
        self.assertTrue(self.problems(kit_step("t", "terminate", bundle=ANDARIUM)))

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


class TransportTests(unittest.TestCase):
    def test_a_wait_for_an_element_is_not_cut_off_before_its_own_time(self) -> None:
        transport = ear_driver.KitTransport(timeout_s=90.0)
        wait = ear_driver.kit_step("w", "wait", "--id", "x", "--element-timeout", "150")
        self.assertEqual(transport.limit_s(wait), 150.0 + ear_driver.WAIT_MARGIN_S)
        self.assertEqual(transport.limit_s(ear_driver.kit_step("p", "ping")), 90.0)
        limits = []
        done = subprocess.CompletedProcess([], 0, "", "")
        with mock.patch.object(
            subprocess, "run", side_effect=lambda *a, **k: limits.append(k["timeout"]) or done
        ):
            self.assertTrue(transport.push(wait).ok)
        self.assertEqual(limits, [180.0])
        command = transport.command(wait)
        self.assertEqual(command[command.index("--timeout") + 1], "165")
        ear_driver.load_kit().parse(["--device", "x", *command[3:]])


class RunnerTests(unittest.TestCase):
    def test_sound_only_start_payload_and_never_sends_front_command(self) -> None:
        result, recorder, transport = run_dry(b1_steps())
        self.assertTrue(result.ok)
        self.assertEqual(sum("screenshot" in a for a in transport.pushed), 0)
        self.assertEqual(sum(SETTINGS in a for a in transport.pushed), 0)
        self.assertEqual(sum("tree" in a for a in transport.pushed), 0)
        starts = [m for m in recorder.sent if m.get("cmd") == "start"]
        self.assertEqual(len(starts), 1)
        start = starts[0]
        self.assertNotIn("allow", start)
        self.assertNotIn("ttl_s", start)
        self.assertIs(start["manual"], False)
        self.assertEqual(start["device"], TEST_DEVICE)
        self.assertEqual(start["run_id"], result.run_id)
        self.assertGreater(start["max_duration_s"], 0)
        self.assertGreater(start["lease_s"], 0)
        self.assertFalse(any(m.get("cmd") == "front" for m in recorder.sent))

    def test_events_file_is_0600_in_the_new_folder_and_never_logs_raw_device(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            folder = ear_files.RunFolder(Path(scratch) / "run")
            result, _, _ = run_dry(b1_steps(), folder=folder)
            self.assertTrue(result.ok)
            events_path = folder.path / "events.jsonl"
            self.assertEqual(events_path.stat().st_mode & 0o777, 0o600)
            self.assertNotIn(TEST_DEVICE, events_path.read_text(encoding="utf-8"))

    def test_steps_inside_app_probe_front_at_both_start_and_end(self) -> None:
        result, _, _ = run_dry(b1_steps())
        self.assertTrue(result.ok)
        wait_card = next(r for r in result.records if r["step"] == "wait-card")
        phases = [p["phase"] for p in wait_card["front_probes"]]
        self.assertEqual(phases, ["start", "end"])
        self.assertIs(wait_card["front_verified"], True)
        pad = next(r for r in result.records if r["step"] == "hand-over-pad")
        self.assertEqual(pad["front_probes"][0]["phase"], "start")
        self.assertEqual(pad["front_probes"][-1]["phase"], "end")
        self.assertIs(pad["front_verified"], True)

    def test_r3_failed_first_probe_after_launch_still_cleans_up_launched_guest(self) -> None:
        class FirstProbeFails(ear_driver.DryTransport):
            def push(self, step: ear_driver.Step) -> ear_driver.Reply:
                if step.argv == ("state", "--host"):
                    self.clock.sleep(0.1)
                    return ear_driver.Reply(True, json.dumps({"ok": True, "state": 3}))
                return super().push(step)

        result, recorder, _ = run_dry(b1_steps(), FirstProbeFails)
        self.assertFalse(result.ok)
        self.assertEqual(result.failed, "launch")
        launch = next(r for r in result.records if r["step"] == "launch")
        self.assertIs(launch["front_verified"], False)
        self.assertEqual(launch["verdict_status"], "not_judged")
        ids = [r["step"] for r in result.records]
        self.assertIn("recorder-stop-after-failure", ids)
        for cleanup in ("end-andarium", "erase-guest", "end-andarium-again"):
            self.assertIn(cleanup, ids)
        self.assertFalse(any(m.get("cmd") == "front" for m in recorder.sent))

    def test_slow_state_probe_over_freshness_limit_fails_as_not_judged(self) -> None:
        """Catches the mutant that dropped FRONT_PROBE_MAX_S (6.3 s probe passed)."""

        class SlowProbe(ear_driver.DryTransport):
            def push(self, step: ear_driver.Step) -> ear_driver.Reply:
                if step.argv == ("state", "--host"):
                    self.clock.sleep(6.3)
                    return ear_driver.Reply(
                        True, json.dumps({"ok": True, "state": ear_driver.STATE_RUNNING_FOREGROUND})
                    )
                return super().push(step)

        result, _, _ = run_dry(b1_steps(), SlowProbe)
        self.assertFalse(result.ok)
        failed_rec = next(r for r in result.records if r["step"] == result.failed)
        self.assertIs(failed_rec["front_verified"], False)
        self.assertEqual(failed_rec["verdict_status"], "not_judged")

    def test_app_crash_in_pad_marks_not_judged_and_aborts(self) -> None:
        class CrashInLastPad(ear_driver.DryTransport):
            def __init__(self, clock):
                super().__init__(clock)
                self.saw_activate = False
                self.pad_probes = 0

            def push(self, step: ear_driver.Step) -> ear_driver.Reply:
                if step.id == "card-activate":
                    self.saw_activate = True
                if step.argv == ("state", "--host") and self.saw_activate:
                    self.pad_probes += 1
                    # Crash after card-activate's end probe and hand-over-pad's start probe.
                    if self.pad_probes >= 3:
                        return ear_driver.Reply(True, json.dumps({"ok": True, "state": 1}))
                return super().push(step)

        result, _, _ = run_dry(b1_steps(), CrashInLastPad)
        self.assertFalse(result.ok)
        self.assertEqual(result.failed, "hand-over-pad")
        pad = next(r for r in result.records if r["step"] == "hand-over-pad")
        self.assertEqual(pad["verdict_status"], "not_judged")

    def test_lost_or_empty_start_reconciles_by_run_id_without_retry_or_cleanup(self) -> None:
        for error_reply in (TimeoutError("lost ack"), {}, {"ok": False}):

            class AmbiguousStart(ear_driver.DryRecorder):
                _reply = error_reply

                def command(self, message: dict) -> dict:
                    if message.get("cmd") == "start":
                        self.sent.append(message)
                        self.recording = True
                        self.run_id = message["run_id"]
                        if isinstance(self._reply, Exception):
                            raise self._reply
                        return self._reply
                    return super().command(message)

            result, recorder, transport = run_dry(b1_steps(), None, AmbiguousStart)
            self.assertFalse(result.ok)
            self.assertEqual(result.failed, "recorder-start")
            self.assertEqual(sum(m["cmd"] == "start" for m in recorder.sent), 1)
            self.assertEqual(sum(m["cmd"] == "status" for m in recorder.sent), 1)
            self.assertEqual(sum(m["cmd"] == "stop" for m in recorder.sent), 1)
            stop_msg = next(m for m in recorder.sent if m["cmd"] == "stop")
            self.assertEqual(stop_msg["run_id"], result.run_id)
            self.assertEqual(sum(r["cleanup"] for r in result.records), 0)
            self.assertEqual(sum("ANDARIUM_ERASE=1" in a for a in transport.pushed), 0)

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

    def test_bad_stop_missing_digest_warning_or_zero_audio_fails_run(self) -> None:
        for bad in (
            {"ok": True, "audio_seconds": 0, "warning": "format changed"},
            {"ok": True, "reason": "stop", "audio_seconds": 5.0, "incomplete": False},
            {
                "ok": True,
                "reason": "control_lost",
                "audio_seconds": 5.0,
                "audio_sha256": "a" * 64,
            },
        ):

            class BadStop(ear_driver.DryRecorder):
                _bad = bad

                def command(self, message: dict) -> dict:
                    ans = super().command(message)
                    if message.get("cmd") == "stop":
                        return {**self._bad, "run_id": ans.get("run_id")}
                    return ans

            result, _, _ = run_dry(b1_steps(), None, BadStop)
            self.assertFalse(result.ok)
            self.assertEqual(result.failed, "recorder-stop")

    def test_a_long_stop_reply_is_recorded_whole(self) -> None:
        class SlowFinish(ear_driver.DryRecorder):
            def command(self, message: dict) -> dict:
                return {**super().command(message), "files": ["x" * 300]}

        result, _, _ = run_dry(b1_steps(), None, SlowFinish)
        (stop,) = [r for r in result.records if r["step"] == "recorder-stop"]
        self.assertEqual(json.loads(stop["reply"])["files"], ["x" * 300])


class LostStopAndSleepTests(unittest.TestCase):
    def test_a_stop_the_recorder_never_got_is_sent_again_until_it_says_stopped(self) -> None:
        class DropsFirstStop(ear_driver.DryRecorder):
            def command(self, message: dict) -> dict:
                if message.get("cmd") == "stop" and not any(m["cmd"] == "stop" for m in self.sent):
                    self.sent.append(message)
                    raise TimeoutError("lost request")
                return super().command(message)

        result, recorder, _ = run_dry(b1_steps(), None, DropsFirstStop)
        self.assertTrue(result.ok)
        self.assertFalse(recorder.recording)
        self.assertEqual([m["cmd"] for m in recorder.sent][-3:], ["stop", "status", "stop"])

    def test_a_lost_stop_reply_fails_the_run_without_a_second_stop(self) -> None:
        class LosesStopReply(ear_driver.DryRecorder):
            def command(self, message: dict) -> dict:
                reply = super().command(message)
                if message.get("cmd") == "stop":
                    raise TimeoutError("lost reply")
                return reply

        result, recorder, _ = run_dry(b1_steps(), None, LosesStopReply)
        self.assertEqual((result.ok, result.failed), (False, "recorder-stop"))
        self.assertEqual(sum(m["cmd"] == "stop" for m in recorder.sent), 1)

    def test_an_unreachable_recorder_stays_recording_and_is_asked_a_bounded_number_of_times(
        self,
    ) -> None:
        class GoesAway(ear_driver.DryRecorder):
            def command(self, message: dict) -> dict:
                if message.get("cmd") in ("stop", "status"):
                    self.sent.append(message)
                    raise ConnectionRefusedError("gone")
                return super().command(message)

        clock = ear_driver.VirtualClock()
        recorder = GoesAway(clock)
        runner = ear_driver.StepRunner(
            b1_steps(),
            ear_driver.DryTransport(clock),
            recorder,
            clock,
            recorder_dir="/nonexistent/rec",
            capture_device=TEST_DEVICE,
        )
        self.assertFalse(runner.run().ok)
        self.assertTrue(runner.recording)  # nobody said it stopped: the lease ends it
        sent = [m["cmd"] for m in recorder.sent]
        self.assertEqual(sent[-4:], ["stop", "status", "stop", "status"])

    def test_a_probe_the_mac_slept_through_is_not_fresh(self) -> None:
        class SleepsInAProbe(ear_driver.DryTransport):
            def push(self, step: ear_driver.Step) -> ear_driver.Reply:
                if step.argv == ("state", "--host"):
                    self.clock.suspend(60)
                return super().push(step)

        result, _, _ = run_dry(b1_steps(), SleepsInAProbe)
        self.assertFalse(result.ok)
        failed = next(r for r in result.records if r["step"] == result.failed)
        self.assertIs(failed["front_verified"], False)


class KitTransportTests(unittest.TestCase):
    def test_the_command_names_the_script_the_bundle_and_no_invented_device(self) -> None:
        step = kit_step("t", "tap", "--id", "x", bundle=ANDARIUM)
        command = ear_driver.KitTransport().command(step)
        self.assertEqual(command[1:3], ["-B", str(ear_driver.KIT_SCRIPT)])
        self.assertNotIn("--device", command)
        self.assertEqual(command[3:], ["--bundle", ANDARIUM, "tap", "--id", "x"])

    def test_the_status_of_the_script_is_the_verdict_of_the_step(self) -> None:
        step = kit_step("p", "ping")
        for code, expected in ((0, True), (3, False)):
            done = subprocess.CompletedProcess([], code, "out", "")
            with mock.patch.object(subprocess, "run", return_value=done) as run:
                self.assertEqual(ear_driver.KitTransport().push(step).ok, expected)
            self.assertEqual(run.call_args.kwargs["stdin"], subprocess.DEVNULL)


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
                if reply:
                    connection.sendall(reply)
            except OSError:
                pass

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    return thread, received, server


class SocketRecorderTests(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.mkdtemp(prefix="ec", dir="/tmp")
        self.addCleanup(shutil.rmtree, folder, ignore_errors=True)
        self.path = os.path.join(folder, "r.sock")

    def test_empty_eof_raises_ambiguous_reply_error(self) -> None:
        thread, _, server = serve_once(self.path, b"")
        with self.assertRaises(ear_driver.AmbiguousReplyError):
            ear_driver.SocketRecorder(self.path).command({"cmd": "start", "dir": "/x"})
        thread.join(10)
        server.close()

    def test_a_command_is_one_json_line_and_the_reply_is_one_json_line(self) -> None:
        thread, received, server = serve_once(self.path, b'{"ok": true}\n')
        reply = ear_driver.SocketRecorder(self.path).command({"cmd": "status"})
        thread.join(10)
        server.close()
        self.assertEqual(reply, {"ok": True})
        self.assertEqual(received, [{"cmd": "status"}])

    def test_a_missing_socket_is_an_error_the_runner_can_catch(self) -> None:
        with self.assertRaises(OSError):
            ear_driver.SocketRecorder("/tmp/ear-no-such-socket").command({"cmd": "status"})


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

    def test_the_control_tool_is_sound_only_and_marks_manual_true(self) -> None:
        def message(*argv: str) -> dict:
            return recorder_ctl.build_message(
                recorder_ctl.parse_arguments(["--socket", "s", *argv])
            )

        self.assertEqual(message("status"), {"cmd": "status"})
        self.assertEqual(message("authorize"), {"cmd": "authorize"})
        self.assertEqual(
            message("heartbeat", "--run-id", "r1"), {"cmd": "heartbeat", "run_id": "r1"}
        )
        start = message("start", "--dir", "/x", "--device", "abc")
        self.assertIs(start["manual"], True)
        self.assertTrue(start["run_id"].startswith("ctl-"))
        self.assertNotIn("allow", start)
        self.assertNotIn("ttl_s", start)
        # Explicit --run-id still sets manual: True!
        start2 = message("start", "--dir", "/x", "--device", "abc", "--run-id", "custom")
        self.assertIs(start2["manual"], True)
        # `front` subcommand no longer exists.
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
            recorder_ctl.parse_arguments(["--socket", "s", "front", "none"])
        self.assertEqual(caught.exception.code, 2)
        # Missing --device is a usage error.
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
            recorder_ctl.parse_arguments(["--socket", "s", "start", "--dir", "/x"])
        self.assertEqual(caught.exception.code, 2)

    def test_the_control_tool_reports_status_and_absent_socket(self) -> None:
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
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(recorder_ctl.main(["--socket", self.path, "status"]), 2)


if __name__ == "__main__":
    unittest.main()
