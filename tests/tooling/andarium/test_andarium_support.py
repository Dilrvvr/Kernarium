#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Andarium side of a device run: its settings, console lines and app."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import json
import pathlib
import plistlib  # noqa: E402
import sys
import tempfile
import unittest
from unittest import mock

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
import andarium  # noqa: E402
import ios_device  # noqa: E402
import kernarium  # noqa: E402

THERMAL = (
    "Andarium thermal state: phase=start state=nominal uptime=1.5\n"
    "Andarium thermal state: phase=change state=fair uptime=400.0\n"
    "Andarium thermal state: phase=change state=serious uptime=800.25\n"
    "Andarium thermal state: phase=finish state=fair uptime=900.0\n"
)


def settings(**keywords: object) -> dict[str, str]:
    return andarium.settings_for(
        **{"cpus": 2, "memory_mib": 1536, "engine": "gadgets", "host_port": 21100, **keywords}
    )


class SettingsTests(unittest.TestCase):
    def test_the_default_launch_starts_normally_on_a_loopback_forward(self) -> None:
        self.assertEqual(
            settings(),
            {
                "ANDARIUM_START": "normal",
                "KERNARIUM_VCPU_COUNT": "2",
                "KERNARIUM_GUEST_MEMORY_MIB": "1536",
                "KERNARIUM_EXECUTION_ENGINE": "gadgets",
                # Andarium's JIT follows an attached debugger, so the run says so.
                "ANDARIUM_JIT": "0",
                "KERNARIUM_HOST_FORWARD": "tcp:127.0.0.1:21100-5555",
                "KERNARIUM_ANDROID_ADB_AUTH": "0",
                # An automated run keeps the phone silent.
                "ANDARIUM_HAPTICS": "0",
            },
        )

    def test_an_authorized_adb_launch_states_no_authorization_setting(self) -> None:
        # A release runtime, which a published package carries, is started
        # without the setting; everything else is the default launch.
        self.assertNotIn("KERNARIUM_ANDROID_ADB_AUTH", settings(adb_authorized=True))
        self.assertEqual(
            {n: v for n, v in settings().items() if n != "KERNARIUM_ANDROID_ADB_AUTH"},
            settings(adb_authorized=True),
        )

    def test_the_authorization_setting_belongs_to_the_runner_s_own_option(self) -> None:
        for adb_authorized in (False, True):
            for value in ("0", "1"):
                with self.subTest(adb_authorized=adb_authorized, value=value):
                    with self.assertRaisesRegex(andarium.AndariumError, "authorized-adb"):
                        settings(
                            adb_authorized=adb_authorized,
                            extra={"KERNARIUM_ANDROID_ADB_AUTH": value},
                        )

    def test_an_authorized_adb_launch_refuses_an_erased_guest(self) -> None:
        for keywords in ({"erase": True}, {"extra": {"ANDARIUM_ERASE": "1"}}):
            with self.subTest(keywords=keywords):
                with self.assertRaisesRegex(andarium.AndariumError, "erase"):
                    settings(adb_authorized=True, **keywords)
        # The application erases on "1" alone, and only the option refuses it.
        settings(adb_authorized=True, extra={"ANDARIUM_ERASE": "0"})
        settings(erase=True)

    def test_a_run_that_tests_haptics_states_no_haptics_setting(self) -> None:
        # The application's own switch then decides, as for a person's launch.
        self.assertNotIn("ANDARIUM_HAPTICS", settings(haptics=True))
        self.assertEqual(
            {name: value for name, value in settings().items() if name != "ANDARIUM_HAPTICS"},
            settings(haptics=True),
        )
        self.assertEqual(andarium.HAPTICS_SETTING, "ANDARIUM_HAPTICS")

    def test_the_stand_in_debugger_is_told_to_a_debug_build_unless_told_otherwise(self) -> None:
        self.assertNotIn("ANDARIUM_JIT_DEBUGGER", settings())
        self.assertEqual(settings(jit_debugger=True)["ANDARIUM_JIT_DEBUGGER"], "1")
        self.assertEqual(
            settings(jit_debugger=True, extra={"ANDARIUM_JIT_DEBUGGER": "0"})[
                "ANDARIUM_JIT_DEBUGGER"
            ],
            "0",
        )

    def test_the_haptics_setting_belongs_to_the_runner_s_own_option(self) -> None:
        for haptics in (False, True):
            for value in ("0", "1"):
                with self.subTest(haptics=haptics, value=value):
                    with self.assertRaisesRegex(andarium.AndariumError, "ANDARIUM_HAPTICS"):
                        settings(haptics=haptics, extra={"ANDARIUM_HAPTICS": value})

    def test_the_optional_knobs_are_set_only_when_asked_for(self) -> None:
        asked = settings(
            start="recovery",
            erase=True,
            disk_size_gib=8,
            extra={"KERNARIUM_FOOTPRINT_LOG_MS": "1000"},
        )
        self.assertEqual(asked["ANDARIUM_START"], "recovery")
        self.assertEqual(asked["ANDARIUM_ERASE"], "1")
        self.assertEqual(asked["KERNARIUM_ANDROID_DISK_SIZE_GIB"], "8")
        self.assertEqual(asked["KERNARIUM_FOOTPRINT_LOG_MS"], "1000")

    def test_a_setting_the_application_would_refuse_is_refused_here(self) -> None:
        for keywords in (
            {"start": "auto"},
            {"memory_mib": 512},
            {"cpus": 0},
            {"host_port": 80},
            {"host_port": 65535},
            {"extra": {"PATH": "/usr/bin"}},
            {"extra": {"KERNARIUM_ANDROID_ADB_AUTH": "1"}},
            {"extra": {"ANDARIUM_START": "recovery"}},
        ):
            with self.subTest(keywords=keywords):
                with self.assertRaises(andarium.AndariumError):
                    settings(**keywords)

    def test_memory_requests_use_the_absolute_ceiling_and_step(self) -> None:
        for mib in (1024, 9152, 1048576):
            with self.subTest(mib=mib):
                self.assertEqual(
                    settings(memory_mib=mib)["KERNARIUM_GUEST_MEMORY_MIB"],
                    str(mib),
                )
        for mib in (1048640, 9153):
            with self.subTest(mib=mib):
                with self.assertRaises(andarium.AndariumError):
                    settings(memory_mib=mib)

    def test_the_forward_port_comes_from_the_guest_slot(self) -> None:
        self.assertEqual(
            andarium.host_port_from_slot({"GUEST_SLOT_PORT_BASE": "21300"}),
            21300,
        )
        for environment in ({}, {"GUEST_SLOT_PORT_BASE": ""}, {"GUEST_SLOT_PORT_BASE": "x"}):
            with self.assertRaisesRegex(andarium.AndariumError, "GUEST_SLOT_PORT_BASE is not set"):
                andarium.host_port_from_slot(environment)


