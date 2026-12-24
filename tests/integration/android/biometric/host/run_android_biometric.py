#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify an Android release's fingerprint sensor (the first-image proof) against the phone stand-in.

The guest is the installed release on the run's own instance, started with the macOS launcher, `--vsock-forward` to the
sensor's port 706 and, for a sensor SKU, `androidboot.product.hardware.sku=<sku>`. The probe application
(tests/integration/android/biometric, --probe-apk) uses the platform's keystore and BiometricPrompt like an application;
the phone stand-in (host/responder.py) connects to the forwarded port once boot has completed and answers the sensor's
requests under a scenario the stage sets.

Each stage can be run on its own (--stages) and prints one line

    STAGE <name> PASS|FAIL|BLOCKED <detail>

followed by the control it was paired with (CONTROL), the checks behind it (CHECK) and its timings with their unit
(TIMING). A stage passes only when no check failed or blocked and a control check passed; BLOCKED names a live trial
that could not be made (no sensor in the SKU, no responder, no baseline, a page that did not render), never a pass.
The stages, in this order:

- boot-time: the seconds from the launch to adb, to sys.boot_completed and to the keyguard, `--boots` times;
- pin: set a PIN with `locksettings`, verify it, the keyguard shows, the PIN unlocks, the host absent;
- keys-make: the original keys (plain, PIN-bound timed AES and EC, PIN-bound per-use) with a known plaintext and a
  note file in the probe's files;
- keys-check: the same keys and the note give their known answers on the same instance with no sensor, with the sensor
  and no host, with the sensor and the host, after a restart and after `adb install -r` of the same probe;
- enrol: drive Settings through a cancellation, an enrolment against the responder, a restart and the enumeration;
- prompt: BiometricPrompt per-use AES, a delayed EC signature, a timed key and a second timed key, the keyguard opened
  by a scan, PIN alone refused on scan-only keys, an expired grant refused, one scan approved and the next rejected;
- hold: a held scan for --hold-seconds with keys used meanwhile, then the PIN verified and the cancellation it causes;
- linkcut: the link cut mid-request: nothing hangs, the PIN works, a retry after a fresh boot works;
- refusals: the caller probes of the sensor and of the private KeyMint interface as the shell and as an application;
- off: SKU none has no sensor, process, registration, port or Settings entry, the same processes as the baseline;
- pin-change: a credential changed while the guest has no sensor: unchanged and changed with the old PIN the template
  and the scan-only key still answer; cleared, or cleared and set again, the template is removed, no scan succeeds with
  it and a new enrolment works;
- offline-removal: a lock-out refuses a scan without asking the host; with the host away the PIN opens the keyguard
  and Settings removes the fingerprint; after a new enrolment and a lock-out, the PIN entered with the host away ends
  the lock-out of the next scan;
- users: a second user and a work profile: the owner's scan opens the owner's key and nobody else's, a work profile with
  the parent's lock reads the parent's enrolment and, once Settings gives it a lock of its own, none of it, and the
  users it made are removed;
- staletap: with --host-probe, a tap made for a request that Android withdrew answers nothing, with the next
  request already shown; the tap for the control that shows then answers it;
- faceid: with --host-probe, the application's own host code against the sensor: a person's tap and iOS's yes, a
  request nobody taps, a miss and its retry, the person's close, an application not in front, changed faces, another
  virtual machine's tag (with a generation of its own and without), a restart of Android, a retired pairing and a
  new one made over the guest's old tag; the last steps end the run's use of the enrolment;
- sigill: the process log, the kernel's lines (read on the host from the launcher's log, where the guest console goes,
  so a user build needs no readable `dmesg`) and the launcher's logs hold no illegal instruction.

An illegal instruction in a log, or a launcher that dies of SIGILL, fails the run at once.

The runner is opt-in: it needs the macos-android17 launcher executable, an installed release, an adb client and the probe
APK. The responder runs on threads of the runner's own process.

usage: run_android_biometric.py --release DIR --probe-apk AndariumBiometricProbe.apk [--emulator uml-darwin-android17]
       [--sku none|haptics|biometric|haptics_biometric] [--engine gadgets|jit] [--stages pin,enrol,prompt]
       [--host-probe andarium-faceid-probe]
       [--instance DIR] [--result-json FILE] [--log-dir DIR]
