# SPDX-License-Identifier: GPL-2.0-or-later
"""Design r4 offline checks and explicit negative controls. No transport."""

import base64
import concurrent.futures
import inspect
import io
import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import tarfile
import tempfile
import textwrap
import threading
import time
import zipfile
from contextlib import contextmanager, redirect_stdout
from importlib import import_module
from pathlib import Path
from types import FunctionType, SimpleNamespace
from unittest.mock import patch

kit = Path(sys.argv[1])
sys.path.insert(0, str(kit / "host"))

D = import_module("driver")

H = D.H
L = D.import_file("lock", kit / "host/local-lock.py")
R = D.import_file("reserve", kit / "host/reserve-number.py")
K = D.import_file("archive", kit / "host/key-archive.py")
F = D.import_file("fixture_signing", Path(__file__).with_name("signing.py"))
T = "a" * 32
INV = "b" * 32
A = "c" * 64
ID = D.PIN["RELEASE_ID"]
OWNER = f"release {ID} {T}"


def denied(action):
    try:
        action()
    except (H.Refusal, OSError, ValueError, SystemExit, KeyError):
        return
    raise AssertionError("action accepted")


def passed(action):
    try:
        action()
    except (H.Refusal, OSError, ValueError, SystemExit):
        raise AssertionError("healthy action refused") from None


def variant(function, *changes):
    source = textwrap.dedent(inspect.getsource(function))
    for before, after in changes:
        assert source.count(before) == 1, before
        source = source.replace(before, after)
    namespace = dict(function.__globals__)
    exec(compile(source, inspect.getfile(function), "exec"), namespace)
    edited = namespace[function.__name__]
    return FunctionType(edited.__code__, function.__globals__, edited.__name__, edited.__defaults__)


def compare(name, readout, good, mutation, note):
    assert readout() == good
    with mutation:
        assert readout() != good, "negative control passed"
    print(f"PASS {name} scoped check; negative control FAIL ({note})", flush=True)


@contextmanager
def fixture():
    with tempfile.TemporaryDirectory(dir=kit.parent, prefix="r4-fixture.") as temporary:
        yield Path(temporary).resolve()


def state(path):
    return {
        "token": path.name,
        "state": "PROBE",
        "sub": "admitted",
        "mode": "release",
        "since": "fixture",
        "boot": "-",
    }


def X1():
    with fixture() as root:
        run = root / T
        H.D1(run)
        D.state_write(run, state(run))
        H.D2(run / "run.lock", b"")
        H.D2(run / "advance.lock", b"")

        def snapshot():
            return {p.name: p.read_bytes() for p in run.iterdir() if p.name != "abort-request"}

        before = snapshot()

        def observe_abort():
            with (
                patch.object(D, "RUNS", root),
                patch.object(D, "restore_job", return_value=None),
                patch.object(D, "status", return_value=5),
                patch.object(D.time, "monotonic", side_effect=lambda: 10**12),
                patch.object(D.time, "sleep", side_effect=OSError("stop fixture wait")),
            ):
                try:
                    D.operate("abort", None, T, [])
                except OSError as error:
                    assert str(error) == "stop fixture wait"
            assert H.read(run / "abort-request") == "seen=PROBE\n"
            return snapshot()

        with H.flock(run / "run.lock"):
            assert D.busy(run)
            with redirect_stdout(io.StringIO()):
                assert D.status(run) == 5
            assert snapshot() == before
            assert observe_abort() == before
        (run / "abort-request").unlink()
        original = H.D2

        def mutate(path, data, **kwargs):
            original(path, data, **kwargs)
            if path.name == "abort-request":
                D.state_write(run, {**state(run), "state": "HELD"})

        with H.flock(run / "run.lock"), patch.object(H, "D2", side_effect=mutate):
            assert observe_abort() != before
    print(
        "PASS X1 live run lock and read-only status; negative control FAIL (live abort writes state)",
        flush=True,
    )


def X2():
    publisher = "d" * 32

    class Trace:
        def __init__(self, target):
            self.target = target
            self.index = 0
            self.points = []

        def call(self, name, func, *args, **kwargs):
            self.points.append(name)
            number = self.index
            self.index += 1
            if (number, "before") == self.target:
                os.kill(os.getpid(), signal.SIGKILL)
            ret = func(*args, **kwargs)
            if (number, "after") == self.target:
                os.kill(os.getpid(), signal.SIGKILL)
            return ret

    class FixtureTransport:
        binding = seal = hash = A
        env = {}
        bind_remote = {}

        def __init__(self, root, trace):
            self.A = root / "authority"
            self.work = root / "remote"
            self.repo = root
            self.remote_helper = self.work / "unit.py"
            self.run = root / "runs" / T
            self.effects = root / "effects"
            self.number = self.A / "numbers"
            self.lock = self.A / "local"
            self.bindings = {
                "LOCAL_JOB_LOCK": str(self.lock),
                "GLOBAL_BUILD_LEDGER": str(self.number),
                "COORDINATOR_KEY_PARENT": str(root / "keys"),
                "SIGNING_CERTIFICATE_INVENTORY": str(root / "certificate-inventory"),
                "REMOTE_TREE": str(self.work / "tree"),
                "REMOTE_PRODUCER": str(self.work / "producer"),
                "REMOTE_SYNC": str(self.work / "sync"),
                "REMOTE_SDK": str(self.work / "sdk"),
            }
            self.trace = trace
            self.submitted = {}
            self.login = {
                "boot": "f" * 16,
                "uid": 24681 if os.getuid() != 24681 else 24682,
                "limits": {},
                "env": {},
            }
            self.mode = "release"

        def record(self, name):
            def effect():
                with self.effects.open("a") as stream:
                    stream.write(name + "\n")

            self.trace.call("mutation:" + name, effect)

        def read_login(self, _token):
            return self.login

        def path(self, token):
            return self.work / token

        def install_H(self):
            pass

        def local(self, argv, bound, data=None, run=None, env=None):
            words = list(map(str, argv))
            if len(words) > 3 and Path(words[3]).name == "local-lock.py":
                action, path, owner = words[4:]
                if action != "close":
                    self.record("local-" + action)
                L.mutate(action, Path(path), owner)
            elif len(words) > 3 and Path(words[3]).name == "reserve-number.py":
                if words[4] == "--observe":
                    return (R.ledger(self.number.read_bytes(), T)[1] + "\n").encode()
                self.record("reserve-number")
                R.reserve(self.A, self.number, ID[:8], T)
            elif any(path.endswith("u6-fetch.sh") for path in words):
                assert env["RUN_TOKEN"] == (T if self.mode == "release" else publisher)
                self.record("fetch")
            elif any(path.endswith("comparison-archive.py") for path in words):
                self.record("comparison-archive")
                Path(words[-1]).write_bytes(b"fixture")
            elif words[-1] == "comparison-fetch":
                self.record("comparison-fetch")
                return ("capture-seal=" + A + "\n").encode()
            return b""

        def ssh(self, argv, *args, **kwargs):
            words = list(map(str, argv))
            if words[0] == "systemd-run":
                unit = next(word for word in words if word.startswith("--unit="))
                if "shape-keys-" in unit and any(
                    "-" + case + "-" in unit for case in ("file", "link", "inode")
                ):
                    assert args[1]
                    raise H.FifoRefusal(
                        next(case for case in ("file", "link", "inode") if "-" + case + "-" in unit)
                    )
                self.record(unit)
                for writer, signer in (("shape-keys", "shape-sign"), ("keys", "sign")):
                    if unit == "--unit=" + H.unit_name(writer, T):
                        self.completed.add(signer)
                return b""
            if words[:3] == ["systemctl", "--user", "kill"] or words[:3] == [
                "systemctl",
                "--user",
                "stop",
            ]:
                self.record("probe-" + words[2])
                self.completed.add("probe-containment" if words[2] == "kill" else "probe-stop")
                return b""
            if words[0] == "sha256sum":
                return (A + "  fixture\n").encode()
            if words[0] == "cat":
                return (
                    b"rc=0\n"
                    if words[-1].endswith(".done")
                    else f"producer={D.PIN['PRODUCER']}\n".encode()
                )
            if words[0] == "grep":
                return (
                    "PASS frozen publisher reached signing boundary without accessing keys\n"
                    + A
                    + "\n"
                ).encode()
            return b"fixture metadata\n"

        def fenced(self, token, label, verb, *words, **_kwargs):
            self.record(label)
            if token != T:
                raise H.Closed("closed")
            if verb == "submit":
                self.submitted[words[0]] = json.loads(words[1])["words"]
            return {
                "p9": b"ext4\n",
                "build-receipt-write": (A + "\n").encode(),
                "install": b"installed\n",
            }.get(verb, b"")

        def remote(self, token, verb, *words, **_kwargs):
            if verb == "boot":
                return (self.login["boot"] + "\n").encode()
            if verb == "lock-check":
                return b"held by T\n"
            if verb == "checks":
                return b'{"core":"limit=0 suid_dumpable=0","swap":"active=0 kinds=- total-kib=0"}\n'
            if verb == "watch":
                step = words[0]
                want = self.submitted[step]
                cgroup = H.Host(self.work, T, uid=self.login["uid"]).cgroup_name(step)
                claim = f"started {INV} {cgroup} args={H.digest(H.canonical(want))}\n"
                outcome = {
                    "probe-containment": "signal main=killed/9 rc=1",
                    "probe-stop": "timeout main=killed/15 rc=1",
                    "probe2": "timeout main=killed/15 rc=1",
                }.get(step, "success main=exited/0 rc=0")
                waiting = (
                    step in ("sign", "shape-sign", "probe-containment", "probe-stop")
                    and step not in self.completed
                )
                info = {
                    "boot": self.login["boot"],
                    "idle": not waiting,
                    "active": "active" if waiting else "inactive",
                    "live": {"InvocationID": INV, "Result": outcome.split()[0]},
                    "probe_live": json.dumps({"InvocationID": INV, "Result": "success"}),
                    "result": None if waiting else f"inv={INV} result={outcome} end\n",
                    "payload": False,
                    "claim": claim,
                    "fp": "shared=equal step=valid\n",
                    "outcome": "ok\n" if step == "probe2" else None,
                }
                info["ready"] = (
                    "inv="
                    + INV
                    + " fifo=1:2 manifest="
                    + (want[-1] if want else A)
                    + " fingerprint=equal preflight=pass\n"
                )
                if step == "probe3":
                    info.update(claim=f"closed inv={INV}\n", fp=None)
                return H.canonical(info)
            if verb == "close":
                return b"closed drained\n"
            if verb == "lock-release":
                self.record("remote-release")
                return b"absent\n"
            if verb in ("observe", "protect-keys"):
                effects = self.effects.read_text().splitlines() if self.effects.exists() else []
                return H.canonical(
                    {
                        "lock": "held by T"
                        if "lock-acquire" in effects and "remote-release" not in effects
                        else "absent",
                        "publication": "published by T" if "install" in effects else "unknown",
                        "key pathname": "absent",
                        "writer ended": "yes",
                        "signer ended": "yes",
                        "units": {},
                        "idle": True,
                    }
                )
            if verb == "probe-pids":
                return b"122:51 123:52\n"
            if verb == "probe-pids-gone":
                assert words[1:] == ("122:51", "123:52")
                return b"gone\n"
            if verb == "report-records":
                return b"{}"
            return b"PASS fixture\n"

    def setup(root, trace, mode="release"):
        transport = FixtureTransport(root, trace)
        transport.mode = mode
        transport.completed = set()
        run = transport.run
        for folder in (transport.A, transport.work, run.parent, run, run / "logs"):
            H.D1(folder)
        H.D2(transport.number, b"75\n")
        record = D.new_record(transport, T, mode, "-" if mode == "release" else publisher)
        H.D2(run / "token", D.encode(record))
        D.state_write(run, {**state(run), "mode": mode})
        if mode == "verify":
            prior = run.parent / publisher
            H.D1(prior)
            baseline = b"fixture metadata\n"
            H.D2(prior / "baseline-before", baseline)
            H.D2(
                prior / "journal",
                (
                    f"fact producer {D.PIN['PRODUCER']}\n"
                    f"fact stamp-prepared sha256={A}\n"
                    f"fact baseline-before sha256={H.digest(baseline)}\n"
                    f"fact build-receipt {A}\n"
                ).encode(),
            )
        kit_root = root / "kit"
        for folder in (
            kit_root,
            kit_root / "requests",
            kit_root / "proof75",
            kit_root / "host",
            kit_root / "requests/build-stage",
            kit_root / "requests/cmp-stage",
            root / "keys",
        ):
            H.D1(folder)
        for name in ("SHA256SUMS", "artifact"):
            for folder in (kit_root / "requests/build-stage", kit_root / "proof75"):
                (folder / name).write_text(f"{A}  ./artifact\n")
        (kit_root / "host/key-archive.py").write_bytes((kit / "host/key-archive.py").read_bytes())
        (kit_root / "host/signing-metadata.py").write_text("dummy\n")
        (kit_root / "host/preflight.sh").write_text("fixture\n")
        (kit_root / "requests/cmp-stage/inventory-r40.py").write_text("dummy\n")
        _, _, tools = F.setup(H, K, root, T)
        F.pin(transport, tools)
        return transport, kit_root

    def run_writer(transport, trace):
        run = transport.run
        real_state = D.state_write
        real_write = H.D2
        real_journal = D.journal

        def trace_state(path, value):
            return trace.call(
                "state:" + value["state"] + "." + value["sub"], real_state, path, value
            )

        def trace_record(path, data, **kwargs):
            return trace.call("record:" + path.name, real_write, path, data, **kwargs)

        def trace_journal(path, line):
            if line.startswith("intent "):
                return trace.call(line, real_journal, path, line)
            return real_journal(path, line)

        with (
            H.flock(run / "run.lock") as fd,
            patch.object(D, "state_write", trace_state),
            patch.object(H, "D2", trace_record),
            patch.object(D, "journal", trace_journal),
            patch.object(D.time, "sleep"),
            redirect_stdout(io.StringIO()),
        ):
            return D.Job(transport, run, D.token_read(run)).run(fd)

    def crash_cuts(mode, steps):
        with fixture() as root:
            trace = Trace(None)
            transport, kit_root = setup(root, trace, mode)
            with patch.object(D, "ROOT", kit_root), patch.object(D, "RUNS", transport.run.parent):
                assert run_writer(transport, trace) == 0
            points = trace.points[:]
            assert set(steps) <= {
                point.split(":")[1].split(".")[0] for point in points if point.startswith("state:")
            }
        for index, point in enumerate(points):
            check_cut(index, point, mode)
        return 2 * len(points)

    def check_cut(index, point, mode):
        for boundary in ("before", "after"):
            with fixture() as root:
                trace = Trace((index, boundary))
                transport, kit_root = setup(root, trace, mode)
                child = os.fork()
                if not child:
                    with (
                        patch.object(D, "ROOT", kit_root),
                        patch.object(D, "RUNS", transport.run.parent),
                    ):
                        os._exit(run_writer(transport, trace))
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    pid, code = os.waitpid(child, os.WNOHANG)
                    if pid:
                        break
                    time.sleep(0.01)
                else:
                    os.kill(child, signal.SIGKILL)
                    os.waitpid(child, 0)
                    raise AssertionError(f"driver cut bound: {point} {boundary}")
                assert os.WIFSIGNALED(code) and os.WTERMSIG(code) == signal.SIGKILL, (
                    point,
                    boundary,
                    code,
                )
                run = transport.run
                prior = D.state_read(run)
                before = transport.effects.read_bytes() if transport.effects.exists() else b""
                with (
                    patch.object(D, "RUNS", run.parent),
                    patch.object(D, "ROOT", kit_root),
                    redirect_stdout(io.StringIO()),
                ):
                    rc = D.operate("abort", transport, T, [])
                afterwards = D.state_read(run)
                if prior["state"] == "COMPLETE":
                    assert rc == 0 and afterwards == prior
                else:
                    assert (
                        rc == 4
                        and afterwards["at"] == prior["state"]
                        and afterwards["at-sub"] == prior["sub"]
                    )
                    assert afterwards["kp"] == (
                        "done" if (run / "keys-intent").exists() else "not-needed"
                    )
                    report = H.read(run / "held.txt")
                    assert ("published by T" in report) == (b"install\n" in before), (
                        point,
                        boundary,
                    )
                after = transport.effects.read_bytes() if transport.effects.exists() else b""
                assert before == after, (point, boundary)

    cuts = {
        mode: crash_cuts(mode, steps)
        for mode, steps in (("release", D.RELEASE), ("verify", D.VERIFY))
    }
    with fixture() as root:
        trace = Trace(None)
        transport, kit_root = setup(root, trace)
        run = transport.run
        D.journal(run, "intent submit-prep")
        transport.record("submit-prep")
        before = transport.effects.read_bytes()
        with (
            patch.object(D, "RUNS", run.parent),
            patch.object(D, "ROOT", kit_root),
            redirect_stdout(io.StringIO()),
        ):
            D.operate("abort", transport, T, [])
        assert transport.effects.read_bytes() == before
        original_close = D.Job.close_mac

        def replay_issued(job):
            transport.record("submit-prep")
            original_close(job)

        with (
            H.flock(run / "run.lock"),
            patch.object(D.Job, "close_mac", replay_issued),
            redirect_stdout(io.StringIO()),
        ):
            D.Job(transport, run, D.token_read(run)).HELD("interrupted")
        assert transport.effects.read_bytes() != before
    print(
        f"PASS X2 {cuts['release']} release and {cuts['verify']} verify-only driver SIGKILL cuts; "
        "negative control FAIL (resubmit an issued step)",
        flush=True,
    )


