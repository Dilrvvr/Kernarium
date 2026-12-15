#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The biometric runner without a guest.

run_android_biometric.py boots a release with a sensor SKU, drives the probe application and the phone stand-in and
prints one verdict per stage. This test runs everything of it that does not need the guest: every parser on text in
the layout the guest prints, the verdict rules, the launcher command, the way stages are reported and the run's exit
status, the guest object on a scripted adb, the stages that need no sensor (and `off`, which needs none) on a scripted
Android, the responder as a child process, and the commands and names the runner uses against the probe
application's source and manifest.
"""

from __future__ import annotations

import argparse
import contextlib
import importlib.util
import io
import json
import os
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
REPOSITORY = TESTS.parent
KIT = TESTS / "integration/android/biometric"
HOST = KIT / "host"
# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
sys.path.insert(0, str(HOST))
import biometric_guest as guests  # noqa: E402
import biometric_parsers as parsers  # noqa: E402
import biometric_stages as stages  # noqa: E402
import biometric_wire as wire  # noqa: E402
import responder as responder_module  # noqa: E402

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
PIN = "135790"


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

    def test_events_are_picked_by_kind_command_and_position(self) -> None:
        state = {"events": [{"k": "a", "id": "c1"}, {"k": "a", "id": "c2"}, {"k": "b", "id": "c2"}]}
        self.assertEqual(len(parsers.events_of(state, "a")), 2)
        self.assertEqual(len(parsers.events_of(state, "a", "c2")), 1)
        self.assertEqual(len(parsers.events_of(state, "a", since=1)), 1)
        self.assertEqual(parsers.result_of({"result": {"x": 1}}), {"x": 1})
        self.assertEqual(parsers.result_of({"result": "no"}), {})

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
        self.assertEqual(parsers.parse_pids("12 abc 7\n"), [12, 7])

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

    def test_a_start_that_did_not_start_is_told_from_one_that_did(self) -> None:
        self.assertIsNone(parsers.start_refusal("Starting: Intent { cmp=a/.B }\n"))
        for refused in (
            "Error type 3\nError: Activity class {a/.B} does not exist.",
            "Error: Activity not started, unable to resolve Intent { act=x }",
            "java.lang.SecurityException: Permission Denial: starting Intent",
        ):
            with self.subTest(refused):
                self.assertIsNotNone(parsers.start_refusal(refused))

    def test_properties_and_the_platform_enrolment_count(self) -> None:
        props = parsers.parse_props("[ro.boot.a]: [b c]\n[x]: []\nnoise\n")
        self.assertEqual(props, {"ro.boot.a": "b c", "x": ""})
        self.assertEqual(parsers.dumpsys_fingerprint_enrolled("Sensor 0\n  Enrolled: 2\n"), 2)
        self.assertEqual(parsers.dumpsys_fingerprint_enrolled("enrolled=0"), 0)
        self.assertIsNone(parsers.dumpsys_fingerprint_enrolled("no count"))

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

    def test_denied_means_found_and_every_dispatched_call_denied(self) -> None:
        self.assertTrue(parsers.denied_everywhere({"lookup": "found", "calls": {"a": "denied"}}))
        self.assertFalse(
            parsers.denied_everywhere({"lookup": "found", "calls": {"a": "denied", "b": "ok"}})
        )
        self.assertFalse(parsers.denied_everywhere({"lookup": "found", "calls": {}}))
        self.assertFalse(parsers.denied_everywhere({"lookup": "null", "calls": {"a": "denied"}}))
        words = parsers.service_words({"lookup": "found", "calls": {"a": "denied", "b": "not-run"}})
        self.assertEqual(words["dispatch"], ["denied"])

    def test_selinux_denials_name_the_domain_they_are_about(self) -> None:
        text = "\n".join(
            (
                "avc: denied { find } for scontext=u:r:untrusted_app:s0 tcontext=u:object_r:hal_fingerprint_service:s0",
                "avc: granted { x } hal_fingerprint_service",
                "avc: denied { read } other",
            )
        )
        self.assertEqual(len(parsers.selinux_denials(text, ("hal_fingerprint_service",))), 1)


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


class Options(unittest.TestCase):
    def test_the_defaults_are_a_silent_run_with_a_sensor_sku(self) -> None:
        options = options_for()
        self.assertEqual(
            (options.sku, options.audio_output, options.engine), ("biometric", "null", "gadgets")
        )
        self.assertEqual(runner.selected_names(options.stages), list(stages.STAGE_NAMES))

    def test_a_missing_or_wrong_option_is_named(self) -> None:
        good = options_for()
        self.assertIsNone(runner.check_options(good))
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            cases = {
                "release": {"release": Path(directory) / "none"},
                "apk": {"probe_apk": Path(directory)},
                "boots": {"boots": 0},
                "timed": {"timed_seconds": 5},
                "stage": {"stages": "pin,bogus"},
                "pin": {"pin": "12"},
                "pin-letters": {"pin": "abcdef"},
            }
            for name, change in cases.items():
                with self.subTest(name):
                    options = argparse.Namespace(**{**vars(good), **change})
                    self.assertIsNotNone(runner.check_options(options))

    def test_stage_names_are_split_and_trimmed(self) -> None:
        self.assertEqual(runner.selected_names(" pin , off,"), ["pin", "off"])
        self.assertEqual(runner.selected_names(""), list(stages.STAGE_NAMES))

    def test_the_baseline_is_the_off_stages_snapshot(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            path = Path(directory) / "baseline.json"
            snapshot = {"processes": ["a"], "log": ["b"]}
            path.write_text(json.dumps({"stages": {"off": {"facts": {"snapshot": snapshot}}}}))
            self.assertEqual(runner.load_baseline(path), snapshot)
            self.assertIsNone(runner.load_baseline(None))
            for bad in (
                "",
                "{}",
                json.dumps({"stages": {"off": {"facts": {"snapshot": {"log": []}}}}}),
            ):
                path.write_text(bad)
                with self.subTest(bad), self.assertRaises(parsers.Failure):
                    runner.load_baseline(path)
            with self.assertRaises(parsers.Failure):
                runner.load_baseline(Path(directory) / "none.json")

    def test_every_stage_has_a_name_a_function_and_a_control(self) -> None:
        self.assertEqual(len(set(stages.STAGE_NAMES)), len(stages.STAGES))
        for stage in stages.STAGES:
            self.assertTrue(callable(stage.function))
            self.assertGreater(len(stage.control), 10, stage.name)
        self.assertEqual(
            list(stages.STAGE_NAMES),
            [
                "boot-time",
                "pin",
                "keys-make",
                "keys-check",
                "enrol",
                "prompt",
                "hold",
                "linkcut",
                "refusals",
                "off",
                "sigill",
            ],
        )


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

    def test_every_sku_is_named_and_the_sensor_ones_are_a_subset(self) -> None:
        self.assertTrue(set(guests.SENSOR_SKUS) < set(guests.SKUS))
        self.assertEqual(guests.SKUS[0], "none")
        for sku in guests.SENSOR_SKUS:
            self.assertIn(f"androidboot.product.hardware.sku={sku}", self.command(sku)[0])

    def test_audio_stays_silent_unless_asked_for(self) -> None:
        command, _ = self.command("none")
        self.assertIn("--audio-output=null", command)
        host, _ = self.command("none", "--audio-output", "host")
        self.assertFalse([item for item in host if item.startswith("--audio-output")])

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


class Reporting(unittest.TestCase):
    """How stages are run and reported, with the stage functions scripted."""

    def session(self, **fields: object) -> types.SimpleNamespace:
        session = types.SimpleNamespace(
            guest=None, log_notes=[], boots=[], collect_logs=lambda label: []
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
            ("f", responder_module.ControlError("no reply"), "FAIL", "ControlError: no reply"),
        ]
        lines, results = self.run_all([(name, error) for name, error, _, _ in cases])
        for result, (name, _, status, text) in zip(results, cases, strict=True):
            self.assertEqual((result.name, result.status), (name, status))
            self.assertIn(text, result.detail)
        self.assertEqual(runner.summarize(results), {"pass": 0, "fail": 5, "blocked": 1})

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

    def test_an_unreadable_log_after_a_failed_stage_does_not_hide_the_failure(self) -> None:
        def collect(label):
            raise OSError("no log")

        session = self.session(guest=object(), collect_logs=collect)
        _, results = self.run_all([("one", parsers.Failure("first"))], session)
        self.assertIn("first", results[0].detail)

    def test_the_stage_runs_in_the_order_of_the_runner_not_of_the_option(self) -> None:
        entries = [
            ("a", lambda c: c.ok("x", control=True)),
            ("b", lambda c: c.ok("x", control=True)),
        ]
        with mock.patch.object(stages, "STAGES", tuple(self.scripted(*entries))):
            results = runner.run_stages(self.session(), ["b", "a"], lambda line: None)
        self.assertEqual([r.name for r in results], ["a", "b"])

    def test_long_details_are_cut_on_one_line(self) -> None:
        self.assertEqual(runner.one_line("a\n  b\t c"), "a b c")
        self.assertTrue(runner.one_line("x" * 2000).endswith("..."))
        self.assertEqual(len(runner.one_line("x" * 2000)), runner.DETAIL_LIMIT)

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

    def test_a_log_dir_keeps_the_logs_of_a_passing_run(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            code, output, _, _ = self.run_main({"a": "PASS"}, "--log-dir", directory)
            self.assertEqual(code, 0)
            self.assertIn("logs kept", output)

    def test_a_bad_option_is_two_and_nothing_runs(self) -> None:
        error = io.StringIO()
        with contextlib.redirect_stderr(error):
            self.assertEqual(runner.main(["--release", "/nonexistent"]), 2)
        self.assertIn("--release", error.getvalue())
        with contextlib.redirect_stderr(error):
            self.assertEqual(runner.main([]), 2)

    def test_a_baseline_that_is_no_baseline_is_two(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            bad = Path(directory) / "b.json"
            bad.write_text("{}")
            release = Path(directory) / "r"
            release.mkdir()
            apk = Path(directory) / "a.apk"
            apk.write_bytes(b"x")
            error = io.StringIO()
            with contextlib.redirect_stderr(error):
                code = runner.main(
                    [
                        "--release",
                        str(release),
                        "--probe-apk",
                        str(apk),
                        "--baseline-json",
                        str(bad),
                    ]
                )
            self.assertEqual(code, 2)
            self.assertIn("off-stage snapshot", error.getvalue())

    def test_the_list_of_stages_runs_nothing(self) -> None:
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertEqual(runner.main(["--list-stages"]), 0)
        self.assertEqual(len(output.getvalue().splitlines()), len(stages.STAGES))


# ---- The guest, on a scripted Android.


class FakeAndroid:
    """The shell, the probe application and the lock screen of a guest, as far as the runner's stages read them. A
    test sets a flag to make the Android wrong one way: a sensor process on a SKU that has none, a key that is not
    refused, a PIN that is not checked."""

    def __init__(self, clock: Clock, sku: str = "biometric") -> None:
        self.clock = clock
        self.sku = sku
        self.sensor = sku in guests.SENSOR_SKUS
        self.pin: str | None = None
        self.locked = False
        self.screen_on = True
        self.typed = ""
        self.pin_time: float | None = None
        self.keys: dict[str, dict] = {}
        self.sealed: set[str] = set()
        self.enrolled = False
        self.events: list[dict] = []
        self.nonce = ""
        self.prompt: dict | None = None
        self.scan_matches = True
        self.commands: list[str] = []
        self.processes = [
            "zygote64",
            "system_server",
            *([parsers.SENSOR_PROCESS] if self.sensor else []),
        ]
        self.registered = self.sensor
        self.accept_any_pin = False
        self.keys_always_open = False
        self.wrong_answers = False
        self.settings_mentions_fingerprint = self.sensor
        self.logcat_text = "12-16 07:20:01.123  1  2 I SystemServer: boot\n"
        if self.sensor:
            self.logcat_text += (
                "12-16 07:20:02.000  3  4 I andarium.fingerprint: listening on port 706\n"
            )
        self.dmesg_text: str | None = "[ 1.0] Linux version\n"
        self.shell_callers = self.good_callers("shell", self.sensor)
        self.app_callers = self.good_callers("app")
        self.fingerprint_page_starts = self.sensor

    @staticmethod
    def good_callers(who: str, registered: bool = True) -> dict:
        shell = who == "shell"
        word = "denied" if shell and registered else "not-run"
        lookup = "found" if shell and registered else "null"
        return {
            "uid": 2000 if shell else 10150,
            "sensor": {
                "service": parsers.SENSOR_SERVICE,
                "lookup": lookup,
                "calls": {"getSensorProps": word, "createSession": word},
            },
            "tokens": {
                "service": parsers.TOKENS_SERVICE,
                "lookup": lookup,
                "calls": {"verifyPasswordToken": word, "mintFingerprintToken": word},
            },
        }

    # -- adb
    def adb(self, arguments: tuple[str, ...]) -> tuple[int, str]:
        if arguments[0] == "shell":
            self.commands.append(arguments[1])
            return self.shell(arguments[1])
        if arguments[0] == "exec-out":
            return 0, json.dumps(
                {
                    "nonce": self.nonce,
                    "now": 1,
                    "failure": "",
                    "promptActive": self.prompt is not None,
                    "events": self.events,
                },
                separators=(",", ":"),
            )
        if arguments[0] == "install":
            return 0, "Performing Streamed Install\nSuccess\n"
        if arguments[0] == "push":
            return 0, "1 file pushed"
        return 1, f"unknown adb command {arguments}"

    def keyguard_text(self) -> str:
        return (
            f"  KeyguardServiceDelegate\n    showing={str(self.locked).lower()}\n    occluded=false\n"
            f"    secure={str(self.pin is not None).lower()}\n"
        )

    def shell(self, command: str) -> tuple[int, str]:
        if command.startswith("am broadcast"):
            self.broadcast(shlex.split(command))
            return 0, "Broadcast completed: result=0"
        found = re.fullmatch(r"locksettings verify --old (\S+)", command)
        if found:
            if self.pin is not None and (found[1] == self.pin or self.accept_any_pin):
                return 0, "Lock credential verified successfully"
            return 255, "Lock credential verification failed"
        found = re.fullmatch(r"locksettings set-pin (\S+)", command)
        if found:
            self.pin = found[1]
            return 0, f"Pin set to '{found[1]}'"
        if command == "dumpsys window policy":
            return 0, self.keyguard_text()
        if command == "dumpsys window":
            focus = (
                guests.PROBE_FOCUS if self.screen_on and not self.locked else "NotificationShade"
            )
            return 0, f"  mCurrentFocus=Window{{1a2b u0 {focus}}}\n"
        found = re.fullmatch(r"input keyevent (\S+)", command)
        if found:
            self.keyevent(found[1])
            return 0, ""
        found = re.fullmatch(r"input text (\S+)", command)
        if found:
            self.typed = found[1]
            return 0, ""
        if command == "ps -A -o NAME":
            return 0, "NAME\n" + "\n".join(self.processes) + "\n"
        if command == "getprop":
            sku = f"[ro.boot.product.hardware.sku]: [{self.sku}]\n" if self.sensor else ""
            return 0, f"[ro.build.type]: [user]\n{sku}"
        if command.startswith("getprop init.svc."):
            running = self.sensor and parsers.SENSOR_PROCESS in self.processes
            return 0, "running\n" if running else "\n"
        if command == "service list":
            sensor = (
                f"2\t{parsers.SENSOR_SERVICE}: [x]\n3\t{parsers.TOKENS_SERVICE}: [y]\n"
                if self.registered
                else ""
            )
            return 0, f"Found 3 services:\n0\tactivity: [x]\n{sensor}"
        if "uiautomator dump" in command:
            return 0, self.ui_text()
        if command.startswith("logcat -d"):
            return 0, self.logcat_text
        if command == "dmesg":
            return (
                (0, self.dmesg_text)
                if self.dmesg_text is not None
                else (1, "dmesg: Operation not permitted")
            )
        if command.startswith("am start -n") and "FingerprintSettingsActivity" in command:
            if self.fingerprint_page_starts:
                return 0, "Starting: Intent { cmp=com.android.settings/... }"
            return 0, "Error type 3\nError: Activity class {com.android.settings/x} does not exist."
        if command.startswith("am start"):
            return 0, "Starting: Intent { }"
        if command.startswith(("am force-stop", "svc ", "wm ", "rm -f", "chmod")):
            return 0, ""
        if command.startswith("CLASSPATH="):
            return 0, json.dumps(self.shell_callers) + "\n"
        return 127, f"unknown shell command {command!r}"

    def keyevent(self, name: str) -> None:
        if name == "KEYCODE_POWER":
            self.screen_on = not self.screen_on
            if not self.screen_on and self.pin is not None:
                self.locked = True
        elif name == "KEYCODE_WAKEUP":
            self.screen_on = True
        elif name == "KEYCODE_ENTER":
            if self.prompt is not None and self.prompt["auth"] in ("credential", "both"):
                if self.typed == self.pin:
                    self.pin_time = self.clock.now
                    self.finish_prompt()
            elif self.locked and self.typed == self.pin:
                self.locked = False
                self.pin_time = self.clock.now
            self.typed = ""

    def ui_text(self) -> str:
        nodes = []
        if self.prompt is not None and self.prompt["auth"] in ("credential", "both"):
            nodes.append(
                (
                    "com.android.systemui",
                    "",
                    "",
                    "com.android.systemui:id/pinEntry",
                    "[0,0][10,10]",
                    False,
                )
            )
        fingerprint = "Fingerprint" if self.settings_mentions_fingerprint else "Screen lock"
        nodes.append(("com.android.settings", fingerprint, "", "", "[0,0][10,10]", False))
        nodes.append(("com.android.settings", "Security", "", "", "[0,0][10,10]", False))
        return hierarchy(*nodes)

    # -- the probe application
    def record(self, identifier: str, kind: str, **fields: object) -> None:
        self.events.append({"k": kind, "t": int(self.clock.now * 1000), "id": identifier, **fields})

    def broadcast(self, words: list[str]) -> None:
        extras: dict[str, object] = {}
        index = words.index("-p") + 2
        while index < len(words):
            flag, name, value = words[index : index + 3]
            extras[name] = (
                value == "true" if flag == "--ez" else int(value) if flag == "--ei" else value
            )
            index += 3
        command = str(extras.pop("cmd"))
        identifier = str(extras.pop("id", ""))
        handler = getattr(self, f"probe_{command}", None)
        if handler is None:
            self.record(identifier, "unknownCommand", cmd=command)
        else:
            handler(identifier, extras)

    def probe_dump(self, identifier: str, extras: dict) -> None:
        self.nonce = str(extras["nonce"])

    def probe_reset(self, identifier: str, extras: dict) -> None:
        self.events.clear()

    def probe_availability(self, identifier: str, extras: dict) -> None:
        code = 0 if self.enrolled else 11 if self.sensor else 12
        self.record(
            identifier,
            "availability",
            result={
                "featureFingerprint": self.sensor,
                "isHardwareDetected": self.sensor,
                "hasEnrolledFingerprints": self.enrolled,
                "canStrong": code,
            },
        )

    def probe_makekey(self, identifier: str, extras: dict) -> None:
        alias = str(extras["alias"])
        outcome = "exists" if alias in self.keys else "created"
        self.keys.setdefault(
            alias, {"auth": extras.get("auth", "none"), "seconds": int(extras.get("seconds", 0))}
        )
        self.record(identifier, "makekey", result={"outcome": outcome, "alias": alias})

    def probe_listkeys(self, identifier: str, extras: dict) -> None:
        items = []
        for alias in str(extras.get("aliases", "")).split(","):
            key = self.keys.get(alias)
            items.append(
                {"alias": alias, "present": key is not None}
                | (
                    {"authRequired": key["auth"] != "none", "validitySeconds": key["seconds"]}
                    if key
                    else {}
                )
            )
        self.record(identifier, "listkeys", keys=items)

    def operate(self, alias: str, op: str, store: bool, granted: bool = False) -> dict:
        key = self.keys.get(alias)
        if key is None:
            return {"outcome": "missing"}
        if key["auth"] != "none" and not granted and not self.keys_always_open:
            timed_ok = (
                key["auth"] == "credential"
                and key["seconds"] > 0
                and self.pin_time is not None
                and self.clock.now - self.pin_time <= key["seconds"]
            )
            if not timed_ok:
                return {
                    "outcome": "failed",
                    "exception": "UserNotAuthenticatedException",
                    "stage": "init",
                }
        if op in ("encrypt", "sign"):
            if store:
                self.sealed.add(alias)
            return {"outcome": "ok"}
        if alias not in self.sealed:
            return {"outcome": "no-vector"}
        if op == "verify":
            return {"outcome": "ok", "verified": not self.wrong_answers}
        return {"outcome": "ok", "matches": not self.wrong_answers}

    def probe_usekey(self, identifier: str, extras: dict) -> None:
        result = self.operate(str(extras["alias"]), str(extras["op"]), bool(extras.get("store")))
        self.record(identifier, "usekey", result=result)

    def probe_prompt(self, identifier: str, extras: dict) -> None:
        self.prompt = {"id": identifier, "auth": extras.get("auth", "biometric"), **extras}
        self.record(identifier, "promptStart")
        if self.prompt["auth"] == "biometric" and self.scan_matches:
            self.finish_prompt()

    def finish_prompt(self) -> None:
        prompt, self.prompt = self.prompt, None
        assert prompt is not None
        identifier = prompt["id"]
        self.record(identifier, "onAuthenticationSucceeded", cryptoObject=bool(prompt.get("alias")))
        self.record(identifier, "promptDone", outcome="succeeded")
        if prompt.get("alias") and not prompt.get("nocrypto"):
            result = self.operate(
                str(prompt["alias"]),
                str(prompt.get("op", "decrypt")),
                bool(prompt.get("store")),
                True,
            )
            self.record(identifier, "cryptoResult", result=result)
        for alias in str(prompt.get("after", "")).split(","):
            if alias:
                self.record(
                    identifier, "usekey", result=self.operate(alias, "encrypt", False, True)
                )

    def probe_callers(self, identifier: str, extras: dict) -> None:
        self.record(identifier, "callers", result=self.app_callers)


class FakeGuest(guests.Guest):
    """The real Guest over a scripted adb."""

    def __init__(self, world: FakeAndroid) -> None:
        super().__init__("adb", "127.0.0.1:1", None, None, 4321, world.sku)
        self.world = world

    def adb_run(self, *arguments: str, timeout: float = 0) -> subprocess.CompletedProcess:
        code, text = self.world.adb(arguments)
        return subprocess.CompletedProcess(list(arguments), code, text)


class FakeResponder:
    process = object()

    def __init__(self) -> None:
        self.scenarios: list[dict] = []
        self.attempt_reply: dict = {
            "ready": False,
            "ended": "closed-before-hello",
            "error": "closed-before-hello",
        }
        self.attempts: list[int] = []

    def scenario(self, **arguments: object) -> None:
        self.scenarios.append(arguments)

    def mark(self) -> int:
        return 0

    def events(self, since: int, event: str | None = None, **match: object) -> list[dict]:
        return []

    def status(self) -> dict:
        return {"held": None}

    def attempt(self, port: int) -> dict:
        self.attempts.append(port)
        return self.attempt_reply


class FakeSession(guests.Session):
    """The real Session's bookkeeping over scripted boots: no launcher, no adb, no responder process."""

    def __init__(self, options: argparse.Namespace, private: Path, clock: Clock) -> None:
        super().__init__(options, "adb", private)
        self.clock = clock
        self.worlds: dict[str, FakeAndroid] = {}
        self.booted: list[tuple[str, bool, bool, str]] = []
        self.keyguard_seconds: list[float | None] = []
        self.responder = FakeResponder()

    def world(self, sku: str) -> FakeAndroid:
        if sku not in self.worlds:
            self.worlds[sku] = FakeAndroid(self.clock, sku)
        return self.worlds[sku]

    def boot(self, sku, *, connect, keyguard=False, probe=True, name=None):
        self.count += 1
        label = name or f"boot{self.count}"
        self.guest = FakeGuest(self.world(sku))
        self.sku = sku
        self.connected = False
        self.booted.append((sku, connect, keyguard, label))
        record = guests.BootRecord(label, sku, 5.0, 40.0)
        if keyguard:
            seconds = self.keyguard_seconds.pop(0) if self.keyguard_seconds else 50.0
            record.keyguard_seconds = seconds
            if seconds is None:
                record.notes.append("the policy dump has no keyguard state")
        self.boots.append(record)
        if connect:
            self.connect_responder(record)
        return record

    def connect_responder(self, record=None) -> float:
        if not self.options.responder:
            raise guests.Blocked("the run has no responder (--no-responder)")
        self.need_sensor()
        self.connected = True
        return 1.0

    def start_responder(self):
        return self.responder

    def stop(self) -> None:
        pass


