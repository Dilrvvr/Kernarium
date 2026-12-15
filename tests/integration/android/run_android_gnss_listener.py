#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify that an NMEA listener gets nothing of an epoch the host took its position back from half way.

The guest's GNSS HAL (android/lineage-24/overlay/gnss) reads the host receiver's epochs in the driver's 256-byte
buffers. When the host withdraws a position after the guest took the front of an epoch, the device closes that epoch
with a no-fix sentence, and the HAL's parser holds the sentences it took, an approximate fix's altitude, speed and
course among them, as an epoch with no fix. The listener policy (location_policy.hpp, listener_sentences) must give a
listener nothing of such an epoch; before commit 0aa68257 it passed it as written.

The guest boots with the macOS test launcher uml-darwin-android17-gnss-test, whose ``--location=interrupted:`` source
(darwin/device/gnss/test_source.hpp) reports an approximate fix with an altitude, a speed and a course, as iOS gives one,
and withdraws it once, on the second buffer's query of one epoch. The platform's own listeners are read through the probe
application (tests/integration/android/location, --probe-apk), which judges what a listener of the precise permission
gets of an approximate fix: no altitude and no speed in a sentence. The probe holds a location, status and NMEA listener
for ``--seconds`` seconds, across the cut. It must pass its ``approximate`` expectation, have seen no altitude and no speed
in any sentence, and have been given the epochs after the cut: more fixes and sentences than the epochs before it could
have made. An image whose policy passes the withdrawn epoch as written fails with the leak: that is the control, the
accepted r29 image.

The row passes only with the source's own record of the cut in that run (a pure judgement, cut_evidence): the query that
withdrew was the third of its epoch, the groups of queries before it were each an epoch of three, the cut group holds the
withdrawn query and the device's immediate new epoch, and a complete epoch follows. A run in which the cut did not land
that way fails, whatever the probe says; it is never a pass and never retried. The probe's totals cannot show that the
guest received the torn epoch (a lost epoch and a withheld one both give the listener nothing), so the record is the
evidence, and the leak of an image without the fix is the proof that the same cut reaches the guest.

Every wait has a deadline, the guest is stopped through its own process on any exit, and it is reached through the
shared adb server, always named with ``-s``. The runner is opt-in: it needs the test launcher, an installed release and
the probe's APK.
usage: run_android_gnss_listener.py --emulator uml-darwin-android17-gnss-test --release DIR --probe-apk AndariumLocationProbe.apk
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import json
import os
import pathlib
import re
import secrets
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
import slot_ports  # noqa: E402

SPEC = importlib.util.spec_from_file_location(
    "boot_android", REPOSITORY / "tools" / "boot_android.py"
)
assert SPEC is not None and SPEC.loader is not None
boot_android = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(boot_android)

DEFAULT_ADB_PORT = 5591
COMMAND_SECONDS = 120
RESULT_SLACK_SECONDS = 60
PACKAGE = "org.example.andarium.locationprobe"
ACTIVITY = f"{PACKAGE}/.LocationActivity"
PERMISSIONS = (
    "android.permission.ACCESS_COARSE_LOCATION",
    "android.permission.ACCESS_FINE_LOCATION",
)
# The position the host reports and the probe expects it near, and what the source adds to it.
LATITUDE, LONGITUDE, ALTITUDE, SPEED, COURSE = 35.6895, 139.6917, 40, 2, 90
DEFAULT_CUT_GROUP = 4
#: The probe spans the cut (the fifth epoch, about four seconds in) and the epochs after it.
DEFAULT_SECONDS = 14
#: A normal approximate epoch gives a listener its six sentences.
EPOCH_SENTENCES = 6
#: Two queries of one epoch are closer than this, and two epochs a second apart (test_source.hpp groupGapNs).
GROUP_GAP_MS = 500
#: The device makes an epoch once a period (VirtioGnssDevice::Options::period), counted from the power-on.
PERIOD_MS = 1000
#: How far an epoch's first query may lie from its period's time, the power-on being the reckoning. A timer is exact to
#: ten milliseconds or so (the controls: 4 to 10 ms), and two timers merge into one group only when the earlier is
#: more than GROUP_GAP_MS late (the later is on time: they are PERIOD_MS - lateness apart, and a gap under
#: GROUP_GAP_MS puts their queries in one group), so a bound under GROUP_GAP_MS rules every merge out.
GROUP_START_TOLERANCE_MS = 400
#: The queries of one epoch (make, buffer 1, buffer 2, and the new epoch's) follow each other at once (0 to 1 ms in the
#: controls); a gap this long inside a group is a stall that the cut must not be judged across.
IN_GROUP_GAP_MS = 250
#: The first group of a power-on holds the epoch made at the power-on and the guest's buffers, and sometimes the
#: retirement the transport's first event runs.
FIRST_GROUP_QUERIES = (3, 4)
#: The probe's listeners last `seconds` from its last begin. The receiver's session lasts as long, a little less when
#: the power-on lags the begin (0 to 1 s in the controls) and never much more; and it must be shorter than the span
#: before the cut (MIN_CUT_GROUP periods), or a session that began before the probe's last begin could have had its
#: cut before the begin.
SESSION_SLACK_MS = 1500
SESSION_LAG_MS = 2500
#: The probe ends its listeners as it writes its result and the runner reads the result within a poll of that, so the
#: receiver's power-off lies this close to the window's end: before it by a poll and the adb round trip, after it by the
#: moment the removal of the listeners takes to reach the host.
END_BEFORE_MS = 5000
END_AFTER_MS = 2000
#: The cut falls this long after the probe's last begin, at the least.
CUT_MARGIN_MS = 1000
#: The smallest cut group that leaves room for a session's slack before the cut.
MIN_CUT_GROUP = 2
#: The receiver's power-off follows the probe's last listener's removal by a moment.
CLOSE_WAIT_SECONDS = 20