"""

from __future__ import annotations

import argparse
import dataclasses
import json
import pathlib
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[4]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
import biometric_guest as guests  # noqa: E402
import biometric_parsers as parsers  # noqa: E402
import biometric_stages as stages  # noqa: E402
import slot_ports  # noqa: E402

DEFAULT_ADB_PORT = 5589
DETAIL_LIMIT = 700


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--release", type=pathlib.Path, help="the installed Android release to boot"
    )
    parser.add_argument(
        "--emulator", type=pathlib.Path, help="the macos-android17 uml-darwin-android17"
    )
    parser.add_argument(
        "--probe-apk",
        type=pathlib.Path,
        help="AndariumBiometricProbe.apk (tests/integration/android/biometric/build-apk.sh)",
    )
    parser.add_argument(
        "--instance",
        type=pathlib.Path,
        help="an existing instance to boot (its PIN, keys and enrolment carry over); default: a fresh one that is removed",
    )
    parser.add_argument(
        "--sku",
        choices=guests.SKUS,
        default="biometric",
        help="the product SKU of the boots; none passes no SKU argument (default: biometric)",
    )
    parser.add_argument("--engine", choices=("gadgets", "jit"), default="gadgets")
    parser.add_argument(
        "--stages",
        default="all",
        help=f"comma-separated stages of {', '.join(stages.STAGE_NAMES)}; default: all",
    )
    parser.add_argument(
        "--list-stages", action="store_true", help="print the stages and their controls"
    )
    parser.add_argument("--boots", type=int, default=3, help="boots of the boot-time stage")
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
        "--audio-output",
        choices=("null", "host"),
        default="null",
        help="null discards guest audio (a silent run); host plays it",
    )
    parser.add_argument(
        "--boot-timeout",
        type=int,
        default=900,
        help="seconds to wait for adbd and for boot_completed",
    )
    parser.add_argument(
        "--settle",
        type=float,
        default=20.0,
        help="seconds the guest settles after boot before the probe is used",
    )
    parser.add_argument("--pin", default="135790", help="the PIN the run sets and uses")
    parser.add_argument("--timed-seconds", type=int, default=60, help="validity of the timed keys")
    parser.add_argument(
        "--hold-seconds",
        type=float,
        default=40.0,
        help="how long the hold stage holds a scan (the framework times a scan request out after 60 s)",
    )
    parser.add_argument(
        "--link-seconds",
        type=float,
        default=60.0,
        help="how long a request may take to end after a cut link",
    )
    parser.add_argument(
        "--no-retry-boot", action="store_true", help="linkcut: skip the retry after a fresh boot"
    )
    parser.add_argument(
        "--no-responder", action="store_true", help="the host is absent: no responder is started"
    )
    parser.add_argument(
        "--host-probe",
        type=pathlib.Path,
        help="andarium-faceid-probe (swift build --product andarium-faceid-probe in Andarium/AndariumCore): the "
        "application's own host code answers the sensor instead of the phone stand-in",
    )
    parser.add_argument(
        "--connect-seconds",
        type=float,
        default=120.0,
        help="how long the responder tries to reach the sensor after boot completed",
    )
    parser.add_argument(
        "--keyguard-cap",
        type=float,
        default=1200.0,
        help="the absolute cap on the seconds to the keyguard",
    )
    parser.add_argument(
        "--keyguard-margin",
        type=float,
        default=15.0,
        help="seconds over the baseline's keyguard time that still pass",
    )
    parser.add_argument(
        "--baseline-keyguard-seconds", type=float, help="the keyguard time of the baseline release"
    )
    parser.add_argument(
        "--baseline-json",
        type=pathlib.Path,
        help="the result file of the off stage on the baseline release (its processes and log lines)",
    )
    parser.add_argument(
        "--control-sku",
        choices=guests.SENSOR_SKUS + ("none",),
        default="biometric",
        help="the SKU of the off stage's control boot; none skips it (a baseline release has no sensor)",
    )
    parser.add_argument(
        "--log-dir",
        type=pathlib.Path,
        help="keep the launcher, responder and guest logs below this directory",
    )
    parser.add_argument("--result-json", type=pathlib.Path, help="write the result here")
    return parser


def check_options(options: argparse.Namespace) -> str | None:
    """What is wrong with the options, or None."""
    if not options.release or not options.release.is_dir():
        return "--release is required and must be an installed release directory"
    if not options.probe_apk or not options.probe_apk.is_file():
        return "--probe-apk is required and must be the built application"
    if options.host_probe and not options.host_probe.is_file():
        return "--host-probe must be the built andarium-faceid-probe"
    if options.host_probe and options.no_responder:
        return "--host-probe and --no-responder name opposite hosts"
    if options.boots < 1:
        return "--boots must be at least 1: a boot-time run with no boot measures nothing"
    if options.timed_seconds < 10:
        return "--timed-seconds must be at least 10"
    unknown = [name for name in selected_names(options.stages) if name not in stages.STAGE_NAMES]
    if unknown:
        return f"no stage {', '.join(unknown)}; the stages are {', '.join(stages.STAGE_NAMES)}"
    if not options.pin.isdigit() or len(options.pin) < 4:
        return "--pin must be at least four digits"
    return None


def selected_names(text: str) -> list[str]:
    if text.strip() in ("", "all"):
        return list(stages.STAGE_NAMES)
    return [name.strip() for name in text.split(",") if name.strip()]


def load_baseline(path: pathlib.Path | None) -> dict | None:
    """The off stage's snapshot (processes, log lines) from a result file of a run on the baseline release."""
    if path is None:
        return None
    try:
        root = json.loads(path.read_text())
        snapshot = root["stages"]["off"]["facts"]["snapshot"]
        missing = [key for key in ("processes", "log") if key not in snapshot]
        if missing:
            raise KeyError(", ".join(missing))
        return snapshot
    except (OSError, ValueError, KeyError, TypeError) as problem:
        raise parsers.Failure(f"{path} holds no off-stage snapshot: {problem}") from problem