def X3():
    def ordering(point, without_claim_fence=False):
        with fixture() as root:
            host = H.Host(root, T)
            host.cgroups = lambda mutation=False: []
            host.parents()
            H.D1(host.run)
            here = threading.local()
            waiting = threading.Event()
            resume = threading.Event()
            closed = threading.Event()
            actual_fence = host.fence
            actual_path = H.path_state
            actual_write = H.D2
            tape = []

            def pause():
                waiting.set()
                assert resume.wait(4), "claim pause bound"

            @contextmanager
            def fence():
                claim_thread = getattr(here, "claim", False)
                if claim_thread and point == "before-fence":
                    pause()
                if claim_thread and without_claim_fence:
                    yield
                else:
                    with actual_fence():
                        yield

            def lookup(path):
                is_claim = getattr(here, "claim", False) and path == host.closed
                if is_claim and point == "before-check":
                    pause()
                value = actual_path(path)
                if is_claim and point == "after-check":
                    pause()
                return value

            def write(path, data, **kwargs):
                if path.name == "claim.prep":
                    tape.append("start" if data.startswith(b"started ") else "closed claim")
                return actual_write(path, data, **kwargs)

            def claim():
                here.claim = True
                return H.unit_claim(host, "prep", ["prep"], INV, host.cgroup_name("prep"))

            def close():
                assert host.close() == "closed drained"
                tape.append("mark")
                closed.set()

            with (
                patch.object(host, "fence", fence),
                patch.object(H, "path_state", lookup),
                patch.object(H, "D2", write),
                concurrent.futures.ThreadPoolExecutor(max_workers=2) as workers,
            ):
                work = workers.submit(claim)
                try:
                    assert waiting.wait(4)
                    shutdown = workers.submit(close)
                    if point == "before-fence" or without_claim_fence:
                        assert closed.wait(4)
                    else:
                        assert not closed.wait(0.1)
                finally:
                    resume.set()
                may_run = work.result(4)
                shutdown.result(4)
            if may_run:
                with H.flock(host.state / "fence"):
                    denied(lambda: H.D2(host.run / "claim.prep", b"a second claim\n"))
                return tape == ["start", "mark"]
            return tape == ["mark", "closed claim"]

    for moment in ("before-fence", "before-check", "after-check"):
        assert ordering(moment)
    assert not ordering("after-check", without_claim_fence=True)
    print(
        "PASS X3 close and claim interleavings; negative control FAIL (claim checks without holding the fence)",
        flush=True,
    )


def X4():
    with fixture() as root:
        host = H.Host(root, T)
        stage = good_stage(host)
        H.D1(host.run / "logs")
        H.D1(root / "runtime")
        host.runtime = root / "runtime"
        release = stage / "releases" / f"lineage24-mainline6.18-4k-{ID}"
        H.D1(release.parent)
        H.D1(release)
        payload = b'{"android":{"build_number":"76"},"root":{}}\n'
        H.D2(release / "release-manifest.json", payload)
        H.D2(stage / "release.sha256", f"{H.digest(payload)}  ./release-manifest.json\n".encode())
        host.units = lambda: {}
        host.idle = lambda _: True
        signed = f"target-files unsigned sha256 {A}\ntarget-files signed sha256 {A}\nkeys deleted after signing\n"
        ack = f"keys received size=10 sha256={A} members=134+2 manifest={A}\npublisher rc=0\n"
        originals = {
            "claim.sign": H.read(host.run / "claim.sign"),
            "final.sign": H.read(host.run / "final.sign"),
            "claim.keys": f"started {INV} {host.cgroup_name('keys')} for={INV}\n",
            "keys.out": "wrote 10\n",
            "outcome.sign": ack,
            "logs/sign.out": signed,
        }
        for name, data in originals.items():
            (host.run / name).write_text(data)

        def gate():
            H.invoke(host, "gate", [ID, INV, A, "10", A, A, A])

        with redirect_stdout(io.StringIO()):
            gate()
        logfile = host.run / "logs/sign.out"
        oversized = b"publisher activity\n" * 250000
        assert len(oversized) > 4 << 20
        logfile.write_bytes(oversized + signed.encode())
        with redirect_stdout(io.StringIO()):
            gate()
        # The 71e gate fails on exactly this input through the metadata reader.
        denied(lambda: H.read(logfile))
        logfile.write_bytes(signed.encode())

        def rejected(label, expected=None):
            out = io.StringIO()
            with redirect_stdout(out):
                denied(gate)
            expected = expected or "(fail|unknown)"
            assert __import__("re").fullmatch(
                f"gate={label} result={expected}\n", out.getvalue()
            ), out.getvalue()
            assert not (root / f"rel-{ID}").exists()

        forged = b"x" * 512 + signed.encode()
        logfile.write_bytes(forged)
        rejected("G6", "fail")
        logfile.write_text(signed)
        print(
            "PASS M5 G6 exact witnesses in a 4,750,000-byte prefix; 71e metadata reader rejects above 4 MiB",
            flush=True,
        )
        for label, name in (
            ("G1", "claim.sign"),
            ("G2", "final.sign"),
            ("G5", "keys.out"),
            ("G6", "logs/sign.out"),
            ("G7", "stage/rel-" + ID + "/release.sha256"),
        ):
            path = host.run / name
            content = path.read_bytes()
            for mutation in ("torn", "missing", "conflict", "unreadable"):
                if mutation == "torn":
                    path.write_bytes(content[:5])
                elif mutation == "missing":
                    path.unlink()
                elif mutation == "conflict":
                    path.write_bytes(b"conflicting fixture\n")
                if mutation == "unreadable":
                    read = H.file_bytes

                    def blocked(candidate, *args, path=path, read=read):
                        if candidate == path:
                            raise PermissionError("fixture")
                        return read(candidate, *args)

                    original_open = os.open

                    def blocked_open(name, *args, original_open=original_open, **kwargs):
                        if name == "sign.out":
                            raise PermissionError("fixture")
                        return original_open(name, *args, **kwargs)

                    with (
                        patch.object(H, "file_bytes", blocked),
                        patch.object(os, "open", blocked_open if label == "G6" else original_open),
                    ):
                        rejected(label, "unknown")
                else:
                    rejected(label, "unknown" if mutation == "missing" else None)
                path.write_bytes(content)
        with (
            patch.object(host, "idle", return_value=False),
            patch.object(H.time, "monotonic", side_effect=(0, 0, 26)),
        ):
            rejected("G3", "fail")
        with patch.object(host, "idle", side_effect=PermissionError("fixture")):
            rejected("G3", "unknown")
        hold = host.runtime / f"r38-sign-{T}"
        hold.mkdir()
        with patch.object(H.time, "monotonic", side_effect=(0, 0, 0, 26)):
            rejected("G4", "fail")
        hold.rmdir()
        actual_path = H.path_state
        with patch.object(
            H,
            "path_state",
            side_effect=lambda path: "unknown" if path == hold else actual_path(path),
        ):
            rejected("G4", "unknown")
        (host.run / "final.sign").write_text(originals["final.sign"].replace("success", "timeout"))
        rejected("G2", "fail")
        with patch.object(H, "U2"), redirect_stdout(io.StringIO()):
            gate()
        job = D.Job.__new__(D.Job)
        job.t = SimpleNamespace(work=host.work, login={"uid": os.getuid()})
        job.T = T
        unit = {
            "claim": originals["claim.sign"],
            "result": originals["final.sign"],
            "live": {"InvocationID": INV, "Result": "success"},
            "idle": True,
            "fp": "shared=equal step=valid\n",
        }
        job.validate_unit(unit, "sign", A)
        faults = (
            ("U1", "claim", originals["claim.sign"].replace(A, "a" * 63 + "b"), "U1"),
            ("U2", "result", originals["final.sign"].replace(INV, "d" * 32), "U2"),
            ("U3", "idle", False, "require"),
            ("U4", "fp", "shared=different step=valid\n", "U4"),
        )
        for label, field, conflicting, reader in faults:
            for value in (None, conflicting):
                try:
                    job.validate_unit({**unit, field: value}, "sign", A)
                except H.Refusal as error:
                    assert str(error) == label
                    assert isinstance(error, H.Unknown) == (value is None)
                else:
                    raise AssertionError(f"{label} accepted")
            if reader != "require":
                with patch.object(H, reader, side_effect=PermissionError("fixture")):
                    try:
                        job.validate_unit(unit, "sign", A)
                    except H.Unknown as error:
                        assert str(error) == label
                    else:
                        raise AssertionError(f"{label} ignored unreadable evidence")
        H.D2(host.run / "abort-request", b"seen=KEYS\n")
        denied(lambda: H.G8(host.run))
        with patch.object(H, "path_state", return_value="unknown"):
            try:
                H.G8(host.run)
            except H.Unknown as error:
                assert str(error) == "G8"
            else:
                raise AssertionError("G8 unreadable accepted")
    print(
        "PASS X4 signing and unit gate faults with row attribution; negative control FAIL (G2 ignores timeout)",
        flush=True,
    )


def good_stage(host):
    for p in (host.runs, host.run, host.run / "stage"):
        H.D1(p)
    stage = host.run / "stage" / f"rel-{ID}"
    H.D1(stage)
    H.D2(stage / "test", b"fixture\n")
    H.D2(host.run / "claim.sign", f"started {INV} {host.cgroup_name('sign')} args={A}\n".encode())
    H.D2(host.run / "final.sign", f"inv={INV} result=success main=exited/0 rc=0 end\n".encode())
    return stage


