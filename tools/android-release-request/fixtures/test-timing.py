# SPDX-License-Identifier: GPL-2.0-or-later
"""Deterministic publication and manager transitions at a watch boundary."""

import argparse
import io
import sys
import tempfile
from contextlib import redirect_stdout
from importlib import import_module
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

KIT = Path(sys.argv[1]).resolve()
sys.path.insert(0, str(KIT / "requests/unit-kit"))
H = import_module("unit")
sys.path.insert(0, str(KIT / "host"))
D = import_module("driver")

INV, OTHER, TOKEN, BOOT, ARGS = "1" * 32, "2" * 32, "3" * 32, "4" * 16, "5" * 64
FINAL = f"inv={INV} result=success main=exited/0 rc=0 end\n"
TIMEOUT = f"inv={INV} result=timeout main=killed/15 rc=1 end\n"
FP = "shared=equal step=valid\n"


class Timeline:
    def __init__(self, path, step, gap):
        self.host = H.Host(path, TOKEN)
        self.host.parents()
        H.D1(self.host.run)
        H.D1(self.host.run / "probe")
        H.D1(self.host.run / "logs")
        self.step = step
        self.unit = H.unit_name(step, self.host.probe_close_token if step == "probe3" else TOKEN)
        self.now = 100.0
        self.gap = gap
        self.events = []
        self.after_read = {}
        self.after_list = None
        self.state = None
        self.result = "success"
        self.inv = INV
        self.load = "loaded"
        self.queued = False
        self.polls = []
        self.job = D.Job.__new__(D.Job)
        self.job.t = SimpleNamespace(work=self.host.work, login={"uid": self.host.runtime.name})
        self.job.T, self.job.boot = TOKEN, BOOT
        self.job.check_abort = lambda: None
        self.job.fact = lambda *_: None
        self.job.begin = lambda *_: ARGS

    def write(self, filename, value):
        H.D2(self.host.run / filename, value.encode())

    def later(self, action):
        due = self.now + self.gap * (len(self.events) + 1)
        self.events.append((due, action))

    def advance(self, elapsed):
        until = self.now + elapsed
        while self.events and self.events[0][0] <= until:
            self.now, action = self.events.pop(0)
            action()
        self.now = until

    def elapsed(self):
        return self.now

    def read(self, path, *args):
        try:
            return self.read_record(path, *args)
        finally:
            if action := self.after_read.pop(path, None):
                action()

    def manager(self, method, *args):
        if method == "list-units":
            reply = f"{self.unit} loaded {self.state} fixture\n" if self.state else ""
            if self.after_list:
                action, self.after_list = self.after_list, None
                action()
            return reply
        if method == "list-jobs":
            return f"1 {self.unit} start waiting\n" if self.queued else ""
        assert method == "show"
        values = {
            "LoadState": self.load,
            "ActiveState": self.state or "inactive",
            "InvocationID": self.inv,
            "Result": self.result,
        }
        return "".join(
            f"{key}={value}\n"
            for word in args[1:]
            if (value := values[key := word[11:]]) is not None
        )

    def claim(self):
        raw = (
            f"closed inv={INV}\n"
            if self.step == "probe3"
            else f"started {INV} {self.host.cgroup_name(self.step)} args={ARGS}\n"
        )
        self.write(f"claim.{self.step}", raw)

    def fingerprint(self):
        self.write(f"probe/fp.{self.step}", FP)

    def ready(self):
        self.write(
            f"{self.step}.ready",
            f"inv={INV} fifo=1:2 keys=1:3 manifest={ARGS} fingerprint=equal preflight=pass\n",
        )

    def final(self):
        self.write(f"final.{self.step}", TIMEOUT if self.step == "probe2" else FINAL)

    def through(self, filename):
        self.after_read[self.host.run / filename] = lambda: self.advance(
            self.gap * len(self.events)
        )

    def run(self, old=False):
        self.read_record = H.file_bytes

        def watch(verb, step, **_kwargs):
            assert verb == "watch" and step == self.step
            self.polls.append(self.now)
            if old:
                return H.canonical(previous_watch(self))
            with redirect_stdout(io.StringIO()) as out:
                H.watch(self.host, step)
            return out.getvalue()

        with (
            patch.object(H, "boot", return_value=BOOT),
            patch.object(H, "systemctl", self.manager),
            patch.object(self.host, "empty", side_effect=lambda _: self.state != "active"),
            patch.object(H, "file_bytes", self.read),
            patch.object(D.time, "monotonic", self.elapsed),
            patch.object(D.time, "sleep", self.advance),
            patch.object(self.job, "remote", watch, create=True),
        ):
            if self.step == "sign":
                if old:
                    previous_sign_ready(self.job)
                else:
                    assert self.job.sign_ready(self.step, ARGS, ARGS)["inv"] == INV
            elif old:
                result = self.job.poll(
                    self.step,
                    lambda d: d["idle"] and (d["result"] is not None or d["claim"] is not None),
                )
                expected = ("timeout", "killed/15", False) if self.step == "probe2" else ()
                self.job.validate_unit(result, self.step, ARGS, *expected)
            elif self.step == "probe2":
                self.job.P4()
            else:
                self.job.unit_gate(self.step, ARGS, deadline=self.now + 45)