QUERY = re.compile(
    r"^GNSS test source: query (\d+) group (\d+) index (\d+) at (\d+) ms gap (-?\d+) ms: (fix|withdrawn)$"
)
POWER = re.compile(r"^GNSS test source: power (on|off) at (\d+) ms$")


class Failure(RuntimeError):
    pass


class NoCut(Failure):
    """The source's record does not show the cut landed as the row needs: nothing is judged from the probe."""


# ---- The source's record.


@dataclass(frozen=True)
class Query:
    number: int
    group: int
    index: int
    utc_ms: int
    gap_ms: int
    withdrawn: bool


@dataclass
class Session:
    """What the source recorded between a power-on and the next power-off."""

    on_ms: int
    queries: list[Query] = field(default_factory=list)
    off_ms: int | None = None


def parse_record(text: str) -> list[Session]:
    """The sessions of the launcher's log, in order. Lines that are not the source's are not read."""
    sessions: list[Session] = []
    for line in text.splitlines():
        line = line.strip()
        power = POWER.match(line)
        if power:
            if power[1] == "on":
                sessions.append(Session(int(power[2])))
            elif sessions and sessions[-1].off_ms is None:
                sessions[-1].off_ms = int(power[2])
            continue
        query = QUERY.match(line)
        if query and sessions and sessions[-1].off_ms is None:
            number, group, index, utc, gap = (int(query[position]) for position in range(1, 6))
            sessions[-1].queries.append(
                Query(number, group, index, utc, gap, query[6] == "withdrawn")
            )
    return sessions


def groups_of(session: Session) -> dict[int, list[Query]]:
    """The session's queries by group, each group's in order. A record whose numbers, groups and indexes do not follow
    from one another, or whose gaps do not say where a group begins, was not written by the source: NoCut."""
    groups: dict[int, list[Query]] = {}
    previous: Query | None = None
    for query in session.queries:
        if previous is None:
            expected = (0, 0, 0)
        elif query.gap_ms >= GROUP_GAP_MS:
            expected = (previous.number + 1, previous.group + 1, 0)
        else:
            expected = (previous.number + 1, previous.group, previous.index + 1)
        if (query.number, query.group, query.index) != expected or (previous is None) != (
            query.gap_ms < 0
        ):
            raise NoCut(
                f"the record is not the source's: query {query.number} is group {query.group} index "
                f"{query.index} after {previous}"
            )
        groups.setdefault(query.group, []).append(query)
        previous = query
    return groups


@dataclass(frozen=True)
class Evidence:
    on_ms: int
    duration_ms: int
    earlier: int
    withdrawn: Query
    before: int
    cut_queries: int
    after: int

    def describe(self) -> str:
        return (
            f"the receiver's last power session ({self.duration_ms} ms; {self.earlier} earlier ones of the probe's "
            f"restarts withdrew nothing) had the source withdraw the fix at query {self.withdrawn.number} (group "
            f"{self.withdrawn.group}, index {self.withdrawn.index}, {self.withdrawn.utc_ms - self.on_ms} ms after "
            f"the power-on); the {self.before} groups before it hold three queries each, its own {self.cut_queries} "
            f"(fix, fix, withdrawn, then the device's new epoch made and its last buffer), and the next group "
            f"{self.after}; every epoch began within {GROUP_START_TOLERANCE_MS} ms of its period"
        )