class DeviceIdentityTests(unittest.TestCase):
    def test_the_details_layouts_supply_exact_identity_values(self) -> None:
        identifier = "-".join(("FABC1234", "1234", "5678", "ABCD", "123456789ABC"))
        udid = "a123456789" * 4
        name = "Fixture [Display]"
        hardware = {"udid": udid, "serialNumber": "SERIAL1234", "ecid": 1234567890}
        common = {"identifier": identifier}
        layouts = (
            {**common, "deviceProperties": {"name": name}, "hardwareProperties": hardware},
            {
                **common,
                "properties": {
                    "device": {"name": name},
                    "hardware": {
                        "UDID": udid,
                        "serialNumber": "SERIAL1234",
                        "ECID": "0x1234567890",
                    },
                },
            },
        )
        for index, result in enumerate(layouts):
            with self.subTest(layout=index):
                with mock.patch.object(ios_device.subprocess, "run") as run:
                    run.return_value.stdout = json.dumps({"result": result}).encode()
                    filter_ = ios_device.device_redactor("test-selector")
                ecid = "1234567890" if index == 0 else "0x1234567890"
                unrelated = "b123456789" * 4
                diagnostic = (
                    f"{identifier} {udid} SERIAL1234 {ecid} "
                    f"{name}_suffix prefix_{name} prefix_{name}_suffix "
                    f"{name}Suffix {unrelated} test-selector"
                )
                self.assertEqual(
                    filter_.sub(ios_device.DEVICE_PLACEHOLDER, diagnostic.encode()).decode(),
                    f"<device> <device> <device> <device> <device>_suffix "
                    f"prefix_<device> prefix_<device>_suffix {name}Suffix {unrelated} <device>",
                )