def X5():
    import ast

    check_sources = (
        D.HELPER,
        kit / "host/local-lock.py",
        kit / "requests/build-stage/publish-witness.py",
    )
    sources = [path.read_text() for path in check_sources] + [D.INSTALLER]
    for source in sources:
        for node in ast.walk(ast.parse(source)):
            if (
                isinstance(node, ast.Call)
                and isinstance(node.func, ast.Attribute)
                and node.func.attr in ("unlink", "rmdir", "rmtree")
            ):
                assert any(keyword.arg == "dir_fd" for keyword in node.keywords), ast.unparse(node)
    for name in ("work", "r38-runs", "run", "stage", "K_T", "keys-INV"):
        with fixture() as root:
            foreign = root / "outside"
            H.D1(foreign)
            H.D2(foreign / "releasekey.pk8", b"outside bytes")
            work = root / "work"
            host = H.Host(work, T)
            host.cgroups = lambda mutation=False: []
            host.idle = lambda *_: True
            if name == "work":
                work.symlink_to(foreign, target_is_directory=True)
                denied(host.close)
            else:
                H.D1(work)
                if name == "r38-runs":
                    host.runs.symlink_to(foreign, target_is_directory=True)
                    denied(host.close)
                elif name == "run":
                    H.D1(host.runs)
                    host.run.symlink_to(foreign, target_is_directory=True)
                    denied(lambda host=host: H.invoke(host, "remove-run", []))
                elif name == "stage":
                    H.D1(host.runs)
                    H.D1(host.run)
                    H.D2(
                        host.run / "claim.sign",
                        f"started {INV} {host.cgroup_name('sign')} args={A}\n".encode(),
                    )
                    H.D2(
                        host.run / "final.sign",
                        f"inv={INV} result=success main=exited/0 rc=0 end\n".encode(),
                    )
                    (host.run / "stage").symlink_to(foreign, target_is_directory=True)
                    denied(lambda host=host: H.install(host, ID, INV, A))
                else:
                    runtime = work / f"r38-sign-{T}"
                    if name == "K_T":
                        runtime.symlink_to(foreign, target_is_directory=True)

                        def leaf(runtime=runtime):
                            with H.directory(runtime) as fd:
                                H.unlink_key_members(fd, INV, {"releasekey.pk8": "f"})

                        denied(leaf)
                    else:
                        H.D1(runtime)
                        keys = runtime / f"keys-{INV}"
                        keys.symlink_to(foreign, target_is_directory=True)
                        with H.directory(runtime) as fd:
                            count = H.unlink_key_members(fd, INV, {"releasekey.pk8": "f"})
                        assert count == {"link": 1} and keys.is_symlink()
                        walk = variant(
                            H.unlink_key_members,
                            (
                                "os.stat(child, dir_fd=parent, follow_symlinks=False)",
                                "os.stat(child,dir_fd=parent,follow_symlinks=True)",
                            ),
                            (
                                "os.open(child, DIR, dir_fd=parent)",
                                "os.open(child,DIR & ~os.O_NOFOLLOW,dir_fd=parent)",
                            ),
                        )
                        with H.directory(runtime) as fd:
                            walk(fd, INV, {"releasekey.pk8": "f"})
                        assert not (foreign / "releasekey.pk8").exists()
                        H.D2(foreign / "releasekey.pk8", b"outside bytes")
            assert H.file_bytes(foreign / "releasekey.pk8") == b"outside bytes"

    with fixture() as root:
        host = H.Host(root, T)
        good_stage(host)
        publication = root / f"rel-{ID}"
        H.D1(publication)
        H.D2(publication / "existing", b"existing publication\n")
        old = H.digest(H.file_bytes(publication / "existing"))
        denied(lambda: H.install(host, ID, INV, A))
        assert (
            old == H.digest(H.file_bytes(publication / "existing"))
            and len(list(publication.iterdir())) == 1
        )
        runtime = root / "known-runtime"
        H.D1(runtime)
        keys = runtime / f"keys-{INV}"
        H.D1(keys)
        H.D2(keys / "releasekey.pk8", b"fixture")
        H.D2(keys / "foreign", b"outside manifest")
        (runtime / "foreign-link").symlink_to(publication / "existing")
        with H.directory(runtime) as fd:
            assert H.unlink_key_members(fd, INV, {"releasekey.pk8": "f"}) == {"file": 1, "link": 1}
        assert (
            H.file_bytes(keys / "foreign") == b"outside manifest"
            and (runtime / "foreign-link").is_symlink()
        )
        assert not (keys / "releasekey.pk8").exists()

    with fixture() as root:
        project = root / "outside"
        H.D1(project)
        H.D2(project / "sentinel", b"safe")
        work = root / "work"
        H.D1(work)
        host = H.Host(work, T)
        stage = good_stage(host)
        (stage / "linked").symlink_to(project)
        denied(lambda: H.install(host, ID, INV, A))
        assert H.read(project / "sentinel") == "safe"

        def bad(fd, device):
            with directory_wrong:
                (project / "sentinel").unlink()

        directory_wrong = patch.object(H, "mount_id", return_value=1)
        with patch.object(H, "sync_tree", side_effect=bad):
            H.install(host, ID, INV, A)
        assert not (project / "sentinel").exists()
        bad_run = subprocess.run(
            [sys.executable, "-I", "-B", "-c", H.LOADER, str(D.HELPER), A, "check-only"],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            timeout=10,
        )
        assert bad_run.returncode == 65
        data = b"raise AssertionError('installer must never execute H')\n"
        digest = H.digest(data)
        command = [
            sys.executable,
            "-I",
            "-S",
            "-B",
            "-c",
            D.INSTALLER,
            str(work),
            digest,
            str(len(data)),
        ]

        def install_worker(payload=data):
            return subprocess.run(command, input=payload, capture_output=True, timeout=10)

        assert install_worker(data[:-1]).returncode == 65
        assert install_worker().stdout == f"H {digest} present\n".encode()
        assert install_worker().returncode == 0
        folder = work / "r38-bin"
        installed = folder / f"unit-{digest}.py"
        assert H.file_bytes(installed) == data
        assert installed.stat().st_mode & 0o777 == 0o400
        assert list(folder.iterdir()) == [installed]
        installed.unlink()
        installed.symlink_to(D.HELPER)
        assert install_worker().returncode != 0 and installed.is_symlink()
        installed.unlink()
        H.D2(installed, b"foreign existing bytes\n", mode=0o400)
        assert install_worker().returncode != 0
        assert H.read(installed) == "foreign existing bytes\n"
    print(
        "PASS X5 descriptor-rooted deletions, six symlink boundaries and foreign inventory; negative control FAIL (follows linked keys-INV)",
        flush=True,
    )


def X6():
    import stat

    with fixture() as root:
        run = root / T
        H.D1(run)
        t = SimpleNamespace(binding=A, seal=A, hash=A)
        record = D.new_record(t, T, "release", "-")
        H.D2(run / "token", D.encode(record))
        assert D.token_read(run)["token"] == T
        H.D2(
            run / "token", D.encode({k: v for k, v in record.items() if k != "self"}), replace=True
        )
        denied(lambda: D.token_read(run))
        with patch.object(H, "require", lambda *_: None):
            assert D.token_read(run)["token"] == T
        failed = run / "incomplete"
        with patch.object(H, "D4", side_effect=OSError("fault")):
            denied(lambda: H.D2(failed, b"fixture\n"))
        assert not failed.exists()
        _, manifest = K.archive(K.dummy("offline-X6"))
        H.D2(run / "keys-manifest", manifest)
        H.D2(run / "keys-intent", f"token={T} manifest={H.digest(manifest)}\n".encode())
        job = D.Job.__new__(D.Job)
        job.r = run
        assert job.protection_manifest() == manifest
        real_read = H.read

        def unreadable(path):
            if path.name == "keys-intent":
                raise PermissionError("fault injection")
            return real_read(path)

        with patch.object(H, "read", unreadable):
            assert job.protection_manifest() == manifest
        H.D2(run / "keys-intent", f"token={T} manifest={A}\n".encode(), replace=True)
        assert job.protection_manifest() == b""
    for filename in (
        "claim.sign",
        "final.sign",
        "outcome.sign",
        "keys.out",
        "publish-receipt",
        "state",
        "token",
        "keys-intent",
    ):
        for point in ("write-sync", "name-publish", "parent-sync"):
            with fixture() as root:
                run = root / T
                H.D1(run)
                transport = SimpleNamespace(binding=A, seal=A, hash=A)
                records = {
                    "claim.sign": f"started {INV} /fixture args={A}\n".encode(),
                    "final.sign": f"inv={INV} result=success main=exited/0 rc=0 end\n".encode(),
                    "outcome.sign": b"publisher rc=0\n",
                    "keys.out": b"wrote 317440\n",
                    "publish-receipt": H.publication(T, ID),
                    "state": D.encode(
                        {
                            **state(run),
                            "state": "COMPLETE",
                            "request-seal": A,
                            "capture-seal": A,
                            "swap": "active=0 kinds=- total-kib=0",
                        }
                    ),
                    "token": D.encode(D.new_record(transport, T, "release", "-")),
                    "keys-intent": f"token={T} inv={INV} fifo=1:2 size=317440 sha256={A} manifest={A}\n".encode(),
                }
                sync = H.D4
                link = H.os.link
                replace = H.os.replace
                f = run / filename

                def broken_sync(fd, point=point, sync=sync):
                    folder = stat.S_ISDIR(os.fstat(fd).st_mode)
                    if point == ("parent-sync" if folder else "write-sync"):
                        raise OSError("fixture sync fault")
                    return sync(fd)

                def broken_publish(original, fixture_point=point):
                    def write(*args, **kwargs):
                        if fixture_point == "name-publish":
                            raise OSError("fixture name publication fault")
                        return original(*args, **kwargs)

                    return write

                with (
                    patch.object(H, "D4", broken_sync),
                    patch.object(H.os, "link", broken_publish(link)),
                    patch.object(H.os, "replace", broken_publish(replace)),
                ):
                    denied(
                        lambda f=f, filename=filename, records=records: H.D2(
                            f, records[filename], replace=filename == "state"
                        )
                    )
                if point == "parent-sync":
                    assert H.file_bytes(f) == records[filename]
                    if filename == "final.sign":
                        H.U2(H.read(f), INV)
                    elif filename == "claim.sign":
                        assert H.U1(H.read(f), A) == INV
                    elif filename == "token":
                        assert D.token_read(run)["token"] == T
                    elif filename == "state":
                        with (
                            patch.object(D, "RUNS", root),
                            redirect_stdout(io.StringIO()) as output,
                        ):
                            assert D.status(run) == 0
                            assert D.main(["completed", T, A]) == 0
                        assert output.getvalue().splitlines() == [f"T {T} COMPLETE", A]
                else:
                    assert H.path_state(f) == "absent"
                    if filename == "state":
                        with patch.object(D, "RUNS", root), redirect_stdout(io.StringIO()):
                            assert D.status(run) == 7
                            denied(lambda: D.main(["completed", T, A]))
                assert all(not item.name.startswith(".") for item in run.iterdir())
                if point == "parent-sync":
                    f.write_bytes(records[filename][:-1])
                    if filename == "state":
                        with patch.object(D, "RUNS", root), redirect_stdout(io.StringIO()):
                            assert D.status(run) == 7
                            denied(lambda: D.main(["completed", T, A]))
                    if filename == "token":
                        denied(lambda run=run: D.token_read(run))
                    if filename == "final.sign":
                        denied(lambda f=f: H.U2(H.read(f), INV))
    with fixture() as root:
        release = root / f"rel-{ID}"
        candidate = root / "candidate"
        tools = root / "bin"
        for folder in (release, candidate, tools):
            H.D1(folder)
        H.D2(release / "release.sha256", b"fixture digests\n")
        ssh = tools / "ssh"
        H.D2(
            ssh,
            b"""#!/bin/bash
if [ "$1" = -O ]; then echo "Master running" >&2; exit 0; fi
[ "$5" = fixture ] || exit 65
case "$6" in
  *publish-receipt*) exec /bin/bash -c "$6" ;;
  tar*) touch "$R38_FIXTURE_TRANSFER"; exit 41 ;;
  *) exit 65 ;;
esac
""",
            mode=0o700,
        )
        marker = root / "transfer-latch"
        status = root / "fetch.status"
        env = {
            "PATH": str(tools) + ":" + os.environ["PATH"],
            "LANG": "C",
            "TMPDIR": str(root),
            "REPO": str(root),
            "R38_BOUND": "1",
            "REMOTE_ALIAS": "fixture",
            "REMOTE_WORK": str(root),
            "REMOTE_TREE": str(root),
            "REMOTE_PRODUCER": str(root),
            "REMOTE_SYNC": str(root),
            "REMOTE_CONVERTER": str(root),
            "REMOTE_SDK": str(root),
            "R38_RUN_DIR": str(root),
            "ST": str(status),
            "RUN_TOKEN": T,
            "RELEASE_ID": ID,
            "N": "76",
            "R38_FIXTURE_TRANSFER": str(marker),
        }
        receipt = release / "publish-receipt"
        for mode in ("absent", "torn", "valid"):
            if mode != "absent":
                body = H.publication(T, ID)
                H.D2(receipt, body if mode == "valid" else body[:-1], replace=True)
            subprocess.run(
                ["bash", kit / "requests/u6-fetch.sh"],
                stdin=subprocess.DEVNULL,
                env=env,
                capture_output=True,
                timeout=18,
                check=False,
            )
            assert marker.exists() == (mode == "valid"), mode
    print(
        "PASS X6 record write failures, torn records and the fetch/COMPLETE consumers; negative control FAIL (token self digest ignored)",
        flush=True,
    )