# ---- Running the stages.


@dataclasses.dataclass
class StageResult:
    name: str
    status: str
    detail: str
    control: str
    checks: list[stages.Check]
    timings: dict[str, float]
    facts: dict
    seconds: float

    def as_json(self) -> dict:
        return {
            "status": self.status,
            "detail": self.detail,
            "control": self.control,
            "seconds": round(self.seconds, 1),
            "checks": [dataclasses.asdict(check) for check in self.checks],
            "timings": self.timings,
            "facts": self.facts,
        }


def one_line(text: str, limit: int = DETAIL_LIMIT) -> str:
    text = " ".join(text.split())
    return text if len(text) <= limit else text[: limit - 3] + "..."


def emit_result(result: StageResult, stage: stages.Stage, emit: Callable[[str], None]) -> None:
    emit(f"STAGE {result.name} {result.status} {one_line(result.detail)}")
    emit(f"CONTROL {result.name} {result.control} (paired with: {stage.control})")
    for check in result.checks:
        emit(f"CHECK {result.name} {check.name} {check.status} {one_line(check.detail, 300)}")
    for label, seconds in result.timings.items():
        emit(f"TIMING {result.name} {label} {seconds:.1f} s")
    emit(f"TIMING {result.name} stage {result.seconds:.1f} s")