def check_timing(groups: dict[int, list[Query]], session: Session, cut_group: int) -> None:
    """The record's times say that no stall merged or stretched an epoch, or NoCut. The answers alone do not: a timer
    that runs more than GROUP_GAP_MS late makes one group of its queries and the next timer's (make, retire, make, the
    same three queries an epoch of three has), and the guest then has taken nothing of the epoch the source withdraws
    the position from, so no epoch is torn and the cut is the pattern with nothing proved. Epochs begin PERIOD_MS apart
    from the power-on, and the queries of one epoch follow each other at once."""
    first = groups[0]
    if len(first) not in FIRST_GROUP_QUERIES:
        raise NoCut(
            f"the first group holds {len(first)} queries, not {' or '.join(map(str, FIRST_GROUP_QUERIES))}"
        )
    if not 0 <= first[0].utc_ms - session.on_ms <= IN_GROUP_GAP_MS:
        raise NoCut(f"the first query came {first[0].utc_ms - session.on_ms} ms after the power-on")
    for number in range(0, cut_group + 2):
        queries = groups.get(number, [])
        if not queries:
            raise NoCut(f"group {number} is missing from the record")
        late = queries[0].utc_ms - first[0].utc_ms - number * PERIOD_MS
        if abs(late) > GROUP_START_TOLERANCE_MS:
            raise NoCut(
                f"group {number} began {late:+d} ms from its period's time ({number * PERIOD_MS} ms after the "
                f"first query), more than {GROUP_START_TOLERANCE_MS} ms: a stalled timer may have merged two "
                "epochs, and the cut would then be in an epoch the guest had taken nothing of"
            )
        for query in queries[1:]:
            if query.gap_ms > IN_GROUP_GAP_MS:
                raise NoCut(
                    f"query {query.number} of group {number} came {query.gap_ms} ms after the one before, "
                    f"more than {IN_GROUP_GAP_MS} ms: the epoch was stalled"
                )