def crash_install(host, point):
    stage = host.run / "stage" / f"rel-{ID}"
    target = host.work / f"rel-{ID}"
    real_move = H.noreplace
    real_sync = H.D4
    real_append = H.D3
    real_tree = H.sync_tree

    def crash():
        os.kill(os.getpid(), signal.SIGKILL)

    if (pid := os.fork()) == 0:
        completed = {"installed": False, "syncs": 0}

        def move(*args):
            real_move(*args)
            if args[-1] == "publish-receipt" and point == "receipt-renamed":
                crash()
            if args[-1] == target.name:
                completed["installed"] = True
                if point == "install-renamed":
                    crash()

        def sync(fd):
            real_sync(fd)
            if completed["installed"]:
                completed["syncs"] += 1
                if completed["syncs"] == 1 and point == "destination-synced":
                    crash()
                if completed["syncs"] == 2 and point == "both-directories-synced":
                    crash()

        def append(fd, line):
            real_append(fd, line)
            if point == "receipt-temporary":
                crash()

        def tree(*args):
            if point == "before-receipt":
                crash()
            real_tree(*args)

        with (
            patch.object(H, "noreplace", move),
            patch.object(H, "D4", sync),
            patch.object(H, "D3", append),
            patch.object(H, "sync_tree", tree),
        ):
            H.install(host, ID, INV, A)
        if point == "after-install":
            crash()
        os._exit(99)
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        seen, status = os.waitpid(pid, os.WNOHANG)
        if seen:
            break
        time.sleep(0.02)
    else:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
        raise AssertionError("install fault bound")
    assert os.WIFSIGNALED(status) and os.WTERMSIG(status) == signal.SIGKILL, point
    assert stage.exists() != target.exists()
    if point == "before-receipt":
        assert (
            stage.is_dir()
            and not (stage / "publish-receipt").exists()
            and not (stage / ".publish-receipt.tmp").exists()
        )
    elif point == "receipt-temporary":
        assert (stage / ".publish-receipt.tmp").read_bytes() == H.publication(T, ID)
    elif point == "receipt-renamed":
        assert (stage / "publish-receipt").read_bytes() == H.publication(T, ID)
    else:
        assert (target / "publish-receipt").read_bytes() == H.publication(T, ID)
    with (
        patch.object(H, "boot", return_value="f" * 16),
        patch.object(host, "units", return_value={}),
        patch.object(host, "jobs", return_value={}),
        patch.object(host, "cgroups", return_value=[]),
    ):
        observed = host.observe(ID)["publication"]
    assert observed == ("not published" if stage.exists() else "published by T"), (point, observed)


def X7():
    points = (
        "before-receipt",
        "receipt-temporary",
        "receipt-renamed",
        "install-renamed",
        "destination-synced",
        "both-directories-synced",
        "after-install",
    )
    for point in points:
        with fixture() as root:
            host = H.Host(root, T)
            stage = good_stage(host)
            release = stage / "releases" / f"lineage24-mainline6.18-4k-{ID}"
            H.D1(release.parent)
            H.D1(release)
            H.D2(release / "manifest", b"fixture")
            H.D2(stage / "release.sha256", f"{H.digest(b'fixture')}  ./manifest\n".encode())
            crash_install(host, point)
    for kind in ("dir", "file", "link"):
        with fixture() as root:
            host = H.Host(root, T)
            good_stage(host)
            final = root / f"rel-{ID}"
            if kind == "dir":
                H.D1(final)
            elif kind == "file":
                final.write_text("foreign")
            else:
                final.symlink_to(root / "missing")
            denied(lambda host=host: H.install(host, ID, INV, A))
            assert os.path.lexists(final)
    with fixture() as root:
        host = H.Host(root, T)
        good_stage(host)
        (host.run / "final.sign").write_text(
            f"inv={INV} result=timeout main=killed/15 rc=124 end\n"
        )
        denied(lambda: H.install(host, ID, INV, A))
        assert not (root / f"rel-{ID}").exists()
        with patch.object(H, "G2"):
            H.install(host, ID, INV, A)
        assert (root / f"rel-{ID}").exists()
    with fixture() as root:
        host = H.Host(root, T)
        good_stage(host)
        denied(lambda: H.install(host, ID, INV, "d" * 64))
        assert not (root / f"rel-{ID}").exists()
        with patch.object(H, "G1"):
            H.install(host, ID, INV, "d" * 64)
        assert (root / f"rel-{ID}").exists()
    print(
        "PASS X7 seven install process deaths and three destination types; negative control FAIL (install bypasses G1/G2)",
        flush=True,
    )


def X8():
    hostile = (
        "LD_PRELOAD",
        "BASH_ENV",
        "ENV",
        "MAGISK_BOOT_LOG_DIR",
        "U6B_TEST_WORK",
        "KG_STATE",
        "PYTHONPATH",
        "JAVA_TOOL_OPTIONS",
    )
    H.manager_environment("PATH=/fixture\nLC_ALL=C")
    stock = "PATH=/fixture\n" + "\n".join(
        f"{name}=private fixture value"
        for name in ("QT_ACCESSIBILITY", "GPG_AGENT_INFO", "SSH_AUTH_SOCK")
    )
    H.manager_environment(stock)
    with fixture() as root:
        host = H.Host(root, T)
        H.D1(host.runs)
        H.D1(host.run)
        H.D1(host.run / "probe")
        H.D2(host.run / "probe/login", b'{"env":{}}\n')
        for name in hostile:
            bad = f"{stock}\n{name}=private fixture value"
            binds = {key: "/fixture" for key in H.BIND}
            with (
                patch.object(H, "systemctl", return_value=bad),
                patch.dict(os.environ, binds),
                patch.object(H, "command") as submit,
            ):
                try:
                    H.submit(host, "probe1", "{}")
                except H.ManagerEnvironmentRefusal as error:
                    assert str(error) == f"manager environment refused: {name}"
                else:
                    raise AssertionError("polluted manager accepted")
                submit.assert_not_called()
                with patch.object(H, "manager_environment"):
                    H.submit(host, "probe1", "{}")
                    submit.assert_called_once()
    print(
        "PASS X8 three named manager extras accepted, eight unknown names refused; negative control FAIL (manager environment allowlist disabled)",
        flush=True,
    )


def X9():
    data, manifest = K.archive(K.dummy("r4"))
    expected = H.manifest_rows(manifest)
    assert len(data) == 317440
    approved = H.verified_delivery(data, len(data), H.digest(data), expected, True)
    assert sum(islink for islink, _ in approved.values()) == 2
    assert sum(not islink for islink, _ in approved.values()) == 134
    denied(lambda: H.verified_delivery(data[:-1], len(data), H.digest(data[:-1]), expected, True))
    denied(lambda: H.verified_delivery(data, len(data), "0" * 64, expected, True))
    denied(lambda: H.verified_delivery(data, len(data), H.digest(data), expected, False))
    for name in ("extra", "../unsafe", "/absolute"):
        altered = io.BytesIO()
        with tarfile.open(fileobj=altered, mode="w") as out:
            item = tarfile.TarInfo(name)
            item.mode = 0o600
            out.addfile(item, io.BytesIO(b""))
        denied(lambda altered=altered: H.archive_rows(altered.getvalue(), expected))
    altered = io.BytesIO()
    with (
        tarfile.open(fileobj=io.BytesIO(data), mode="r:") as source,
        tarfile.open(fileobj=altered, mode="w") as out,
    ):
        for member in source:
            payload = source.extractfile(member) if member.isfile() else None
            if member.name == "testkey.pk8":
                member.linkname = "subdir/releasekey.pk8"
            out.addfile(member, payload)
    denied(
        lambda: H.verified_delivery(
            altered.getvalue(),
            len(altered.getvalue()),
            H.digest(altered.getvalue()),
            expected,
            True,
        )
    )
    with fixture() as root, H.directory(root) as fd:
        other = root / "other"
        H.D1(other)
        (root / "intermediate").symlink_to(other, target_is_directory=True)

        def open_linked_directory():
            with H.directory(root / "intermediate") as parent:
                return H.fifo_open(parent, "missing", "0:0")

        denied(open_linked_directory)
        assert not list(other.iterdir())
        denied(lambda: H.fifo_open(fd, "missing", "0:0"))
        assert not (root / "missing").exists()
        create = variant(
            H.fifo_open,
            (
                "os.O_WRONLY | os.O_NONBLOCK | os.O_NOFOLLOW, dir_fd=parent",
                "os.O_WRONLY|os.O_NONBLOCK|os.O_NOFOLLOW|os.O_CREAT,0o600,dir_fd=parent",
            ),
        )
        denied(lambda: create(fd, "missing", "0:0"))
        assert (root / "missing").exists()
        denied(lambda: H.fifo_open(fd, "missing", "0:0"))
        (root / "linked").symlink_to(root / "missing")
        denied(lambda: H.fifo_open(fd, "linked", "0:0"))
        os.mkfifo("fifo", 0o600, dir_fd=fd)
        denied(lambda: H.fifo_open(fd, "fifo", "0:0"))
        reader = os.open("fifo", os.O_RDONLY | os.O_NONBLOCK, dir_fd=fd)
        try:
            info = os.fstat(reader)
            denied(lambda: H.fifo_open(fd, "fifo", "0:0"))
            writer = H.fifo_open(fd, "fifo", f"{info.st_dev}:{info.st_ino}")
            os.close(writer)
        finally:
            os.close(reader)
    print(
        "PASS X9 FIFO identities and refusal shapes, archive paths, digest and EOF; negative control FAIL (writer adds O_CREAT)",
        flush=True,
    )


def X10():
    def exercise(phase, mutant=False):
        with fixture() as root:
            run = root / T
            H.D1(run)
            job = D.Job.__new__(D.Job)
            job.r, job.T, job.mode, job.boot, job.swap = run, T, "release", "", ""
            job.state = {**state(run), "state": "KEYS"}
            job.close_mac = lambda: None
            job.local_owner = lambda: "absent"
            job.ledger = lambda: "no-76"
            D.state_write(run, job.state)
            driver_pause = threading.Event()
            go = threading.Event()
            abort_waiting = threading.Event()
            real_write = D.state_write
            real_guard = H.G8
            real_flock = H.flock
            actor = threading.local()

            def pause():
                driver_pause.set()
                assert go.wait(4)

            def stop_after_check(path):
                real_guard(path)
                if phase == "checked":
                    pause()

            def stop_at_write(path, value):
                paused = value["state"] == "INSTALL"
                if paused and phase == "before-write":
                    pause()
                result = real_write(path, value)
                if paused and phase == "after-write":
                    pause()
                return result

            @contextmanager
            def fence(path, seconds=60):
                if mutant and getattr(actor, "driver", False) and path.name == "advance.lock":
                    yield None
                else:
                    with real_flock(path, seconds) as fd:
                        yield fd

            def advance():
                actor.driver = True
                try:
                    job.advance("INSTALL", "entry")
                except H.Refusal:
                    pass

            def request_abort():
                abort_waiting.set()
                with H.flock(run / "advance.lock", 4):
                    seen = D.state_read(run)["state"]
                    H.D2(run / "abort-request", f"seen={seen}\n".encode())
                    return seen

            if phase == "before-check":
                seen = request_abort()
                assert seen == "KEYS"
                advance()
            else:
                with (
                    patch.object(D, "state_write", stop_at_write),
                    patch.object(H, "G8", stop_after_check),
                    patch.object(H, "flock", fence),
                    concurrent.futures.ThreadPoolExecutor(max_workers=2) as workers,
                ):
                    advancing = workers.submit(advance)
                    try:
                        assert driver_pause.wait(4)
                        aborting = workers.submit(request_abort)
                        assert abort_waiting.wait(4)
                        if mutant:
                            assert aborting.result(4) == "KEYS"
                        else:
                            assert not (run / "abort-request").exists()
                    finally:
                        go.set()
                    advancing.result(4)
                    seen = aborting.result(4)
            # The same writer reaches HELD after noticing the request.
            seen_state = D.state_read(run)["state"]
            denied(job.check_abort)
            assert job.HELD("abort", early=True) == 4
            held = D.state_read(run)
            return seen == seen_state == held["at"] and held["state"] == "HELD"

    for phase in ("before-check", "checked", "before-write", "after-write"):
        assert exercise(phase)
    assert not exercise("checked", mutant=True)
    print(
        "PASS X10 abort at every advance-lock boundary; negative control FAIL (state advance outside the fence)",
        flush=True,
    )


def X11():
    with fixture() as root:
        run = root / T
        H.D1(run)
        job = D.Job.__new__(D.Job)
        job.r, job.T, job.mode, job.boot, job.swap = run, T, "release", "", ""
        job.state = state(run)
        job.id = ID
        job.close_mac = lambda: None
        job.local_owner = lambda: "absent"
        job.ledger = lambda: "no-76"
        planted = {
            "host": "fixture-private-building-host",
            "device": "/fixture/private-swap-device",
            "foreign": "foreign-synthetic-hidden-entry",
        }
        fake = f"Filename Type Size Used Priority\n{planted['device']} fixture-unrecognized-type 4 0 -2\n"
        H.D2(run / "keys-intent", b"fixture\n")

        def remote(verb, *args, **kwargs):
            if verb == "close":
                return b"closed drained\n"
            return H.canonical(
                {
                    "key pathname": "present",
                    "signer ended": "yes",
                    "writer ended": "yes",
                    "lock": "held by another",
                    "owner": planted["host"],
                    "foreign": {"file": 1},
                }
            )

        job.remote = remote
        job.protection_manifest = lambda: b""

        def report():
            D.journal(run, "fact swap " + H.swap(fake))
            with redirect_stdout(io.StringIO()) as status:
                job.HELD("fail")
                assert D.status(run) == 4
            return status.getvalue() + H.read(run / "journal") + H.read(run / "state")

        assert not any(value in report() for value in planted.values())
        with patch.object(
            H, "swap", return_value="active=1 kinds=other total-kib=4 device=" + planted["device"]
        ):
            assert planted["device"] in report()
    print(
        "PASS X11 HELD, status, state and journal redaction; negative control FAIL (swap fact includes Filename)",
        flush=True,
    )