class Guests(unittest.TestCase):
    """The real Guest on a scripted adb."""

    def setUp(self) -> None:
        self.clock = Clock()
        patch = fake_time(self.clock)
        patch.__enter__()
        self.addCleanup(patch.__exit__, None, None, None)
        self.world = FakeAndroid(self.clock)
        self.guest = FakeGuest(self.world)

    def test_a_broadcast_names_its_command_and_types_its_extras(self) -> None:
        identifier = self.guest.broadcast(
            "makekey", alias="a b", seconds=60, store=True, algo=None, auth="credential"
        )
        self.assertEqual(identifier, "c1")
        command = self.world.commands[-1]
        words = shlex.split(command)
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
        self.assertEqual(self.guest.broadcast("reset"), "c2")

    def test_the_state_comes_back_with_the_nonce_the_guest_was_given(self) -> None:
        state = self.guest.state()
        self.assertEqual(state["events"], [])
        self.assertTrue(state["nonce"].startswith("n"))

    def test_a_probe_that_never_answers_is_a_failure_after_its_time(self) -> None:
        self.world.probe_dump = lambda identifier, extras: None
        with self.assertRaises(parsers.Failure) as caught:
            self.guest.state()
        self.assertIn("no state with its nonce", str(caught.exception))
        self.assertGreaterEqual(self.clock.now, 1000 + guests.PROBE_SECONDS)

    def test_keys_are_made_used_and_listed_through_the_probe(self) -> None:
        self.assertEqual(self.guest.make_key("k", "aes", "none")["outcome"], "created")
        self.assertEqual(self.guest.make_key("k", "aes", "none")["outcome"], "exists")
        self.guest.make_key("t", "aes", "credential", 60)
        self.assertIn("--ei seconds 60", self.world.commands[-2])
        self.assertEqual(self.guest.use_key("k", "encrypt", store=True)["outcome"], "ok")
        self.assertEqual(self.guest.use_key("k", "decrypt"), {"outcome": "ok", "matches": True})
        self.assertEqual(self.guest.use_key("nope", "encrypt")["outcome"], "missing")
        listed = self.guest.list_keys(["k", "t", "nope"])
        self.assertEqual(listed["t"]["validitySeconds"], 60)
        self.assertTrue(listed["k"]["present"])
        self.assertFalse(listed["nope"]["present"])

    def test_a_command_the_probe_does_not_know_never_completes(self) -> None:
        with self.assertRaises(parsers.Failure) as caught:
            self.guest.command("nonsense", "nonsense", wait=3)
        self.assertIn("unknownCommand", str(caught.exception))

    def test_a_shell_command_that_fails_is_a_failure_with_its_words(self) -> None:
        with self.assertRaises(parsers.Failure) as caught:
            self.guest.shell("no such command")
        self.assertIn("exited 127", str(caught.exception))
        self.assertIn("unknown shell command", self.guest.try_shell("no such command"))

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

    def test_a_scan_prompt_runs_to_its_crypto_result(self) -> None:
        self.guest.make_key("b", "aes", "biometric")
        outcome = self.guest.prompt("b", "encrypt", "biometric", store=True)
        self.assertEqual(outcome.outcome, "succeeded")
        self.assertEqual(outcome.crypto, {"outcome": "ok"})

    def test_a_prompt_that_never_ends_is_a_failure_naming_what_came(self) -> None:
        self.world.scan_matches = False
        with self.assertRaises(parsers.Failure) as caught:
            self.guest.prompt(None, seconds=3)
        self.assertIn("promptStart", str(caught.exception))

    def test_the_keyguard_follows_the_screen_and_the_pin(self) -> None:
        self.guest.shell("locksettings set-pin 135790")
        self.guest.lock()
        self.assertTrue(self.guest.keyguard().showing)
        seconds = self.guest.unlock_with_pin("135790")
        self.assertGreater(seconds, 0)
        self.assertFalse(self.guest.keyguard().showing)
        self.assertEqual(self.guest.unlock_with_pin("135790"), 0.0)

    def test_a_wrong_pin_leaves_the_keyguard_and_the_wait_fails(self) -> None:
        self.guest.shell("locksettings set-pin 135790")
        self.guest.lock()
        with self.assertRaises(parsers.Failure) as caught:
            self.guest.unlock_with_pin("000000")
        self.assertIn("showing=False", str(caught.exception))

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

    def test_the_kernel_log_falls_back_and_says_none_when_neither_reads(self) -> None:
        self.assertIn("Linux version", self.guest.kernel_log())
        self.world.dmesg_text = None
        self.world.logcat_text = ""
        self.assertIsNone(self.guest.kernel_log())

    def test_the_caller_probe_is_read_as_the_shell_and_as_the_application(self) -> None:
        shell = self.guest.shell_callers(Path("/probe.apk"))
        self.assertEqual(shell["uid"], 2000)
        app = self.guest.app_callers()
        self.assertEqual(app["uid"], 10150)
        self.assertEqual(app["sensor"]["lookup"], "null")
        launched = [command for command in self.world.commands if command.startswith("CLASSPATH=")]
        self.assertEqual(
            launched,
            [f"CLASSPATH={guests.SHELL_APK} app_process /system/bin {guests.CALLER_CLASS} 2>&1"],
        )
        self.assertIn(f"rm -f {guests.SHELL_APK}", self.world.commands)


