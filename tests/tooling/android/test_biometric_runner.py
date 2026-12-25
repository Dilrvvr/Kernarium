#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The biometric runner without a guest.

run_android_biometric.py boots a release with a sensor SKU, drives the probe application and the phone stand-in and
prints one verdict per stage. This test runs the parts of it that decide something and need no guest: every parser on
text in the layout the platform prints, the verdict rules, the reading of the caller probe, the way stages are
reported and the run's exit status (an illegal instruction in a log fails the run), the launcher command, the
detection of a launcher's SIGILL, the responder handle and the commands the runner sends against the probe
application's source.
"""

from __future__ import annotations

import argparse
import contextlib
import importlib.util
import io
import json
import re
import shlex
import socket
import subprocess
import sys
import tempfile
import threading
import time
import types
import unittest
from pathlib import Path
from unittest import mock

TESTS = Path(__file__).resolve().parents[2]
KIT = TESTS / "integration/android/biometric"
HOST = KIT / "host"
# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
sys.path.insert(0, str(HOST))
import biometric_guest as guests  # noqa: E402
import biometric_parsers as parsers  # noqa: E402
import biometric_stages as stages  # noqa: E402
import biometric_wire as wire  # noqa: E402
import host_probe  # noqa: E402

SPEC = importlib.util.spec_from_file_location(
    "run_android_biometric", HOST / "run_android_biometric.py"
)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)

ACTIVITY = KIT / "app/src/org/example/andarium/biometricprobe/BiometricActivity.java"
CALLER_PROBE = KIT / "app/src/org/example/andarium/biometricprobe/CallerProbe.java"
MANIFEST = KIT / "app/AndroidManifest.xml"


class Clock:
    """Time that only the code under test moves: a sleep is a step of the clock, never a wait."""

    def __init__(self) -> None:
        self.now = 1000.0

    def monotonic(self) -> float:
        self.now += 0.001
        return self.now

    def monotonic_ns(self) -> int:
        return int(self.monotonic() * 1e9)

    def sleep(self, seconds: float) -> None:
        self.now += seconds


@contextlib.contextmanager
def fake_time(clock: Clock):
    with mock.patch.multiple(
        time, monotonic=clock.monotonic, monotonic_ns=clock.monotonic_ns, sleep=clock.sleep
    ):
        yield


def hierarchy(*nodes: tuple) -> str:
    """`uiautomator dump` text for nodes of (package, text, description, resource id, bounds, clickable)."""
    items = "".join(
        f'<node index="0" text="{text}" resource-id="{rid}" class="android.widget.Button" '
        f'package="{package}" content-desc="{description}" clickable="{str(clickable).lower()}" '
        f'bounds="{bounds}" />'
        for package, text, description, rid, bounds, clickable in nodes
    )
    return (
        "UI hierchary dumped to: /data/local/tmp/x.xml\n"
        f"<?xml version='1.0' encoding='UTF-8' standalone='yes' ?><hierarchy rotation=\"0\">{items}"
        "</hierarchy>\n"
    )


FIXTURES = tempfile.TemporaryDirectory(prefix="bio")
RELEASE = Path(FIXTURES.name) / "release"
RELEASE.mkdir()
PROBE_APK = Path(FIXTURES.name) / "probe.apk"
PROBE_APK.write_bytes(b"apk")


def options_for(*arguments: str, **overrides: object) -> argparse.Namespace:
    options = runner.build_parser().parse_args(
        ["--release", str(RELEASE), "--probe-apk", str(PROBE_APK), *arguments]
    )
    options.responder = not options.no_responder
    options.baseline = None
    for name, value in overrides.items():
        setattr(options, name, value)
    return options


class Parsers(unittest.TestCase):
    def test_a_sigill_is_found_in_every_form_the_guest_reports_it(self) -> None:
        for line in (
            "F DEBUG   : Fatal signal 4 (SIGILL), code 1 (ILL_ILLOPC), fault addr 0x0 in tid 1 (x)",
            "[  12.3] Internal error: Oops - Undefined instruction: 0002 [#1] SMP",
            "kernel: x[123]: unhandled exception: Illegal instruction at 0x1",
            "got signal 4 (Illegal instruction)",
            "si_code ILL_ILLOPC",
        ):
            with self.subTest(line):
                self.assertEqual(len(parsers.sigill_lines(f"ok\n{line}\nok")), 1)

    def test_the_kernels_lines_are_the_launcher_logs_lines_that_carry_printks_time(self) -> None:
        log = (
            "Android: made the installation's identity\n"
            "[    0.000000][    T0] Linux version 6.18.67 (kernarium@kernarium)\n"
            "Darwin host alarm: taken on a host thread which owns no virtual CPU\n"
            "[   12.250000][    T1] init: starting service 'vendor.fingerprint-andarium'\n"
            "[   13.5][ C2] a line with a caller context\n"
            "[ 14.000001] a line without a caller\n"
            "vsock forward 127.0.0.1:62730 -> guest port 706\n"
        )
        console = parsers.kernel_console(log)
        assert console is not None
        self.assertEqual(
            console.splitlines(),
            [
                "[    0.000000][    T0] Linux version 6.18.67 (kernarium@kernarium)",
                "[   12.250000][    T1] init: starting service 'vendor.fingerprint-andarium'",
                "[   13.5][ C2] a line with a caller context",
                "[ 14.000001] a line without a caller",
            ],
        )

    def test_a_launcher_log_without_the_kernels_banner_is_no_reading_of_the_kernel(self) -> None:
        # A console that was not logged, or not from its start, must not pass as a kernel that said nothing.
        self.assertIsNone(parsers.kernel_console(""))
        self.assertIsNone(
            parsers.kernel_console("Darwin: ELF exit(130) called from 0x600000202df8\n")
        )
        self.assertIsNone(
            parsers.kernel_console("[   12.250000][    T1] init: no banner before this\n")
        )

    def test_an_illegal_instruction_planted_in_the_kernels_lines_is_found_there_only(self) -> None:
        banner = "[    0.000000][    T0] Linux version 6.18.67 (sample)\n"
        planted = "[   42.123456][  T512] x[512]: unhandled exception: Illegal instruction at 0x1"
        console = parsers.kernel_console(banner + "host line\n" + planted + "\n")
        assert console is not None
        self.assertEqual(parsers.sigill_lines(console), [planted])
        # The same words on a host line are not the kernel's: the launcher-log scan reports those.
        host_only = parsers.kernel_console(banner + "host: Illegal instruction at 0x1\n")
        assert host_only is not None
        self.assertEqual(parsers.sigill_lines(host_only), [])

    def test_other_lines_are_not_a_sigill(self) -> None:
        text = "signal 11 (SIGSEGV)\nsignal 40\nFatal signal 44\nillegal argument\nSIGKILL"
        self.assertEqual(parsers.sigill_lines(text), [])

    def test_log_lines_fold_times_and_numbers(self) -> None:
        one = "12-16 07:20:01.123  1234  1250 I andarium.fingerprint: listening on port 706"
        two = "12-16 07:21:55.900  99  101 I andarium.fingerprint: listening on port 706"
        self.assertEqual(parsers.normalize_log_line(one), parsers.normalize_log_line(two))
        self.assertTrue(parsers.normalize_log_line(one).startswith("I andarium"))
        before = {parsers.normalize_log_line(one)}
        self.assertEqual(parsers.new_log_lines(before, f"{two}\nunrelated", parsers.SENSOR_LOG), [])
        fresh = "12-16 07:22:00.000  1  2 W andarium.fingerprint: other"
        self.assertEqual(
            len(parsers.new_log_lines(before, f"{two}\n{fresh}", parsers.SENSOR_LOG)), 1
        )

    def test_identifiers_and_addresses_in_hexadecimal_fold_to_one_line(self) -> None:
        one = "12-16 07:20:01.123  1  2 V SafetyCenterRefreshTrac: Refresh with id: 3c1a-be4a-9e1-bfc2_5 started for source id: AndroidBiometrics"
        two = "12-16 07:21:55.900  3  4 V SafetyCenterRefreshTrac: Refresh with id: a7dbd-8c2-4d9-a1-6ae3d_7 started for source id: AndroidBiometrics"
        self.assertEqual(parsers.normalize_log_line(one), parsers.normalize_log_line(two))
        proxy_one = "12-16 07:20:01.123  1  2 D x: Biometric callback Proxy@c1e2f, mPriority=0"
        proxy_two = "12-16 07:21:55.900  3  4 D x: Biometric callback Proxy@9ab07, mPriority=0"
        self.assertEqual(
            parsers.normalize_log_line(proxy_one), parsers.normalize_log_line(proxy_two)
        )

    def test_an_absent_service_is_the_same_report_at_any_level(self) -> None:
        # r39 logs the report of a service that is not published as a warning; r40 as an error, with the exception's
        # own line and the frames of the caller that asked first. None of that is the sensor's.
        warning = "12-16 07:20:01.123  1234  1250 W SystemServiceRegistry: No service published for: fingerprint"
        error = "12-17 09:10:11.500  98  99 E SystemServiceRegistry: No service published for: fingerprint"
        exception = (
            "12-17 09:10:11.501  98  99 E SystemServiceRegistry: "
            "android.os.ServiceManager$ServiceNotFoundException: No service published for: fingerprint"
        )
        frame = (
            "12-17 09:10:11.502  98  99 E SystemServiceRegistry: \tat "
            "com.android.server.biometrics.BiometricService.<init>(BiometricService.java:412)"
        )
        pattern = re.compile(r"fingerprint|biometric", re.I)
        baseline = parsers.baseline_log_lines(warning, pattern)
        after = "\n".join((error, exception, frame, warning))
        self.assertEqual(parsers.new_log_lines(baseline, after, pattern), [])
        # A baseline recorded before the comparison folded the level reads the same way.
        raw = {parsers.normalize_log_line(warning)}
        self.assertEqual(parsers.new_log_lines(raw, after, pattern), [])
        # The report of another service, or the same words from another tag, is still new.
        other = "12-17 09:10:11.600  98  99 E SystemServiceRegistry: No service published for: biometric_foo"
        self.assertEqual(
            parsers.new_log_lines(baseline, f"{after}\n{other}", pattern),
            ["SystemServiceRegistry: No service published for: biometric_foo"],
        )
        elsewhere = (
            "12-17 09:10:11.700  98  99 E AuthService: No service published for: fingerprint"
        )
        self.assertEqual(
            parsers.new_log_lines(baseline, f"{after}\n{elsewhere}", pattern),
            [parsers.normalize_log_line(elsewhere)],
        )

    def test_only_the_frames_of_an_absent_service_report_are_dropped(self) -> None:
        pattern = re.compile(r"fingerprint|biometric", re.I)
        header = (
            "12-17 09:10:11.501  98  99 E SystemServiceRegistry: "
            "android.os.ServiceManager$ServiceNotFoundException: No service published for: fingerprint"
        )
        frame = (
            "12-17 09:10:11.502  98  99 E SystemServiceRegistry: \tat "
            "com.android.server.biometrics.BiometricService.<init>(BiometricService.java:412)"
        )
        # A frame of an exception whose own line does not name the sensor (so it never reaches the comparison)
        # is a frame the comparison must see: here the report's frames and another exception's follow each other.
        crash = "12-17 09:10:12.000  98  99 E SystemServiceRegistry: java.lang.NullPointerException: boom"
        crash_frame = (
            "12-17 09:10:12.001  98  99 E SystemServiceRegistry: \tat "
            "android.hardware.fingerprint.FingerprintManager.<init>(FingerprintManager.java:77)"
        )
        text = "\n".join((header, frame, crash, crash_frame))
        self.assertEqual(
            sorted(parsers.baseline_log_lines(text, pattern)),
            sorted(
                {
                    "SystemServiceRegistry: No service published for: fingerprint",
                    parsers.normalize_log_line(crash_frame),
                }
            ),
        )
        # The frames of an exception that no absent-service report opened stay, whatever tag they carry.
        self.assertEqual(
            parsers.baseline_log_lines(crash_frame, pattern),
            {parsers.normalize_log_line(crash_frame)},
        )
        # A report from one thread does not hide the frames of another thread's exception.
        elsewhere = crash_frame.replace("  98  99 ", "  98  77 ")
        self.assertEqual(
            parsers.baseline_log_lines(f"{header}\n{elsewhere}\n{frame}", pattern),
            {
                "SystemServiceRegistry: No service published for: fingerprint",
                parsers.normalize_log_line(elsewhere),
            },
        )
        # Any other line of the reporting thread ends the report's stack.
        between = "12-17 09:10:11.503  98  99 D AuthService: biometric ready"
        self.assertEqual(
            parsers.baseline_log_lines(f"{header}\n{between}\n{crash_frame}", pattern),
            {
                "SystemServiceRegistry: No service published for: fingerprint",
                parsers.normalize_log_line(between),
                parsers.normalize_log_line(crash_frame),
            },
        )
        # The frames are still new against a baseline that holds only the report.
        baseline = parsers.baseline_log_lines(header, pattern)
        self.assertEqual(
            parsers.new_log_lines(baseline, f"{header}\n{frame}\n{crash}\n{crash_frame}", pattern),
            [parsers.normalize_log_line(crash_frame)],
        )

    def test_the_probes_label_is_the_probes_only_in_the_launchers_tags(self) -> None:
        pattern = re.compile(r"fingerprint|biometric", re.I)
        index = "12-20 18:47:29.336  1041  1060 D AlphabeticIndexCompat: computeSectionName: cs: Biometric Probe sectionName: B"
        service = "12-20 18:47:30.000  900  910 W BiometricService: authenticator list shows Biometric Probe"
        self.assertEqual(
            parsers.baseline_log_lines(f"{index}\n{service}", pattern),
            {parsers.normalize_log_line(service)},
        )
        # The package name is the probe's wherever it is written.
        package = "12-20 18:47:30.100  900  910 W BiometricService: caller org.example.andarium.biometricprobe"
        self.assertEqual(parsers.baseline_log_lines(package, pattern), set())

    def test_the_probe_applications_lines_are_no_baseline_lines(self) -> None:
        probe = "12-16 07:20:01.123  1  2 D LauncherApps: onPackageAdded 10,org.example.andarium.biometricprobe"
        own = "12-16 07:20:02.000  1  2 D SystemServerTiming: FingerprintCredentialsAvailable"
        pattern = re.compile(r"fingerprint|biometric", re.I)
        self.assertEqual(
            parsers.baseline_log_lines(f"{probe}\n{own}", pattern),
            {parsers.normalize_log_line(own)},
        )
        self.assertEqual(
            parsers.new_log_lines(set(), f"{probe}\n{own}", pattern),
            [parsers.normalize_log_line(own)],
        )

    def test_the_launcher_listing_the_probes_label_is_no_baseline_line(self) -> None:
        # Once the home screen runs, the launcher logs the label of each application it lists.
        index = "12-20 18:47:29.336  1041  1060 D AlphabeticIndexCompat: computeSectionName: cs: Biometric Probe sectionName: B"
        apps = "12-20 18:47:29.735  1041  1041 D AlphabeticalAppsList: addAppsWithSections: adding sectionName: B with appInfoTitle: Biometric Probe"
        own = "12-16 07:20:02.000  1  2 D SystemServerTiming: FingerprintCredentialsAvailable"
        pattern = re.compile(r"fingerprint|biometric", re.I)
        self.assertEqual(parsers.baseline_log_lines(f"{index}\n{apps}", pattern), set())
        self.assertEqual(
            parsers.new_log_lines(set(), f"{index}\n{apps}\n{own}", pattern),
            [parsers.normalize_log_line(own)],
        )

    def test_native_programs_leave_out_kernel_threads_and_applications(self) -> None:
        names = {
            "init",
            "[kworker/0:3]",
            "[binder:1846_2]",
            "com.android.documentsui",
            ".adservices",
            "android.hardware.vibrator-service.andarium",
            "vendor.qti.hal",
            "surfaceflinger",
        }
        self.assertEqual(
            parsers.native_programs(names),
            {
                "init",
                "android.hardware.vibrator-service.andarium",
                "vendor.qti.hal",
                "surfaceflinger",
            },
        )

    def test_on_demand_programs_are_no_difference_on_either_side(self) -> None:
        common = {"init", "surfaceflinger", "android.hardware.vibrator-service.andarium"}
        before = common | {"artd", "dexopt_chroot_setup"}
        after = common | {"idmap2d"}
        self.assertEqual(parsers.native_programs(before), common)
        self.assertEqual(parsers.native_programs(after), common)
        self.assertEqual(parsers.native_programs(after) - parsers.native_programs(before), set())
        self.assertEqual(parsers.native_programs(before) - parsers.native_programs(after), set())

    def test_a_program_that_is_not_on_demand_stays_a_difference(self) -> None:
        sensor = "android.hardware.biometrics.fingerprint-service.andarium"
        before = {"init", "artd"}
        after = {"init", "idmap2d", sensor, "artd_helper", "vendor.fingerprint-andarium"}
        self.assertEqual(
            parsers.native_programs(after) - parsers.native_programs(before),
            {sensor, "artd_helper", "vendor.fingerprint-andarium"},
        )

    def test_adbds_echo_of_the_runners_commands_is_not_a_sensor_line(self) -> None:
        echo = "12-16 01:04:00.974   549   549 I adbd    : adbd service requested 'shell,v2,raw:getprop init.svc.vendor.fingerprint-andarium'"
        own = "12-16 01:04:01.000  1234  1250 I andarium.fingerprint: listening on port 706"
        self.assertEqual(parsers.log_lines_matching(f"{echo}\n{own}", parsers.SENSOR_LOG), [own])

    def test_libcs_denial_of_the_runners_own_state_query_is_not_a_sensor_line(self) -> None:
        denial = '12-16 04:34:23.191  2059  2059 W libc    : Access denied finding property "init.svc.vendor.fingerprint-andarium"'
        other = '12-16 04:34:23.200  2059  2059 W libc    : Access denied finding property "init.svc.vendor.fingerprint-andarium-2"'
        own = "12-16 04:34:24.000  1234  1250 I andarium.fingerprint: listening on port 706"
        self.assertEqual(
            parsers.log_lines_matching(f"{denial}\n{other}\n{own}", parsers.SENSOR_LOG),
            [other, own],
        )

    def test_probe_state_is_checked_for_its_fields(self) -> None:
        text = json.dumps(
            {"nonce": "n", "now": 1, "failure": "", "promptActive": False, "events": [{"k": "x"}]}
        )
        self.assertEqual(parsers.parse_probe_state(text)["nonce"], "n")
        for bad in (
            "",
            "[]",
            "5",
            '{"nonce": "n"}',
            text.replace('"events": [', '"events": 1, "z": ['),
        ):
            with self.subTest(bad), self.assertRaises(parsers.Failure):
                parsers.parse_probe_state(bad)

    def test_key_outcomes_have_one_word_each(self) -> None:
        self.assertEqual(parsers.key_outcome({"outcome": "ok"}), "ok")
        self.assertEqual(
            parsers.key_outcome({"outcome": "ok", "matches": False}), "ok-but-wrong-answer"
        )
        self.assertEqual(
            parsers.key_outcome({"outcome": "ok", "verified": False}), "ok-but-wrong-answer"
        )
        failed = {
            "outcome": "failed",
            "exception": "UserNotAuthenticatedException",
            "stage": "init",
        }
        self.assertEqual(parsers.key_outcome(failed), "failed:UserNotAuthenticatedException@init")
        self.assertEqual(parsers.key_outcome({"outcome": "missing"}), "missing")
        self.assertEqual(parsers.key_outcome({}), "unreported")
        self.assertTrue(parsers.key_refused(failed))
        self.assertFalse(
            parsers.key_refused({**failed, "exception": "KeyPermanentlyInvalidatedException"})
        )
        self.assertFalse(parsers.key_refused({"outcome": "ok"}))
        wrapped = {
            "outcome": "failed",
            "exception": "IllegalBlockSizeException",
            "stage": "final",
            "causeMessage": "Key user not authenticated (internal Keystore code: -26 message: x)",
        }
        self.assertTrue(parsers.key_refused(wrapped))
        self.assertFalse(parsers.key_refused({**wrapped, "causeMessage": "Invalid input length"}))
        self.assertTrue(parsers.key_worked({"outcome": "ok", "matches": True}))
        self.assertFalse(parsers.key_worked(failed))

    def test_processes_and_services_are_read_from_the_shells_listings(self) -> None:
        names = parsers.process_names("NAME\nzygote64\n\nsystem_server\n")
        self.assertEqual(names, {"zygote64", "system_server"})
        self.assertTrue(parsers.has_process({"android.hardware.x-service.andarium"}, "x-service"))
        self.assertFalse(parsers.has_process(names, "fingerprint"))
        listing = f"Found 2 services:\n0\tactivity: [x]\n1\t{parsers.SENSOR_SERVICE}: [android.hardware.biometrics.fingerprint.IFingerprint]\n"
        self.assertTrue(parsers.service_listed(listing, parsers.SENSOR_SERVICE))
        self.assertFalse(parsers.service_listed(listing, parsers.TOKENS_SERVICE))
        self.assertFalse(
            parsers.service_listed(
                "1\tother." + parsers.SENSOR_SERVICE + ": [x]", parsers.SENSOR_SERVICE
            )
        )

    def test_locksettings_words(self) -> None:
        self.assertTrue(parsers.parse_set_pin("Pin set to '135790'"))
        self.assertFalse(parsers.parse_set_pin("Error: something"))
        self.assertTrue(parsers.parse_lock_verify("Lock credential verified successfully"))
        for refused in (
            "Old password '1' didn't match",
            "Lock credential verification failed",
            "Lock credential verification failed. Please try again in 30000 ms",
        ):
            with self.subTest(refused):
                self.assertIs(parsers.parse_lock_verify(refused), False)
        self.assertIsNone(parsers.parse_lock_verify(""))
        self.assertIsNone(parsers.parse_lock_verify("Exception: no service"))

    def test_the_users_and_credentials_the_stages_make_are_read_from_the_shell(self) -> None:
        self.assertTrue(parsers.parse_clear_pin("Lock credential cleared"))
        self.assertFalse(parsers.parse_clear_pin("Old password '1' didn't match"))
        self.assertFalse(parsers.parse_clear_pin("Lock credential cleared\nError while executing"))
        self.assertEqual(
            parsers.parse_secure_user_id(
                "  User 0\n    SID: cd354c7689a3d992\n    CredentialType: PIN\n"
            ),
            0xCD354C7689A3D992,
        )
        self.assertEqual(parsers.parse_secure_user_id("    SID: 0000000000000000\n"), 0)
        self.assertIsNone(parsers.parse_secure_user_id("Current lock settings service state:"))
        self.assertTrue(parsers.unified_challenge("Profile uses unified challenge"))
        self.assertFalse(parsers.unified_challenge("Lock credential verified successfully"))
        self.assertEqual(parsers.parse_created_user("Success: created user id 12\n"), 12)
        for refused in (
            "Error: couldn't create User.\n",
            "",
            "Error: java.lang.IllegalStateException",
        ):
            with self.subTest(refused):
                self.assertIsNone(parsers.parse_created_user(refused))

    def test_the_frameworks_removal_of_stale_templates_is_read_from_its_log(self) -> None:
        log = (
            "12-16 09:00:01.234  1021  1190 W FingerprintProvider/0: Removing 2 stale templates of user 0\n"
            "12-16 09:00:02.000  1021  1190 W FingerprintProvider/0: User 10 stays unverified\n"
            "12-16 09:00:03.000  1021  1190 D FingerprintProvider/0: Removing 0 stale templates elsewhere\n"
        )
        self.assertEqual(parsers.stale_removals(log), [(2, 0)])
        self.assertEqual(parsers.stale_removals("nothing here"), [])
        self.assertEqual(len(parsers.log_lines_matching(log, parsers.CREDENTIAL_CHECK_LINES)), 3)

    def test_the_templates_each_user_has_are_read_from_the_fingerprint_dump(self) -> None:
        dump = (
            "Dumping for sensorId: 0, provider: FingerprintProvider\n"
            "Fps state: 0\n"
            '{"service":"FingerprintProvider/0","prints":[{"id":0,"count":1,"accept":4},'
            '{"id":10,"count":0,"accept":0}]}\n'
            "HAL deaths since last reboot: 0\n"
        )
        self.assertEqual(parsers.parse_fingerprint_counts(dump), {0: 1, 10: 0})
        two = dump + '{"service":"FingerprintProvider/1","prints":[{"id":0,"count":2}]}\n'
        self.assertEqual(parsers.parse_fingerprint_counts(two), {0: 3, 10: 0})
        for text in (
            "",
            "Dumping for sensorId: 0\n",
            '{"service":"x","prints":[{"id":0}]}',
            '{"service":"x","prints":"none"}',
        ):
            with self.subTest(text), self.assertRaises(parsers.Failure):
                parsers.parse_fingerprint_counts(text)

    def test_list_entries_are_found_by_pattern_and_whole_text(self) -> None:
        nodes = parsers.parse_ui_dump(
            hierarchy(
                ("com.android.settings", "Fingerprint", "", "", "[0,0][1,1]", False),
                ("com.android.settings", "Fingerprint 2", "", "", "[2,2][4,4]", True),
                ("com.android.settings", "Add fingerprint 3", "", "", "[5,5][7,7]", True),
                ("com.android.systemui", "Fingerprint 1", "", "", "[8,8][9,9]", True),
            )
        )
        found = parsers.find_matching(nodes, (r"fingerprint \d+",), parsers.SETTINGS_PACKAGE)
        self.assertEqual([node.text for node in found], ["Fingerprint 2"])
        self.assertEqual(len(parsers.find_matching(nodes, (r"fingerprint \d+",))), 2)

    def test_the_credential_sheets_pin_pad_gives_its_digits_and_enter_key(self) -> None:
        system = "com.android.systemui"
        pad = [(system, "", "", f"{system}:id/compose_credential_view", "[0,0][9,9]", False)]
        pad.append((system, "", "", "cred_pin_pad", "[0,1][9,9]", False))
        for number, digit in enumerate("1234567890"):
            pad.append((system, digit, "", "", f"[{number},0][{number + 1},1]", True))
        enter = (system, "", "", f"{system}:id/key_enter", "[20,0][22,1]", True)
        digits, key = parsers.pin_pad(parsers.parse_ui_dump(hierarchy(*pad, enter))) or ({}, None)
        self.assertEqual(sorted(digits), list("0123456789"))
        self.assertEqual(digits["1"].center, (0, 0))
        self.assertEqual(key.center, (21, 0))
        self.assertIsNone(parsers.pin_pad(parsers.parse_ui_dump(hierarchy(*pad[2:], enter))))
        self.assertIsNone(parsers.pin_pad(parsers.parse_ui_dump(hierarchy(*pad))))

    def test_the_keyguard_is_read_from_the_policy_dump(self) -> None:
        text = "  KeyguardServiceDelegate\n    showing=true\n    occluded=false\n    secure=true\n"
        self.assertEqual(parsers.parse_keyguard(text), parsers.Keyguard(True, True, False))
        self.assertEqual(
            parsers.parse_keyguard("    showing=false\n"), parsers.Keyguard(False, None, None)
        )
        self.assertIsNone(parsers.parse_keyguard("nothing here"))
        self.assertIsNone(parsers.parse_keyguard("  mKeyguardShowingstuff"))

    def test_the_focus_is_the_window_the_dump_names(self) -> None:
        text = "  mCurrentFocus=Window{1a2b u0 a.b/a.b.Activity}\n  mFocusedApp=x"
        self.assertEqual(parsers.parse_focus(text), "a.b/a.b.Activity")
        self.assertIsNone(parsers.parse_focus("mCurrentFocus=null"))
        self.assertEqual(parsers.parse_focus_user(text), 0)
        self.assertEqual(parsers.parse_focus_user("  mCurrentFocus=Window{1a2b u11 a.b/c}"), 11)
        self.assertIsNone(parsers.parse_focus_user("mCurrentFocus=null"))

    def test_a_start_that_did_not_start_is_told_from_one_that_did(self) -> None:
        self.assertIsNone(parsers.start_refusal("Starting: Intent { cmp=a/.B }\n"))
        for refused in (
            "Error type 3\nError: Activity class {a/.B} does not exist.",
            "Error: Activity not started, unable to resolve Intent { act=x }",
            "java.lang.SecurityException: Permission Denial: starting Intent",
        ):
            with self.subTest(refused):
                self.assertIsNotNone(parsers.start_refusal(refused))

    def test_properties_are_read_as_pairs(self) -> None:
        props = parsers.parse_props("[ro.boot.a]: [b c]\n[x]: []\nnoise\n")
        self.assertEqual(props, {"ro.boot.a": "b c", "x": ""})

    def test_an_interface_dump_is_parsed_with_its_bounds(self) -> None:
        text = hierarchy(
            ("com.android.settings", "Next", "", "id/next", "[100,200][300,400]", True),
            ("com.android.settings", "Fingerprint", "", "", "[0,0][10,10]", False),
            ("com.android.systemui", "", "PIN", "pinEntry", "[1,1][3,3]", False),
        )
        nodes = parsers.parse_ui_dump(text)
        self.assertEqual(len(nodes), 3)
        self.assertEqual(nodes[0].center, (200, 300))
        self.assertEqual(
            [node.text for node in parsers.find_words(nodes, ("next",), parsers.SETTINGS_PACKAGE)],
            ["Next"],
        )
        self.assertTrue(parsers.mentions(nodes, "fingerprint", parsers.SETTINGS_PACKAGE))
        self.assertFalse(parsers.mentions(nodes, "fingerprint", "com.android.systemui"))
        self.assertEqual(parsers.pin_entry(nodes), nodes[2])
        self.assertEqual(
            parsers.window_packages(nodes), ["com.android.settings", "com.android.systemui"]
        )

    def test_clickable_buttons_come_first(self) -> None:
        nodes = parsers.parse_ui_dump(
            hierarchy(
                ("p", "Next", "", "", "[0,0][1,1]", False),
                ("p", "next", "", "", "[2,2][4,4]", True),
            )
        )
        self.assertEqual(parsers.find_words(nodes, ("Next",))[0].bounds, (2, 2, 4, 4))

    def test_a_dump_that_is_not_a_hierarchy_is_a_failure(self) -> None:
        for text in (
            "",
            "ERROR: null root node returned by UiTestAutomationBridge.",
            "<?xml version='1.0'?><a/>",
            "<?xml <",
        ):
            with self.subTest(text), self.assertRaises(parsers.Failure):
                parsers.parse_ui_dump(text)

    def caller(self, **services: dict) -> dict:
        base = {"uid": 2000}
        for name in ("sensor", "tokens"):
            base[name] = services.get(
                name, {"lookup": "found", "calls": {"a": "denied", "b": "denied"}}
            )
        return base

    def test_the_caller_probe_is_the_last_json_line(self) -> None:
        root = self.caller()
        text = "WARNING: linker\n" + json.dumps(root) + "\n"
        self.assertEqual(parsers.parse_caller_probe(text), root)
        for bad in (
            "",
            "no json",
            "{not json}",
            json.dumps({"uid": 1}),
            json.dumps({**root, "sensor": {"lookup": "x"}}),
        ):
            with self.subTest(bad), self.assertRaises(parsers.Failure):
                parsers.parse_caller_probe(bad)

    def test_a_lookup_that_gave_nothing_says_nothing_of_dispatch(self) -> None:
        found = {"lookup": "found"}
        null = {"lookup": "null"}
        unreachable = {"lookup": "api-unreachable"}
        self.assertEqual(parsers.lookup_blocked(null, found), "blocked")
        self.assertEqual(parsers.lookup_blocked(null, null), "absent")
        self.assertEqual(parsers.lookup_blocked(found, found), "found")
        self.assertEqual(parsers.lookup_blocked(unreachable, found), "unreachable")
        self.assertEqual(parsers.lookup_blocked(found, unreachable), "unreachable")
        self.assertEqual(parsers.lookup_blocked({}, found), "unreadable")

    def test_selinux_denials_name_the_domain_they_are_about(self) -> None:
        text = "\n".join(
            (
                "avc: denied { find } for scontext=u:r:untrusted_app:s0 tcontext=u:object_r:hal_fingerprint_service:s0",
                "avc: granted { x } hal_fingerprint_service",
                "avc: denied { read } other",
            )
        )
        self.assertEqual(len(parsers.selinux_denials(text, ("hal_fingerprint_service",))), 1)

    def test_a_call_is_refused_when_the_lookup_found_the_service_and_every_call_gave_a_word_asked_for(
        self,
    ) -> None:
        found = {"lookup": "found", "calls": {"a": "denied", "b": "not-run"}}
        self.assertEqual(parsers.service_words(found)["dispatch"], ["denied"])
        self.assertTrue(
            parsers.calls_all_in(
                {"lookup": "found", "calls": {"a": "transport:DeadObjectException"}},
                parsers.REFUSED_AT_BINDER,
            )
        )
        self.assertTrue(
            parsers.calls_all_in(
                {"lookup": "found", "calls": {"a": "denied"}}, parsers.DENIED_BY_SERVICE
            )
        )
        for service, words in (
            ({"lookup": "found", "calls": {"a": "denied", "b": "ok"}}, parsers.DENIED_BY_SERVICE),
            ({"lookup": "found", "calls": {"a": "unknown-transaction"}}, parsers.REFUSED_AT_BINDER),
            ({"lookup": "found", "calls": {"a": "empty-reply"}}, parsers.DENIED_BY_SERVICE),
            ({"lookup": "found", "calls": {"a": "denied"}}, parsers.REFUSED_AT_BINDER),
            ({"lookup": "found", "calls": {}}, parsers.DENIED_BY_SERVICE),
            ({"lookup": "null", "calls": {"a": "denied"}}, parsers.DENIED_BY_SERVICE),
        ):
            with self.subTest(service=service, words=words):
                self.assertFalse(parsers.calls_all_in(service, words))


class Verdicts(unittest.TestCase):
    def test_a_pass_needs_a_control_that_passed(self) -> None:
        checks = stages.Checks()
        checks.ok("a")
        self.assertEqual(checks.verdict()[0], stages.BLOCKED)
        self.assertIn("no control", checks.verdict()[1])
        checks.ok("b", control=True)
        self.assertEqual(checks.verdict()[0], stages.PASS)
        self.assertEqual(checks.control_text(), "b=PASS")

    def test_a_failure_outweighs_everything_and_a_block_outweighs_a_pass(self) -> None:
        checks = stages.Checks()
        checks.ok("a", control=True)
        checks.block("b", "no baseline")
        self.assertEqual(checks.verdict(), (stages.BLOCKED, "b: no baseline"))
        checks.fail("c", "wrong")
        self.assertEqual(checks.verdict(), (stages.FAIL, "c: wrong"))

    def test_a_failed_control_is_no_control(self) -> None:
        checks = stages.Checks()
        checks.fail("control", "broken", control=True)
        checks.ok("a")
        self.assertEqual(checks.verdict()[0], stages.FAIL)
        self.assertEqual(checks.control_text(), "control=FAIL")

    def test_a_stage_that_needs_no_control_passes_without_one(self) -> None:
        checks = stages.Checks(need_control=False)
        checks.ok("a")
        self.assertEqual(checks.verdict()[0], stages.PASS)
        self.assertEqual(checks.control_text(), "none ran")

    def test_expect_records_the_side_it_took(self) -> None:
        checks = stages.Checks()
        self.assertTrue(checks.expect("x", True, "good", "bad"))
        self.assertFalse(checks.expect("y", False, "good", "bad"))
        self.assertEqual(
            [(c.name, c.status, c.detail) for c in checks.items],
            [("x", "PASS", "good"), ("y", "FAIL", "bad")],
        )

    def test_the_verdict_names_the_first_six_failures(self) -> None:
        checks = stages.Checks()
        for number in range(9):
            checks.fail(f"f{number}", "no")
        detail = checks.verdict()[1]
        self.assertIn("f5", detail)
        self.assertNotIn("f6", detail)


class CallerReading(unittest.TestCase):
    """The refusals stage's reading of one service: the shell's calls and the application's lookup and calls."""

    def read(self, shell: dict, app: dict, words: tuple[str, ...]) -> tuple[str, str]:
        checks = stages.Checks(need_control=False)
        stages.caller_reading("sensor", shell, app, checks, words)
        return checks.verdict()

    def test_the_policys_refusals_pass(self) -> None:
        for word in parsers.REFUSED_AT_BINDER:
            with self.subTest(word):
                shell = {"lookup": "found", "calls": {"a": word, "b": word}}
                status, detail = self.read(shell, {"lookup": "null"}, parsers.REFUSED_AT_BINDER)
                self.assertEqual(status, stages.PASS, detail)
        shell = {"lookup": "found", "calls": {"a": "denied"}}
        self.assertEqual(
            self.read(shell, {"lookup": "null"}, parsers.DENIED_BY_SERVICE)[0], stages.PASS
        )

    def test_a_shell_call_that_got_through_fails_whatever_the_words_asked_for(self) -> None:
        for word in ("ok", "unknown-transaction", "empty-reply", "exception:3"):
            with self.subTest(word):
                shell = {"lookup": "found", "calls": {"a": word}}
                for words in (parsers.REFUSED_AT_BINDER, parsers.DENIED_BY_SERVICE):
                    status, detail = self.read(shell, {"lookup": "null"}, words)
                    self.assertEqual(status, stages.FAIL)
                    self.assertIn("sensor-shell-dispatch", detail)

    def test_the_wrong_kind_of_refusal_fails(self) -> None:
        # The sensor's calls from the shell never reach its process; a service that says `denied` is a different policy.
        shell = {"lookup": "found", "calls": {"a": "denied"}}
        status, detail = self.read(shell, {"lookup": "null"}, parsers.REFUSED_AT_BINDER)
        self.assertEqual((status, "sensor-shell-dispatch" in detail), (stages.FAIL, True))

    def test_a_service_the_shell_cannot_find_fails_even_when_the_application_finds_none(
        self,
    ) -> None:
        status, detail = self.read(
            {"lookup": "null", "calls": {"a": "not-run"}},
            {"lookup": "null"},
            parsers.DENIED_BY_SERVICE,
        )
        self.assertEqual(status, stages.FAIL)
        self.assertIn("sensor-shell-lookup", detail)

    def test_an_application_that_finds_the_service_must_be_refused_too(self) -> None:
        shell = {"lookup": "found", "calls": {"a": "denied"}}
        got_through = {"lookup": "found", "calls": {"a": "ok", "b": "denied"}}
        status, detail = self.read(shell, got_through, parsers.DENIED_BY_SERVICE)
        self.assertEqual(status, stages.FAIL)
        self.assertIn("sensor-app-dispatch", detail)
        # Finding the service is itself a failure of the policy; its calls are judged by their own check.
        for word, expected in (
            *((w, "PASS") for w in (*parsers.REFUSED_AT_BINDER, "denied")),
            ("ok", "FAIL"),
        ):
            with self.subTest(word):
                checks = stages.Checks(need_control=False)
                found = {"lookup": "found", "calls": {"a": word}}
                stages.caller_reading("sensor", shell, found, checks, parsers.DENIED_BY_SERVICE)
                statuses = {item.name: item.status for item in checks.items}
                self.assertEqual(statuses["sensor-app-dispatch"], expected)
                self.assertEqual(statuses["sensor-app-lookup"], "FAIL")

    def test_a_lookup_the_platform_does_not_allow_is_blocked_not_passed(self) -> None:
        shell = {"lookup": "found", "calls": {"a": "denied"}}
        status, detail = self.read(shell, {"lookup": "api-unreachable"}, parsers.DENIED_BY_SERVICE)
        self.assertEqual(status, stages.BLOCKED)
        self.assertIn("sensor-app-lookup", detail)