def X12():
    for phase in ("before", "holding"):
        with fixture() as root:
            host = H.Host(root, T)
            host.cgroups = lambda mutation=False: []
            host.parents()
            arrived = threading.Event()
            go = threading.Event()
            done = threading.Event()
            real_fence = host.fence
            local = threading.local()

            @contextmanager
            def fence(arrived=arrived, go=go, local=local, phase=phase, real_fence=real_fence):
                command_thread = getattr(local, "command", False)
                if command_thread and phase == "before":
                    arrived.set()
                    assert go.wait(4)
                with real_fence():
                    yield

            def touched(*_words, arrived=arrived, go=go, phase=phase):
                if phase == "holding":
                    arrived.set()
                    assert go.wait(4)
                H.D2(root / "effect", b"fixture\n")

            def command(host=host, local=local):
                local.command = True
                try:
                    H.invoke(host, "fenced", ["install", "--", "install", ID, INV, A])
                except H.Closed:
                    return False
                return True

            def close(done=done, host=host):
                result = host.close()
                done.set()
                return result

            with (
                patch.object(host, "fence", fence),
                patch.object(H, "install", touched),
                concurrent.futures.ThreadPoolExecutor(max_workers=2) as workers,
            ):
                work = workers.submit(command)
                try:
                    assert arrived.wait(4)
                    closing = workers.submit(close)
                    if phase == "before":
                        assert done.wait(4)
                    else:
                        assert not done.wait(0.1)
                        assert H.path_state(host.closed) == "absent"
                finally:
                    go.set()
                assert work.result(4) == (phase == "holding")
                assert closing.result(4) == "closed drained"
                assert (root / "effect").exists() == (phase == "holding")
    with fixture() as root:
        host = H.Host(root, T)
        with (
            patch.object(host, "cgroups", return_value=["r38-m-upload-" + T + ".service"]),
            patch.object(host, "empty", return_value=False),
        ):
            ticks = iter((0, 0, 91))
            with patch.object(H.time, "monotonic", side_effect=lambda: next(ticks)):
                assert host.close().startswith("closed not-drained")
            with patch.object(host, "cgroups", return_value=[]):
                assert host.close() == "closed drained"
        run = root / T
        H.D1(run)
        transport = SimpleNamespace(install_H=lambda: None)
        job = SimpleNamespace(
            close_mac=lambda: None, id=ID, local_owner=lambda: "absent", ledger=lambda: "no-76"
        )

        def mocked_read(verb, *args, **kwargs):
            if verb == "observe":
                return b'{"lock":"absent","idle":true,"key pathname":"absent"}\n'
            assert verb == "close"
            return (host.close() + "\n").encode()

        job.remote = mocked_read
        with (
            patch.object(D, "RUNS", root),
            patch.object(D, "restore_job", return_value=job),
            patch.object(host, "empty", return_value=False),
            patch.object(host, "cgroups", return_value=["r38-m-upload-" + T + ".service"]),
        ):
            ticks = iter(range(0, 10000, 100))
            with patch.object(H.time, "monotonic", side_effect=lambda: next(ticks)):
                denied(lambda: D.operate("hand", transport, T, ["settled", "fixture"]))
            assert not (run / "settled").exists()
            with patch.object(host, "cgroups", return_value=[]):
                assert D.operate("hand", transport, T, ["settled", "fixture"]) == 0
    print(
        "PASS X12 command before/inside fence and occupied mutation drain; negative control FAIL (skip mutation-cgroup drain)",
        flush=True,
    )


def admissions(root, serialized):
    release_build = SimpleNamespace(
        binding=A,
        seal=A,
        hash=A,
        A=root,
        repo=root,
        env={},
        bindings={},
        check_producer=lambda: None,
    )
    (root / "runs").mkdir(mode=0o700)
    barrier = threading.Barrier(2)
    if serialized:
        release_build.install_H = lambda: barrier.wait(2) if False else None
    else:
        release_build.install_H = lambda: barrier.wait(timeout=4)

    def spawn(argv, **kwargs):
        run = root / "runs" / argv[-2]
        D.state_write(run, {**D.state_read(run), "sub": "driver"})

    plain = H.flock

    @contextmanager
    def selected(path, seconds=60):
        if not serialized and path.name == ".r38-admission":
            yield None
        else:
            with plain(path, seconds) as fd:
                yield fd

    with (
        patch.object(D, "RUNS", root / "runs"),
        patch.object(H, "flock", selected),
        patch.object(D.subprocess, "Popen", spawn),
        patch.object(
            D.datetime,
            "date",
            type(
                "Date",
                (),
                {"today": staticmethod(lambda: SimpleNamespace(strftime=lambda _: ID[:8]))},
            ),
        ),
    ):

        def attempt(_):
            try:
                return D.admit(release_build, "-")
            except (H.Refusal, OSError):
                return 1

        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            result = list(pool.map(attempt, range(2), timeout=8))
    return sum(code == 0 for code in result)


def X13():
    with fixture() as root:
        assert admissions(root, True) == 1
    with fixture() as root:
        assert admissions(root, False) == 2
    points = ("installer", "run-dir", "token", "run-lock", "state", "last", "detach", "handshake")
    for separate in (False, True):
        for point in points:
            with fixture() as root:
                run_dirs = (root / "runs", root / ("clone-runs" if separate else "runs"))
                H.D1(run_dirs[0])
                if separate:
                    H.D1(run_dirs[1])
                clone = (
                    D.import_file("second_admission_fixture", kit / "host/driver.py")
                    if separate
                    else D
                )
                original_flock = H.flock
                original_d1 = H.D1
                original_d2 = H.D2
                original_state = D.state_read
                ready = threading.Event()
                go = threading.Event()
                actor = threading.local()
                calls = []

                def pause(name, actor=actor, go=go, point=point, ready=ready):
                    if name == point and actor.index == 0:
                        ready.set()
                        assert go.wait(5), "first admission pause bound"

                def installer(actor=actor, calls=calls):
                    calls.append(actor.index)
                    pause("installer")

                def directory(
                    path, *args, actor=actor, original_d1=original_d1, run_dirs=run_dirs, **kwargs
                ):
                    if path.parent == run_dirs[actor.index]:
                        pause("run-dir")
                    return original_d1(path, *args, **kwargs)

                def write(path, data, original_d2=original_d2, **kwargs):
                    if path.name in ("token", "state", ".r38-last"):
                        pause("last" if path.name == ".r38-last" else path.name)
                    return original_d2(path, data, **kwargs)

                @contextmanager
                def flock(path, seconds=60, original_flock=original_flock):
                    if path.name == "run.lock":
                        pause("run-lock")
                    with original_flock(path, seconds) as fd:
                        yield fd

                def spawn(
                    argv,
                    actor=actor,
                    original_d2=original_d2,
                    original_state=original_state,
                    run_dirs=run_dirs,
                    **kwargs,
                ):
                    pause("detach")
                    run = run_dirs[actor.index] / argv[-2]
                    original_d2(
                        run / "state",
                        D.encode({**original_state(run), "sub": "driver"}),
                        replace=True,
                    )

                def handshake(path, actor=actor, original_state=original_state):
                    if actor.index == 0:
                        pause("handshake")
                    return original_state(path)

                trans = SimpleNamespace(
                    A=root,
                    repo=root,
                    bindings={},
                    binding=A,
                    seal=A,
                    hash=A,
                    env={},
                    install_H=installer,
                    check_producer=lambda: None,
                )

                def attempt(driver, index, actor=actor, trans=trans):
                    actor.index = index
                    try:
                        return driver.admit(trans, "-")
                    except H.Refusal:
                        return 1

                fake_date = type(
                    "Date",
                    (),
                    {"today": staticmethod(lambda: SimpleNamespace(strftime=lambda _: ID[:8]))},
                )
                with (
                    patch.object(D, "RUNS", run_dirs[0]),
                    patch.object(clone, "RUNS", run_dirs[1]),
                    patch.object(D.datetime, "date", fake_date),
                    patch.object(H, "flock", flock),
                    patch.object(H, "D1", directory),
                    patch.object(H, "D2", write),
                    patch.object(D, "state_read", handshake),
                    patch.object(D.subprocess, "Popen", spawn),
                    concurrent.futures.ThreadPoolExecutor(max_workers=2) as threads,
                    redirect_stdout(io.StringIO()) as stdout,
                ):
                    accepted = threads.submit(attempt, D, 0)
                    try:
                        assert ready.wait(5), (separate, point)
                        refused = threads.submit(attempt, clone, 1)
                        assert refused.result(5) in (1, 75), (separate, point)
                    finally:
                        go.set()
                    assert accepted.result(5) == 0
                lines = stdout.getvalue().splitlines()
                assert sum(line.endswith(" admitted") for line in lines) == 1 and calls == [0], (
                    separate,
                    point,
                )
    with fixture() as root:
        run = root / "runs" / T
        H.D1(run.parent)
        H.D1(run)
        H.D2(root / ".r38-last", f"runs={run.parent} token={T}\n".encode())
        calls = []
        t = SimpleNamespace(
            A=root, install_H=lambda: calls.append("host contacted"), check_producer=lambda: None
        )
        fake_date = type(
            "Date", (), {"today": staticmethod(lambda: SimpleNamespace(strftime=lambda _: ID[:8]))}
        )
        with patch.object(D.datetime, "date", fake_date):
            denied(lambda: D.admit(t, "-"))
            D.state_write(
                run,
                {
                    **state(run),
                    "state": "HELD",
                    "at": "PREP",
                    "at-sub": "entry",
                    "reason": "fail",
                    "kp": "not-needed",
                },
            )
            denied(lambda: D.admit(t, "-"))
        assert not calls
    print(
        "PASS X13 both kit layouts at every admission boundary; negative control FAIL (no shared admission flock)",
        flush=True,
    )


def X14():
    with fixture() as root:
        target = root / "lock"
        capture = []
        active = False

        def audit(event, args):
            if active and event in (
                "os.mkdir",
                "os.link",
                "os.rename",
                "os.remove",
                "os.rmdir",
                "fcntl.fcntl",
            ):
                capture.append((event, args[0]))

        sys.addaudithook(audit)
        real_sync, real_rename, real_write = H.D4, H.noreplace, os.write

        def observed_sync(fd):
            value = real_sync(fd)
            capture.append(("sync", os.fstat(fd).st_ino))
            return value

        def observed_rename(source, destination, left, right):
            answer = real_rename(source, destination, left, right)
            capture.append(("noreplace", right))
            return answer

        def observed_write(fd, data):
            answer = real_write(fd, data)
            capture.append(("write", data))
            return answer

        def trace(action, mutant=False):
            nonlocal active
            capture.clear()
            sync = (lambda _fd: None) if mutant else observed_sync
            active = True
            try:
                with (
                    patch.object(H, "D4", sync),
                    patch.object(L, "D4", sync),
                    patch.object(L, "noreplace", observed_rename),
                    patch.object(os, "write", observed_write),
                ):
                    action()
            finally:
                active = False
            return list(capture)

        def marker(entries, kind, after=-1, matching=None):
            return next(
                index
                for index, (name, value) in enumerate(entries)
                if index > after and name == kind and (matching is None or value == matching)
            )

        def ordered(entries, *sequence):
            at = -1
            try:
                for kind, value in sequence:
                    at = marker(entries, kind, at, value)
            except StopIteration:
                return False
            return True

        root_inode = root.stat().st_ino
        acquired = trace(lambda: L.mutate("acquire", target, OWNER))
        lock_inode = target.stat().st_ino
        owner_inode = (target / "owner").stat().st_ino
        assert ordered(
            acquired,
            ("os.mkdir", None),
            ("sync", lock_inode),
            ("sync", root_inode),
            ("sync", owner_inode),
            ("os.link", None),
            ("sync", lock_inode),
            ("noreplace", "lock"),
            ("sync", root_inode),
        )
        released = trace(lambda: L.mutate("release", target, OWNER))
        assert ordered(
            released,
            ("noreplace", ".r38-retired-" + T),
            ("sync", root_inode),
            ("os.remove", "owner"),
            ("sync", lock_inode),
            ("os.rmdir", ".r38-retired-" + T),
            ("sync", root_inode),
        )
        ledger = root / "ledger"
        H.D2(ledger, b"75\n")
        reservation = trace(lambda: R.reserve(root, ledger, ID[:8], "1" * 32))
        expected = f"76 # reserved {ID[:8]} {'1' * 32}\n".encode()
        assert [value for name, value in reservation if name == "write"] == [expected]
        assert ordered(reservation, ("write", expected), ("sync", ledger.stat().st_ino))
        run = root / "run"
        created = trace(lambda: H.D1(run))
        assert ordered(
            created, ("os.mkdir", "run"), ("sync", run.stat().st_ino), ("sync", root_inode)
        )
        for record in ("token", "state", "keys-intent"):
            path = run / record
            written = trace(
                lambda path=path, record=record: H.D2(
                    path, b"value=fixture\n", replace=record == "state"
                )
            )
            assert ordered(
                written,
                ("sync", path.stat().st_ino),
                ("os.rename" if record == "state" else "os.link", None),
                ("sync", run.stat().st_ino),
            )
        unsafe = root / "unsafe-lock"
        bad = trace(lambda: L.mutate("acquire", unsafe, f"release {ID} {'2' * 32}"), mutant=True)
        assert not ordered(bad, ("noreplace", "unsafe-lock"), ("sync", root_inode))
        for malformed in (b"75\n7", b"75\n\0\n"):
            ledger.write_bytes(malformed)
            denied(lambda: R.reserve(root, ledger, ID[:8], "3" * 32))
            assert ledger.read_bytes() == malformed
            result = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    "-B",
                    kit / "host/reserve-number.py",
                    "--observe",
                    ledger,
                    T,
                ],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                timeout=8,
                check=True,
            )
            assert result.stdout == b"invalid\n"
    print(
        "PASS X14 sync order around locks, ledger, run and records; negative control FAIL (old undurable rename)",
        flush=True,
    )