class StageRig(unittest.TestCase):
    """Stages on a scripted Android and a scripted session."""

    def setUp(self) -> None:
        self.clock = Clock()
        patch = fake_time(self.clock)
        patch.__enter__()
        self.addCleanup(patch.__exit__, None, None, None)
        self.directory = tempfile.TemporaryDirectory(prefix="bio")
        self.addCleanup(self.directory.cleanup)

    def session(self, *arguments: str, **overrides: object) -> FakeSession:
        return FakeSession(
            options_for(*arguments, **overrides), Path(self.directory.name), self.clock
        )

    def run_stage(self, session: FakeSession, name: str) -> tuple[str, str, stages.Checks]:
        function = next(stage.function for stage in stages.STAGES if stage.name == name)
        checks = stages.Checks()
        try:
            function(session, checks)
            status, detail = checks.verdict()
        except guests.SigillFound:
            raise
        except guests.Blocked as blocked:
            status, detail = stages.BLOCKED, str(blocked)
        except parsers.Failure as failure:
            status, detail = stages.FAIL, str(failure)
        return status, detail, checks

    def check(self, checks: stages.Checks, name: str) -> stages.Check:
        return next(item for item in checks.items if item.name == name)


class BootTime(StageRig):
    def test_each_boot_is_timed_and_compared_with_the_baseline(self) -> None:
        session = self.session("--boots", "3", "--baseline-keyguard-seconds", "50")
        session.keyguard_seconds = [52.0, 55.0, 49.0]
        status, detail, checks = self.run_stage(session, "boot-time")
        self.assertEqual(status, "PASS", detail)
        self.assertEqual(len(session.booted), 3)
        self.assertEqual(checks.facts["keyguard_seconds"]["boots"], 3)
        self.assertEqual(checks.facts["keyguard_seconds"]["mean"], 52.0)
        self.assertTrue(self.check(checks, "against-baseline").control)

    def test_a_boot_slower_than_the_baseline_plus_the_margin_fails(self) -> None:
        session = self.session("--boots", "2", "--baseline-keyguard-seconds", "50")
        session.keyguard_seconds = [80.0, 90.0]
        status, detail, _ = self.run_stage(session, "boot-time")
        self.assertEqual(status, "FAIL")
        self.assertIn("against-baseline", detail)

    def test_no_baseline_is_blocked_not_passed(self) -> None:
        session = self.session("--boots", "1")
        status, detail, _ = self.run_stage(session, "boot-time")
        self.assertEqual(status, "BLOCKED")
        self.assertIn("--baseline-keyguard-seconds", detail)

    def test_an_unreadable_keyguard_is_blocked_and_the_cap_is_a_failure(self) -> None:
        session = self.session("--boots", "1", "--baseline-keyguard-seconds", "50")
        session.keyguard_seconds = [None]
        self.assertEqual(self.run_stage(session, "boot-time")[0], "BLOCKED")
        session = self.session(
            "--boots", "1", "--baseline-keyguard-seconds", "50", "--keyguard-cap", "60"
        )
        session.keyguard_seconds = [61.0]
        status, detail, _ = self.run_stage(session, "boot-time")
        self.assertEqual(status, "FAIL")
        self.assertIn("cap", detail)