class Reporting(unittest.TestCase):
    """How stages are run and reported, with the stage functions scripted."""

    def session(self, **fields: object) -> types.SimpleNamespace:
        session = types.SimpleNamespace(
            guest=None,
            log_notes=[],
            boots=[],
            collect_logs=lambda label: [],
            stop_guest=lambda: None,
        )
        for name, value in fields.items():
            setattr(session, name, value)
        return session

    def scripted(self, *entries: tuple[str, object]) -> list[stages.Stage]:
        built = []
        for name, behaviour in entries:

            def function(session, checks, behaviour=behaviour):
                if isinstance(behaviour, BaseException):
                    raise behaviour
                behaviour(checks)

            built.append(stages.Stage(name, function, f"control of {name}"))
        return built

    def run_all(self, entries, session=None) -> tuple[list[str], list]:
        lines: list[str] = []
        with mock.patch.object(stages, "STAGES", tuple(self.scripted(*entries))):
            results = runner.run_stages(
                session or self.session(), [name for name, _ in entries], lines.append
            )
        return lines, results

    def test_a_passing_stage_prints_its_verdict_control_checks_and_timings(self) -> None:
        def behave(checks):
            checks.ok("first", "fine", control=True)
            checks.timing("step", 1.25)

        lines, results = self.run_all([("pin", behave)])
        self.assertEqual(results[0].status, "PASS")
        self.assertTrue(lines[0].startswith("STAGE pin PASS 1 checks: first (fine)"))
        self.assertEqual(lines[1], "CONTROL pin first=PASS (paired with: control of pin)")
        self.assertIn("CHECK pin first PASS fine", lines)
        self.assertIn("TIMING pin step 1.2 s", lines)
        self.assertTrue(any(line.startswith("TIMING pin stage ") for line in lines))

    def test_each_exception_a_stage_may_raise_is_a_verdict_not_a_crash(self) -> None:
        cases = [
            ("a", parsers.Failure("boom"), "FAIL", "Failure: boom"),
            ("b", guests.Blocked("no sensor"), "BLOCKED", "no sensor"),
            ("c", subprocess.TimeoutExpired("adb", 5), "FAIL", "TimeoutExpired"),
            ("d", OSError("gone"), "FAIL", "OSError: gone"),
            ("e", KeyError("k"), "FAIL", "KeyError"),
        ]
        lines, results = self.run_all([(name, error) for name, error, _, _ in cases])
        for result, (name, _, status, text) in zip(results, cases, strict=True):
            self.assertEqual((result.name, result.status), (name, status))
            self.assertIn(text, result.detail)
        self.assertEqual(runner.summarize(results), {"pass": 0, "fail": 4, "blocked": 1})

    def test_an_illegal_instruction_fails_the_stage_and_blocks_the_rest(self) -> None:
        lines, results = self.run_all(
            [("a", guests.SigillFound("the launcher died of SIGILL")), ("b", lambda checks: None)]
        )
        self.assertEqual([r.status for r in results], ["FAIL", "BLOCKED"])
        self.assertIn("SIGILL", results[0].detail)
        self.assertIn("illegal instruction", results[1].detail)
        self.assertTrue(lines[0].startswith("STAGE a FAIL SIGILL"))

    def test_the_logs_are_read_after_each_stage_and_a_sigill_there_is_a_failure(self) -> None:
        def passing(checks):
            checks.ok("a", control=True)

        labels = []

        def collect(label):
            labels.append(label)
            return ["F DEBUG : Fatal signal 4 (SIGILL)"] if label == "one" else []

        session = self.session(guest=object(), collect_logs=collect)
        lines, results = self.run_all([("one", passing), ("two", passing)], session)
        self.assertEqual(labels, ["one"])
        self.assertEqual([r.status for r in results], ["FAIL", "BLOCKED"])
        self.assertIn("after one", results[0].detail)

    def test_a_failed_stage_still_has_its_logs_read(self) -> None:
        session = self.session(guest=object(), collect_logs=lambda label: ["SIGILL in a tombstone"])
        _, results = self.run_all([("one", parsers.Failure("x"))], session)
        self.assertIn("SIGILL", results[0].detail)
        self.assertIn("after one", results[0].detail)

    def test_a_stage_that_failed_half_way_leaves_the_next_one_a_fresh_boot(self) -> None:
        stopped: list[int] = []
        session = self.session(guest=object(), stop_guest=lambda: stopped.append(1))
        self.run_all(
            [("one", parsers.Failure("x")), ("two", lambda checks: checks.ok("c", "d"))], session
        )
        self.assertEqual(stopped, [1])

    def test_an_unreadable_log_after_a_failed_stage_does_not_hide_the_failure(self) -> None:
        def collect(label):
            raise OSError("no log")

        session = self.session(guest=object(), collect_logs=collect)
        _, results = self.run_all([("one", parsers.Failure("first"))], session)
        self.assertIn("first", results[0].detail)

    def test_the_result_document_carries_every_stage(self) -> None:
        def behave(checks):
            checks.ok("c", "d", control=True)
            checks.facts["note"] = 1

        _, results = self.run_all([("pin", behave)])
        document = runner.result_document(options_for(), self.session(), results)
        self.assertEqual(document["summary"], {"pass": 1, "fail": 0, "blocked": 0})
        stage = document["stages"]["pin"]
        self.assertEqual((stage["status"], stage["facts"]), ("PASS", {"note": 1}))
        self.assertEqual(
            stage["checks"][0], {"name": "c", "status": "PASS", "detail": "d", "control": True}
        )
        json.dumps(document)