def previous_watch(model):
    """The earlier read order and list/show split, with the same event schedule."""

    def maybe(name):
        try:
            return H.read(model.host.run / name)
        except FileNotFoundError:
            return None

    host, step, unit = model.host, model.step, model.unit
    owner = H.Host(host.work, host.probe_close_token) if step == "probe3" else host
    active = owner.units().get(unit)
    live = H.show(unit, "InvocationID", "Result") if active else None
    return {
        "boot": BOOT,
        "claim": maybe(f"claim.{step}"),
        "result": maybe(f"final.{step}"),
        "fp": maybe(f"probe/fp.{step}"),
        "ready": maybe(f"{step}.ready"),
        "active": active,
        "live": live,
        "payload": False,
        "idle": host.idle([unit, H.unit_name(step, TOKEN, True)]),
    }


def previous_sign_ready(job):
    reply = job.poll("sign", lambda d: d["ready"] is not None or d["result"] is not None)
    inv = H.U1(reply["claim"] or "", ARGS, job.helper.cgroup_name("sign"))
    H.U4(reply["fp"])
    H.require(
        reply["active"] == "active" and reply["live"]["InvocationID"] == inv,
        "sign invocation inactive",
    )


def refuses(fn, reason):
    try:
        fn()
    except H.Refusal as error:
        assert str(error) == reason, (str(error), reason)
    else:
        raise AssertionError(f"accepted {reason}")


def step_timing(model, case):
    if case == "claim":
        model.state = "active"
        for action in (model.claim, model.fingerprint, model.ready):
            model.later(action)
        model.through("claim.sign")
    elif case == "fingerprint":
        model.state = "active"
        model.claim()
        model.later(model.fingerprint)
        model.later(model.ready)
        model.through("probe/fp.sign")
    elif case == "ready":
        model.state = "activating"
        model.claim()
        model.fingerprint()
        model.later(lambda: setattr(model, "state", "active"))
        model.later(model.ready)
        model.after_list = lambda: model.advance(2 * model.gap)
    elif case == "outcome":
        model.state = "active"
        model.claim()
        model.fingerprint()
        model.later(lambda: model.write("outcome.probe2", "ok\n"))
        model.later(lambda: setattr(model, "state", None))
        model.later(model.final)
        model.through("final.probe2")
    elif case == "final":
        model.claim()
        model.later(model.final)
    elif case == "collected":
        model.claim()
        model.final()
        model.state, model.load, model.inv = "inactive", "not-found", "0" * 32


def heartbeat_gap(root):
    model = Timeline(root, "probe2", 1.0)
    path = model.host.run / "probe/probe2.heartbeat"
    H.write_heartbeat(path, b"100.0\n")
    old_sample = H.heartbeat_sample(model.host)
    replace = H.os.replace

    def observe(verb):
        out = io.StringIO()
        with redirect_stdout(out):
            H.invoke(model.host, verb, [])
        return out.getvalue().encode()

    def pending(*args, **kwargs):
        assert H.heartbeat_sample(model.host) == old_sample
        replace(*args, **kwargs)

    with patch.object(model.job, "remote", observe, create=True):
        with patch.object(H.os, "replace", side_effect=SystemExit):
            # Termination at the publication boundary leaves a complete old sample.
            try:
                H.write_heartbeat(path, b"100.1\n")
            except SystemExit:
                pass
        with patch.object(H.time, "sleep", return_value=None):
            model.job.P5()
        (path.parent / ("." + path.name)).unlink()
        with patch.object(H.os, "replace", side_effect=pending):
            H.write_heartbeat(path, b"100.1\n")
    assert H.heartbeat_sample(model.host) != old_sample
    try:
        # Legacy write_text opens the published name with O_TRUNC. A manager
        # kill here can leave the same empty sample at both reads.
        with path.open("wb"):
            H.heartbeat_sample(model.host)
    except H.Refusal as error:
        assert str(error) == "invalid probe heartbeat"
        assert H.digest(path.read_bytes()) == H.digest(b"")
    else:
        raise AssertionError("accepted truncated heartbeat")