class Pin(StageRig):
    def test_the_pin_is_set_verified_refused_when_wrong_and_unlocks(self) -> None:
        session = self.session()
        status, detail, checks = self.run_stage(session, "pin")
        self.assertEqual(status, "PASS", detail)
        self.assertEqual(session.booted[0][:3], ("biometric", False, True))
        self.assertTrue(self.check(checks, "wrong-pin-refused").control)
        self.assertIn("pin unlock", checks.timings)

    def test_a_responder_connected_before_the_pin_stage_is_a_failure(self) -> None:
        session = self.session()
        original = session.boot

        def boot(*arguments, **keywords):
            record = original(*arguments, **keywords)
            session.connected = True
            return record

        session.boot = boot
        status, detail, _ = self.run_stage(session, "pin")
        self.assertEqual(status, "FAIL")
        self.assertIn("host-absent", detail)

    def test_a_guest_that_accepts_any_pin_fails_the_wrong_pin_control(self) -> None:
        session = self.session()
        session.world("biometric").accept_any_pin = True
        status, detail, _ = self.run_stage(session, "pin")
        self.assertEqual(status, "FAIL")
        self.assertIn("wrong-pin-refused", detail)

    def test_a_pin_the_guest_cannot_set_is_a_failure(self) -> None:
        session = self.session()
        world = session.world("biometric")
        world.shell = lambda command: (
            (1, "Error: no") if "set-pin" in command or "verify" in command else (0, "")
        )
        status, detail, _ = self.run_stage(session, "pin")
        self.assertEqual(status, "FAIL")
        self.assertIn("could not be set", detail)