class MainExit(unittest.TestCase):
    """The exit status and the result file of a whole run, with the stages scripted."""

    def run_main(
        self, statuses: dict[str, str], *arguments: str
    ) -> tuple[int, str, dict | None, Path]:
        def make(status: str):
            def function(session, checks):
                if status == "PASS":
                    checks.ok("c", control=True)
                elif status == "FAIL":
                    checks.fail("c", "bad")
                else:
                    checks.block("c", "cannot")

            return function

        entries = tuple(
            stages.Stage(name, make(status), "control") for name, status in statuses.items()
        )
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            root = Path(directory)
            release = root / "release"
            release.mkdir()
            apk = root / "probe.apk"
            apk.write_bytes(b"apk")
            result = root / "result.json"
            stopped: list[bool] = []
            session_class = type(
                "StubSession",
                (guests.Session,),
                {"stop": lambda self: stopped.append(True)},
            )
            output = io.StringIO()
            with (
                mock.patch.object(stages, "STAGES", entries),
                mock.patch.object(stages, "STAGE_NAMES", tuple(statuses)),
                mock.patch.object(guests, "Session", session_class),
                contextlib.redirect_stdout(output),
                mock.patch.object(tempfile, "tempdir", directory),
            ):
                code = runner.main(
                    [
                        "--release",
                        str(release),
                        "--probe-apk",
                        str(apk),
                        "--result-json",
                        str(result),
                        *arguments,
                    ]
                )
            document = json.loads(result.read_text()) if result.exists() else None
            self.assertEqual(stopped, [True], "the session is always stopped")
            return code, output.getvalue(), document, root

    def test_all_pass_is_zero_and_nothing_is_kept(self) -> None:
        code, output, document, root = self.run_main({"a": "PASS", "b": "PASS"})
        self.assertEqual(code, 0)
        self.assertIn("RESULT pass=2 fail=0 blocked=0", output)
        self.assertNotIn("logs kept", output)
        self.assertEqual(document["summary"]["pass"], 2)

    def test_a_failure_is_one_and_the_logs_are_kept(self) -> None:
        code, output, document, _ = self.run_main({"a": "PASS", "b": "FAIL", "c": "BLOCKED"})
        self.assertEqual(code, 1)
        self.assertIn("RESULT pass=1 fail=1 blocked=1", output)
        self.assertIn("logs kept", output)

    def test_blocked_alone_is_three(self) -> None:
        code, output, _, _ = self.run_main({"a": "PASS", "b": "BLOCKED"})
        self.assertEqual(code, 3)
        self.assertIn("logs kept", output)

    def test_a_bad_option_is_two_and_nothing_runs(self) -> None:
        error = io.StringIO()
        with contextlib.redirect_stderr(error):
            self.assertEqual(runner.main(["--release", "/nonexistent"]), 2)
        self.assertIn("--release", error.getvalue())
        with contextlib.redirect_stderr(error):
            self.assertEqual(runner.main([]), 2)