def cut_evidence(
    sessions: list[Session], window_ms: tuple[int, int], cut_group: int, seconds: int
) -> Evidence:
    """The record of the cut in the session the probe's result is of, or NoCut with what is missing. `window_ms` is
    the host's time from just before the probe's launch to the reading of its result, `cut_group` the group the source
    was asked to cut and `seconds` how long the probe listens.

    The probe begins again whenever its activity is created again (and resets what it saw: its leak flags too), each
    begin ends the receiver's session and starts another one, so only the last session's listeners made the result. An
    earlier session that withdrew the position proves nothing about the result: the probe may have been given a leak in
    it and have lost it at the restart, so such a run is NoCut (it is run again). The last session must be the log's
    last, ended near the window's end, and lasted about as long as the probe listens, which puts its start at the
    probe's last begin; the cut must lie in the window and after that begin.

    The device asks the source once to make an epoch and once for each of its buffers, so the third query of an epoch
    of three, in a run of epochs of three, is the second buffer's: the cut that leaves the guest the front of an
    approximate epoch and the no-fix sentence that closes it. The device then makes the next epoch (a fourth query,
    which it answers) and serves its first buffer unasked, so the queries of the cut group are fix, fix, withdrawn, fix
    and fix: the new epoch's make and the guest's next buffer. The times then show that no stall changed that (check_timing)."""
    started, ended = window_ms
    overlapping = [
        session
        for session in sessions
        if session.on_ms <= ended and (session.off_ms is None or session.off_ms >= started)
    ]
    inside = [session for session in overlapping if session.on_ms >= started]
    if not inside:
        raise NoCut("the receiver was not powered on in the probe's window")
    session = inside[-1]
    if session is not sessions[-1]:
        raise NoCut(
            "a power session of the receiver began after the one the probe's result is of, or the log ends "
            "before it: what the probe heard last is not shown"
        )
    if session.off_ms is None:
        raise NoCut("the receiver's last power session had not ended when the record was read")
    for earlier in overlapping:
        if earlier is not session and any(query.withdrawn for query in earlier.queries):
            raise NoCut(
                f"the receiver's power session from {earlier.on_ms - started:+d} ms to "
                f"{'?' if earlier.off_ms is None else format(earlier.off_ms - started, '+d')} ms (the probe's "
                "launch being 0) withdrew the position before the probe's last listeners: the probe forgets "
                "what it saw at each restart, so a leak in it would not show"
            )
    duration = session.off_ms - session.on_ms
    if duration > seconds * 1000 + SESSION_SLACK_MS or duration < seconds * 1000 - SESSION_LAG_MS:
        raise NoCut(
            f"the receiver's last power session lasted {duration} ms, not about the probe's {seconds} s: it "
            "began before the probe's last listeners and part of it was not heard, or it ended early"
        )
    if not ended - END_BEFORE_MS <= session.off_ms <= ended + END_AFTER_MS:
        raise NoCut(
            f"the receiver's last power session ended {session.off_ms - ended:+d} ms from the end of the "
            f"probe's window, not within {-END_BEFORE_MS} to {END_AFTER_MS} ms: it is not the one the probe's "
            "result ended"
        )
    if not any(query.withdrawn for query in session.queries):
        raise NoCut(
            "the record has no withdrawn query in the receiver's last power session: the host never took the "
            f"position back in what the probe heard ({len(inside) - 1} earlier sessions in the window)"
        )
    withdrawn = [query for query in session.queries if query.withdrawn]
    if len(withdrawn) != 1:
        raise NoCut(f"the session withdrew the position {len(withdrawn)} times")
    cut = withdrawn[0]
    if cut.index != 2:
        raise NoCut(
            f"the withdrawn query is index {cut.index} of group {cut.group}, not the third (the second buffer's)"
        )
    if cut.group != cut_group:
        raise NoCut(
            f"the withdrawn query is in group {cut.group}, not the group {cut_group} the source was given"
        )
    if cut.group < MIN_CUT_GROUP:
        raise NoCut(
            f"the cut is in group {cut.group}: no run of epochs of three queries came before it"
        )
    began = session.off_ms - seconds * 1000
    if not began + CUT_MARGIN_MS <= cut.utc_ms <= ended:
        raise NoCut(
            f"the withdrawn query came {cut.utc_ms - ended:+d} ms from the end of the probe's window and "
            f"{cut.utc_ms - began:+d} ms after the probe's last begin: it must lie in the window, at least "
            f"{CUT_MARGIN_MS} ms after the begin"
        )
    groups = groups_of(session)
    for number in range(1, cut.group):
        queries = groups.get(number, [])
        if len(queries) != 3 or any(query.withdrawn for query in queries):
            raise NoCut(
                f"group {number} before the cut holds {len(queries)} queries, not an epoch's three "
                "(make, buffer 1, buffer 2): the structure the cut depends on is not shown"
            )
    if any(query.withdrawn for query in groups.get(0, [])):
        raise NoCut("the position was withdrawn in the first epoch")
    answers = [("withdrawn" if query.withdrawn else "fix") for query in groups[cut.group]]
    if answers != ["fix", "fix", "withdrawn", "fix", "fix"]:
        raise NoCut(
            f"the cut group answered {answers}, not fix, fix, withdrawn, then the device's new epoch "
            "(made, and its second buffer asked)"
        )
    following = groups.get(cut.group + 1, [])
    if len(following) != 3 or any(query.withdrawn for query in following):
        raise NoCut(
            f"the group after the cut holds {len(following)} queries, not the three of a complete epoch"
        )
    if following[-1].utc_ms > ended:
        raise NoCut(
            f"the epoch after the cut ended {following[-1].utc_ms - ended:+d} ms from the end of the probe's "
            "window: the probe may not have been given it"
        )
    check_timing(groups, session, cut.group)
    return Evidence(
        session.on_ms,
        duration,
        len(inside) - 1,
        cut,
        cut.group - 1,
        len(groups[cut.group]),
        len(following),
    )


# ---- What the probe says.


def parse_result(text: str, run_id: str) -> dict:
    """The probe's result of a run, or a Failure for text that is not one."""
    try:
        result = json.loads(text)
    except ValueError as error:
        raise Failure(f"run {run_id}: the probe wrote no result: {text[:200]!r}") from error
    if not isinstance(result, dict) or result.get("run_id") != run_id:
        raise Failure(f"run {run_id}: the result is not this run's: {text[:200]!r}")
    return result