class Keys(StageRig):
    def test_the_original_keys_are_made_used_and_then_checked(self) -> None:
        session = self.session()
        status, detail, checks = self.run_stage(session, "keys-make")
        self.assertEqual(status, "PASS", detail)
        self.assertEqual(
            sorted(session.world("biometric").keys),
            [
                "ctl-plain",
                "orig-pin-peruse-aes",
                "orig-pin-timed-aes",
                "orig-pin-timed-ec",
                "orig-plain",
            ],
        )
        status, detail, checks = self.run_stage(session, "keys-check")
        self.assertEqual(status, "PASS", detail)
        self.assertTrue(self.check(checks, "fresh-key-control").control)

    def test_a_key_that_did_not_survive_is_named(self) -> None:
        session = self.session()
        self.assertEqual(self.run_stage(session, "keys-make")[0], "PASS")
        del session.world("biometric").keys["orig-pin-timed-ec"]
        status, detail, _ = self.run_stage(session, "keys-check")
        self.assertEqual(status, "FAIL")
        self.assertIn("orig-pin-timed-ec-present", detail)

    def test_a_wrong_answer_from_a_key_is_a_failure_not_a_pass(self) -> None:
        session = self.session()
        self.assertEqual(self.run_stage(session, "keys-make")[0], "PASS")
        session.world("biometric").wrong_answers = True
        status, detail, _ = self.run_stage(session, "keys-check")
        self.assertEqual(status, "FAIL")
        self.assertIn("orig-plain-answer", detail)
        self.assertIn("ok-but-wrong-answer", detail)

    def test_a_pin_bound_key_that_the_guest_refuses_after_the_pin_is_a_failure(self) -> None:
        session = self.session()
        self.assertEqual(self.run_stage(session, "keys-make")[0], "PASS")
        world = session.world("biometric")
        world.pin_time = None
        world.keyevent = lambda name: None
        status, detail, _ = self.run_stage(session, "keys-check")
        self.assertEqual(status, "FAIL")

    def test_a_timed_key_outside_its_window_is_refused_by_the_scripted_guest(self) -> None:
        session = self.session()
        world = session.world("biometric")
        world.keys["t"] = {"auth": "credential", "seconds": 10}
        world.pin_time = self.clock.now
        self.assertEqual(world.operate("t", "encrypt", False)["outcome"], "ok")
        self.clock.sleep(11)
        self.assertEqual(
            world.operate("t", "encrypt", False)["exception"], "UserNotAuthenticatedException"
        )