def X15():
    states = (
        "PROBE",
        "LOCK",
        "PREFLIGHT",
        "RESERVE",
        "PREP",
        "BUILD",
        "SIGN",
        "KEYS",
        "INSTALL",
        "VERIFY",
        "UNLOCK",
        "COMPLETE",
    )
    verifies = ("PROBE", "LOCK", "PREFLIGHT", "VERIFY", "UNLOCK", "COMPLETE")
    watched = ("PROBE", "PREP", "BUILD", "SIGN", "KEYS", "VERIFY")
    for mode, sequence in (("release", states), ("verify", verifies)):
        for row in states[:-1]:
            possible = row in sequence
            for event in ("ok", *D.EVENTS):
                if not possible or event in ("poll failed", "bound") and row not in watched:
                    expected = (None, False)
                elif event == "ok":
                    expected = (sequence[sequence.index(row) + 1], False)
                elif event == "driver loss":
                    expected = ("interrupted", row == "KEYS")
                elif event == "poll failed":
                    expected = (row, False)
                else:
                    expected = ("HELD", row == "KEYS")
                assert D.transition(row, mode, event) == expected, (row, mode, event)
        for term in ("COMPLETE", "HELD"):
            assert all(
                D.transition(term, mode, e) == (term, False)
                for e in (*D.EVENTS, "ok", "unrecognized")
            )
    with patch.object(D, "VERIFY", states):
        assert D.transition("PREFLIGHT", "verify", "ok") != ("VERIFY", False)
    job = D.Job.__new__(D.Job)
    job.t = SimpleNamespace(bindings={"GLOBAL_BUILD_LEDGER": "fixture"}, A=Path("/fixture"))
    job.id, job.boot, job.T = ID, "old", T
    order = []
    job.intent = lambda verb: order.append(verb)
    job.mac = lambda *_: order.append("append")
    job.ledger = lambda: order.append("ledger") or "76-by-token " + T
    job.remote = lambda verb: order.append(verb) or b"new\n"
    denied(job.RESERVE)
    assert order == ["reserve", "append", "ledger", "boot"]
    from itertools import combinations

    priority = ("reboot", "unknown", "bound", "fail", "abort")
    for width in range(1, len(priority) + 1):
        for events in combinations(priority, width):
            assert tuple(D.prioritized_events(reversed(events))) == events
    with fixture() as root:
        run = root / T
        H.D1(run)
        D.state_write(
            run,
            {
                **state(run),
                "state": "HELD",
                "at": "PROBE",
                "at-sub": "entry",
                "reason": "fail",
                "kp": "not-needed",
            },
        )
        job = D.Job.__new__(D.Job)
        job.r = run
        with (
            H.flock(run / "run.lock") as fd,
            patch.object(H, "path_state", side_effect=AssertionError("terminal consumed abort")),
        ):
            assert job.run(fd) == 0
    print(
        "PASS X15 all matrix cells and RESERVE boot read; negative control FAIL (verify follows release reservation)",
        flush=True,
    )


def X16():
    prefix = "Filename Type Size Used Priority\n"
    for name, kind in (
        ("partition", "partition"),
        ("file", "file"),
        ("virtual", "other"),
        ("type with spaces", "other"),
        ("kind\x1bother", "other"),
    ):
        body = prefix + f"/fixture/path {name} 4 0 -2\n"
        assert H.swap(body) == f"active=1 kinds={kind} total-kib=4"
    assert H.swap(prefix) == "active=0 kinds=- total-kib=0"
    mixed = prefix + "/dev/zram0 partition 128 0 5\n/fixture/swapfile file 256 0 -2\n"
    assert H.swap(mixed) == "active=2 kinds=file,partition total-kib=384"
    denied(lambda: H.swap(prefix + "/fixture/path partition word 0 -2\n"))
    denied(lambda: H.swap(prefix + "/fixture/path partition 4 0\n"))
    denied(lambda: H.swap("unreadable"))
    with fixture() as root:

        def proc_read(path, *_, **__):
            if str(path) == "/proc/swaps":
                raise PermissionError("fixture")
            return "core" if path.name == "core_pattern" else "0"

        host = H.Host(root, T)
        with (
            patch.object(Path, "read_text", proc_read),
            patch.object(H, "output", return_value="yes\n"),
            patch.object(H, "systemctl", return_value=""),
        ):
            denied(lambda: H.invoke(host, "checks", []))
            fallback = variant(
                H.read_swap,
                (
                    'raise Unknown("P8 swap state unreadable") from error',
                    f"return swap({prefix!r})",
                ),
            )
            with patch.object(H, "read_swap", fallback):
                H.invoke(host, "checks", [])
    print(
        "PASS X16 swap counts, kinds and malformed/unreadable input; negative control FAIL (unreadable input mapped to empty swaps)",
        flush=True,
    )


def stop_fixture(root, phase, operation):
    inv = root / "ledger"
    lock = root / "lock"
    inv.write_text("75\n")
    run = root / T
    H.D1(run)
    journal = run / "journal"
    journal.write_text("fixture journal unreadable\n")
    journal.chmod(0)
    real_flock = H.flock
    target = L if operation == "acquire" else R
    ready = root / "paused"
    D.state_write(run, {**state(run), "state": "LOCK" if operation == "acquire" else "RESERVE"})
    transport = SimpleNamespace(install_H=lambda: None, bindings={"LOCAL_JOB_LOCK": str(lock)})
    recovery = D.Job.__new__(D.Job)
    recovery.owner, recovery.t = OWNER, transport
    recovery.close_mac = lambda: L.mutate("close", lock, OWNER)
    recovery.ledger = lambda: R.ledger(inv.read_bytes(), T)[1]

    def remote(verb, *rest, **kwargs):
        if verb == "close":
            return b"closed drained\n"
        assert verb == "observe"
        return b'{"lock":"absent","idle":true,"key pathname":"absent"}\n'

    recovery.remote = remote
    recovery.id = ID

    def settled():
        with patch.object(D, "RUNS", root), patch.object(D, "restore_job", return_value=recovery):
            return D.operate("hand", transport, T, ["settled", "fixture"])

    def pause():
        ready.touch()
        os.kill(os.getpid(), signal.SIGSTOP)

    if (pid := os.fork()) == 0:

        @contextmanager
        def fence(path, seconds=60):
            if phase == "before":
                pause()
            with real_flock(path, seconds) as fd:
                yield fd

        def pause_before(action):
            def wrapped(*args):
                pause()
                return action(*args)

            return wrapped

        def sync_after(action):
            def wrapped(*args):
                result = action(*args)
                pause()
                return result

            return wrapped

        try:
            with patch.object(target, "flock", fence):
                if operation == "acquire":
                    with (
                        patch.object(L, "D1", pause_before(L.D1) if phase == "holding" else L.D1),
                        patch.object(
                            L,
                            "noreplace",
                            sync_after(L.noreplace) if phase == "mutated" else L.noreplace,
                        ),
                    ):
                        L.mutate("acquire", lock, OWNER)
                else:
                    with (
                        patch.object(
                            R, "ledger", pause_before(R.ledger) if phase == "holding" else R.ledger
                        ),
                        patch.object(R, "D3", sync_after(R.D3) if phase == "mutated" else R.D3),
                    ):
                        R.reserve(root, inv, ID[:8], T)
        except (H.Refusal, SystemExit):
            os._exit(73)
        os._exit(0)
    stop = time.monotonic() + 6
    result = False
    try:
        while time.monotonic() < stop:
            found, child_status = os.waitpid(pid, os.WUNTRACED | os.WNOHANG)
            if found:
                assert os.WIFSTOPPED(child_status), (phase, operation, child_status)
                break
            time.sleep(0.01)
        else:
            raise AssertionError("pause deadline")
        assert ready.is_file()
        if phase == "before":
            assert settled() == 0 and (run / "settled").is_file()
        else:
            with patch.object(L, "flock", side_effect=lambda path: real_flock(path, 0)):
                denied(settled)
            assert H.path_state(root / "r38-closed") == "absent"
            assert not (run / "settled").exists()
            if phase == "holding":
                with patch.object(recovery, "close_mac"):
                    assert settled() == 0
                (run / "settled").unlink()
        os.kill(pid, signal.SIGCONT)
        until = time.monotonic() + 6
        while time.monotonic() < until:
            completed, child_status = os.waitpid(pid, os.WNOHANG)
            if completed:
                result = True
                break
            time.sleep(0.01)
        assert result, "resume deadline"
        assert os.WEXITSTATUS(child_status) == (73 if phase == "before" else 0)
        if phase == "before":
            assert not lock.exists() and inv.read_text() == "75\n"
        else:
            if operation == "acquire":
                L.mutate("release", lock, OWNER)
            assert settled() == 0 and (run / "settled").is_file()
            L.mutate("close", lock, OWNER)
        assert (root / "r38-closed" / T).is_file()
    finally:
        if not result:
            try:
                os.kill(pid, signal.SIGKILL)
                os.waitpid(pid, 0)
            except (ProcessLookupError, ChildProcessError):
                pass
        journal.chmod(0o600)


def X17():
    for phase in ("before", "holding", "mutated"):
        for operation in ("acquire", "reserve"):
            with fixture() as root:
                stop_fixture(root, phase, operation)
    with fixture() as root:
        target = root / "lock"
        inventory = root / "ledger"
        inventory.write_text("75\n")
        L.mutate("close", target, OWNER)
        denied(lambda: L.mutate("acquire", target, OWNER))
        denied(lambda: R.reserve(root, inventory, ID[:8], T))
        before = inventory.read_text()
        with patch.object(R, "path_state", return_value="absent"):
            R.reserve(root, inventory, ID[:8], T)
        assert before != inventory.read_text()
    print(
        "PASS X17 six owned paused children; negative control FAIL (late reserve ignores Mac tombstone)",
        flush=True,
    )


def M1_S6():
    def scenario(root, action, unreadable=False):
        run = root / T
        H.D1(run)
        H.D2(run / "run.lock", b"")
        H.D2(run / "keys-intent", b"fixture")
        journal = run / "journal"
        H.D2(journal, b"child pending " + b"1" * 32 + b"\n")
        D.state_write(run, {**state(run), "state": "KEYS", "sub": "stream"})
        lock = root / "local"
        L.mutate("acquire", lock, OWNER)
        ledger = root / "numbers"
        H.D2(ledger, f"76 # reserved {ID[:8]} ".encode() + T.encode() + b"\n")
        actions = []

        def install():
            actions.append(("ssh", H.path_state(root / "r38-closed" / T)))
            raise H.Unknown("fixture connection unavailable")

        def local(argv, *args, **kwargs):
            words = list(map(str, argv))
            if Path(words[3]).name == "local-lock.py":
                actions.append(("mac", "closed"))
                return L.mutate(words[4], Path(words[5]), words[6])
            return b"76-by-token " + T.encode() + b"\n"

        t = SimpleNamespace(
            A=root,
            work=root,
            bindings={
                "REMOTE_TREE": str(root),
                "LOCAL_JOB_LOCK": str(lock),
                "GLOBAL_BUILD_LEDGER": str(ledger),
            },
            install_H=install,
            local=local,
            remote=lambda *_args, **_kwargs: (_ for _ in ()).throw(
                AssertionError("transport still offline")
            ),
        )
        j = D.Job(t, run, {"mode": "release", "id": ID})
        real = H.read

        def read(path):
            if unreadable and path == journal:
                raise PermissionError("fixture journal unavailable")
            return real(path)

        with (
            patch.object(D, "RUNS", root),
            patch.object(D, "restore_job", return_value=j),
            patch.object(H, "read", read),
            redirect_stdout(io.StringIO()),
        ):
            try:
                rc = action("abort", t, T, [])
            except H.Unknown:
                rc = 1
        report = (run / "held.txt").read_text() if (run / "held.txt").exists() else ""
        assert lock.is_dir() and ledger.read_bytes().startswith(b"76 # reserved")
        return (
            rc == 4
            and D.state_read(run)["state"] == "HELD"
            and "kp=unknown" in report
            and "local children unknown" in report
            and "remote unknown" in report
            and actions == [("mac", "closed"), ("ssh", "present")]
        )

    old = variant(
        D.operate,
        (
            'with H.flock(run / "run.lock", 0):',
            'with H.flock(run/"run.lock",0):\n        t.install_H()',
        ),
    )
    missing_report = variant(
        D.Job.HELD, ('lines.append(f"local children {local_children}")', "pass")
    )
    for unreadable in (False, True):
        with fixture() as root:
            assert scenario(root, D.operate, unreadable)
        with fixture() as root:
            assert not scenario(root, old, unreadable)
        with fixture() as root, patch.object(D.Job, "HELD", missing_report):
            assert not scenario(root, D.operate, unreadable)
    print(
        "PASS M1/S6 offline KEYS abort with durable local settlement and unknowns; 71e early SSH and omitted report reject",
        flush=True,
    )


def M2():
    remote = os.getuid() + 1
    job = D.Job.__new__(D.Job)
    job.T = T
    job.t = SimpleNamespace(work=Path("/fixture"), login={"uid": remote})
    host = H.Host("/fixture", T, uid=remote)
    for step in ("probe1", "sign"):
        claim = f"started {INV} {host.cgroup_name(step)} args={A}\n"
        live = {"InvocationID": INV, "Result": "success"}
        info = {
            "claim": claim,
            "result": f"inv={INV} result=success main=exited/0 rc=0 end\n",
            "live": live,
            "idle": True,
            "probe_live": json.dumps(live),
            "fp": "shared=equal step=valid\n",
        }
        job.validate_unit(info, step, A)
        with patch.object(D.Job, "helper", property(lambda _: H.Host("/fixture", T))):
            denied(lambda info=info, step=step: job.validate_unit(info, step, A))
    transport = D.Transport.__new__(D.Transport)
    transport.bind_remote = {}
    for wrong in (False, -1, 2**32 - 1, "501"):
        transport.remote = lambda *_args, wrong=wrong: json.dumps({"uid": wrong}).encode()
        denied(lambda: transport.read_login(T))
    print(
        "PASS M2 U1 on probe1 and sign with distinct operator and remote UIDs; 71e local UID rejects",
        flush=True,
    )


def fake_producer(root, verifier_modules=None):
    repo = root / "source"
    repo.mkdir()

    def git(*args, input=None):
        return (
            subprocess.run(
                ["git", "-C", str(repo), *args],
                input=input,
                capture_output=True,
                check=True,
                timeout=20,
            )
            .stdout.strip()
            .decode()
        )

    git("init", "--quiet", "--template=")
    tools = repo / "android/lineage-24/tools"
    tools.mkdir(parents=True)
    module = tools / "sign_release.py"
    module.write_text("frozen = True\n")
    for name, body in (verifier_modules or {}).items():
        (tools / name).write_text(body)
    for path in ("kernel/common/artifacts", "kernel/common/abi"):
        folder = repo / path
        folder.mkdir(parents=True)
        (folder / "fixture").write_text("fixture\n")
    git("add", "--", "android", "kernel")
    tree = git("write-tree")
    obj = (
        f"tree {tree}\nauthor Fixture <fixture> 1000 +0000\n"
        "committer Fixture <fixture> 1000 +0000\n\nSynthetic producer\n"
    ).encode()
    rev = git("hash-object", "-t", "commit", "-w", "--stdin", input=obj)
    git("update-ref", "HEAD", rev)
    return repo, module, rev, tree