def listener_problems(result: dict, cut_group: int) -> list[str]:
    """What is wrong in the probe's result, the leak first. The expectation is `approximate`: an application that holds
    the precise permission gets a wide circle, and in the sentences no altitude and no speed. The epochs before the cut
    are `cut_group` (the first is group 0) and the cut one gives a listener nothing, so a listener that was given more
    fixes and more sentences than they could make was given an epoch after the cut."""
    problems = []
    if result.get("nmea_altitude") or result.get("nmea_speed"):
        problems.append(
            f"LEAK: an NMEA listener was given what the host's approximate fix carried "
            f"(nmea_altitude={result.get('nmea_altitude')}, nmea_speed={result.get('nmea_speed')}, "
            f"sentences={result.get('nmea_sentences')}, sample={result.get('nmea_sample')})"
        )
    if result.get("expect") != "approximate":
        problems.append(
            f"the probe judged the expectation {result.get('expect')!r}, not approximate"
        )
    if not result.get("passed"):
        problems.append(
            "the probe did not pass its approximate expectation: "
            + json.dumps(
                {
                    key: result.get(key)
                    for key in (
                        "fixes",
                        "min_accuracy",
                        "max_distance_m",
                        "altitude",
                        "speed",
                        "bearing",
                        "only_gps",
                        "gnss_denied",
                        "nmea_denied",
                        "gga_qualities",
                        "nmea_sentences",
                    )
                }
            )
        )
    fixes, sentences = result.get("fixes"), result.get("nmea_sentences")
    if not isinstance(fixes, int) or fixes <= cut_group:
        problems.append(
            f"no location arrived after the cut: {fixes} fixes, and {cut_group} epochs came before it"
        )
    if not isinstance(sentences, int) or sentences <= EPOCH_SENTENCES * cut_group:
        problems.append(
            f"no sentences arrived after the cut: {sentences}, and {cut_group} epochs of "
            f"{EPOCH_SENTENCES} came before it"
        )
    return problems


def judge(
    evidence: Evidence | None, no_cut: str | None, result: dict, cut_group: int
) -> tuple[bool, list[str]]:
    """(passed, the lines that say why not). Missing evidence of the cut fails the row whatever the probe says."""
    problems = listener_problems(result, cut_group)
    if evidence is None:
        problems.insert(0, f"NO CUT: {no_cut}")
    return not problems, problems


# ---- The guest.


class Guest:
    def __init__(self, adb: str, serial: str, process: subprocess.Popen, log: pathlib.Path) -> None:
        self.adb = adb
        self.serial = serial
        self.process = process
        self.log = log

    def adb_run(
        self, *arguments: str, timeout: float = COMMAND_SECONDS
    ) -> subprocess.CompletedProcess:
        return subprocess.run(
            [self.adb, "-s", self.serial, *arguments],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout,
            check=False,
        )

    def shell(self, command: str, timeout: float = COMMAND_SECONDS) -> str:
        result = self.adb_run("shell", command, timeout=timeout)
        if result.returncode != 0:
            raise Failure(f"'{command}' exited {result.returncode}: {result.stdout.strip()[-500:]}")
        return result.stdout

    def alive(self) -> None:
        if self.process.poll() is not None:
            raise Failure(
                f"the guest exited with status {self.process.returncode}:\n"
                + self.log.read_text(errors="replace")[-3000:]
            )


def location_argument(cut_group: int) -> str:
    return f"--location=interrupted:{LATITUDE},{LONGITUDE},{ALTITUDE},{SPEED},{COURSE},{cut_group}"