class Refusals(StageRig):
    def ready_session(self) -> FakeSession:
        session = self.session()
        session.world("biometric").enrolled = True
        return session

    def test_a_shell_denied_and_an_application_that_finds_nothing_pass_with_their_control(
        self,
    ) -> None:
        session = self.ready_session()
        status, detail, checks = self.run_stage(session, "refusals")
        self.assertEqual(status, "PASS", detail)
        self.assertTrue(self.check(checks, "authorized-calls").control)
        self.assertEqual(checks.facts["callers"]["shell"]["uid"], 2000)

    def test_a_shell_call_that_is_not_denied_fails(self) -> None:
        session = self.ready_session()
        session.world("biometric").shell_callers["tokens"]["calls"]["mintFingerprintToken"] = "ok"
        status, detail, _ = self.run_stage(session, "refusals")
        self.assertEqual(status, "FAIL")
        self.assertIn("tokens-shell-dispatch", detail)

    def test_an_application_that_finds_the_service_and_is_not_denied_fails(self) -> None:
        session = self.ready_session()
        app = session.world("biometric").app_callers
        app["sensor"] = {
            "lookup": "found",
            "calls": {"getSensorProps": "ok", "createSession": "denied"},
        }
        status, detail, _ = self.run_stage(session, "refusals")
        self.assertEqual(status, "FAIL")
        self.assertIn("sensor-app-dispatch", detail)

    def test_a_lookup_the_platform_does_not_allow_is_blocked_not_passed(self) -> None:
        session = self.ready_session()
        session.world("biometric").app_callers["tokens"]["lookup"] = "api-unreachable"
        status, detail, _ = self.run_stage(session, "refusals")
        self.assertEqual(status, "BLOCKED")
        self.assertIn("tokens-app-lookup", detail)

    def test_a_service_the_shell_cannot_find_is_a_failure_even_when_the_application_finds_none(
        self,
    ) -> None:
        session = self.ready_session()
        shell = session.world("biometric").shell_callers
        shell["sensor"] = {"lookup": "null", "calls": {"a": "not-run"}}
        status, detail, _ = self.run_stage(session, "refusals")
        self.assertEqual(status, "FAIL")
        self.assertIn("sensor-shell-lookup", detail)

    def test_a_sensor_stage_on_a_sku_without_a_sensor_is_blocked(self) -> None:
        session = self.session("--sku", "none")
        status, detail, _ = self.run_stage(session, "refusals")
        self.assertEqual(status, "BLOCKED")
        self.assertIn("no sensor", detail)

    def test_without_a_responder_a_sensor_stage_is_blocked(self) -> None:
        session = self.session("--no-responder")
        status, detail, _ = self.run_stage(session, "refusals")
        self.assertEqual(status, "BLOCKED")
        self.assertIn("no responder", detail)