class ConsoleTests(unittest.TestCase):
    def test_the_launch_gives_the_application_its_arguments_only_after_two_dashes(self) -> None:
        plain = ios_device.launch_command("device", andarium.APPLICATION)
        self.assertEqual(plain[-1], andarium.APPLICATION.bundle_id)
        self.assertNotIn("--", plain)
        stopped = ios_device.launch_command("device", andarium.APPLICATION, start_stopped=True)
        self.assertIn("--start-stopped", stopped)
        asked = ios_device.launch_command(
            "device", andarium.APPLICATION, arguments=("-AppleLanguages", "(en)")
        )
        self.assertEqual(asked[:-3], plain)
        self.assertEqual(asked[-3:], ["--", "-AppleLanguages", "(en)"])
        self.assertEqual(asked.index("--"), asked.index(andarium.APPLICATION.bundle_id) + 1)

    def test_the_runtime_result_is_the_last_andarium_line(self) -> None:
        self.assertIsNone(andarium.runtime_result("Kernarium: boot\n"))
        self.assertEqual(
            andarium.runtime_result("Andarium: runtime returned 3\nAndarium: runtime returned 0\n"),
            0,
        )
        # Kernarium's line is not Andarium's.
        self.assertIsNone(andarium.runtime_result("Kernarium: runtime returned 0\n"))
        self.assertIsNone(kernarium.runtime_result("Andarium: runtime returned 0\n"))

    def test_the_thermal_record_has_the_start_the_finish_and_the_changes(self) -> None:
        record = andarium.thermal_record("noise\n" + THERMAL)
        self.assertEqual(record["start"], {"state": "nominal", "uptime_seconds": 1.5})
        self.assertEqual(record["finish"], {"state": "fair", "uptime_seconds": 900.0})
        self.assertEqual([c["state"] for c in record["changes"]], ["fair", "serious"])
        self.assertTrue(record["complete"])

    def test_a_run_missing_either_end_is_incomplete(self) -> None:
        start, change, _, finish = THERMAL.splitlines()
        for lines in ([start], [change, finish], []):
            with self.subTest(lines=lines):
                record = andarium.thermal_record("\n".join(lines))
                self.assertFalse(record["complete"])