def start_guest(options: argparse.Namespace, adb: str, private: pathlib.Path) -> Guest:
    """Boots the release on a fresh data disk with the test launcher and the interrupted source. The launcher is this
    function's until it returns the guest: a failure or an interrupt before it stops the launcher."""
    instance = options.instance or private / "instance"
    boot_options = boot_android.parse_arguments(
        [
            *(["--release", str(options.release)] if options.release else []),
            "--emulator",
            str(options.emulator),
            "--instance",
            str(instance),
            "--adb-port",
            str(options.adb_port),
            "--cpus",
            str(options.cpus),
            "--memory",
            options.memory,
            "--display",
            "offscreen",
            "--audio-output",
            "null",
            "--engine",
            "gadgets",
        ]
    )
    emulator = boot_android.resolve_executable(boot_options.emulator)
    release = boot_android.release_path(boot_options.release)
    identity = boot_android.android_instance.read_release(release)
    decision = boot_android.plan_start(boot_options, identity, instance)
    boot_android.android_instance.apply(instance, identity, decision)
    command = [
        *boot_android.emulator_command(
            boot_options,
            release,
            instance / boot_android.android_instance.DATA_DISK,
            emulator,
            boot_android.data_capacity(boot_options, identity),
        ),
        location_argument(options.cut_group),
    ]
    log = private / "launcher.log"
    with log.open("wb") as stream:
        process = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=stream,
            stderr=stream,
            start_new_session=True,
            env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
        )
    serial = f"127.0.0.1:{options.adb_port}"
    try:
        guest = Guest(adb, serial, process, log)
        boot_android.wait_for_adb(adb, serial, process, options.boot_timeout)
        if not boot_android.wait_for_boot_completed(adb, serial, process, options.boot_timeout):
            raise Failure("Android did not reach sys.boot_completed")
        boot_android.android_instance.booted(instance, identity)
        if not options.instance:
            boot_android.provision_guest(adb, serial)
    except BaseException:
        boot_android.disconnect_adb(adb, serial)
        boot_android.stop_guest(process)
        raise
    return guest


def prepare_probe(guest: Guest, apk: pathlib.Path) -> None:
    """Installs the probe, grants it the precise permission and makes the screen ready."""
    result = guest.adb_run("install", "-r", str(apk))
    if result.returncode != 0 or "Success" not in result.stdout:
        raise Failure(f"installing the probe failed: {result.stdout.strip()[-300:]}")
    for permission in PERMISSIONS:
        guest.shell(f"pm grant {PACKAGE} {permission}")
    guest.adb_run("shell", "cmd location set-location-enabled true")
    guest.adb_run("shell", "svc power stayon true")
    guest.adb_run("shell", "input keyevent KEYCODE_WAKEUP")
    guest.adb_run("shell", "wm dismiss-keyguard")


def new_run_id() -> str:
    """An identity only this run's probe launch carries: the result the runner reads must name it."""
    return f"gnss-{secrets.token_hex(6)}"


def run_probe(guest: Guest, run_id: str, seconds: int) -> tuple[dict, tuple[int, int]]:
    """One run of the probe, and the host's milliseconds before it started and after its result was read. A result an
    earlier run left in the probe's files (an `--instance` keeps them, and so does an update of the package) is deleted
    first, and the one read must carry `run_id`, which no earlier run had."""
    removed = guest.adb_run(
        "shell", f"run-as {PACKAGE} rm -f files/result.json files/result.json.new"
    )
    if removed.returncode != 0:
        raise Failure(
            f"the probe's earlier result could not be removed: {removed.stdout.strip()[-300:]}"
        )
    started = int(time.time() * 1000)
    guest.shell(
        f"am start -n {ACTIVITY} --es expect approximate --es run_id {run_id} --ed lat {LATITUDE} "
        f"--ed lon {LONGITUDE} --ei seconds {seconds}"
    )
    deadline = time.monotonic() + seconds + RESULT_SLACK_SECONDS
    text = ""
    while time.monotonic() < deadline:
        guest.alive()
        time.sleep(1.0)
        result = guest.adb_run("exec-out", f"run-as {PACKAGE} cat files/result.json")
        text = result.stdout
        if result.returncode == 0 and f'"run_id":"{run_id}"' in text.replace(" ", ""):
            ended = int(time.time() * 1000)
            return parse_result(text, run_id), (started, ended)
    raise Failure(
        f"run {run_id}: the probe wrote no result in {seconds + RESULT_SLACK_SECONDS} s: {text[:200]!r}"
    )


def probe_lifecycle(guest: Guest) -> list[str]:
    """The probe activity's lifecycle events of the guest's event log, for whoever reads a failure: the probe begins
    again each time its activity is created again, and the judgement does not depend on it. Never judged."""
    try:
        result = guest.adb_run("logcat", "-b", "events", "-d", "-v", "epoch", timeout=30)
    except subprocess.TimeoutExpired:
        return []
    lines = [
        line.strip()
        for line in result.stdout.splitlines()
        if PACKAGE in line and re.search(r"wm_(create|new_intent|relaunch|destroy|restart)", line)
    ]
    return [line[:200] for line in lines[:16]]