class Off(StageRig):
    def baseline(self, session: FakeSession) -> dict:
        guest = FakeGuest(session.world("none"))
        return {
            "processes": sorted(guest.processes()),
            "log": sorted(
                {
                    parsers.normalize_log_line(line)
                    for line in parsers.log_lines_matching(guest.logcat(), stages.FINGERPRINT_LINES)
                }
            ),
        }

    def test_a_sku_none_boot_has_nothing_and_the_sensor_boot_has_it(self) -> None:
        session = self.session()
        session.options.baseline = self.baseline(session)
        status, detail, checks = self.run_stage(session, "off")
        self.assertEqual(status, "PASS", detail)
        self.assertEqual([booted[0] for booted in session.booted], ["none", "biometric"])
        self.assertEqual(session.responder.attempts, [4321] * 3)
        for name in (
            "control-process",
            "control-registered",
            "control-hardware",
            "settings-entry",
            "sku-none",
        ):
            self.assertTrue(self.check(checks, name).control, name)
        self.assertEqual(checks.facts["settings_mentions_fingerprint_off"], False)
        self.assertEqual(
            checks.facts["snapshot"]["processes"], sorted(session.world("none").processes)
        )

    def test_a_snapshot_of_one_run_is_a_baseline_for_the_next(self) -> None:
        session = self.session()
        _, _, checks = self.run_stage(session, "off")
        document = {"stages": {"off": {"facts": checks.facts}}}
        path = Path(self.directory.name) / "baseline.json"
        path.write_text(json.dumps(document))
        again = self.session()
        again.options.baseline = runner.load_baseline(path)
        status, detail, _ = self.run_stage(again, "off")
        self.assertEqual(status, "PASS", detail)

    def failing(self, change, name: str, **arguments: object) -> None:
        session = self.session(**arguments)
        session.options.baseline = self.baseline(session)
        change(session.world("none"))
        status, detail, _ = self.run_stage(session, "off")
        self.assertEqual(status, "FAIL", detail)
        self.assertIn(name, detail)

    def test_a_sensor_process_on_sku_none_fails(self) -> None:
        self.failing(lambda world: world.processes.append(parsers.SENSOR_PROCESS), "no-process")

    def test_a_registered_service_on_sku_none_fails(self) -> None:
        def change(world: FakeAndroid) -> None:
            world.registered = True

        self.failing(change, "not-registered")

    def test_the_fingerprint_feature_on_sku_none_fails(self) -> None:
        def change(world: FakeAndroid) -> None:
            world.sensor = True

        self.failing(change, "no-feature")

    def test_a_port_that_answers_on_sku_none_fails(self) -> None:
        session = self.session()
        session.options.baseline = self.baseline(session)
        session.responder.attempt_reply = {"ready": True, "ended": None, "error": None}
        status, detail, _ = self.run_stage(session, "off")
        self.assertEqual(status, "FAIL")
        self.assertIn("no-port", detail)

    def test_a_direct_launch_of_the_fingerprint_page_that_starts_fails(self) -> None:
        self.failing(
            lambda world: setattr(world, "fingerprint_page_starts", True), "direct-launch-refused"
        )

    def test_a_sensor_log_line_on_sku_none_fails(self) -> None:
        def change(world: FakeAndroid) -> None:
            world.logcat_text += "12-16 07:20:03.000  1  2 I andarium.fingerprint: hello\n"

        self.failing(change, "no-sensor-log")

    def test_a_process_the_baseline_lacks_fails(self) -> None:
        self.failing(lambda world: world.processes.append("extra.service"), "baseline-processes")

    def test_a_fingerprint_entry_in_settings_on_sku_none_fails(self) -> None:
        def change(world: FakeAndroid) -> None:
            world.settings_mentions_fingerprint = True

        self.failing(change, "settings-entry")

    def test_no_baseline_and_no_control_boot_are_blocked_never_passed(self) -> None:
        session = self.session("--control-sku", "none")
        status, detail, checks = self.run_stage(session, "off")
        self.assertEqual(status, "BLOCKED")
        self.assertIn("baseline", detail)
        self.assertEqual(self.check(checks, "control-boot").status, "BLOCKED")
        self.assertEqual([booted[0] for booted in session.booted], ["none"])

    def test_a_control_boot_with_no_sensor_process_fails_the_control(self) -> None:
        session = self.session()
        session.options.baseline = self.baseline(session)
        session.world("biometric").processes = ["zygote64"]
        status, detail, _ = self.run_stage(session, "off")
        self.assertEqual(status, "FAIL")
        self.assertIn("control-process", detail)

    def test_without_a_responder_the_port_is_blocked(self) -> None:
        session = self.session("--no-responder")
        session.options.baseline = self.baseline(session)
        status, detail, _ = self.run_stage(session, "off")
        self.assertEqual(status, "BLOCKED")
        self.assertIn("no-port", detail)


class Sigill(StageRig):
    def test_a_run_that_read_no_log_is_blocked(self) -> None:
        status, detail, checks = self.run_stage(self.session(), "sigill")
        self.assertEqual(status, "BLOCKED")
        self.assertTrue(self.check(checks, "scanner-control").control)

    def test_clean_logs_pass_with_the_scanner_control(self) -> None:
        session = self.session()
        session.boot("biometric", connect=False)
        log = Path(self.directory.name) / "launcher.log"
        log.write_text("fine\n")
        session.launcher_logs.append(log)
        status, detail, _ = self.run_stage(session, "sigill")
        self.assertEqual(status, "PASS", detail)

    def test_an_unreadable_kernel_log_is_blocked(self) -> None:
        session = self.session()
        session.boot("biometric", connect=False)
        world = session.world("biometric")
        world.dmesg_text = None
        world.logcat_text += ""
        log = Path(self.directory.name) / "launcher.log"
        log.write_text("fine\n")
        session.launcher_logs.append(log)
        with mock.patch.object(FakeGuest, "kernel_log", lambda self: None):
            status, detail, _ = self.run_stage(session, "sigill")
        self.assertEqual(status, "BLOCKED")
        self.assertIn("kernel unreadable or empty", detail)

    def test_a_sigill_in_the_guest_log_ends_the_run(self) -> None:
        session = self.session()
        session.boot("biometric", connect=False)
        session.world(
            "biometric"
        ).logcat_text += "F DEBUG : Fatal signal 4 (SIGILL), code 1 (ILL_ILLOPC)\n"
        with self.assertRaises(guests.SigillFound):
            self.run_stage(session, "sigill")

    def test_a_sigill_in_any_launcher_log_ends_the_run(self) -> None:
        session = self.session()
        log = Path(self.directory.name) / "launcher.log"
        log.write_text("host: SIGILL in the engine\n")
        session.launcher_logs.append(log)
        with self.assertRaises(guests.SigillFound):
            self.run_stage(session, "sigill")


