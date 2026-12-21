#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A device cabled to another Mac is reached through the device route, and nothing
changes for a device on this Mac's cable.

``UML_IOS_DEVICE_ROUTE`` names an executable that takes devicectl's own words
(tests/integration/support/ios_device.py). The route here is a fake that logs its
arguments and prints what the test chose; the real one is the site's own and lives
outside the repository. The tests check that every builder of a devicectl command
goes through the seam, that nothing is different with the variable unset, that a
routed device is refused for the USB-only tools of this Mac, that the report count
and the system-alert question are asked of the route, and that a routed summary
says its wall clock includes the hop. Every identifier here is invented, and nothing
touches a device.
"""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import os
import pathlib
import stat
import sys
import tempfile
import types
import unittest
from unittest import mock

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "gpu"))
sys.path.insert(0, str(REPOSITORY / "tests" / "perf"))
sys.path.insert(0, str(HERE))
import ios_device  # noqa: E402
import ios_device_alert  # noqa: E402
import ios_device_reports  # noqa: E402
import ios_jit_debugger  # noqa: E402
import run_ios_device_android as android_runner  # noqa: E402
import run_ios_device_vk_cts as vk_cts  # noqa: E402
import run_ios_device_workload as workload_runner  # noqa: E402

DEVICE = "00000000-0000000000000000"
FAKE_ROUTE = """\
#!{python}
import json, os, sys
with open(os.environ["FAKE_ROUTE_LOG"], "a") as log:
    log.write(json.dumps(sys.argv[1:]) + "\\n")
words = sys.argv[1:]
if words[:3] == ["device", "info", "details"]:
    print(json.dumps({{"result": {{"deviceProperties": {{"name": "routed"}},
                                  "connectionProperties": {{"transportType": "route"}}}}}}))
elif words[:1] == ["report-slots"]:
    print(os.environ.get("FAKE_ROUTE_SLOTS_LINE", "device reports: nothing to move"))
    sys.exit(int(os.environ.get("FAKE_ROUTE_SLOTS_RC", "0")))
elif words[:1] == ["host"]:
    print(os.environ.get("FAKE_ROUTE_TREE", ""))
    sys.exit(int(os.environ.get("FAKE_ROUTE_HOST_RC", "0")))