def numbered_controls(root, gap):
    for manager in ([], {"InvocationID": INV, "Result": "success", "Extra": ""}):
        refuses(lambda manager=manager: H.U2(FINAL, INV, manager), "U2 manager")

    def closed(control):
        model = Timeline(root / control, "probe3", gap)
        if control != "start-refused":
            model.claim()
        if control == "start-refused":
            model.write("final.probe3", "start-refused rc=1 end\n")
        elif control == "wrong-claim":
            model.write("final.probe3", FINAL.replace(INV, OTHER))
        elif control != "missing-final":
            model.final()
        if control == "payload":
            model.write("logs/probe3.out", "unexpected payload\n")
        if control in ("manager-conflict", "manager-incomplete", "manager-missing-invocation"):
            model.state = "inactive"
            model.inv = OTHER if control == "manager-conflict" else "0" * 32
        if control == "manager-missing-invocation":
            model.inv = None
            model.later(lambda: setattr(model, "state", None))
        if control == "manager-conflict-before-idle":
            model.state, model.inv, model.result = "deactivating", OTHER, ""
            model.later(lambda: setattr(model, "state", None))
        if control == "queued-derived":
            model.queued = True
            model.later(lambda: setattr(model, "queued", False))
        return model

    for name, label in (
        ("missing-final", "bound"),
        ("wrong-claim", "U2"),
        ("start-refused", "U2"),
        ("payload", "U4"),
        ("manager-conflict", "U2"),
        ("manager-conflict-before-idle", "U2"),
        ("manager-incomplete", "bound"),
    ):
        (root / name).mkdir()
        refuses(closed(name).run, label)
    for name in ("queued-derived", "manager-missing-invocation"):
        (root / name).mkdir()
        pending = closed(name)
        pending.run()
        assert len(pending.polls) >= 2
    (root / "stale-ready").mkdir()
    stale = Timeline(root / "stale-ready", "sign", gap)
    stale.state = "active"
    stale.claim()
    stale.fingerprint()
    stale.ready()
    stale.final()
    stale.run(old=True)
    refuses(stale.run, "sign ended before transfer")
    (root / "missing-outcome").mkdir()
    missing = Timeline(root / "missing-outcome", "probe2", gap)
    missing.claim()
    missing.fingerprint()
    missing.final()
    refuses(missing.run, "P4 payload outcome")
    print(
        "PASS r4k missing and conflicting terminal evidence, true start refusal, closed payload, "
        "derived pending job, ended signer and missing outcome"
    )


def cleanup_observations(root, gap):
    model = Timeline(root, "sign", gap)
    host = model.host
    host.runtime = root / "runtime"
    host.runtime.mkdir()
    runtime = host.runtime / f"r38-sign-{TOKEN}"
    runtime.mkdir()
    model.later(runtime.rmdir)
    with (
        patch.object(H.time, "monotonic", model.elapsed),
        patch.object(H.time, "sleep", model.advance),
    ):
        H.G4(host)
        assert not runtime.exists()
        model.queued = True
        model.later(lambda: setattr(model, "queued", False))
        with patch.object(host, "idle", side_effect=lambda _: not model.queued):
            H.G3(host)
        assert not model.queued
    with (
        patch.object(host, "empty", return_value=True),
        patch.object(host, "idle", side_effect=OSError),
    ):
        assert host.key_fields()["signer ended"] == "unknown"
    print(
        "PASS r4k G3 and G4 wait for teardown, unreadable manager state never certifies key units ended"
    )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("kit", type=Path)
    parser.add_argument("--gap", type=float, default=3.0)
    args = parser.parse_args()
    if not 0 < args.gap < 10:
        parser.error("--gap must be between zero and ten seconds")
    with tempfile.TemporaryDirectory(dir=KIT.parent, prefix="release-timing-") as scratch:
        root = Path(scratch)
        for name, step, old_error in (
            ("claim", "sign", "invalid started claim"),
            ("fingerprint", "sign", "U4"),
            ("ready", "sign", "sign invocation inactive"),
            ("outcome", "probe2", "U2"),
            ("final", "probe3", "U2"),
            ("collected", "probe3", "U2"),
        ):
            for old in (True, False):
                work = root / f"{name}-{old}"
                work.mkdir()
                timeline = Timeline(work, step, args.gap)
                step_timing(timeline, name)
                if old:
                    refuses(lambda timeline=timeline: timeline.run(old=True), old_error)
                else:
                    timeline.run()
                    assert len(timeline.polls) >= (1 if name == "collected" else 2)
            print(f"PASS r4k {name}: legacy timing control fails and production passes")
        for name in ("heartbeat", "controls", "cleanup"):
            (root / name).mkdir()
        heartbeat_gap(root / "heartbeat")
        print("PASS r4k heartbeat: legacy truncated-write control fails and production passes")
        numbered_controls(root / "controls", args.gap)
        cleanup_observations(root / "cleanup", args.gap)
    print("PASS r4k timing gaps 7/7: legacy fails, production passes")


if __name__ == "__main__":
    main()