def M3_S4():
    with fixture() as root:
        repo, module, rev, tree = fake_producer(root)
        source = D.producer_source
        with source.tools_at(repo, rev, tree, root) as pinned:
            module.write_text("raise RuntimeError('checkout changed')\n")
            assert (pinned / "sign_release.py").read_text() == "frozen = True\n"
            denied(lambda: source.check(repo, rev, tree))
        transport = D.Transport.__new__(D.Transport)
        transport.repo = repo
        transport.install_H = lambda: (_ for _ in ()).throw(
            AssertionError("admission reached host")
        )
        job = D.Job.__new__(D.Job)
        job.t = transport
        job.r = root
        transport.local = lambda *_args, **_kwargs: (_ for _ in ()).throw(
            AssertionError("SIGN reached key setup")
        )
        with patch.dict(D.PIN, {"PRODUCER": rev, "PRODUCER_TREE": tree}):
            denied(lambda: D.admit(transport, "-"))
            denied(job.SIGN)
            denied(job.KEYS)
            old_sign = variant(D.Job.SIGN, ("self.t.check_producer()", "pass"))
            try:
                old_sign(job)
            except AssertionError as error:
                assert str(error) == "SIGN reached key setup"
            else:
                raise AssertionError("old SIGN never reached unpinned checkout")
        module.write_text("frozen = True\n")
        denied(lambda: source.check(repo, rev, A[:40]))
        frozen = root / "pinned"
        source.checkout(repo, rev, tree, frozen)
        assert (
            frozen / "android/lineage-24/tools/sign_release.py"
        ).read_text() == "frozen = True\n"

    def check_prep(action):
        seen = {}
        job = D.Job.__new__(D.Job)
        job.t = SimpleNamespace(
            work=Path("/fixture/work"), bindings={"REMOTE_PRODUCER": "/fixture/source"}
        )
        job.t.ssh = lambda argv: (
            b"rc=0\n"
            if str(argv[1]).endswith(".done")
            else f"producer={D.PIN['PRODUCER']}\n".encode()
        )
        job.mutate = lambda name, verb, path, *words: seen.update({name: str(path)})
        job.upload = job.fact = job.unit = lambda *_: None
        action(job)
        return seen

    old = variant(
        D.Job.PREP,
        (
            'self.t.bindings["REMOTE_PRODUCER"],',
            "self.t.work,",
        ),
    )
    assert check_prep(D.Job.PREP)["producer-checkout"] == "/fixture/source"
    assert check_prep(old)["producer-checkout"] == "/fixture/work"
    print(
        "PASS M3/S4 admission and pre-stream producer checks, Git object snapshot and syncfs target; 71e permits changed source and syncs work",
        flush=True,
    )


def bundle_source(root):
    frozen = root / "frozen"
    source = D.producer_source
    source.git(
        root,
        "clone",
        "--no-checkout",
        "--template=",
        "--",
        str(kit / "requests/build-stage/u6.bundle"),
        str(frozen),
        allow_local=True,
    )
    source.git(frozen, "checkout", "--detach", D.PIN["PRODUCER"])
    return frozen


def M4():
    with fixture() as root:
        frozen = bundle_source(root)
        H.D1(root / "keys")
        source, inventory, _ = F.setup(H, K, root, T, apex=True)
        meta = io.BytesIO()
        with zipfile.ZipFile(meta, "w") as target:
            target.writestr(
                "META/apexkeys.txt",
                'name="com.example.apex.apex" container_private_key="signed/com.example.apex.pk8"\n',
            )
            target.writestr("META/apkcerts.txt", "")
        outputs = []
        job = D.Job.__new__(D.Job)
        job.receipt = job.unsigned = A
        job.target = "/fixture/target-files.zip"
        job.id = ID
        job.t = SimpleNamespace(
            bindings={
                "COORDINATOR_KEY_PARENT": str(source.parent),
                "SIGNING_CERTIFICATE_INVENTORY": str(inventory),
            },
            local=lambda *_args, **_kwargs: None,
            ssh=lambda *_args, **_kwargs: meta.getvalue(),
        )
        F.pin(job.t, frozen / "android/lineage-24/tools")
        job.mutate = lambda *_args, **_kwargs: outputs.append("manifest")
        job.begin = lambda *_args: outputs.append("sign started")
        job.poll = lambda *_args: (_ for _ in ()).throw(H.Refusal("fixture stops before stream"))
        new_pem, new_pk8, new_cert, _ = F.material("fixture-apex")
        old_pem, old_pk8, old_cert, _ = F.material("fixture-old-apex")
        cases = (
            ("known", (new_pem, new_pk8, new_cert), "fixture stops before stream"),
            (
                "old-apex",
                (old_pem, old_pk8, old_cert),
                "signing identity absent from r37 image: com.example.apex.x509.pem",
            ),
            (
                "old-payload",
                (old_pem, new_pk8, new_cert),
                "signing identity absent from r37 image: com.example.apex.pem",
            ),
            (
                "wrong-private",
                (new_pem, old_pk8, new_cert),
                "cannot verify signing member: com.example.apex.pk8",
            ),
        )
        for label, values, expected in cases:
            for suffix, value in zip((".pem", ".pk8", ".x509.pem"), values, strict=True):
                (source / ("com.example.apex" + suffix)).write_bytes(value)
            job.r = root / label
            H.D1(job.r)
            outputs.clear()
            try:
                job.SIGN()
            except H.Refusal as error:
                assert str(error) == expected, str(error)
            else:
                raise AssertionError("fixture failed to stop signing")
            assert outputs == (["manifest", "sign started"] if label == "known" else [])
        for suffix, value in zip((".pem", ".pk8", ".x509.pem"), cases[1][1], strict=True):
            (source / ("com.example.apex" + suffix)).write_bytes(value)
        job.r = root / "old-check"
        H.D1(job.r)
        old = variant(
            K.check_members,
            (
                "for base in sorted(certificates):",
                "for base in sorted(certificates & {'releasekey', 'platform', 'media', 'shared'}):",
            ),
            ("for member in sorted(payloads):", "for member in ():"),
        )
        original = D.import_file

        def load(name, path):
            module = original(name, path)
            if name == "archive":
                module.check_members = old
            return module

        with patch.object(D, "import_file", load):
            denied(job.SIGN)
        assert outputs == ["manifest", "sign started"]
    print(
        "PASS M4 6/6 frozen publisher routes; old APEX pair and payload refuse; wrong private half refuses; 71f platform-only control reaches signer"
    )


def fixture_apk(members, cert, spki, scheme):
    data = io.BytesIO()
    with zipfile.ZipFile(data, "w") as archive:
        for name, value in members.items():
            archive.writestr(name, value)
    unsigned = data.getvalue()
    central = struct.unpack_from("<I", unsigned, len(unsigned) - 6)[0]

    def lp(value):
        return struct.pack("<I", len(value)) + value

    sdk = struct.pack("<II", 31, 40) if scheme == 3 else b""
    signed = lp(b"fixture digest") + lp(lp(cert)) + sdk + lp(b"")
    signer = lp(signed) + sdk + lp(b"fixture signature") + lp(spki)
    block_bytes = struct.pack("<I", 0x7109871A if scheme == 2 else 0xF05368C0) + lp(lp(signer))
    block = struct.pack("<Q", len(block_bytes)) + block_bytes
    size = struct.pack("<Q", len(block) + 24)
    block = size + block + size + b"APK Sig Block 42"
    adjusted = bytearray(unsigned[central:])
    struct.pack_into("<I", adjusted, len(adjusted) - 6, central + len(block))
    return unsigned[:central] + block + bytes(adjusted)


def M4Inventory():
    with fixture() as root:
        frozen = bundle_source(root)
        inventory_api = D.import_file("inventory_fixture", kit / "host/inventory.py")
        crypto = D.import_file("crypto_fixture", kit / "host/signing_crypto.py")
        ident = D.PIN["BASELINE_ID"]
        assert shutil.which("fsck.erofs") and shutil.which("mkfs.erofs"), (
            "fixture requires preinstalled erofs-utils"
        )
        tree = root / "tree"
        tree.mkdir()
        pem, _, crt, cert_digest = F.material("fixture-apex")
        spki = crypto.public_key(pem, "PEM")
        der = base64.b64decode(b"".join(crt.splitlines()[1:-1]))
        public = crypto.avb_public(spki)
        apex = fixture_apk({"apex_pubkey": public}, der, spki, 3)
        capsule = fixture_apk({"original_apex": apex}, der, spki, 2)
        (tree / "fixture.capex").write_bytes(capsule)
        fixture_key = root / "fixture.pem"
        H.D2(fixture_key, pem)
        fixture_cert = root / "fixture.x509.pem"
        H.D2(fixture_cert, crt)
        pkcs7 = F.openssl(
            "smime",
            "-sign",
            "-binary",
            "-outform",
            "DER",
            "-signer",
            str(fixture_cert),
            "-inkey",
            str(fixture_key),
            data=b"fixture",
        )
        with zipfile.ZipFile(tree / "v1.apk", "w") as archive:
            archive.writestr("META-INF/CERT.RSA", pkcs7)
        with zipfile.ZipFile(tree / "otacerts.zip", "w") as archive:
            archive.writestr("fixture.x509.pem", crt)
        part = root / "fixture.erofs"
        subprocess.run(
            ["mkfs.erofs", "-zlz4", part, tree],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            check=True,
            timeout=20,
        )
        payload = part.read_bytes()
        release = root / "release"
        (release / "guest").mkdir(parents=True)
        (release / "provenance").mkdir()
        work = root / "work"
        work.mkdir()
        artifact = root / "artifact"
        artifact.mkdir()
        receipt = release / "provenance/build-receipt.tsv"
        trusted_receipt = "".join(
            f"signing_certificate_sha256_{role}\t{cert_digest}\n" for role in F.PLATFORM
        )
        receipt.write_text(trusted_receipt)
        manifest = {"schema_version": 8, "release_id": ident, "inventory": []}
        manifest_bytes = json.dumps(manifest).encode()
        (release / "release-manifest.json").write_bytes(manifest_bytes)
        description = json.dumps(
            {
                "release": {
                    "release_id": ident,
                    "release_manifest_sha256": inventory_api.digest(manifest_bytes),
                    "system_partition_sha256": inventory_api.digest(payload),
                }
            }
        ).encode()
        (artifact / "artifact.json").write_bytes(description)
        descriptor = (
            f"LINEAGE24_ACCEPTED_AOT_RELEASE_ID='{ident}'\n"
            f"LINEAGE24_ACCEPTED_AOT_ARTIFACT_SHA256='{inventory_api.digest(description)}'\n"
        )
        pins = inventory_api.pins(descriptor, artifact, release, ident)
        vendor_tree = root / "vendor-tree"
        vendor_tree.mkdir()
        empty_tree = root / "empty-tree"
        empty_tree.mkdir()
        vendor_pem, vendor_pk8, vendor_cert, vendor_digest = F.material("fixture-vendor")
        vendor_spki = crypto.public_key(vendor_pem, "PEM")
        vendor_der = base64.b64decode(b"".join(vendor_cert.splitlines()[1:-1]))
        vendor_pub = crypto.avb_public(vendor_spki)
        name = "fixture-vendor"
        (vendor_tree / (name + ".apex")).write_bytes(
            fixture_apk({"apex_pubkey": vendor_pub}, vendor_der, vendor_spki, 3)
        )

        def pack(directory):
            image = directory.with_suffix(".erofs")
            subprocess.run(
                ["mkfs.erofs", "-zlz4", image, directory],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                check=True,
                timeout=20,
            )
            return image.read_bytes()

        vendor, empty = pack(vendor_tree), pack(empty_tree)
        disk = release / "guest/system.img"
        layout_path = release / "guest/partition-layout.json"

        def write_disk(*, system=payload, vendor_image=vendor):
            data = bytearray(b"x" * 512)
            partitions = []
            for partition, contents in zip(
                inventory_api.PARTITIONS, (system, vendor_image, empty, empty, empty), strict=True
            ):
                partitions.append(
                    {
                        "name": partition,
                        "start_bytes": len(data),
                        "image_bytes": len(contents),
                        "size_bytes": len(contents),
                        "sha256": inventory_api.digest(contents),
                    }
                )
                data.extend(contents)
            disk.write_bytes(data)
            layout_path.write_text(
                json.dumps(
                    {
                        "schema_version": 2,
                        "system_disk": {
                            "size_bytes": len(data),
                            "partitions": partitions,
                            "sha256": inventory_api.digest(data),
                        },
                    }
                )
            )
            return bytes(data)

        baseline_disk = write_disk()
        shim_dir = root / "fixture-bin"
        shim_dir.mkdir()
        shim = shim_dir / "fsck.erofs"
        shim.write_text(
            '#!/bin/sh\n[ "$1" != --version ] || { echo "available decompressors: lz4, zstd"; exit 0; }\n'
            'exec "$R38_FIXTURE_FSCK" "$@"\n'
        )
        shim.chmod(0o700)
        env = {
            **os.environ,
            "R38_FIXTURE_FSCK": shutil.which("fsck.erofs"),
            "PATH": str(shim_dir) + os.pathsep + os.environ["PATH"],
        }
        modules = {
            "android_image": (frozen / "android/lineage-24/tools/android_image.py").read_text(),
            "extract_image": (frozen / "tools/aot/extract_image.py").read_text(),
            "signing_identities": (kit / "host/signing_identities.py").read_text(),
        }

        def invoke(operator_layout=None):
            layout = layout_path.read_bytes() if operator_layout is None else operator_layout
            program = inventory_api.remote_program(
                modules, (kit / "host/inventory.py").read_text(), layout
            )
            result = subprocess.run(
                [sys.executable, "-I", "-B", "-", work, release, *pins],
                input=program,
                capture_output=True,
                timeout=30,
                check=False,
                env=env,
            )
            assert not list(work.iterdir()), "inventory scratch leaked"
            return result

        def read_inventory(header):
            out = invoke()
            assert out.returncode == 0, out.stderr or out.stdout
            actual, _, rows = out.stdout.decode().partition("\n")
            assert actual == header
            return inventory_api.parse_inventory(rows)

        header = "archives system=3 vendor={} product=0 system_ext=0 odm=0"
        approved = read_inventory(header.format(1))
        assert approved == {
            "cert": {cert_digest, vendor_digest},
            "payload": {inventory_api.digest(public), inventory_api.digest(vendor_pub)},
        }
        vendor_members = {
            name + ".x509.pem": (False, vendor_cert),
            name + ".pk8": (False, vendor_pk8),
            name + ".pem": (False, vendor_pem),
        }
        K.check_members(vendor_members, {name}, {name + ".pem"}, approved)
        write_disk(vendor_image=empty)
        without_vendor = read_inventory(header.format(0))
        denied(lambda: K.check_members(vendor_members, {name}, {name + ".pem"}, without_vendor))
        print("PASS VendorOnly production key check refuses without vendor and accepts with vendor")

        write_disk()
        layout = layout_path.read_bytes()
        out = invoke(layout + b" ")
        assert out.returncode == 69 and b"layout bytes differ" in out.stdout
        disk.write_bytes(baseline_disk[:-1] + bytes([baseline_disk[-1] ^ 1]))
        out = invoke()
        assert out.returncode == 69 and b"system.img SHA-256 differs" in out.stdout
        bad_system = payload[:-1] + bytes([payload[-1] ^ 1])
        write_disk(system=bad_system)
        out = invoke()
        assert out.returncode == 69 and b"disagrees with tracked SHA-256" in out.stdout
        bad_vendor = vendor[:-1] + bytes([vendor[-1] ^ 1])
        write_disk(vendor_image=bad_vendor)
        document = json.loads(layout_path.read_bytes())
        document["system_disk"]["partitions"][1]["sha256"] = inventory_api.digest(vendor)
        layout_path.write_text(json.dumps(document))
        out = invoke()
        assert out.returncode == 69 and b"vendor partition SHA-256 differs" in out.stdout
        write_disk()
        receipt.write_text(trusted_receipt.replace(cert_digest, "0" * 64, 1))
        out = invoke()
        assert (
            out.returncode == 69 and b"receipt certificate absent from verified image" in out.stdout
        )
    print(
        "PASS M4Inventory v1/v2/v3 and CAPEX; layout, disk, system, vendor and receipt controls refuse"
    )