class ResponderProcess(unittest.TestCase):
    """The responder as the runner starts it: a child process behind its control socket."""

    def test_it_starts_serves_connects_and_stops(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            handle = guests.ResponderHandle(Path(directory))
            self.addCleanup(handle.stop)
            handle.start()
            self.assertIsNotNone(handle.process)
            self.assertEqual(handle.status()["links"], 0)
            handle.scenario(default="miss", queue=["timeout"])
            self.assertEqual(handle.status()["queued"], 1)
            mark = handle.mark()
            self.assertEqual(handle.events(mark), [])
            probe = socket.socket()
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
            probe.close()
            reply = handle.attempt(port)
            self.assertFalse(reply["ready"])
            self.assertEqual([e["ev"] for e in handle.events(mark)], ["connect-failed"])
            self.assertEqual(len(handle.events(mark, "connect-failed")), 1)
            self.assertEqual(handle.events(mark, "connect-failed", nothing=1), [])
            clock = Clock()
            with fake_time(clock), self.assertRaises(parsers.Failure):
                handle.connect(port, 3)
            secret = Path(directory) / "responder-secret"
            self.assertEqual(oct(secret.stat().st_mode & 0o777), "0o600")
            process = handle.process
            socket_directory = handle.directory
            handle.stop()
            self.assertIsNone(handle.process)
            self.assertIsNotNone(process.returncode)
            self.assertFalse(socket_directory.exists())
            handle.stop()

    def test_a_connect_through_the_handle_reaches_a_listening_sensor(self) -> None:
        with tempfile.TemporaryDirectory(prefix="bio") as directory:
            handle = guests.ResponderHandle(Path(directory))
            self.addCleanup(handle.stop)
            handle.start()
            server = socket.socket()
            self.addCleanup(server.close)
            server.bind(("127.0.0.1", 0))
            server.listen(1)
            server.settimeout(30)
            port = server.getsockname()[1]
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
            seconds = handle.connect(port, 40)
            thread.join(30)
            self.assertGreaterEqual(seconds, 0)
            self.assertEqual(wire.decode(served[0], wire.HOST).kind, wire.READY)
            self.assertEqual([e["ev"] for e in handle.events(0)][:3], ["connect", "hello", "ready"])


class ProbeConsistency(unittest.TestCase):
    """What the runner sends and reads against the probe application's own source."""

    def setUp(self) -> None:
        self.java = ACTIVITY.read_text()
        self.cases = set(re.findall(r'case "([a-z]+)":', self.java))
        self.extras = set(re.findall(r'get(?:String|Int|Boolean)Extra\("(\w+)"', self.java))

    def test_every_command_the_runner_sends_is_one_the_probe_handles(self) -> None:
        sent = set()
        for path in HOST.glob("biometric_*.py"):
            sent |= set(re.findall(r'\.(?:broadcast|command)\(\s*"([a-z]+)"', path.read_text()))
        sent |= {"dump"}
        self.assertTrue(
            {"makekey", "usekey", "prompt", "listkeys", "availability", "callers", "cancelprompt"}
            <= sent
        )
        self.assertEqual(sent - self.cases, set(), "commands the probe does not know")

    def test_every_extra_the_runner_sends_is_one_the_probe_reads(self) -> None:
        text = (HOST / "biometric_guest.py").read_text()
        sent = set(
            re.findall(
                r"^\s+(\w+)=",
                text[text.index("def prompt(") : text.index("def finish_prompt")],
                re.M,
            )
        )
        sent |= {"alias", "algo", "auth", "seconds", "op", "store", "aliases", "nonce", "id"}
        sent -= {"command_id"}
        self.assertEqual(sent - self.extras, set(), "extras the probe never reads")

    def test_the_names_the_runner_uses_are_the_probes(self) -> None:
        self.assertIn(f'ACTION = "{guests.PROBE_ACTION}"', self.java)
        self.assertIn(f'package="{guests.PROBE_PACKAGE}"', MANIFEST.read_text())
        self.assertTrue(
            CALLER_PROBE.read_text().startswith(("// SPDX", "/*"))
            or "package " in CALLER_PROBE.read_text()
        )
        self.assertIn(f"package {guests.PROBE_PACKAGE};", CALLER_PROBE.read_text())
        self.assertIn("class CallerProbe", CALLER_PROBE.read_text())
        self.assertEqual(guests.CALLER_CLASS, f"{guests.PROBE_PACKAGE}.CallerProbe")
        self.assertIn('android:name=".BiometricActivity"', MANIFEST.read_text())
        self.assertEqual(guests.PROBE_ACTIVITY, f"{guests.PROBE_PACKAGE}/.BiometricActivity")

    def test_the_services_and_the_process_are_the_guests(self) -> None:
        header = (REPOSITORY / "android/lineage-24/overlay/biometric").glob("*")
        text = "\n".join(path.read_text(errors="replace") for path in header if path.is_file())
        for name in (
            parsers.SENSOR_PROCESS,
            parsers.SENSOR_INIT_SERVICE,
            parsers.TOKENS_SERVICE,
            parsers.SENSOR_SERVICE,
        ):
            with self.subTest(name):
                haystack = (
                    text
                    + (REPOSITORY / "android/lineage-24/overlay/lineage_andarium.mk").read_text()
                )
                stem = name.split("/")[0]
                self.assertTrue(stem in haystack or stem.rsplit(".", 1)[0] in haystack, name)

    def test_the_probe_reports_the_availability_words_the_stages_read(self) -> None:
        for word in (
            "featureFingerprint",
            "hasEnrolledFingerprints",
            "isHardwareDetected",
            "canStrong",
        ):
            self.assertIn(f'"{word}"', self.java)

    def test_the_caller_probe_prints_the_words_the_parsers_read(self) -> None:
        source = CALLER_PROBE.read_text()
        for word in (
            "uid",
            "sensor",
            "tokens",
            "lookup",
            "calls",
            "denied",
            "not-run",
            "api-unreachable",
            "null",
            "found",
        ):
            self.assertIn(f'"{word}"', source)

    def test_the_probe_reports_a_failure_by_the_class_name_the_runner_matches(self) -> None:
        self.assertIn('out.put("exception", problem.getClass().getSimpleName())', self.java)
        for name in parsers.REFUSAL_EXCEPTIONS:
            self.assertTrue(name.endswith("Exception") and name.isidentifier(), name)

    def test_the_manifest_asks_for_the_biometric_permission(self) -> None:
        self.assertIn("android.permission.USE_BIOMETRIC", MANIFEST.read_text())

    def test_the_apk_script_names_the_package(self) -> None:
        text = (KIT / "build-apk.sh").read_text()
        self.assertIn(guests.PROBE_PACKAGE, text)
        self.assertTrue(os.access(KIT / "build-apk.sh", os.X_OK))


if __name__ == "__main__":
    unittest.main()