def run_stage(session: guests.Session, stage: stages.Stage) -> tuple[StageResult, bool]:
    """Runs one stage and reads the logs after it; the result and whether the run ends here (an illegal instruction)."""
    checks = stages.Checks()
    started = time.monotonic()
    stop = False
    try:
        stage.function(session, checks)
        status, detail = checks.verdict()
        if session.guest is not None and stage.name != "sigill":
            found = session.collect_logs(stage.name)
            if found:
                raise guests.SigillFound(f"after {stage.name}: {found[0]}")
    except guests.SigillFound as found:
        status, detail, stop = stages.FAIL, f"SIGILL: {found}", True
    except guests.Blocked as blocked:
        status, detail = stages.BLOCKED, str(blocked)
    except (
        parsers.Failure,
        subprocess.SubprocessError,
        OSError,
        ValueError,
        KeyError,
        TypeError,
    ) as failure:
        status, detail = stages.FAIL, f"{type(failure).__name__}: {failure}"
        # A failed stage may have left the guest in a state that hides an illegal instruction: read the logs anyway.
        if session.guest is not None:
            try:
                found_after = session.collect_logs(stage.name)
            except (parsers.Failure, OSError, subprocess.SubprocessError):
                found_after = []
            if found_after:
                status, detail, stop = (
                    stages.FAIL,
                    f"SIGILL: after {stage.name}: {found_after[0]}",
                    True,
                )
        # The next stage starts from a boot of its own: a stage that stopped half way may have cut the link, left a
        # sheet or a page open, or changed the PIN.
        session.stop_guest()
    result = StageResult(
        stage.name,
        status,
        detail,
        checks.control_text(),
        checks.items,
        checks.timings,
        checks.facts,
        time.monotonic() - started,
    )
    return result, stop


def run_stages(
    session: guests.Session, names: list[str], emit: Callable[[str], None] = print
) -> list[StageResult]:
    """The selected stages in their own order, each reported as it ends. A stage left unrun by an illegal instruction is
    reported blocked."""
    ordered = [stage for stage in stages.STAGES if stage.name in names]
    results: list[StageResult] = []
    stopped = False
    for stage in ordered:
        if stopped:
            result = StageResult(
                stage.name,
                stages.BLOCKED,
                "not run: an earlier stage hit an illegal instruction",
                "none ran",
                [],
                {},
                {},
                0.0,
            )
        else:
            result, stopped = run_stage(session, stage)
        emit_result(result, stage, emit)
        results.append(result)
    return results


def summarize(results: list[StageResult]) -> dict[str, int]:
    return {
        "pass": sum(1 for item in results if item.status == stages.PASS),
        "fail": sum(1 for item in results if item.status == stages.FAIL),
        "blocked": sum(1 for item in results if item.status == stages.BLOCKED),
    }


def result_document(
    options: argparse.Namespace, session: guests.Session, results: list[StageResult]
) -> dict:
    return {
        "release": options.release.name,
        "sku": options.sku,
        "engine": options.engine,
        "summary": summarize(results),
        "stages": {item.name: item.as_json() for item in results},
        "boots": [dataclasses.asdict(record) for record in session.boots],
        "log_notes": session.log_notes,
    }


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    options = parser.parse_args(argv)
    if options.list_stages:
        for stage in stages.STAGES:
            print(f"{stage.name}: control: {stage.control}")
        return 0
    problem = check_options(options)
    if problem:
        print(f"run_android_biometric.py: {problem}", file=sys.stderr)
        return 2
    options.responder = not options.no_responder
    try:
        options.baseline = load_baseline(options.baseline_json)
    except parsers.Failure as failure:
        print(f"run_android_biometric.py: {failure}", file=sys.stderr)
        return 2
    adb = shutil.which(options.adb) or options.adb
    if options.log_dir:
        options.log_dir.mkdir(parents=True, exist_ok=True)
        private = pathlib.Path(tempfile.mkdtemp(prefix="android-biometric-", dir=options.log_dir))
    else:
        private = pathlib.Path(tempfile.mkdtemp(prefix="android-biometric-"))
    session = guests.Session(options, adb, private)
    previous = signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    results: list[StageResult] = []
    try:
        results = run_stages(session, selected_names(options.stages))
    finally:
        signal.signal(signal.SIGTERM, previous)
        session.stop()
    counts = summarize(results)
    print(
        f"RESULT pass={counts['pass']} fail={counts['fail']} blocked={counts['blocked']}",
        flush=True,
    )
    document = result_document(options, session, results)
    if options.result_json:
        options.result_json.write_text(json.dumps(document, indent=2) + "\n")
    (private / "result.json").write_text(json.dumps(document, indent=2) + "\n")
    if counts["fail"] or counts["blocked"] or options.log_dir:
        print(f"logs kept in {private}", flush=True)
    else:
        shutil.rmtree(private, ignore_errors=True)
    if counts["fail"]:
        return 1
    return 3 if counts["blocked"] else 0


if __name__ == "__main__":
    sys.exit(main())