def S1():
    with fixture() as root:
        host = H.Host(root, T)
        host.parents()
        H.D1(host.run)
        H.D1(host.run / "probe")
        step = "probe-containment"
        H.D2(host.run / "probe" / f"{step}.pids", b"11:100 12:200\n")
        args = [step, "11:100", "12:200"]
        with patch.object(
            H, "process_start", side_effect=lambda pid: None if pid == "11" else "201"
        ):
            H.invoke(host, "probe-pids-gone", args)
        with (
            patch.object(
                H, "process_start", side_effect=lambda pid: None if pid == "11" else "200"
            ),
            patch.object(H.time, "monotonic", side_effect=(0, 26)),
        ):
            denied(lambda: H.invoke(host, "probe-pids-gone", args))
        calls = []
        job = D.Job.__new__(D.Job)
        job.T = T
        job.begin = job.intent = job.machine = job.unit_gate = lambda *_, **_kw: None
        job.poll = lambda *_, **_kw: {"result": None}

        def remote(verb, *_args, **_kwargs):
            calls.append(verb)
            return b"11:100 12:200\n" if verb == "probe-pids" else b"still running\n"

        job.remote = remote
        denied(job.P2)
        denied(job.P3)
        old = variant(
            D.Job.descendant_probe,
            (
                '    H.require(\n        self.remote("probe-pids-gone", step, *identities) == b"gone\\n",\n        "P2/P3 recorded processes remain",\n    )',
                "    pass",
            ),
        )
        old(job, step, "kill")
        old(job, "probe-stop", "stop")
        assert calls.count("probe-pids-gone") == 2
        host.runtime = root / "runtime"
        H.D1(host.runtime)
        runtime = host.runtime / f"r38-shape-sign-{T}"
        H.D1(runtime)
        payload = io.BytesIO(b"non-empty input")
        with (
            patch.object(H, "nodump"),
            patch.object(H, "tmpfs"),
            patch.object(H.sys, "stdin", SimpleNamespace(buffer=payload)),
            H.directory(runtime),
        ):
            fifo = runtime / ("in-" + INV)
            for reason in ("file", "link", "inode"):
                if reason == "file":
                    H.D2(fifo, b"dummy")
                elif reason == "link":
                    fifo.symlink_to(runtime / "missing")
                else:
                    os.mkfifo(fifo, 0o600)
                reader = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK) if reason == "inode" else None
                try:
                    H.stream_keys(
                        host, "shape-keys-" + reason, [INV, "0:0", "15", runtime.name], INV
                    )
                except H.FifoRefusal as error:
                    assert str(error) == reason
                else:
                    raise AssertionError("writer accepted malformed target")
                finally:
                    if reader is not None:
                        os.close(reader)
                    fifo.unlink()
                assert payload.tell() == 0
    print(
        "PASS S1 both process identities rechecked and three target-specific refusals before reading; 71e skips identity check",
        flush=True,
    )


def S2():
    with patch.object(sys, "argv", ["live.py", str(kit)]):
        live = D.import_file("fixture_live", Path(__file__).with_name("live.py"))
    with fixture() as root, patch.object(live.shutil, "which", return_value=None):
        fixture_run = live.Live(root)

        def unit(label, argv, properties, wait):
            assert wait
            path = Path(properties["StandardOutput"].removeprefix("append:"))
            assert path.is_relative_to(root) and properties["StandardError"] == "append:" + str(
                path
            )
            if label == "l11":
                (path.parent / "ran").touch()
                if argv[-1] == "yes":
                    (path.parent / "accepted").touch()
                    return "fixture", SimpleNamespace(returncode=0, stdout="")
                H.D2(path, b"PermissionError: fixture noexec\n")
            else:
                Path(argv[-3]).write_text("123\n")
                H.D2(
                    path,
                    b"CORE (-1, -1)\n"
                    if properties["LimitCORE"] == "infinity"
                    else b"CORE (0, 0)\n",
                )
            # --wait output contains client diagnostics only.
            return "fixture", SimpleNamespace(returncode=1, stdout="Waiting for fixture service\n")

        def observed_unit(label, argv, properties, wait):
            properties = {"LimitCORE": "0", **properties}
            return unit(label, argv, properties, wait)

        fixture_run.unit = observed_unit
        assert fixture_run.L11_noexec() and not fixture_run.L11_noexec(True)
        assert fixture_run.L12() and not fixture_run.L12(True)
        old11 = variant(live.Live.L11_noexec, ("not in H.read(output)", "not in result.stdout"))
        old12 = variant(
            live.Live.L12,
            ("evidence = H.read(output).splitlines()", "evidence = result.stdout.splitlines()"),
        )
        try:
            old11(fixture_run)
        except RuntimeError as error:
            assert str(error) == "L11 noexec was not the observed refusal"
        else:
            raise AssertionError("L11 used client output")
        assert not old12(fixture_run)
    print(
        "PASS S2 L11/L12 read fixture work output; 71e client output rejects the same work evidence",
        flush=True,
    )


def S5():
    valid = [
        ("status", "repo"),
        ("status", "repo", T),
        ("status", "repo", "settings", A, T, "--remote"),
        ("status", "repo", "settings", A, T, "--remote", "--token-record-lost"),
        ("start", "repo", "settings", A),
        ("preflight-observe", "repo", "settings", A),
        ("start", "--verify", T, "repo", "settings", A),
        ("abort", "repo", "settings", A, T),
        ("abort", "repo", "settings", A, T, "--token-record-lost"),
        ("hand", "repo", "settings", A, T, "settled", "--token-record-lost"),
        ("hand", "repo", "settings", A, T, "stop", "--token-record-lost"),
    ]
    invalid = [
        ("status", "repo", "settings", A, T),
        ("status", "repo", "settings", A, T, "--token-record-lost"),
        ("status", "repo", "settings", A, T, "--token-record-lost", "--remote"),
        ("status", "repo", "unbound"),
        ("start", "--verify", INV, "repo", "settings", A, "extra"),
        ("preflight-observe", "repo", "settings", A, "extra"),
        ("preflight-observe", "repo", "settings", "invalid-seal"),
        ("abort", "repo", "settings", A, T, "--remote"),
        ("hand", "repo", "settings", A, T, "settled"),
        ("hand", "repo", "settings", A, T, "stop", "extra"),
        ("hand", "repo", "settings", A, T, "settled", "bad\nline"),
    ]
    with fixture() as root:
        shim = root / "python3"
        shim.write_text('#!/bin/sh\nif [ "$3" = - ]; then exit 0; fi\nexit 77\n')
        shim.chmod(0o700)
        env = {**os.environ, "PATH": str(root) + os.pathsep + os.environ["PATH"]}
        for args in [*valid, *invalid]:
            result = subprocess.run(
                ["bash", kit / "run-release.sh", *args],
                env=env,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                timeout=10,
            )
            assert result.returncode == (77 if args in valid else 64), (args[0], result.stderr)
            if args in valid:
                D.validate_cli(args[0], args[1:])
            else:
                with patch.object(D, "bind", side_effect=AssertionError("invalid form dispatched")):
                    denied(lambda args=args: D.main(args))
        # Remove the public argument guard on the real dispatcher as in 71e.
        with (
            patch.object(D, "validate_cli"),
            patch.object(D, "bind", return_value={}) as binding,
            patch.object(D, "Transport"),
            patch.object(D, "operate", return_value=77),
        ):
            assert D.main(invalid[0]) == 77 and binding.called
    print(
        "PASS S5 launcher and Python command forms agree; 71e missing --remote dispatches",
        flush=True,
    )


def N1():
    """Drive the sealed candidate verifier using a tiny pinned producer."""
    with fixture() as root:
        modules = {
            "release_common.py": (
                "def verify_release(release, android):\n"
                "    assert release.is_dir()\n"
                "    assert not (android.parents[1] / 'stray').exists()\n"
            ),
            "release_inputs.py": (
                "LIST_RELATIVE = 'unused'\n"
                "def object_ids(root, inputs, revision): return {}\n"
                "def input_paths(path): return []\n"
            ),
        }
        repo, module, revision, tree = fake_producer(root, modules)
        producer = D.producer_source
        producer.check(repo, revision, tree)
        candidate = root / "candidate" / "release"
        candidate.mkdir(parents=True)
        (candidate / "release-manifest.json").write_text(
            json.dumps(
                {
                    "schema_version": 9,
                    "acceptance": "accepted",
                    "release_id": ID,
                    "android": {"build_number": 76},
                    "outer": {"revision": revision, "input_trees": {}},
                    "kernel": {"release": "6.18.67-gdf319b36fc3d"},
                }
            )
        )
        request = root / "request"
        (request / "host").mkdir(parents=True)
        (request / "verify-candidate.py").write_bytes((kit / "verify-candidate.py").read_bytes())
        (request / "REQUEST.env").write_text(
            f"RELEASE_ID={ID}\nBUILD_NUMBER=76\nPRODUCER={revision}\nPRODUCER_TREE={tree}\n"
        )
        code = (kit / "host/producer.py").read_text()
        helper = request / "host/producer.py"
        helper.write_text(code)

        def verify():
            return subprocess.run(
                [sys.executable, "-I", "-B", request / "verify-candidate.py", repo, candidate],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                check=False,
                timeout=90,
            )

        (repo / "stray").write_text("written after transfer\n")
        result = verify()
        assert result.returncode == 0, result.stderr
        assert "PASS fetched signed build 76 identity" in result.stdout
        denied(lambda: producer.check(repo, revision, tree))
        late_check = "check(repo, revision, tree, allow_untracked=True)"
        assert code.count(late_check) == 1
        helper.write_text(code.replace(late_check, "check(repo, revision, tree)"))
        assert verify().returncode != 0, "71f checkout guard accepted untracked file"
        helper.write_text(code)
        module.write_text("frozen = False\n")
        assert verify().returncode != 0, "tracked edit accepted"
        module.write_text("frozen = True\n")
        obj = (
            f"tree {tree}\nparent {revision}\nauthor Fixture <fixture> 1000 +0000\n"
            "committer Fixture <fixture> 1000 +0000\n\nSame tree with another HEAD\n"
        ).encode()
        new_head = (
            subprocess.run(
                ["git", "-C", repo, "hash-object", "-t", "commit", "-w", "--stdin"],
                input=obj,
                capture_output=True,
                check=True,
                timeout=20,
            )
            .stdout.decode()
            .strip()
        )
        producer.git(repo, "update-ref", "HEAD", new_head)
        assert verify().returncode != 0, "different HEAD accepted"
    print(
        "PASS N1 candidate accepts late untracked file; 71f guard, tracked edit, and moved HEAD refuse"
    )


selected = sys.argv[2:] or [f"X{n}" for n in range(1, 18)]
if any(name.startswith("X") for name in selected):
    for check in (M1_S6, M2, M3_S4, S1, S2, S5):
        check()
for name in selected:
    if name not in {"N1", "M4", "M4Inventory", *(f"X{n}" for n in range(1, 18))}:
        raise SystemExit("unknown fixture: " + name)
    globals()[name]()