"""


class Routed(unittest.TestCase):
    """A fake route on disk and the variable that names it."""

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = pathlib.Path(folder.name)
        self.route = self.folder / "route"
        self.route.write_text(FAKE_ROUTE.format(python=sys.executable))
        self.route.chmod(self.route.stat().st_mode | stat.S_IXUSR)
        self.log = self.folder / "route.log"
        environment = {"FAKE_ROUTE_LOG": str(self.log)}
        patcher = mock.patch.dict(os.environ, environment)
        patcher.start()
        self.addCleanup(patcher.stop)
        os.environ.pop(ios_device.ROUTE_VARIABLE, None)

    def use_route(self) -> None:
        os.environ[ios_device.ROUTE_VARIABLE] = str(self.route)

    def calls(self) -> list[list[str]]:
        if not self.log.exists():
            return []
        return [json.loads(line) for line in self.log.read_text().splitlines()]


class Seam(Routed):
    def test_unset_is_devicectl_as_before(self) -> None:
        self.assertEqual(
            ios_device.device_command("device", "info", "details"),
            ["xcrun", "devicectl", "device", "info", "details"],
        )
        self.assertIsNone(ios_device.device_route())

    def test_an_empty_variable_is_unset(self) -> None:
        os.environ[ios_device.ROUTE_VARIABLE] = ""
        self.assertIsNone(ios_device.device_route())
        self.assertEqual(ios_device.device_command("x")[:2], ["xcrun", "devicectl"])

    def test_set_every_builder_goes_through_the_route(self) -> None:
        self.use_route()
        self.assertEqual(
            ios_device.device_command("device", "info", "lockState"),
            [str(self.route), "device", "info", "lockState"],
        )
        # the JIT debugger's own name for the same builder
        self.assertEqual(
            ios_jit_debugger.device_command("device", "x"), [str(self.route), "device", "x"]
        )
        os.environ.pop(ios_device.ROUTE_VARIABLE)
        self.assertEqual(ios_jit_debugger.device_command("device", "x")[:2], ["xcrun", "devicectl"])

    def test_the_vk_cts_runner_goes_through_the_seam_too(self) -> None:
        self.use_route()
        self.assertEqual(vk_cts.device_command("device", "x"), [str(self.route), "device", "x"])

    def test_no_module_builds_a_devicectl_command_of_its_own(self) -> None:
        for path in sorted((REPOSITORY / "tests").rglob("*.py")):
            if "tooling" in path.parts or path.name == "ios_device.py":
                continue
            self.assertNotIn('"xcrun", "devicectl"', path.read_text(encoding="utf-8"), path.name)

    def test_a_routed_device_is_not_on_this_macs_cable(self) -> None:
        self.use_route()
        self.assertEqual(ios_device.device_transport("routed"), "route")
        with self.assertRaises(ios_device.NotOnCable) as refused:
            ios_device.require_usb_cable("routed", "iproxy")
        text = str(refused.exception)
        self.assertIn("another Mac's cable", text)
        self.assertIn("iproxy was not started", text)
        self.assertNotIn("routed", text.replace("device route", ""))

    def test_the_summary_field_is_absent_unrouted_and_says_the_hop_when_routed(self) -> None:
        self.assertIsNone(ios_device.route_record(("seconds",)))
        self.use_route()
        record = ios_device.route_record(("seconds", "boot_seconds"))
        self.assertEqual(
            record,
            {
                "routed": True,
                "comparable_wall_clock": False,
                "wall_clock_includes_the_hop": ["seconds", "boot_seconds"],
            },
        )


class Reports(Routed):
    def options(self, *flags: str) -> argparse.Namespace:
        parser = argparse.ArgumentParser(allow_abbrev=False)
        ios_device_reports.add_arguments(parser)
        parser.add_argument("--device", default="routed")
        return parser.parse_args(list(flags))

    def run_preflight(self, *flags: str) -> list[str]:
        lines: list[str] = []
        ios_device_reports.preflight(self.options(*flags), [], emit=lines.append)
        return lines

    def test_the_count_is_the_routes(self) -> None:
        self.use_route()
        lines = self.run_preflight()
        self.assertEqual(lines, ["device reports: nothing to move"])
        self.assertEqual(self.calls(), [["report-slots", "--device", "routed"]])

    def test_a_short_store_refuses_unless_it_is_left(self) -> None:
        self.use_route()
        os.environ["FAKE_ROUTE_SLOTS_RC"] = str(ios_device_reports.EXIT_REPORTS_SHORT)
        with self.assertRaises(ios_device_reports.ReportsShort):
            self.run_preflight()
        self.run_preflight("--leave-device-reports")
        os.environ["FAKE_ROUTE_SLOTS_RC"] = "1"
        with self.assertRaises(ios_device.DeviceError) as failed:
            self.run_preflight("--leave-device-reports")
        self.assertNotIsInstance(failed.exception, ios_device_reports.ReportsShort)

    def test_moving_the_store_is_refused_before_anything_is_counted(self) -> None:
        self.use_route()
        with self.assertRaises(ios_device.DeviceError) as refused:
            self.run_preflight("--move-device-reports")
        self.assertIn("device route", str(refused.exception))
        self.assertEqual(self.calls(), [])

    def test_a_route_that_cannot_be_started_is_a_failure_not_a_pass(self) -> None:
        os.environ[ios_device.ROUTE_VARIABLE] = str(self.folder / "missing")
        with self.assertRaises(ios_device_reports.ToolFailed):
            self.run_preflight()

    def test_unset_the_store_is_counted_as_before(self) -> None:
        with (
            mock.patch.object(ios_device_reports, "DeviceStore") as store,
            mock.patch.object(
                ios_device_reports, "ensure_report_slots", return_value="slots"
            ) as ensure,
        ):
            result = ios_device_reports.preflight(self.options(), [])
        self.assertEqual(result, "slots")
        store.assert_called_once_with("routed")
        ensure.assert_called_once()
        self.assertEqual(self.calls(), [])


class Alert(Routed):
    def test_unset_the_host_is_this_macs_client(self) -> None:
        self.assertEqual(
            tuple(ios_device_alert.host_command()), tuple(ios_device_alert.HOST_COMMAND)
        )

    def test_routed_the_question_goes_to_the_routes_host(self) -> None:
        self.use_route()
        self.assertEqual(tuple(ios_device_alert.host_command()), (str(self.route), "host"))
        reading = ios_device_alert.read_alert("routed", seconds=30)
        self.assertEqual(
            self.calls(),
            [
                [
                    "host",
                    "--device",
                    "routed",
                    "--bundle",
                    "com.apple.springboard",
                    "--timeout",
                    "60",
                    "tree",
                ]
            ],
        )
        self.assertIsNotNone(reading)

    def test_a_named_host_wins_over_the_route(self) -> None:
        self.use_route()
        ios_device_alert.read_alert("routed", host=[str(self.route), "named"], seconds=30)
        self.assertEqual(self.calls()[0][:1], ["named"])


class Summaries(Routed):
    runs = 0

    def test_the_android_runner_names_its_wall_clock_fields(self) -> None:
        runner = android_runner
        self.assertEqual(
            runner.ROUTED_WALL_CLOCK, ("seconds", "boot_seconds", "waited_for_active_seconds")
        )
        run = object.__new__(runner.Run)
        run.summary = {}
        run.problems = []
        run.created = False
        run.redact = None
        run.options = types.SimpleNamespace(device=DEVICE)
        run.write_summary()
        self.assertNotIn("device_route", run.summary)
        self.use_route()
        run.write_summary()
        self.assertEqual(
            run.summary["device_route"]["wall_clock_includes_the_hop"],
            list(runner.ROUTED_WALL_CLOCK),
        )
        self.assertFalse(run.summary["device_route"]["comparable_wall_clock"])

    def workload_summary(self) -> dict:
        runner = workload_runner
        self.runs += 1
        artifact_root = self.folder / f"artifacts{self.runs}"
        script = self.folder / "script.sh"
        script.write_text("true\n")
        payload = mock.Mock()
        payload.write.return_value = self.folder / "payload.cpio"
        patches = [
            mock.patch.object(runner.ios_device, "device_redactor", return_value=None),
            mock.patch.object(runner.ios_device_reports, "preflight"),
            mock.patch.object(runner, "build_payload", return_value=payload),
            mock.patch.object(runner.kernarium, "payload_name", return_value="payload.cpio"),
            mock.patch.object(runner.ios_device, "copy_to_device"),
            mock.patch.object(runner.kernarium, "settings_for", return_value={}),
            mock.patch.object(runner.ios_device, "run_device_console", return_value="console"),
            mock.patch.object(runner.kernarium, "require_automation_boot"),
            mock.patch.object(runner.kernarium, "report_payload_removal"),
            mock.patch.object(runner.kernarium, "session_exit", return_value=0),
            mock.patch.object(runner.kernarium, "runtime_result", return_value=0),
        ]
        with contextlib.ExitStack() as stack:
            for patch in patches:
                stack.enter_context(patch)
            with contextlib.redirect_stdout(io.StringIO()):
                status = runner.main(
                    [
                        "--device",
                        "routed",
                        "--script",
                        str(script),
                        "--artifact-root",
                        str(artifact_root),
                    ]
                )
        self.assertEqual(status, 0)
        (summary,) = artifact_root.glob("*/summary.json")
        return json.loads(summary.read_text())

    def test_the_workload_summary_says_its_seconds_include_the_hop_only_when_routed(self) -> None:
        self.assertNotIn("device_route", self.workload_summary())
        self.use_route()
        record = self.workload_summary()["device_route"]
        self.assertEqual(record["wall_clock_includes_the_hop"], ["seconds"])
        self.assertFalse(record["comparable_wall_clock"])


class JitDebugger(Routed):
    def test_routed_it_refuses_before_any_device_command(self) -> None:
        self.use_route()
        errors = io.StringIO()
        with contextlib.redirect_stderr(errors):
            status = ios_jit_debugger.main(
                [
                    "--device",
                    "routed",
                    "--bundle-id",
                    "com.example.app",
                    "--process-name",
                    "app",
                    "--log",
                    str(self.folder / "log"),
                ]
            )
        self.assertEqual(status, 2)
        self.assertIn("device route", errors.getvalue())
        self.assertEqual(self.calls(), [])


if __name__ == "__main__":
    unittest.main()