class ApplicationTests(unittest.TestCase):
    def test_a_launch_clears_both_families_and_keeps_the_rest(self) -> None:
        inherited = {
            "DEVICECTL_CHILD_KERNARIUM_ROOTFS": "x",
            "DEVICECTL_CHILD_ANDARIUM_ERASE": "1",
            "DEVICECTL_CHILD_UML_GPU_FRAME_STATS": "1",
            "UNRELATED_SETTING": "kept",
        }
        with mock.patch.dict(ios_device.os.environ, inherited):
            environment = ios_device.device_launch_environment(andarium.APPLICATION, settings())
            kernarium_environment = ios_device.device_launch_environment(kernarium.APPLICATION, {})
        self.assertNotIn("DEVICECTL_CHILD_KERNARIUM_ROOTFS", environment)
        self.assertNotIn("DEVICECTL_CHILD_ANDARIUM_ERASE", environment)
        self.assertEqual(environment["DEVICECTL_CHILD_ANDARIUM_START"], "normal")
        self.assertEqual(environment["DEVICECTL_CHILD_ANDARIUM_HAPTICS"], "0")
        self.assertEqual(environment["DEVICECTL_CHILD_UML_GPU_FRAME_STATS"], "1")
        # Kernarium still clears only its own family.
        self.assertNotIn("DEVICECTL_CHILD_KERNARIUM_ROOTFS", kernarium_environment)
        self.assertEqual(kernarium_environment["DEVICECTL_CHILD_ANDARIUM_ERASE"], "1")

    def test_a_haptics_run_does_not_inherit_a_silenced_launch(self) -> None:
        # An inherited setting would silence the run that tests haptics.
        inherited = {"DEVICECTL_CHILD_ANDARIUM_HAPTICS": "0"}
        with mock.patch.dict(ios_device.os.environ, inherited):
            environment = ios_device.device_launch_environment(
                andarium.APPLICATION, settings(haptics=True)
            )
        self.assertNotIn("DEVICECTL_CHILD_ANDARIUM_HAPTICS", environment)

    def test_the_focus_is_what_the_console_said_last(self) -> None:
        self.assertTrue(andarium.application_is_active(""))
        self.assertFalse(andarium.application_is_active("x\nAndarium: application inactive\n"))
        self.assertTrue(
            andarium.application_is_active(
                "Andarium: application inactive\nAndarium: application active\n"
            )
        )
        self.assertFalse(
            andarium.application_is_active(
                "Andarium: application active\nAndarium: application inactive\n"
            )
        )

    def test_the_two_applications_are_told_apart(self) -> None:
        self.assertEqual(andarium.APPLICATION.bundle_id, "com.imxieyi.andarium")
        self.assertEqual(kernarium.APPLICATION.bundle_id, "com.imxieyi.Kernarium")

    def test_only_the_automation_android_runtime_is_accepted(self) -> None:
        with tempfile.TemporaryDirectory() as name:
            app = pathlib.Path(name) / "Andarium.app"
            with self.assertRaisesRegex(andarium.AndariumError, "no KRuntime"):
                andarium.require_automation_app(app)
            for framework in andarium.ANDROID_RUNTIME_FRAMEWORKS:
                directory = app / "Frameworks" / f"{framework}.framework"
                directory.mkdir(parents=True)
                (directory / framework).write_bytes(b"release runtime")
            with self.assertRaisesRegex(andarium.AndariumError, "release"):
                andarium.require_automation_app(app)
            for framework in andarium.ANDROID_RUNTIME_FRAMEWORKS:
                directory = app / "Frameworks" / f"{framework}.framework"
                (directory / framework).write_bytes(b"x\0KERNARIUM_ANDROID_ADB_AUTH\0y")
            andarium.require_automation_app(app)

    def test_only_the_bundle_the_runner_launches_is_accepted(self) -> None:
        with tempfile.TemporaryDirectory() as name:
            app = pathlib.Path(name) / "Andarium.app"
            app.mkdir()
            with self.assertRaisesRegex(andarium.AndariumError, "cannot read the Info.plist"):
                andarium.require_launched_identifier(app)
            with (app / "Info.plist").open("wb") as stream:
                plistlib.dump({"CFBundleIdentifier": "org.example.Other"}, stream)
            with self.assertRaisesRegex(
                andarium.AndariumError,
                f"is 'org.example.Other', but the runner launches '{andarium.BUNDLE_ID}'",
            ):
                andarium.require_launched_identifier(app)
            with (app / "Info.plist").open("wb") as stream:
                plistlib.dump({"CFBundleIdentifier": andarium.BUNDLE_ID}, stream)
            andarium.require_launched_identifier(app)

    def test_the_console_must_report_authorization_off(self) -> None:
        andarium.require_adb_authorization_off(andarium.ADB_AUTH_OFF_LINE)
        with self.assertRaisesRegex(andarium.AndariumError, "release runtime"):
            andarium.require_adb_authorization_off("Linux version 6.18\n")


if __name__ == "__main__":
    unittest.main()