class Launcher(unittest.TestCase):
    """The launcher's command for one boot, with the release's own start-up logic scripted."""

    def fake_boot_android(self, seen: dict) -> types.SimpleNamespace:
        real = guests.load_boot_android()

        def parse(arguments: list[str]) -> argparse.Namespace:
            seen["arguments"] = arguments
            return real.parse_arguments(arguments)

        def emulator_command(options, release, data_disk, emulator, capacity):
            seen["options"] = options
            return real.emulator_command(options, release, data_disk, emulator, capacity)

        return types.SimpleNamespace(
            parse_arguments=parse,
            resolve_executable=lambda path: Path("/emulator") if path is None else Path(path),
            release_path=lambda path: Path(path),
            android_instance=types.SimpleNamespace(
                read_release=lambda release: "identity",
                apply=lambda instance, identity, decision: None,
                DATA_DISK="data.img",
            ),
            plan_start=lambda options, identity, instance: "decision",
            emulator_command=emulator_command,
            data_capacity=lambda options, identity: 8,
        )

    def command(self, sku: str, *arguments: str) -> tuple[list[str], dict]:
        seen: dict = {}
        options = options_for(*arguments)
        command, identity = guests.launcher_command(
            options, self.fake_boot_android(seen), Path("/release"), Path("/instance"), sku
        )
        self.assertEqual(identity, "identity")
        return command, seen

    def test_a_sensor_sku_adds_the_forward_and_the_kernel_argument(self) -> None:
        command, seen = self.command("biometric", "--emulator", "/emulator")
        self.assertIn("--vsock-forward=127.0.0.1:0-706", command)
        self.assertEqual(command[-1], "androidboot.product.hardware.sku=biometric")
        self.assertEqual(command[-2], "--vsock-forward=127.0.0.1:0-706")
        self.assertIn("--android-release=/release", command)
        self.assertEqual(command[0], "/emulator")
        arguments = seen["arguments"]
        self.assertEqual(arguments[arguments.index("--display") + 1], "offscreen")
        self.assertEqual(arguments[arguments.index("--audio-output") + 1], "null")
        self.assertEqual(arguments[arguments.index("--instance") + 1], "/instance")

    def test_sku_none_passes_no_sku_argument_but_keeps_the_forward(self) -> None:
        command, _ = self.command("none")
        self.assertIn("--vsock-forward=127.0.0.1:0-706", command)
        self.assertFalse([item for item in command if "product.hardware.sku" in item])

    def test_the_forward_port_is_read_from_the_launchers_log(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            log = Path(directory) / "log"
            log.write_text("noise\nvsock forward 127.0.0.1:50123 -> guest port 706\n")
            running = types.SimpleNamespace(poll=lambda: None, returncode=None)
            self.assertEqual(guests.vsock_forward_port(log, running, 706), 50123)
            log.write_text("vsock forward 127.0.0.1:9 -> guest port 5561\n")
            clock = Clock()
            with fake_time(clock), self.assertRaises(parsers.Failure):
                guests.vsock_forward_port(log, running, 706)
            exited = types.SimpleNamespace(poll=lambda: 3, returncode=3)
            with fake_time(clock), self.assertRaises(parsers.Failure) as caught:
                guests.vsock_forward_port(log, exited, 706)
            self.assertIn("status 3", str(caught.exception))


class GuestRules(unittest.TestCase):
    """What the guest object decides without adb: the probe's commands, its prompt reading and an illegal instruction."""

    def test_a_broadcast_names_its_command_and_types_its_extras(self) -> None:
        sent: list[tuple[str, ...]] = []

        class Recording(guests.Guest):
            def adb_run(self, *arguments: str, timeout: float = 0) -> subprocess.CompletedProcess:
                sent.append(arguments)
                return subprocess.CompletedProcess(list(arguments), 0, "")

        guest = Recording("adb", "s", None, None, 1, "none")
        identifier = guest.broadcast(
            "makekey", alias="a b", seconds=60, store=True, algo=None, auth="credential"
        )
        self.assertEqual(identifier, "c1")
        self.assertEqual(sent[0][0], "shell")
        words = shlex.split(sent[0][1])
        self.assertEqual(words[:3], ["am", "broadcast", "-a"])
        self.assertEqual(words[3], guests.PROBE_ACTION)
        self.assertIn(guests.PROBE_PACKAGE, words)
        for expected in (
            ["--es", "cmd", "makekey"],
            ["--es", "id", "c1"],
            ["--es", "alias", "a b"],
            ["--ei", "seconds", "60"],
            ["--ez", "store", "true"],
            ["--es", "auth", "credential"],
        ):
            index = words.index(expected[1])
            self.assertEqual(words[index - 1 : index + 2], expected)
        self.assertNotIn("algo", words)
        self.assertEqual(guest.broadcast("dump"), "c2")

    def test_the_prompt_outcome_reads_its_events(self) -> None:
        events = [
            {"k": "promptStart", "t": 10},
            {"k": "onAuthenticationFailed", "t": 20},
            {"k": "onAuthenticationSucceeded", "t": 30, "cryptoObject": True},
            {"k": "cryptoResult", "t": 4030, "result": {"outcome": "ok"}},
            {"k": "usekey", "result": {"outcome": "ok"}},
            {"k": "promptDone", "outcome": "succeeded"},
        ]
        outcome = guests.PromptOutcome(events)
        self.assertEqual(outcome.outcome, "succeeded")
        self.assertEqual(outcome.failed_scans, 1)
        self.assertEqual(outcome.crypto, {"outcome": "ok"})
        self.assertEqual(outcome.after, [{"outcome": "ok"}])
        self.assertEqual(outcome.time_of("cryptoResult"), 4030)
        self.assertIsNone(outcome.error_code)
        self.assertEqual(guests.PromptOutcome(events[:2]).outcome, "open")
        self.assertEqual(guests.PromptOutcome([{"k": "promptNotStarted"}]).outcome, "not-started")
        error = guests.PromptOutcome(
            [{"k": "onAuthenticationError", "code": 5}, {"k": "promptDone", "outcome": "error"}]
        )
        self.assertEqual((error.outcome, error.error_code), ("error", 5))

    def test_a_launcher_that_died_of_sigill_is_found_at_once(self) -> None:
        process = types.SimpleNamespace(poll=lambda: -4)
        guest = guests.Guest("adb", "s", process, None, 1, "none")
        with self.assertRaises(guests.SigillFound):
            guest.alive()
        guest.process = types.SimpleNamespace(poll=lambda: 1)
        with self.assertRaises(parsers.Failure) as caught:
            guest.alive()
        self.assertNotIsInstance(caught.exception, guests.SigillFound)
        guest.process = types.SimpleNamespace(poll=lambda: None)
        guest.alive()

    def test_the_launchers_log_is_scanned_from_where_it_was_left(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            log = Path(directory) / "launcher.log"
            log.write_text("booting\n")
            guest = guests.Guest(
                "adb", "s", types.SimpleNamespace(poll=lambda: None), log, 1, "none"
            )
            guest.alive()
            with log.open("a") as stream:
                stream.write("host: Illegal instruction at 0x1\n")
            with self.assertRaises(guests.SigillFound) as caught:
                guest.alive()
            self.assertIn("Illegal instruction", str(caught.exception))
            guest.alive()
            guest.log = Path(directory) / "missing"
            guest.alive()


class KernelLines(unittest.TestCase):
    """The sigill stage reads the kernel on the host, from the launcher's log, so that a user build's shell needs
    no readable dmesg."""

    BANNER = "[    0.000000][    T0] Linux version 6.18.67 (sample)\n"
    PLANTED = "[   42.123456][  T512] x[512]: unhandled exception: Illegal instruction at 0x1\n"

    def session(self, directory: str, launcher_log: str):
        private = Path(directory)
        log = private / "boot1-launcher.log"
        log.write_text(launcher_log)
        session = guests.Session(argparse.Namespace(instance=None), "adb", private)
        guest = guests.Guest("adb", "s", types.SimpleNamespace(poll=lambda: None), log, 1, "none")
        # A user build's shell: the guest is never asked for dmesg, and its logcat is clean.
        guest.adb_run = mock.Mock(
            side_effect=AssertionError("the guest was asked for its kernel log")
        )
        guest.logcat = lambda: "I SystemServer: clean\n"
        session.guest = guest
        session.launcher_logs.append(log)
        return session

    def sigill(self, session) -> tuple[str, str]:
        checks = stages.Checks()
        stages.stage_sigill(session, checks)
        return checks.verdict()

    def test_a_clean_console_and_logcat_pass_the_stage_without_asking_the_guest(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            session = self.session(directory, "host\n" + self.BANNER + "[ 1.0][ T1] init: up\n")
            status, detail = self.sigill(session)
            self.assertEqual(status, stages.PASS, detail)
            self.assertEqual(session.log_notes, [])
            kept = (Path(directory) / "sigill-kernel.txt").read_text()
            self.assertIn("Linux version", kept)
            self.assertNotIn("host", kept)

    def test_an_illegal_instruction_the_kernel_logged_ends_the_stage_with_that_line(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            session = self.session(directory, self.BANNER + self.PLANTED)
            with self.assertRaises(guests.SigillFound) as caught:
                self.sigill(session)
            self.assertIn("Illegal instruction at 0x1", str(caught.exception))

    def test_a_launcher_log_without_a_kernel_blocks_the_stage_as_an_unreadable_kernel(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            session = self.session(directory, "Darwin: ELF exit(130) called from 0x1\n")
            status, detail = self.sigill(session)
            self.assertEqual(status, stages.BLOCKED)
            self.assertIn("kernel unreadable or empty", detail)

    def test_the_launchers_own_lines_are_still_scanned_for_an_illegal_instruction(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            session = self.session(directory, self.BANNER + "host: Illegal instruction at 0x1\n")
            with self.assertRaises(guests.SigillFound):
                self.sigill(session)

    def test_a_missing_launcher_log_blocks_the_stage(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            session = self.session(directory, self.BANNER)
            session.guest.log = Path(directory) / "missing"
            status, detail = self.sigill(session)
            self.assertEqual(status, stages.BLOCKED)
            self.assertIn("kernel unreadable or empty", detail)


class ResponderHandleTests(unittest.TestCase):
    """The phone stand-in as the runner holds it: on threads of the runner's own process, logging to its directory."""

    def handle(self) -> tuple[guests.ResponderHandle, Path]:
        directory = tempfile.TemporaryDirectory(prefix="bio")
        self.addCleanup(directory.cleanup)
        handle = guests.ResponderHandle(Path(directory.name))
        self.addCleanup(handle.stop)
        return handle, Path(directory.name) / "responder-log.jsonl"

    def unused_port(self) -> int:
        probe = socket.socket()
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
        probe.close()
        return port

    def test_a_scenario_events_and_the_log_file_follow_the_responder(self) -> None:
        handle, log = self.handle()
        handle.scenario(default="hold", queue=["miss"])
        self.assertEqual(handle.status()["queued"], 1)
        mark = handle.mark()
        self.assertEqual(handle.events(mark), [])
        reply = handle.attempt(self.unused_port())
        self.assertFalse(reply["ready"])
        self.assertEqual([e["ev"] for e in handle.events(mark)], ["connect-failed"])
        self.assertEqual(len(handle.events(mark, "connect-failed")), 1)
        self.assertEqual(handle.events(mark, "connect-failed", nothing=1), [])
        with self.assertRaises(ValueError):
            handle.scenario(default="bogus")
        self.assertEqual(
            [json.loads(line)["ev"] for line in log.read_text().splitlines()],
            ["scenario", "connect-failed"],
        )

    def test_a_connect_to_a_port_nobody_listens_on_fails_after_its_time(self) -> None:
        handle, _ = self.handle()
        clock = Clock()
        with fake_time(clock), self.assertRaises(parsers.Failure) as caught:
            handle.connect(self.unused_port(), 3)
        self.assertIn("did not answer", str(caught.exception))

    def test_a_connect_through_the_handle_reaches_a_listening_sensor(self) -> None:
        handle, _ = self.handle()
        server = socket.socket()
        self.addCleanup(server.close)
        server.bind(("127.0.0.1", 0))
        server.listen(1)
        server.settimeout(30)
        served = []

        def sensor() -> None:
            client, _ = server.accept()
            with client:
                client.sendall(wire.hello(bytes(range(1, 17))))
                client.settimeout(30)
                served.append(client.recv(wire.HEADER_SIZE))
                time.sleep(0.3)

        thread = threading.Thread(target=sensor, daemon=True)
        thread.start()
        seconds = handle.connect(server.getsockname()[1], 40)
        thread.join(30)
        self.assertGreaterEqual(seconds, 0)
        self.assertEqual(wire.decode(served[0], wire.HOST).kind, wire.READY)
        self.assertEqual([e["ev"] for e in handle.events(0)][:3], ["connect", "hello", "ready"])


FAKE_PROBE = """#!{python}
import json, sys
boots = 0
def say(**fields):
    print(json.dumps(fields), flush=True)
say(ev="started", t=0.0)
for line in sys.stdin:
    words = line.split()
    if words[0] == "scenario":
        say(ev="scenario", default=words[1], queued=len(words[2].split(",")) if len(words) > 2 else 0, t=0.1)
    elif words[0] == "boot":
        boots += 1
        say(ev="boot", port=int(words[1]), t=0.2)
        if boots == 1 and {refuse_first}:
            say(ev="connect", link=1, t=0.3)
            say(ev="closed", reason="closed-before-hello", t=0.3)
        else:
            say(ev="connect", link=boots, t=0.3)
            say(ev="hello", t=0.3)
            say(ev="ready", t=0.3)
            say(ev="request", n=7, kind="auth", outcome="hold", queued=0, user=0, template=1, t=0.4)
    elif words[0] == "drop":
        say(ev="closed", reason="peer-closed", t=0.5)
    elif words[0] == "machine":
        say(ev="machine", own=len(words) > 2 and words[2] == "own", t=0.5)
    elif words[0] == "regenerate":
        say(ev="regenerated", t=0.5)
    elif words[0] == "arm-stale":
        say(ev="armed", control=True, t=0.5)
    elif words[0] == "stale-tap":
        count = int(words[1])
        say(ev="stale-tap", count=count, withdrawn=count - {late}, other=0 + {late}, asked=0, t=0.6)
    elif words[0] == "stale-close":
        say(ev="stale-close", control=True, t=0.6)
    elif words[0] == "act":
        say(ev="act", control=True, t=0.6)
    elif words[0] == "quit":
        say(ev="quit", t=0.6)
        break
"""


class ProbeHandleTests(unittest.TestCase):
    """The application's own host code as the runner holds it: a process that takes commands and prints JSON lines in
    the phone stand-in's shapes. The probe itself is a Swift tool; these use a script that speaks its protocol."""

    def handle(self, refuse_first: bool = False, late: int = 0) -> host_probe.ProbeHandle:
        directory = tempfile.TemporaryDirectory(prefix="bio")
        self.addCleanup(directory.cleanup)
        script = Path(directory.name) / "andarium-faceid-probe"
        script.write_text(
            FAKE_PROBE.format(python=sys.executable, refuse_first=refuse_first, late=late)
        )
        script.chmod(0o755)
        handle = host_probe.ProbeHandle(Path(directory.name), script)
        self.addCleanup(handle.stop)
        return handle

    def test_a_machine_with_a_generation_of_its_own_and_a_new_generation_are_commands(self) -> None:
        handle = self.handle()
        handle.machine("a")
        handle.machine("b", own=True)
        handle.regenerate()
        self.assertEqual([e["own"] for e in handle.events(0, "machine")], [False, True])
        self.assertEqual(len(handle.events(0, "regenerated")), 1)

    def test_the_faceid_stage_is_blocked_before_any_boot_without_the_probe(self) -> None:
        session = types.SimpleNamespace(options=types.SimpleNamespace(host_probe=None))
        with self.assertRaises(guests.Blocked):
            stages.stage_faceid(session, stages.Checks())

    def test_the_staletap_stage_is_blocked_before_any_boot_without_the_probe(self) -> None:
        session = types.SimpleNamespace(options=types.SimpleNamespace(host_probe=None))
        with self.assertRaises(guests.Blocked):
            stages.stage_staletap(session, stages.Checks())

    def test_a_tap_for_a_request_that_ended_is_armed_made_and_counted(self) -> None:
        handle = self.handle()
        armed = handle.arm_stale()
        self.assertTrue(armed["control"])
        taps = handle.stale_taps(20)
        self.assertEqual(
            (taps["count"], taps["withdrawn"], taps["other"], taps["asked"]), (20, 20, 0, 0)
        )
        self.assertTrue(handle.stale_close()["control"])
        mark = handle.mark()
        handle.act()
        self.assertEqual(len(handle.events(mark, "act")), 1)

    def test_a_stale_tap_that_was_not_refused_is_reported_as_it_was(self) -> None:
        handle = self.handle(late=2)
        handle.arm_stale()
        taps = handle.stale_taps(5)
        self.assertEqual((taps["withdrawn"], taps["other"]), (3, 2))

    def test_a_connect_makes_the_link_and_the_status_reads_the_log(self) -> None:
        handle = self.handle()
        handle.scenario(default="hold", queue=["miss", "match"])
        self.assertEqual(handle.current, ("hold", ["miss", "match"]))
        self.assertEqual(handle.events(0, "scenario")[0]["queued"], 2)
        self.assertEqual(handle.status()["links"], 0)
        self.assertGreaterEqual(handle.connect(4242, 10), 0)
        self.assertEqual(handle.events(0, "boot")[0]["port"], 4242)
        handle.wait_event(0, "request", 10)
        status = handle.status()
        self.assertEqual(status["links"], 1)
        self.assertTrue(status["connected"] and status["ready"])
        self.assertIsNone(status["ended"])
        self.assertEqual((status["held"], status["last_request"]), (7, 7))
        mark = handle.mark()
        handle.drop()
        handle.wait_event(mark, "closed", 10)
        status = handle.status()
        self.assertEqual(status["ended"], "peer-closed")
        self.assertFalse(status["connected"] or status["ready"])
        self.assertIsNone(status["held"])

    def test_a_forward_that_closed_before_hello_is_asked_again(self) -> None:
        handle = self.handle(refuse_first=True)
        handle.connect(4242, 30)
        self.assertEqual(len(handle.events(0, "boot")), 2)
        self.assertTrue(handle.status()["ready"])

    def test_an_outcome_nobody_can_play_is_refused_and_the_log_is_kept_in_the_run_directory(
        self,
    ) -> None:
        handle = self.handle()
        for outcome in ("timeout", "bogus"):
            with self.subTest(outcome), self.assertRaises(parsers.Failure):
                handle.scenario(default=outcome)
        handle.scenario(default="match")
        self.assertEqual(
            [json.loads(line)["ev"] for line in handle.log_path.read_text().splitlines()],
            ["started", "scenario"],
        )

    def test_a_probe_that_has_exited_ends_a_wait_and_the_stop_leaves_no_process(self) -> None:
        handle = self.handle()
        handle.stop()
        self.assertIsNotNone(handle.process.poll())
        with self.assertRaises(parsers.Failure):
            handle.wait_event(0, "ready", 5)


class RecordingGuest(guests.Guest):
    """A guest whose adb records what it is asked and answers from `replies` (the output of the next calls, in order)."""

    def __init__(self, *replies: str) -> None:
        super().__init__("adb", "s", None, None, 1, "none")
        self.sent: list[tuple[str, ...]] = []
        self.replies = list(replies)

    def adb_run(self, *arguments: str, timeout: float = 0) -> subprocess.CompletedProcess:
        self.sent.append(arguments)
        reply = self.replies.pop(0) if self.replies else ""
        return subprocess.CompletedProcess(list(arguments), 0, reply)

    def shells(self) -> list[str]:
        return [arguments[1] for arguments in self.sent if arguments[0] == "shell"]


class UserRules(unittest.TestCase):
    """The probe's commands go to the user the block names and to no other; the note file and the credential commands."""

    def test_a_command_goes_to_the_owner_unless_a_block_names_a_user(self) -> None:
        guest = RecordingGuest()
        guest.broadcast("availability")
        with guest.as_user(10):
            self.assertEqual(guest.run_as(), f"run-as {guests.PROBE_PACKAGE} --user 10")
            guest.broadcast("availability")
        guest.broadcast("availability")
        words = [shlex.split(command) for command in guest.shells()]
        self.assertEqual([("--user" in each) for each in words], [False, True, False])
        self.assertEqual(words[1][words[1].index("--user") + 1], "10")
        self.assertEqual(words[1][:3], ["am", "broadcast", "--user"])
        self.assertEqual(guest.run_as(), f"run-as {guests.PROBE_PACKAGE}")
        self.assertEqual(guest.user, 0)

    def test_the_user_is_given_back_when_a_block_fails(self) -> None:
        guest = RecordingGuest()
        with self.assertRaises(RuntimeError), guest.as_user(11):
            raise RuntimeError("x")
        self.assertEqual(guest.user, 0)

    def test_the_note_is_one_line_in_the_probes_files_and_read_back_as_that_line(self) -> None:
        guest = RecordingGuest()
        guest.write_note(stages.NOTE_LINE)
        words = shlex.split(guest.shells()[0])
        self.assertEqual(words[:3], ["run-as", guests.PROBE_PACKAGE, "sh"])
        self.assertEqual(shlex.split(words[4]), ["echo", stages.NOTE_LINE, ">", "files/note.txt"])
        reader = RecordingGuest(f"{stages.NOTE_LINE}\n")
        self.assertEqual(reader.read_note(), stages.NOTE_LINE)
        self.assertIn("cat files/note.txt", reader.sent[0][1])

    def test_locksettings_always_names_its_user_and_puts_the_options_before_the_credential(
        self,
    ) -> None:
        guest = RecordingGuest("a", "b", "c")
        stages.locksettings(guest, "set-pin", old="1111", new="2222")
        stages.locksettings(guest, "verify", user=10)
        stages.locksettings(guest, "clear", old="2222")
        self.assertEqual(
            guest.shells(),
            [
                "locksettings set-pin --user 0 --old 1111 2222",
                "locksettings verify --user 10",
                "locksettings clear --user 0 --old 2222",
            ],
        )

    def test_the_other_pin_differs_in_every_digit_and_keeps_the_length(self) -> None:
        for pin in ("135790", "0000", "98765432"):
            with self.subTest(pin):
                other = stages.other_pin(pin)
                self.assertEqual(len(other), len(pin))
                self.assertTrue(other.isdigit())
                self.assertTrue(all(a != b for a, b in zip(pin, other, strict=True)))

    def test_each_round_changes_the_credential_the_way_it_is_named(self) -> None:
        cases = {
            "control": ([], ("135790", "")),
            "change": (
                ["locksettings set-pin --user 0 --old 135790 680235"],
                ("680235", ""),
            ),
            "reset": (
                [
                    "locksettings clear --user 0 --old 135790",
                    "locksettings set-pin --user 0 680235",
                ],
                ("680235", ""),
            ),
            "clear": (["locksettings clear --user 0 --old 135790"], (None, "")),
        }
        for name, (commands, result) in cases.items():
            with self.subTest(name):
                guest = RecordingGuest("Lock credential cleared", "Pin set to '680235'")
                if name == "change":
                    guest = RecordingGuest("Pin set to '680235'")
                self.assertEqual(stages.change_credential(guest, name, "135790", "680235"), result)
                self.assertEqual(guest.shells(), commands)

    def test_a_credential_command_that_did_not_work_is_said_so_and_leaves_the_pin_to_restore(
        self,
    ) -> None:
        guest = RecordingGuest("Old password '135790' didn't match")
        current, said = stages.change_credential(guest, "reset", "135790", "680235")
        self.assertEqual(current, "135790")
        self.assertIn("didn't match", said)
        self.assertEqual(len(guest.shells()), 1)
        guest = RecordingGuest(
            "Lock credential cleared", "New credential doesn't satisfy admin policies"
        )
        current, said = stages.change_credential(guest, "reset", "135790", "680235")
        self.assertIn("admin policies", said)


class SettingsGuest(RecordingGuest):
    """A guest whose Settings shows the security page and, after a tap on its "Device unlock" row,
    the device unlock page (`unlock_page`: the rows that page lists)."""

    ROW = (360, 651)
    SETTINGS = "com.android.settings"

    def __init__(
        self, unlock_page: tuple[str, ...], *, opens: bool = True, refuse: bool = False
    ) -> None:
        super().__init__()
        self.unlock_page = unlock_page
        self.opens = opens
        self.refuse = refuse
        self.page = "security"

    def adb_run(self, *arguments: str, timeout: float = 0) -> subprocess.CompletedProcess:
        self.sent.append(arguments)
        command = arguments[-1]
        reply = ""
        if command.startswith("am start"):
            reply = "Error: unable to resolve Intent" if self.refuse else "Starting: Intent"
        elif command.startswith("input tap"):
            if self.opens and tuple(int(word) for word in command.split()[2:]) == self.ROW:
                self.page = "device-unlock"
        elif "uiautomator dump" in command:
            reply = self.dump()
        return subprocess.CompletedProcess(list(arguments), 0, reply)

    def node(self, text: str, resource: str, bounds: str, description: str = "") -> tuple:
        identifier = f"{self.SETTINGS}:id/{resource}"
        return (self.SETTINGS, text, description, identifier, bounds, False)

    def dump(self) -> str:
        if self.page == "security":
            # The banner above the rows repeats the row's words; only the row's own title opens
            # the page.
            return hierarchy(
                self.node("", "collapsing_toolbar", "[0,0][720,150]", "Security"),
                self.node("Device unlock", "banner_header", "[30,300][180,340]"),
                self.node("Device unlock", "title", "[0,630][720,672]"),
                self.node("Screen lock only", "summary", "[40,672][320,692]"),
            )
        rows = (
            self.node(text, "title", f"[40,{400 + 100 * index}][320,{440 + 100 * index}]")
            for index, text in enumerate(self.unlock_page)
        )
        return hierarchy(
            self.node("", "collapsing_toolbar", "[0,0][720,150]", "Device unlock"), *rows
        )


class SettingsEntryRules(unittest.TestCase):
    """The off stage's settings-entry check looks for the fingerprint entry where Android 17's
    Settings keeps it: on the device unlock page, one tap from the security page."""

    def check(self, guest: SettingsGuest) -> bool | None:
        with mock.patch.object(stages.time, "sleep"), mock.patch.object(guests.time, "sleep"):
            return stages.fingerprint_in_settings(guest)

    def test_a_sensor_sku_lists_the_entry_on_the_device_unlock_page(self) -> None:
        guest = SettingsGuest(("Screen lock", "Fingerprint"))
        self.assertIs(self.check(guest), True)
        # The tap went to the row's title (not to the banner's header of the same words), and
        # the page was left.
        self.assertIn("input tap 360 651", guest.shells())
        self.assertEqual(guest.shells()[-1], "input keyevent KEYCODE_HOME")

    def test_a_sku_without_a_sensor_lists_no_entry_there(self) -> None:
        self.assertIs(self.check(SettingsGuest(("Screen lock",))), False)

    def test_a_page_that_did_not_open_tells_nothing(self) -> None:
        # The tap missed: the security page stays, and it must not read as "no entry".
        self.assertIsNone(self.check(SettingsGuest(("Screen lock",), opens=False)))

    def test_an_intent_nothing_resolves_tells_nothing(self) -> None:
        guest = SettingsGuest(("Screen lock", "Fingerprint"), refuse=True)
        self.assertIsNone(self.check(guest))
        self.assertFalse([each for each in guest.shells() if each.startswith("input tap")])


class OneLockGuest(RecordingGuest):
    """A guest whose Settings walks the pages that give a work profile a lock of its own: the security page with the
    "Use one lock" switch, the parent's PIN, the lock kinds, and the new PIN asked twice."""

    SETTINGS = "com.android.settings"
    SWITCH = (360, 420)

    def __init__(self, *, switch: bool = True) -> None:
        super().__init__()
        self.switch = switch
        self.page = "security"
        self.typed: list[str] = []
        self.pin: str | None = None

    def adb_run(self, *arguments: str, timeout: float = 0) -> subprocess.CompletedProcess:
        self.sent.append(arguments)
        command = arguments[-1]
        reply = ""
        if command.startswith("am start"):
            reply = "Starting: Intent"
        elif command.startswith("input tap"):
            self.tap_at(tuple(int(word) for word in command.split()[2:]))
        elif command.startswith("input text"):
            self.typed.append(command.split()[2])
        elif command == "input keyevent KEYCODE_ENTER":
            self.submit()
        elif "uiautomator dump" in command:
            reply = self.dump()
        elif command.startswith("locksettings verify"):
            words = command.split()
            old = words[words.index("--old") + 1] if "--old" in words else None
            if self.pin is None:
                reply = "Profile uses unified challenge"
            elif old == self.pin:
                reply = "Lock credential verified successfully"
            else:
                reply = "Old password didn't match"
        return subprocess.CompletedProcess(list(arguments), 0, reply)

    def tap_at(self, point: tuple[int, ...]) -> None:
        if self.page == "security" and point == self.SWITCH:
            self.page = "parent-pin"
        elif self.page == "kinds" and point == (360, 620):
            self.page = "new-pin"

    def submit(self) -> None:
        if self.page == "parent-pin":
            self.page = "kinds"
        elif self.page == "new-pin":
            self.page = "again"
        elif self.page == "again" and self.typed[-1] == self.typed[-2]:
            self.pin, self.page = self.typed[-1], "security"

    def node(self, text: str, resource: str, bounds: str) -> tuple:
        return (self.SETTINGS, text, "", f"{self.SETTINGS}:id/{resource}", bounds, False)

    def dump(self) -> str:
        if self.page == "security":
            rows = [self.node("More security and privacy", "collapsing_toolbar", "[0,0][720,150]")]
            if self.switch:
                rows.append(self.node("Use one lock", "title", "[0,400][720,440]"))
            return hierarchy(*rows)
        if self.page == "kinds":
            return hierarchy(
                self.node("Pattern", "title", "[0,500][720,540]"),
                self.node("PIN", "title", "[0,600][720,640]"),
                self.node("Password", "title", "[0,700][720,740]"),
            )
        return hierarchy(self.node("", "password_entry", "[100,500][620,560]"))


class ProfileLockRules(unittest.TestCase):
    """The work profile gets a lock of its own where Settings offers one, not from the shell, which Android refuses
    for a profile with a unified lock."""

    def give(self, guest: OneLockGuest) -> None:
        session = types.SimpleNamespace(g=guest, options=argparse.Namespace(pin="135790"))
        with fake_time(Clock()):
            stages.give_profile_own_lock(session, 11, "680245")

    def test_the_parents_pin_answers_the_switch_and_the_profiles_pin_is_typed_twice(self) -> None:
        guest = OneLockGuest()
        self.give(guest)
        self.assertEqual(guest.typed, ["135790", "680245", "680245"])
        self.assertEqual(guest.pin, "680245")
        self.assertIn(
            "am start -a com.android.settings.MORE_SECURITY_PRIVACY_SETTINGS", guest.shells()
        )
        self.assertFalse([each for each in guest.shells() if each.startswith("locksettings set")])

    def test_a_page_with_no_switch_is_a_failure_that_names_it(self) -> None:
        with self.assertRaisesRegex(parsers.Failure, "one-lock switch did not show"):
            self.give(OneLockGuest(switch=False))

    def test_the_stage_gives_the_lock_through_settings_and_never_through_set_pin(self) -> None:
        sent: list[str] = []

        class Guest:
            def try_shell(self, command: str, timeout: float = 0) -> str:
                sent.append(command)
                return "Profile uses unified challenge"

            def fingerprint_counts(self) -> dict[int, int]:
                return {0: 1}

            def foreground_probe(self) -> None:
                pass

            def as_user(self, user: int):
                return contextlib.nullcontext()

            def availability(self) -> dict:
                return {"user": 11, "canStrong": stages.BIOMETRIC_ERROR_NONE_ENROLLED}

            def make_key(self, alias: str, algo: str, auth: str, seconds: int = 0) -> dict:
                return {"outcome": "failed", "exceptionClass": "IllegalStateException"}

        responder = types.SimpleNamespace(
            scenario=lambda **kwargs: None, mark=lambda: 0, events=lambda *args, **kwargs: []
        )
        session = types.SimpleNamespace(
            g=Guest(), r=responder, options=argparse.Namespace(pin="135790")
        )
        refused = types.SimpleNamespace(outcome="error", error_code=11, crypto=None)
        checks = stages.Checks()
        with (
            mock.patch.object(stages, "add_user", return_value=11),
            mock.patch.object(stages, "give_profile_own_lock") as give,
            mock.patch.object(
                stages,
                "driven_availability",
                return_value={"canStrong": stages.BIOMETRIC_ERROR_NONE_ENROLLED},
            ),
            mock.patch.object(stages, "scan_ended", return_value=(refused, "by itself")),
        ):
            stages.work_profile(session, checks, [])
        give.assert_called_once_with(session, 11, stages.other_pin("135790"))
        self.assertFalse([command for command in sent if "set-pin" in command])
        verdicts = {check.name: check.status for check in checks.items}
        self.assertEqual(verdicts["profile-own-enrolment"], stages.PASS)
        self.assertEqual(verdicts["profile-own-key-not-opened"], stages.PASS)


class StageTable(unittest.TestCase):
    def test_every_stage_is_named_once_with_a_control_and_in_the_runners_help(self) -> None:
        names = [stage.name for stage in stages.STAGES]
        self.assertEqual(len(names), len(set(names)))
        self.assertEqual(tuple(names), stages.STAGE_NAMES)
        self.assertEqual(names[-1], "sigill")
        for stage in stages.STAGES:
            with self.subTest(stage.name):
                self.assertTrue(stage.control.strip())
                self.assertRegex(runner.__doc__ or "", rf"(?m)^- {re.escape(stage.name)}:")


class ProbeCommands(unittest.TestCase):
    """The commands and names the runner sends, against the probe application's own source."""

    def test_every_command_the_runner_sends_is_one_the_probe_handles(self) -> None:
        handled = set(re.findall(r'case "([a-z]+)":', ACTIVITY.read_text()))
        sent = {"dump"}
        for path in HOST.glob("biometric_*.py"):
            sent |= set(re.findall(r'\.(?:broadcast|command)\(\s*"([a-z]+)"', path.read_text()))
        self.assertTrue(
            {"makekey", "usekey", "prompt", "listkeys", "availability", "callers"} <= sent
        )
        self.assertEqual(sent - handled, set(), "commands the probe does not know")

    def test_the_names_the_runner_uses_are_the_probes(self) -> None:
        self.assertIn(f'ACTION = "{guests.PROBE_ACTION}"', ACTIVITY.read_text())
        manifest = MANIFEST.read_text()
        self.assertIn(f'package="{guests.PROBE_PACKAGE}"', manifest)
        self.assertIn('android:name=".BiometricActivity"', manifest)
        self.assertEqual(guests.PROBE_ACTIVITY, f"{guests.PROBE_PACKAGE}/.BiometricActivity")
        caller = CALLER_PROBE.read_text()
        self.assertIn(f"package {guests.PROBE_PACKAGE};", caller)
        self.assertIn("class CallerProbe", caller)
        self.assertEqual(guests.CALLER_CLASS, f"{guests.PROBE_PACKAGE}.CallerProbe")

    def test_the_caller_probe_prints_the_words_the_stages_expect(self) -> None:
        source = CALLER_PROBE.read_text()
        for word in (
            *parsers.DENIED_BY_SERVICE,
            "not-run",
            "api-unreachable",
            "unknown-transaction",
            "empty-reply",
            "transport:",
        ):
            self.assertIn(word, source)


if __name__ == "__main__":
    unittest.main()