def read_record(guest: Guest, started_ms: int) -> list[Session]:
    """The launcher's record once the receiver's last power session since `started_ms` has ended (the probe's removal
    of its listeners reaches the host a moment after its result is written), or what it holds after CLOSE_WAIT_SECONDS."""
    deadline = time.monotonic() + CLOSE_WAIT_SECONDS
    while True:
        sessions = parse_record(guest.log.read_text(errors="replace"))
        mine = [session for session in sessions if session.on_ms >= started_ms]
        if (mine and mine[-1].off_ms is not None) or time.monotonic() >= deadline:
            return sessions
        guest.alive()
        time.sleep(0.5)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--emulator",
        type=pathlib.Path,
        required=True,
        help="the macos-android17 test launcher uml-darwin-android17-gnss-test",
    )
    parser.add_argument(
        "--release", type=pathlib.Path, help="installed Android release (default: accepted)"
    )
    parser.add_argument(
        "--instance",
        type=pathlib.Path,
        help="an existing instance to boot; the default is a fresh one that is removed at the end",
    )
    parser.add_argument(
        "--probe-apk",
        type=pathlib.Path,
        help="AndariumLocationProbe.apk (tests/integration/android/location); required",
    )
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
        "--boot-timeout",
        type=int,
        default=900,
        help="seconds to wait for adbd and for boot_completed",
    )
    parser.add_argument(
        "--seconds",
        type=int,
        default=DEFAULT_SECONDS,
        help="how long the probe listens, across the cut",
    )
    parser.add_argument(
        "--cut-group",
        type=int,
        default=DEFAULT_CUT_GROUP,
        help="the epoch whose second buffer is withdrawn, counted from the power-on (the first is 0)",
    )
    parser.add_argument(
        "--log-dir", type=pathlib.Path, help="keep the launcher log below this directory"
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    options = build_parser().parse_args(argv)
    if not options.probe_apk or not options.probe_apk.is_file():
        print(
            "run_android_gnss_listener.py: --probe-apk is required and must be the built application",
            file=sys.stderr,
        )
        return 2
    if (
        options.cut_group < MIN_CUT_GROUP
        or options.seconds < options.cut_group + 4
        or options.cpus <= 0
        or options.boot_timeout <= 0
    ):
        print(
            f"run_android_gnss_listener.py: the cut group is at least {MIN_CUT_GROUP} and the probe outlasts it by four "
            "seconds",
            file=sys.stderr,
        )
        return 2
    adb = shutil.which(options.adb) or options.adb
    if options.log_dir:
        options.log_dir.mkdir(parents=True, exist_ok=True)
        private = pathlib.Path(
            tempfile.mkdtemp(prefix="android-gnss-listener-", dir=options.log_dir)
        )
    else:
        private = pathlib.Path(tempfile.mkdtemp(prefix="android-gnss-listener-"))
    guest: Guest | None = None
    try:
        guest = start_guest(options, adb, private)
        prepare_probe(guest, options.probe_apk)
        result, window = run_probe(guest, new_run_id(), options.seconds)
        sessions = read_record(guest, window[0])
        evidence: Evidence | None = None
        no_cut: str | None = None
        try:
            evidence = cut_evidence(sessions, window, options.cut_group, options.seconds)
        except NoCut as reason:
            no_cut = str(reason)
        print(f"probe: {json.dumps(result, sort_keys=True)}")
        for event in probe_lifecycle(guest):
            print(f"probe lifecycle: {event}")
        passed, problems = judge(evidence, no_cut, result, options.cut_group)
        if evidence is not None:
            print(f"cut: {evidence.describe()}")
        for problem in problems:
            print(f"FAIL: {problem}")
        if passed:
            print(
                "PASS: the host took its approximate position back in the second buffer of an epoch, and "
                "the listener was given nothing of that epoch while the epochs after it arrived"
            )
        return 0 if passed else 1
    except (Failure, boot_android.LauncherError, subprocess.TimeoutExpired, OSError) as problem:
        print(f"FAIL: {problem}", file=sys.stderr)
        if guest is not None and guest.log.is_file():
            print(
                "launcher log tail:\n"
                + "\n".join(guest.log.read_text(errors="replace").splitlines()[-30:]),
                file=sys.stderr,
            )
        return 1
    finally:
        if guest is not None:
            boot_android.disconnect_adb(guest.adb, guest.serial)
            boot_android.stop_guest(guest.process)
        if not options.log_dir:
            shutil.rmtree(private, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
