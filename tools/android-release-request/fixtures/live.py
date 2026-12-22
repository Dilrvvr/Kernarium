# SPDX-License-Identifier: GPL-2.0-or-later
"""Operator-only real user-manager fixture driver for design r4.

Run with the job lock held. Both paths are explicit, and the SSH alias must
already authenticate back to this host so L5 can cut an actual connection.
"""

import argparse
import datetime
import io
import json
import os
import pwd
import re
import secrets
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, nullcontext, redirect_stdout
from functools import wraps
from importlib import import_module
from inspect import signature
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch


def parse_args():
    parser = argparse.ArgumentParser()
    parser.add_argument("kit", metavar="KIT")
    parser.add_argument("fixture_parent", metavar="FIXTURE_PARENT")
    parser.add_argument("ssh_alias", metavar="FIXTURE_SSH_ALIAS")
    parser.add_argument("--only", metavar="L5,L17")
    parser.add_argument("--repeat", type=int, metavar="N")
    parser.add_argument("--keep-failed", action="store_true")
    args = parser.parse_args()
    if args.repeat is not None and (args.only is None or args.repeat < 1):
        parser.error("--repeat needs --only and a positive count")
    return args


ARGS = parse_args() if __name__ == "__main__" else None
KIT = Path(ARGS.kit if ARGS is not None else sys.argv[1]).resolve()
sys.path.insert(0, str(KIT / "requests/unit-kit"))
H = import_module("unit")

sys.path.insert(0, str(KIT / "host"))
D = import_module("driver")

ARCHIVE = D.import_file("fixture_archive", KIT / "host/key-archive.py")
SIGNING = D.import_file("fixture_signing", Path(__file__).with_name("signing.py"))
SSH_CLIENT = (
    "ssh",
    "-o",
    "BatchMode=yes",
    "-o",
    "ConnectTimeout=5",
    "-S",
    "none",
    "-o",
    "StrictHostKeyChecking=yes",
    "-o",
    "UpdateHostKeys=no",
    "-o",
    "CheckHostIP=no",
    "-o",
    "ClearAllForwardings=yes",
    "-o",
    "PermitLocalCommand=no",
)
ID = D.PIN["RELEASE_ID"]
FIXTURE_DAY = datetime.datetime.strptime(ID[:8], "%Y%m%d").date()


PREFLIGHT = D.import_file("fixture_preflight", Path(__file__).with_name("preflight.py"))
BOOTSTRAP_TOOLS = ("/usr/bin/python3", "/usr/bin/timeout", "ssh")
# Includes commands reached through the production helpers and the controls.
ROW_TOOLS = (
    *BOOTSTRAP_TOOLS,
    "/bin/false",
    "/bin/bash",
    "/bin/sleep",
    "/bin/true",
    "/usr/bin/env",
    "/usr/bin/touch",
    sys.executable,
    "busctl",
    "bash",
    "cat",
    "chmod",
    "env",
    "findmnt",
    "git",
    "grep",
    "loginctl",
    "mv",
    "ps",
    "sha256sum",
    "systemctl",
    "systemd-run",
    "tar",
    "timeout",
)
LOGIN_ENV = (
    "PATH",
    "HOME",
    "USER",
    "LOGNAME",
    "SHELL",
    "LANG",
    "TERM",
    "TZ",
    "XDG_RUNTIME_DIR",
    "DBUS_SESSION_BUS_ADDRESS",
)
# The manager's permitted desktop and agent names are never sampled from SSH.
LOGIN_QUERY = (
    "import json,os,sys; from pathlib import Path; "
    "print(json.dumps(dict(challenge=Path(sys.argv[1]).read_text(), uid=os.getuid(), "
    "cwd=os.getcwd(), mask=os.umask(0), env={k:os.environ[k] for k in sys.argv[2:] if k in os.environ})))"
)


@contextmanager
def login_context(sample, scratch):
    account = pwd.getpwuid(os.getuid())
    H.require(
        sample["uid"] == os.getuid()
        and Path(sample["cwd"]).resolve() == Path(account.pw_dir).resolve(),
        "fixture SSH must log in as the same account in its home",
    )
    env = {key: sample["env"][key] for key in LOGIN_ENV if key in sample["env"]}
    H.require(
        env.get("PATH") and env.get("HOME") == account.pw_dir,
        "fixture SSH login PATH or HOME missing",
    )
    runtime = f"/run/user/{os.getuid()}"
    H.require(
        env.get("XDG_RUNTIME_DIR", runtime) == runtime, "fixture SSH runtime directory mismatch"
    )
    env.update(XDG_RUNTIME_DIR=runtime, TMPDIR=str(scratch))
    cwd, original = Path.cwd(), dict(os.environ)
    mask = os.umask(sample["mask"])
    try:
        os.chdir(account.pw_dir)
        os.environ.clear()
        os.environ.update(env)
        yield
    finally:
        os.umask(mask)
        os.chdir(cwd)
        os.environ.clear()
        os.environ.update(original)


def failure_text(argv, status, stderr):
    raw = stderr.encode() if isinstance(stderr, str) else stderr or b""
    return f"{Path(argv[0]).name} exit={status} stderr={raw[-300:].decode(errors='replace')!r}"


def error_location(error):
    frame = traceback.extract_tb(error.__traceback__, limit=-1)[0]
    return f"{Path(frame.filename).name}:{frame.lineno}"


def check_tools(tools):
    missing = [tool for tool in dict.fromkeys(tools) if shutil.which(tool) is None]
    for tool in missing:
        print(f"fixture preflight: missing executable {tool}", file=sys.stderr, flush=True)
    if missing:
        raise SystemExit(1)


def redacted_tail(data, values):
    start = max(0, len(data) - 600)
    if not values:
        return data[start:]
    pattern = b"|".join(map(re.escape, values))
    pieces = []
    for match in re.finditer(pattern, data):
        if match.end() > start:
            pieces.extend((data[start : match.start()], b"<binding>"))
            start = match.end()
    pieces.append(data[start:])
    return b"".join(pieces)


class FixtureDate(datetime.date):
    @classmethod
    def today(cls):
        return FIXTURE_DAY


class FixtureTransport(D.Transport):
    """Use the real user manager with generated bindings and a local fixture transport."""

    unavailable = False

    def __init__(self, repo, bindings, seal, failures=None):
        super().__init__(repo, bindings, seal)
        self.env.update(
            {key: os.environ[key] for key in (*LOGIN_ENV, "TMPDIR") if key in os.environ}
        )
        self.failures = failures
        self.command = threading.local()

    def command_failed(self, argv, status, stderr):
        detail = failure_text(argv, status, stderr)
        self.command.failure = detail
        if self.failures is not None:
            self.failures.append(detail)

    def check_producer(self):
        # Real Git admission and immutable source loading are covered offline.
        pass

    def local(self, argv, bound, data=None, run=None, stream=None, remote=False, env=None):
        if list(argv[:3]) == ["ssh", "-O", "check"]:
            if self.unavailable:
                raise H.Unknown("fixture connection unavailable")
            return b""
        self.command.failure = None
        try:
            return super().local(argv, bound, data, run, stream, remote, env)
        except H.Refusal as error:
            if self.command.failure:
                error.add_note(self.command.failure)
            raise

    def ssh(self, argv, bound=50, data=None, run=None, stream=None, mac_bound=None):
        if self.unavailable:
            raise H.Unknown("fixture connection unavailable")
        return self.local(
            argv, mac_bound if mac_bound is not None else bound, data, run, stream, remote=True
        )


class FixtureJob(D.Job):
    def unit_gate(self, step, *args, **kwargs):
        try:
            return super().unit_gate(step, *args, **kwargs)
        except H.Refusal as error:
            error.fixture_unit = (self.t.path(self.T), step)
            raise


def environment_units(host, transport):
    login, helper, sha = transport.login, transport.remote_helper, transport.hash
    for step in ("shape-prep", "probe1", "keys"):
        expected = H.E(host, step, [], login, transport.bind_remote, helper, sha)
        yield H.systemd(expected["unit"], expected["properties"], expected["argv"])
    with patch.object(transport, "ssh", side_effect=lambda argv, *_args, **_kwargs: argv):
        yield D.Transport.fenced(transport, host.token, "fixture-manager-env", "boot", bound=20)
    yield H.F(host, "probe1", "{}", login["env"], helper, sha)


def synced_after(action, transition, paths):
    """Observe successful syncs of the named inodes after the mutation is visible."""

    def identity(info):
        return info.st_dev, info.st_ino

    pending = {identity(path.stat()) for path in paths}
    H.require(not transition(), "L17 transition already visible before mutation")
    owner, name = (H.fcntl, "fcntl") if sys.platform == "darwin" else (os, "fsync")
    original = getattr(owner, name)

    def observe(fd, *args):
        result = original(fd, *args)
        if (not args or args == (H.fcntl.F_FULLFSYNC,)) and transition():
            pending.discard(identity(os.fstat(fd)))
        return result

    with patch.object(owner, name, observe):
        action()
    return not pending


class Live:
    def __init__(self, root):
        self.root = root
        self.units = []
        self.leaves = []
        self.runtime_dirs = []
        self.tokens = set()
        self.failures = []
        self.children = []
        self.unit_runs = {}

    def R(self, argv, bound=30):
        try:
            result = subprocess.run(
                argv,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                timeout=bound,
                check=False,
            )

        except subprocess.TimeoutExpired as error:
            error.add_note(failure_text(argv, 124, error.stderr))
            raise
        if result.returncode:
            self.failures.append(failure_text(argv, result.returncode, result.stderr))
        result.stdout = result.stdout.decode("utf-8", errors="replace")
        result.stderr = result.stderr.decode("utf-8", errors="replace")
        return result

    def spawn(self, argv, **kwargs):
        log = self.root / ("client-stderr-" + secrets.token_hex(8))
        with log.open("xb") as stderr:
            child = subprocess.Popen(argv, stderr=stderr, **kwargs)
        self.children.append((child, argv, log))
        return child

    def unit_tails(self, unit=None):
        if unit is None:
            # Outside a unit gate, use the latest log from this fixture case.
            latest = None
            for run in self.unit_runs:
                try:
                    with H.directory(run / "logs") as parent:
                        for name in os.listdir(parent):
                            if not re.fullmatch(r"[a-z0-9-]+\.(out|final)", name):
                                continue
                            info = os.stat(name, dir_fd=parent, follow_symlinks=False)
                            if stat.S_ISREG(info.st_mode) and (
                                latest is None or info.st_mtime_ns > latest[0]
                            ):
                                latest = info.st_mtime_ns, run, name.split(".")[0]
                except OSError:
                    continue
            if latest is None:
                return ""
            unit = latest[1:]
        run, step = unit
        bindings = self.unit_runs[run]
        secrets_to_mask = sorted(
            {os.fsencode(value) for value in bindings if value}, key=len, reverse=True
        )
        overlap = max(map(len, secrets_to_mask), default=0)
        parts = []
        with H.directory(run / "logs") as parent:
            for extension in ("out", "final"):
                name = f"{step}.{extension}"
                text = "<absent or unreadable>"
                try:
                    fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=parent)
                    try:
                        info = os.fstat(fd)
                        if stat.S_ISREG(info.st_mode):
                            offset = max(0, info.st_size - 600 - overlap)
                            data = os.pread(fd, 600 + overlap, offset)
                            text = repr(
                                redacted_tail(data, secrets_to_mask).decode(
                                    "utf-8", errors="replace"
                                )
                            )
                    finally:
                        os.close(fd)
                except OSError:
                    pass
                parts.append(f"{name}={text}")
        return " ".join(parts)

    def unit(self, label, argv, properties=None, wait=False):
        name = f"r38-fixture-{label}-{secrets.token_hex(16)}"
        service = name + ".service"
        self.units.append(service)
        prefix = {
            "ExitType": "main",
            "SendSIGKILL": "yes",
            "KillMode": "control-group",
            "TimeoutStopSec": "2s",
            "Restart": "no",
            "WorkingDirectory": str(self.root),
            "LimitCORE": "0",
            "UMask": "0077",
        }
        prefix.update(properties or {})
        if prefix.get("RuntimeDirectory") == "$fixture":
            prefix["RuntimeDirectory"] = name
            self.runtime_dirs.append(Path(f"/run/user/{os.getuid()}") / name)
        options = ["--wait"] if wait else []
        return service, self.R(H.systemd(service, prefix, argv, *options))

    def until(self, condition, seconds=8):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            result = condition()
            if result:
                return result
            time.sleep(0.1)
        return False

    def stop(self, name):
        self.R(["systemctl", "--user", "stop", name], 12)

    def alive(self, pid, unit):
        try:
            raw = Path(f"/proc/{pid}/cgroup").read_text()
            return raw.rstrip().endswith("/" + unit)
        except FileNotFoundError:
            return False

    def L1(self, mutant=False):
        handoff = self.root / ("L1-" + secrets.token_hex(8))
        script = (
            "import os,pathlib,signal,sys,time; pid=os.fork(); "
            "os.setsid() if pid==0 else None\n"
            "if pid==0:\n"
            " signal.signal(signal.SIGTERM,signal.SIG_IGN)\n"
            " child=os.fork()\n"
            " if child: pathlib.Path(sys.argv[1]).write_text(f'{os.getpid()} {child}\\n')\n"
            " while True: time.sleep(1)\n"
            "else:\n"
            " while True: time.sleep(1)"
        )
        name, result = self.unit(
            "l1",
            ["/usr/bin/python3", "-I", "-B", "-c", script, str(handoff)],
            {"KillMode": "process" if mutant else "control-group", "RuntimeMaxSec": "20s"},
        )
        if result.returncode or not self.until(
            lambda: handoff.is_file() and handoff.stat().st_size
        ):
            raise RuntimeError("fixture service failed to start")
        pids = [int(word) for word in handoff.read_text().split()]
        self.leaves.extend((pid, name) for pid in pids)
        cgroup = Path(f"/sys/fs/cgroup{H.show(name, 'ControlGroup')['ControlGroup']}")
        current = set((cgroup / "cgroup.procs").read_text().splitlines())
        if not all(str(pid) in current for pid in pids):
            return False
        self.stop(name)
        success = bool(self.until(lambda: not any(self.alive(pid, name) for pid in pids), 4))
        self.clean_leaves()
        return success

    def L2(self, mutant=False):
        result = []
        for case in ("success", "failure", "timeout", "stop", "kill"):
            payload = (
                ["/bin/true"]
                if case == "success"
                else ["/bin/false"]
                if case == "failure"
                else ["/bin/sleep", "12"]
            )
            properties = {
                "RuntimeDirectory": "$fixture",
                "RuntimeDirectoryMode": "0700",
                "RuntimeDirectoryPreserve": "yes" if mutant else "no",
                "RuntimeMaxSec": "2s" if case == "timeout" else "10s",
            }
            name, code = self.unit(
                "l2", payload, properties, wait=case in ("success", "failure", "timeout")
            )
            path = self.runtime_dirs[-1]
            if case in ("stop", "kill"):
                if code.returncode:
                    raise RuntimeError("fixture stop service failed to start")
                if case == "kill":
                    self.R(
                        [
                            "systemctl",
                            "--user",
                            "kill",
                            "--kill-whom=main",
                            "--signal=SIGKILL",
                            name,
                        ]
                    )
                else:
                    self.stop(name)
            result.append(bool(self.until(lambda path=path: not path.exists(), 4)))
        return all(result)

    def L3(self, mutant=False):
        properties = {
            "RuntimeDirectory": "$fixture",
            "RuntimeDirectoryMode": "0700",
            "RuntimeDirectoryPreserve": "no",
        }
        if not mutant:
            properties["RuntimeMaxSec"] = "2s"
        _, out = self.unit("l3", ["/bin/sleep", "4"], properties, wait=True)
        final = H.wait_result(out.stdout + out.stderr)
        return (
            out.returncode != 0
            and final is not None
            and final[0] == "timeout"
            and not self.runtime_dirs[-1].exists()
        )

    def L14(self, mutant=False):
        root = self.root / ("rename-" + secrets.token_hex(8))
        H.D1(root)
        source = root / "source"
        target = root / "target"
        H.D1(source)
        H.D1(target)
        with H.flock(root / "fence"):
            try:
                with H.flock(root / "fence", 0):
                    return False
            except BlockingIOError:
                pass
            if mutant:
                return self.R(["mv", "-T", source, target]).returncode != 0
            try:
                with H.directory(root) as fd:
                    H.noreplace(fd, fd, "source", "target")
            except FileExistsError:
                return source.is_dir() and target.is_dir()
            return False

    def fresh(self, label):
        path = self.root / (label + "-" + secrets.token_hex(8))
        H.D1(path)
        token = secrets.token_hex(16)
        self.tokens.add(token)
        host = H.Host(path, token)
        host.parents()
        H.D1(host.run)
        return host

    def driver_fixture(self, label, stage="PROBE", bootstrap=True):
        root = self.root / (label + "-" + secrets.token_hex(8))
        H.D1(root)
        for name in ("runs", "work", "authority", "keys"):
            H.D1(root / name)
        ledger = root / "authority/numbers"
        H.D2(ledger, b"75\n")
        bindings = {
            "REMOTE_ALIAS": "fixture",
            "REMOTE_WORK": str(root / "work"),
            "REMOTE_TREE": str(root / "tree"),
            "REMOTE_PRODUCER": str(root / "producer"),
            "REMOTE_SYNC": str(root / "sync"),
            "REMOTE_CONVERTER": str(root / "converter"),
            "REMOTE_SDK": str(root / "sdk"),
            "COORDINATOR_KEY_PARENT": str(root / "keys"),
            "LOCAL_JOB_LOCK": str(root / "authority/local-lock"),
            "GLOBAL_BUILD_LEDGER": str(ledger),
            "SIGNING_CERTIFICATE_INVENTORY": str(root / "certificate-inventory"),
        }
        bindings_path = root / "bindings"
        H.D2(
            bindings_path,
            "".join(f"{name}='{value}'\n" for name, value in bindings.items()).encode(),
        )
        transport = FixtureTransport(
            root,
            D.bind(str(bindings_path)),
            H.digest((KIT / "SHA256SUMS").read_bytes()),
            self.failures,
        )
        token = secrets.token_hex(16)
        self.tokens.add(token)
        run = root / "runs" / token
        H.D1(run)
        H.D1(run / "logs")
        H.D2(run / "advance.lock", b"")
        H.D2(run / "run.lock", b"")
        record = D.new_record(transport, token, "release", "-")
        H.D2(run / "token", D.encode(record))
        D.state_write(
            run,
            {
                "token": token,
                "state": stage,
                "mode": "release",
                "sub": "driver",
                "since": D.timestamp(),
                "boot": "-",
            },
        )
        host = H.Host(root / "work", token)
        self.unit_runs[host.run] = tuple(bindings.values())
        if bootstrap:
            transport.install_H()
            host.parents()
            H.D1(host.run)
            for name in ("probe", "logs", "stage", "tmp"):
                H.D1(host.run / name)
        return SimpleNamespace(
            root=root,
            transport=transport,
            run=run,
            host=host,
            job=FixtureJob(transport, run, record),
            ledger=ledger,
            token=token,
            keys=root / "keys",
        )

    def operator(self, fixture, action, *args):
        stdout = io.StringIO()
        with patch.object(D, "RUNS", fixture.run.parent), redirect_stdout(stdout):
            status = D.operate(action, fixture.transport, fixture.token, list(args))
        return status, stdout.getvalue()

    def setup_dummy(self, fixture):
        entries = ARCHIVE.dummy(fixture.token)
        archive, manifest = ARCHIVE.archive(entries)
        sources = fixture.keys / "lineage-24"
        H.D1(sources)
        for name, (link, value) in entries.items():
            if link:
                (sources / name).symlink_to(value)
            else:
                H.D2(sources / name, value)
        return archive, manifest, sources

    def fixture_locks(self, fixture):
        host = fixture.host
        fixture.job.mac(
            "local-lock.py",
            "acquire",
            fixture.transport.bindings["LOCAL_JOB_LOCK"],
            fixture.job.owner,
            record=False,
        )
        H.lock_acquire(host, ID)
        assert fixture.job.local_owner() == host.owner() == "held by T"

    def helper_variant(self, fixture, old, new):
        transport = fixture.transport
        program = transport.helper_bytes.decode()
        H.require(program.count(old) == 1, "fixture patch site")
        transport.helper_bytes = program.replace(old, new, 1).encode()
        transport.hash = H.digest(transport.helper_bytes)
        transport.remote_helper = transport.work / "r38-bin" / f"unit-{transport.hash}.py"
        transport.install_H()
        record = D.new_record(transport, fixture.token, "release", "-")
        H.D2(fixture.run / "token", D.encode(record), replace=True)
        fixture.job.record = record

    def stream_fixture(self, label, stop_at="none"):
        fixture = self.driver_fixture(label, "KEYS")
        job = self.native_shapes(fixture)
        archive, manifest, _ = self.setup_dummy(fixture)
        H.D2(fixture.run / "keys-manifest", manifest)
        H.D2(fixture.host.run / "keys-manifest", manifest)
        stub = (
            '        if step=="sign":\n'
            "            keys=receive_keys(host,step,runtime,inv,int(size),archive,manifest)\n"
            '            D2(host.run/"stream-complete",b"ok\\n")\n'
            "            time.sleep(18)\n"
            "            return\n"
        )
        self.helper_variant(
            fixture,
            '        if step == "sign":\n            target_file =',
            stub + '        if step == "sign":\n            target_file =',
        )
        if stop_at == "before-open":
            before = "    nodump()\n    with directory(host.runtime / runtime) as parent:"
            pause = '    nodump()\n    D2(host.run/"writer-paused",b"before open\\n")\n    os.kill(os.getpid(),signal.SIGSTOP)\n    with directory(host.runtime/runtime) as parent:'
            self.helper_variant(fixture, before, pause)
        if stop_at == "after-open":
            before = '        fd = fifo_open(parent, "in-" + inv, inode)\n        count = 0'
            pause = '        fd=fifo_open(parent,"in-"+inv,inode)\n        D2(host.run/"writer-paused",b"open\\n")\n        os.kill(os.getpid(),signal.SIGSTOP)\n        count=0'
            self.helper_variant(fixture, before, pause)
        if stop_at == "after-eof":
            point = '        D2(\n            host.run / (step + ".out"),\n            (f"wrote {count}\\n" if count == int(size) else f"short {count}\\n").encode(),\n        )'
            self.helper_variant(
                fixture,
                point,
                point
                + '\n        D2(host.run/"writer-paused",b"after EOF\\n")\n        os.kill(os.getpid(),signal.SIGSTOP)',
            )
        words = [
            ID,
            "76",
            "a" * 64,
            "b" * 64,
            str(len(archive)),
            H.digest(archive),
            H.digest(manifest),
        ]
        job.begin("sign", words)
        ready = job.poll("sign", lambda report: report["ready"] is not None)["ready"]
        values = dict(field.split("=", 1) for field in ready.split())
        job.inv = values["inv"]
        runtime_name = f"r38-sign-{fixture.token}"
        writer = job.expected(
            "keys", [values["inv"], values["fifo"], str(len(archive)), runtime_name]
        )
        fixture.runtime = fixture.host.runtime / runtime_name
        fixture.archive = archive
        fixture.writer = writer
        fixture.signer = H.unit_name("sign", fixture.token)
        fixture.command = H.systemd(
            writer["unit"], writer["properties"], writer["argv"], "--pipe", "--wait", "--quiet"
        )
        H.D2(
            fixture.run / "keys-intent",
            f"token={fixture.token} inv={values['inv']} fifo={values['fifo']} size={len(archive)} sha256={H.digest(archive)} manifest={H.digest(manifest)}\n".encode(),
        )
        return fixture

    def stop_writer(self, fixture):
        self.stop(fixture.writer["unit"])
        self.stop(fixture.signer)
        assert self.until(
            lambda: (
                fixture.host.empty(fixture.writer["unit"]) and fixture.host.empty(fixture.signer)
            )
        )

    def L5(self, mutant=False):
        for cut in ("before-open", "midstream", "after-eof", "ssh-drop"):
            fixture = self.stream_fixture("l5", cut)
            args = fixture.command
            if cut == "ssh-drop":
                args = [
                    *SSH_CLIENT,
                    self.fixture_ssh,
                    shlex.join(["timeout", "-k", "3", "45", *args]),
                ]
            writer = self.spawn(args, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL)
            try:
                if cut == "before-open":
                    assert self.until(
                        lambda fixture=fixture: (fixture.host.run / "writer-paused").exists()
                    )
                elif cut == "after-eof":
                    writer.stdin.write(fixture.archive)
                    writer.stdin.close()
                    assert self.until(
                        lambda fixture=fixture: (fixture.host.run / "writer-paused").exists()
                    )
                    assert self.until(
                        lambda fixture=fixture: (fixture.host.run / "stream-complete").exists()
                    )
                else:
                    assert self.until(
                        lambda fixture=fixture: not fixture.host.empty(fixture.writer["unit"])
                    )
                    writer.stdin.write(fixture.archive[:16384])
                    writer.stdin.flush()
                assert writer.poll() is None
                writer.kill()
                writer.wait(timeout=8)
                if not writer.stdin.closed:
                    writer.stdin.close()
                _, shown = self.operator(fixture, "status", "--remote")
                fields = json.loads(shown.splitlines()[-1])
                occupied = not fixture.host.empty(fixture.writer["unit"])
                writer_ended = "yes" if mutant else fields["writer ended"]
                if occupied and writer_ended == "yes":
                    return False
                # The signer must accept only the full EOF case.
                marker = fixture.host.run / "stream-complete"
                if (cut == "after-eof") != marker.exists():
                    return False
            finally:
                if writer.poll() is None:
                    writer.kill()
                    writer.wait(timeout=8)
                if not writer.stdin.closed:
                    writer.stdin.close()
                self.stop_writer(fixture)
            if fixture.runtime.exists():
                return False
            second = self.R(fixture.command, 12)
            if second.returncode == 0 or fixture.runtime.exists():
                return False
        return True

    def L15(self, mutant=False):
        fixture = self.stream_fixture("l15", "after-open")
        self.fixture_locks(fixture)
        writer = self.spawn(
            ["timeout", "-k", "2", "3", *fixture.command],
            stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
        )
        try:
            assert self.until(lambda: (fixture.host.run / "writer-paused").exists())
            writer.wait(timeout=8)
            writer.stdin.close()
            assert not fixture.host.empty(fixture.writer["unit"])
            _, shown = self.operator(fixture, "status", "--remote")
            fields = json.loads(shown.splitlines()[-1])
            writer_ended = "yes" if mutant else fields["writer ended"]
            if writer_ended != "no":
                return False
            for command in (("release-remote-lock",), ("settled", "fixture")):
                try:
                    self.operator(fixture, "hand", *command)
                except H.Refusal:
                    pass
                else:
                    return False
            return (
                not fixture.host.empty(fixture.writer["unit"])
                and fixture.host.owner() == "held by T"
            )
        finally:
            if writer.poll() is None:
                writer.kill()
                writer.wait(timeout=8)
            if not writer.stdin.closed:
                writer.stdin.close()
            self.stop_writer(fixture)

    def native_shapes(self, fixture, *, short_probe1=False):
        job = fixture.job
        if short_probe1:
            point = (
                '    record = final_record(result.stdout, result.returncode, expected["unit"], inv)'
            )
            inject = (
                '    if step == "probe1":\n'
                '        result.stdout = re.sub(r"(?m)^(Running as unit: [^;\\n]+); invocation ID: [a-f0-9]{32}$",r"\\1",result.stdout)\n'
                '        require(f\'Running as unit: {expected["unit"]}\\n\' in result.stdout, "fixture short wait header")\n'
                '        D2(host.run/"probe/short-wait.probe1", b"short header exercised\\n")\n'
            )
            self.helper_variant(fixture, point, inject + point)
        job.t.read_login(job.T)
        job.boot = job.t.login["boot"]
        H.D2(fixture.host.run / "probe/login", H.canonical(job.t.login) + b"\n")
        # Preserve the login/binding order used by E when it constructs argv.
        job.t.login = json.loads(H.read(fixture.host.run / "probe/login"))

        def poll(step, condition, *, deadline=None):
            def read():
                info = json.loads(job.remote("watch", step, record=False))
                return info if condition(info) else False

            seconds = 55 if deadline is None else min(55, deadline - time.monotonic())
            result = self.until(read, seconds)
            H.require(result, "native fixture unit didn't reach its observation")
            return result

        job.poll = poll
        for step in H.STEPS:
            self.units.extend(
                (
                    H.unit_name(step, job.T),
                    H.unit_name(step, job.T, True),
                    H.unit_name("m-submit-" + step, job.T),
                )
            )
        job.P1()
        if short_probe1:
            H.require(
                H.read(fixture.host.run / "probe/short-wait.probe1") == "short header exercised\n",
                "fixture did not exercise short wait header",
            )
            print("PASS fixture probe1 accepted injected short systemd-run wait header", flush=True)
        return job

    def L10(self, mutant=False, perturbations=("limit", "env")):
        result = []
        for perturbation in perturbations:
            fixture = self.driver_fixture("l10")
            job = self.native_shapes(fixture, short_probe1=True)
            archive, manifest, _ = self.setup_dummy(fixture)
            H.D2(fixture.host.run / "probe/keys-manifest", manifest)
            if mutant == "skip-step":
                self.helper_variant(
                    fixture,
                    '    check_environment(environment, expected["env"])',
                    "    check_environment({k:v for k,v in environment.items() if k not in STEP_VARIABLES},\n"
                    '                      {k:v for k,v in expected["env"].items() if k not in STEP_VARIABLES})',
                )
            elif mutant:
                self.helper_variant(
                    fixture,
                    "    fingerprint(host, step, actual)",
                    "    D2(host.run/'probe'/f'fp.{step}',b'shared=equal step=valid\\n')",
                )
            words = [
                ID,
                "76",
                "0" * 64,
                "0" * 64,
                str(len(archive)),
                H.digest(archive),
                H.digest(manifest),
            ]
            template = job.expected("shape-sign", words)
            argv = list(template["argv"])
            properties = dict(template["properties"])
            if perturbation == "limit":
                properties["LimitNOFILE"] = "32:32"
            elif perturbation == "env":
                argv.insert(2, "MAGISK_BOOT_LOG_DIR=/fixture")
            else:
                argv = [
                    arg.replace("R38_STEP=shape-sign", "R38_STEP=shape-mismatch") for arg in argv
                ]
            start = self.R(H.systemd(template["unit"], properties, argv), 15)
            if start.returncode:
                raise RuntimeError("L10 injection refused at submission instead of fingerprint")
            ready = fixture.host.run / "shape-sign.ready"
            try:
                assert self.until(
                    lambda fixture=fixture, ready=ready, template=template: (
                        ready.is_file() or fixture.host.empty(template["unit"])
                    ),
                    12,
                )
                result.append(not ready.exists())
            finally:
                self.stop(template["unit"])
        return all(result)

    def L20_manager_environment(self, mutant=False):
        fixture = self.driver_fixture("l20-manager-env")
        fixture.transport.read_login(fixture.token)
        names = ("QT_ACCESSIBILITY", "GPG_AGENT_INFO", "SSH_AUTH_SOCK")
        observed = []
        for index, argv in enumerate(environment_units(fixture.host, fixture.transport)):
            first = argv.index("/usr/bin/env")
            options = argv[:first]
            if mutant:
                options = [
                    word for word in options if not word.startswith("--property=UnsetEnvironment=")
                ]
            evidence = fixture.host.run / f"manager-environment-{index}"
            # Exercise the actual unit properties with a stand-in first executable.
            # Per-unit input simulates inherited names without changing the manager.
            probe = (
                "import json,os,sys; from pathlib import Path; "
                "Path(sys.argv[1]).write_text(json.dumps([k for k in sys.argv[2:] if k in os.environ]))"
            )
            result = self.R(
                [
                    *options,
                    "--wait",
                    *[f"--setenv={name}=fixture" for name in names],
                    "/usr/bin/python3",
                    "-I",
                    "-B",
                    "-c",
                    probe,
                    str(evidence),
                    *names,
                ],
                30,
            )
            H.require(result.returncode == 0, "L20 environment probe could not run")
            observed.append(json.loads(evidence.read_text()))
        if mutant:
            H.require(observed == [list(names)] * 5, "L20 injected unit environment missing")
        elif observed == [[]] * 5:
            print(
                "L20 manager extras absent in shape, run, write-keys, fenced and final units",
                flush=True,
            )
        return observed == [[]] * 5

    def L20(self, mutant=False):
        if mutant == "skip-step":
            return self.L10(mutant, ("step",))
        fixture = self.driver_fixture("l20")
        job = self.native_shapes(fixture, short_probe1=True)
        if mutant:
            self.helper_variant(
                fixture,
                'check_base(shared, json.loads(read(host.run / "probe/base")))',
                'check_base(record,json.loads(read(host.run/"probe/base")))',
            )
        try:
            original_validate = job.validate_unit

            def cross_uid(*args, **kwargs):
                uid = job.t.login["uid"]
                with patch.object(D.os, "getuid", return_value=uid + 1):
                    return original_validate(*args, **kwargs)

            job.validate_unit = cross_uid
            job.P11()
            self.units.extend(H.unit_name("m-" + name, job.T) for name in ("probe-keys-manifest",))
            job.P7()
        except H.Refusal:
            if mutant:
                return False
            raise

        def refuses(call):
            try:
                call()
            except H.Refusal:
                return True
            return False

        base = json.loads(H.read(fixture.host.run / "probe/base"))
        for step in ("shape-prep", "shape-build", "shape-sign", "shape-cmp"):
            evidence = json.loads(H.read(fixture.host.run / "probe" / f"fingerprint.{step}"))
            H.check_base(evidence["shared"], base)
            effective = evidence["step"]["properties"]
            env = evidence["step"]["environment"]
            for name in effective:
                if not refuses(
                    lambda effective=effective, name=name: H.check_readback(
                        effective, {**effective, name: "invalid fixture property"}
                    )
                ):
                    return False
            for name in env:
                if not refuses(
                    lambda env=env, name=name: H.check_environment(
                        {**env, name: "wrong fixture value"}, env
                    )
                ):
                    return False

            def variations(value):
                yield "wrong fixture value"
                if isinstance(value, dict):
                    for name, child in value.items():
                        for substitution in variations(child):
                            yield {**value, name: substitution}

            for field in base:
                for value in variations(evidence["shared"][field]):
                    if not refuses(
                        lambda evidence=evidence, field=field, value=value: H.check_base(
                            {**evidence["shared"], field: value}, base
                        )
                    ):
                        return False
        return self.L10(False, ("step",))

    def published_builder(self, fixture, alteration):
        transport, work = fixture.transport, fixture.host.work
        tree = Path(transport.bindings["REMOTE_TREE"])
        producer = Path(transport.bindings["REMOTE_PRODUCER"])
        sync = Path(transport.bindings["REMOTE_SYNC"])
        sdk = Path(transport.bindings["REMOTE_SDK"])
        tools = fixture.root / "builder-bin"
        H.D1(tools)
        H.D1(sdk)
        for path, value in (
            (work / "stamp-prepared", b"new prepared fixture producer"),
            (work / "u6-build.number", b"76\n"),
            (work / "u6-prep.done", b"rc=0\n"),
            (work / "u6-build.done", b"rc=0\n"),
            (work / "prep-out/heads.txt", b"fixture\n"),
            (sync / "sync.done", b"rc=0\n"),
            (tree / "out-andarium-user/.lineage24-build-variant", b"user\n"),
            (Path(fixture.job.target), b"fixture target files\n"),
        ):
            path.parent.mkdir(parents=True, exist_ok=True)
            H.D2(path, value)
        for phase in ("check", "pin", "mesa", "access", "preflight", "apply", "port"):
            H.D2(work / f"stamp-{phase}", b"ok\n")
        verifiers = producer / "android/lineage-24/tools"
        verifiers.mkdir(parents=True)
        for tool in ("verify-aosp-patches", "verify-mesa-venus-source"):
            H.D2(verifiers / f"{tool}.py", b"raise SystemExit(0)\n")
        for name, script in (
            (
                "git",
                'case "$3" in rev-parse) printf "%s\\n" "$FIXTURE_HEAD";; status) ;; *) exit 2;; esac',
            ),
            ("getent", 'printf "builder:x:5:5::%s:/bin/bash\\n" "$FIXTURE_HOME"'),
            ("df", 'printf "header\\nfixture 900000000 0 800000000 1%% /\\n"'),
        ):
            H.D2(tools / name, f"#!/bin/sh\n{script}\n".encode(), mode=0o700)
        transport.env.update(
            PATH=str(tools) + os.pathsep + transport.env["PATH"],
            FIXTURE_HEAD=D.PIN["PRODUCER"],
            FIXTURE_HOME=str(fixture.root),
        )
        if alteration == "stamp":
            H.D2(work / "stamp-prepared", b"changed prepared stamp\n", replace=True)

    def L21(self, mutant=False):
        def verify_ssh(real_ssh, preflight_source, baseline, probes, preflight_calls):
            ssh_signature = signature(real_ssh)

            @wraps(real_ssh)
            def ssh(*args, **kwargs):
                call = ssh_signature.bind(*args, **kwargs)
                words = list(map(str, call.arguments["argv"]))
                preflight = call.arguments.get("data") == preflight_source
                if preflight:
                    preflight_calls.append("verify")
                    if mutant:
                        argv = list(call.arguments["argv"])
                        argv[-7] = D.PIN["BASELINE_STAMP_SHA256"]
                        argv[-2] = "74"
                        call.arguments["argv"] = argv
                    result = real_ssh(*call.args, **call.kwargs)
                    H.require(
                        result == b"PASS published build-76 baseline and prepared sources\n",
                        "verify preflight missing builder evidence",
                    )
                    probes.append("verify-preflight")
                    return result
                if words[0] == "grep" and "partition and file comparison captured" in words[2]:
                    return b"fixture comparison captured\n"
                if words[:3] == ["python3", "-B", "-"]:
                    return baseline
                return real_ssh(*args, **kwargs)

            return ssh

        for alteration in ("none", "stamp", "inventory", "receipt"):
            fixture = self.driver_fixture("l21", "INSTALL")
            publisher = fixture.job
            host = fixture.host
            self.fixture_locks(fixture)
            invocation = "8" * 32
            _, args = self.prep_install(
                host,
                invocation,
                f"inv={invocation} result=success main=exited/0 rc=0 end\n",
            )
            baseline = b"complete fixture baseline\n"
            stamp = H.digest(b"new prepared fixture producer")
            self.published_builder(fixture, alteration)
            build_receipt = H.build_receipt(host, publisher.target)
            H.D2(host.state / "build-receipt", build_receipt)
            H.D2(fixture.run / "baseline-before", baseline)
            publisher.fact("baseline-before", "sha256=" + H.digest(baseline))
            publisher.fact("producer", D.PIN["PRODUCER"])
            publisher.fact("stamp-prepared", "sha256=" + stamp)
            publisher.fact("build-receipt", H.digest(build_receipt))
            H.install(host, ID, invocation, args)
            dest = host.work / f"rel-{ID}"
            H.D2(dest / "release.sha256", b"fixture release digests\n")
            if alteration == "inventory":
                H.D2(
                    fixture.run / "baseline-before",
                    b"altered inventory\n",
                    replace=True,
                )
            if alteration == "receipt":
                H.D2(dest / "publish-receipt", H.publication("9" * 32, ID), replace=True)
            # The release run is interrupted after atomic install, and an operator settles it.
            self.operator(fixture, "abort")
            self.operator(fixture, "hand", "release-remote-lock")
            self.operator(fixture, "hand", "release-local-lock")
            self.operator(fixture, "hand", "settled", "fixture publication")
            token = secrets.token_hex(16)
            self.tokens.add(token)
            run = fixture.run.parent / token
            H.D1(run)
            H.D1(run / "logs")
            record = D.new_record(fixture.transport, token, "verify", fixture.token)
            self.unit_runs[fixture.transport.path(token)] = tuple(
                fixture.transport.bindings.values()
            )
            H.D2(run / "token", D.encode(record))
            D.state_write(
                run,
                {
                    "token": token,
                    "state": "PROBE",
                    "mode": "verify",
                    "sub": "admitted",
                    "since": D.timestamp(),
                    "boot": "-",
                },
            )
            job = D.Job(fixture.transport, run, record)
            probes = []
            preflight_calls = []

            def stub_probe(job=job, probes=probes):
                job.t.read_login(job.T)
                job.boot = H.boot()
                job.swap = "active=0 kinds=- total-kib=0"
                H.D1(job.helper.run)
                H.D1(job.helper.run / "tmp")
                probes.append("probe")

            def stub_lock(fixture=fixture, job=job):
                job.mac(
                    "local-lock.py",
                    "acquire",
                    fixture.transport.bindings["LOCAL_JOB_LOCK"],
                    job.owner,
                    record=False,
                )
                with job.helper.fence():
                    H.lock_acquire(job.helper, ID)

            real_remote = fixture.transport.remote

            def remote(token, verb, *words, real_remote=real_remote, **kwargs):
                if verb == "p10":
                    return b"PASS P10 fixture\n"
                return real_remote(token, verb, *words, **kwargs)

            real_ssh = fixture.transport.ssh
            preflight_source = (KIT / "host/preflight.sh").read_bytes()
            ssh = verify_ssh(real_ssh, preflight_source, baseline, probes, preflight_calls)
            assert signature(ssh) == signature(D.Transport.ssh.__get__(fixture.transport))

            staged = fixture.root / "fixture-kit"
            for folder in (
                "host",
                "requests",
                "requests/build-stage",
                "requests/cmp-stage",
                "requests/unit-kit",
                "proof75",
            ):
                (staged / folder).mkdir(parents=True, exist_ok=True)
            (staged / "requests/build-stage/SHA256SUMS").write_text("fixture seal\n")
            (staged / "host/preflight.sh").write_bytes(preflight_source)
            (staged / "requests/cmp-stage/inventory-r40.py").write_text("fixture inventory\n")
            (staged / "proof75/SHA256SUMS").write_text(f"{H.digest(b'fixture')}  ./image\n")
            for script in ("local-lock.py", "reserve-number.py"):
                shutil.copyfile(KIT / "host" / script, staged / "host" / script)
            shutil.copyfile(KIT / "requests/unit-kit/unit.py", staged / "requests/unit-kit/unit.py")

            def local(
                argv,
                *args,
                dest=dest,
                fixture=fixture,
                probes=probes,
                run=run,
                token=token,
                **kwargs,
            ):
                words = list(map(str, argv))
                if any(item.endswith("u6-fetch.sh") for item in words):
                    env = kwargs["env"]
                    assert env["RUN_TOKEN"] == fixture.token and env["R38_RUN_DIR"] == str(run)
                    assert (
                        H.read(dest / "publish-receipt")
                        == H.publication(fixture.token, ID).decode()
                    )
                    candidate = run / "candidate" / f"lineage24-mainline6.18-4k-{ID}"
                    H.D1(candidate)
                    H.D2(candidate / "fixture", b"candidate\n")
                    probes.append("fetch")
                elif any(item.endswith("verify-candidate.py") for item in words):
                    assert H.read(Path(words[-1]) / "fixture") == "candidate\n"
                elif any(item.endswith("comparison-archive.py") for item in words):
                    H.D2(Path(words[-1]), b"fixture archive\n")
                elif words[-1] == "comparison-fetch":
                    assert kwargs["env"]["R38_RUN_TOKEN"] == token
                    assert [name for name in probes if name.startswith("cmp-")] == [
                        "cmp-proof75",
                        "cmp-r40",
                    ]
                    probes.append("capture")
                    return f"capture-seal={H.digest(token.encode())}\n".encode()
                else:
                    return FixtureTransport.local(fixture.transport, argv, *args, **kwargs)
                return b""

            def comparison_fenced(_token, label, verb, *args, job=job, **kwargs):
                compare = job.helper.run / "compare"
                if verb == "mkdir-compare":
                    H.D1(compare)
                    H.D1(compare / "proof")
                elif label == "compare-upload":
                    assert kwargs["stream"].read() == b"fixture archive\n"
                elif label != "compare-seal":
                    raise H.Refusal("unexpected verification mutation")
                return b""

            def upload(label, source, names, destination, bound):
                assert label == "proof-upload" and names == ["SHA256SUMS", "image"]
                H.D2(destination / "image", b"fixture")

            def compare(step, words, probes=probes, token=token):
                assert words[-1] == token and words[0] in ("proof75", "r40")
                probes.append(step)

            with (
                patch.object(D, "RUNS", run.parent),
                patch.object(fixture.transport, "remote", remote),
                patch.object(fixture.transport, "ssh", ssh),
                patch.object(job, "PROBE", stub_probe),
                patch.object(fixture.transport, "fenced", comparison_fenced),
                patch.object(fixture.transport, "local", local),
                patch.object(job, "LOCK", stub_lock),
                patch.object(job, "upload", upload),
                patch.object(job, "unit", compare),
                patch.object(D, "ROOT", staged),
                H.flock(run / "run.lock") as fd,
                redirect_stdout(io.StringIO()),
            ):
                exit_code = job.run(fd)
            current = D.state_read(run)
            accepted = (
                exit_code == 0
                and current["state"] == "COMPLETE"
                and current["publisher"] == fixture.token
                and probes
                == [
                    "probe",
                    "verify-preflight",
                    "fetch",
                    "cmp-proof75",
                    "cmp-r40",
                    "capture",
                ]
            )
            if not accepted and not mutant and alteration != "none":
                H.require(
                    current["state"] == "HELD"
                    and current["at"] == "PREFLIGHT"
                    and current["at-sub"] == "builder"
                    and current["reason"] == "fail",
                    f"L21 {alteration} refused at the wrong check",
                )
                if alteration == "inventory":
                    H.require(not preflight_calls, "L21 altered inventory reached builder")
                else:
                    expected = {
                        "stamp": "preflight-prepared-digest",
                        "receipt": "preflight-published-receipt-identity",
                    }[alteration]
                    H.require(
                        preflight_calls == ["verify"]
                        and f"Failed check: {expected}\n" in H.read(run / "held.txt"),
                        f"L21 {alteration} lost builder diagnostic",
                    )
            elif accepted != (alteration == "none"):
                return False
            if mutant:
                break
        return True

    def dummy_signer(self, fixture):
        archive, manifest, sources = self.setup_dummy(fixture)
        host = fixture.host
        service = H.unit_name("sign", host.token)
        runtime_name = f"r38-sign-{fixture.token}"
        runtime = host.runtime / runtime_name
        self.units.append(service)
        self.runtime_dirs.append(runtime)
        script = (
            "import os,pathlib,shutil,sys,time;"
            "p=pathlib.Path(os.environ['RUNTIME_DIRECTORY']); inv=os.environ['INVOCATION_ID'];"
            "shutil.copytree(sys.argv[1],p/('keys-'+inv),symlinks=True);"
            "os.mkfifo(p/('in-'+inv),0o600);"
            "pathlib.Path(sys.argv[2]).write_text(inv+'\\n');"
            "time.sleep(120)"
        )
        marker = host.run / "fixture-sign-inv"
        props = {
            "RuntimeDirectory": runtime_name,
            "RuntimeDirectoryMode": "0700",
            "RuntimeDirectoryPreserve": "no",
            "LimitCORE": "0",
            "UMask": "0077",
            "WorkingDirectory": str(host.run),
            "TimeoutStopSec": "5s",
            "RuntimeMaxSec": "140s",
            "KillMode": "control-group",
            "ExitType": "main",
            "SendSIGKILL": "yes",
        }
        result = self.R(
            H.systemd(
                service, props, ["/usr/bin/python3", "-I", "-B", "-c", script, sources, marker]
            )
        )
        if result.returncode or not self.until(lambda: marker.is_file() and marker.stat().st_size):
            raise RuntimeError("dummy signer did not initialize")
        invocation = marker.read_text().strip()
        H.require(H.HEX.fullmatch(invocation), "dummy signer invocation")
        H.D2(fixture.run / "keys-manifest", manifest)
        H.D2(host.run / "keys-manifest", manifest)
        H.D2(
            host.run / "claim.sign",
            f"started {invocation} {host.cgroup_name('sign')} args={'a' * 64}\n".encode(),
        )
        fifo = (runtime / f"in-{invocation}").stat()
        seal = H.digest(manifest)
        H.D2(
            fixture.run / "keys-intent",
            f"token={fixture.token} inv={invocation} fifo={fifo.st_dev}:{fifo.st_ino} size={len(archive)} sha256={H.digest(archive)} manifest={seal}\n".encode(),
        )
        return service, runtime

    def L8(self, mutant=False):
        results = []
        for variant in ("corrupt-state", "unreadable-intent", "lost-token"):
            fixture = self.driver_fixture("l8", "KEYS")
            self.fixture_locks(fixture)
            service, runtime = self.dummy_signer(fixture)
            # The fixture process owns the driver's lock until SIGKILL.
            child = self.spawn(
                [
                    sys.executable,
                    "-I",
                    "-B",
                    "-c",
                    "import fcntl,sys,time; f=open(sys.argv[1]); fcntl.flock(f,2); print('locked',flush=True); time.sleep(60)",
                    fixture.run / "run.lock",
                ],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
            )
            try:
                assert self.until(lambda fixture=fixture: D.busy(fixture.run), 6)
                child.kill()
                child.communicate(timeout=8)
            finally:
                if child.poll() is None:
                    child.kill()
                    child.communicate(timeout=8)
            (fixture.run / "state").write_text("invalid fixture state\n")
            if variant == "unreadable-intent":
                (fixture.run / "keys-intent").chmod(0)
            options = []
            if variant == "lost-token":
                (fixture.run / "token").unlink()
                try:
                    self.operator(fixture, "abort")
                except H.Refusal:
                    pass
                else:
                    return False
                options = ["--token-record-lost"]
            try:
                status, _ = self.operator(fixture, "status", "--remote", *options)
                assert status == 0
                observed = fixture.transport.remote

                def remote(token, verb, *args, observed=observed, **kwargs):
                    if mutant and verb == "protect-keys":
                        raise H.Unknown("fixture mutant skipped protection")
                    return observed(token, verb, *args, **kwargs)

                with patch.object(fixture.transport, "remote", remote):
                    status, report = self.operator(fixture, "abort", *options)
                record = D.state_read(fixture.run)
                results.append(
                    status == 4
                    and record["at"] == "unknown"
                    and record["kp"] == "done"
                    and "key pathname: absent" in report
                    and "writer ended: yes" in report
                    and "signer ended: yes" in report
                    and not runtime.exists()
                    and D.Job(fixture.transport, fixture.run, fixture.job.record).local_owner()
                    == "held by T"
                    and fixture.host.owner() == "held by T"
                    and (not options or "Binding unverified" in report)
                )
            finally:
                self.stop(service)
            if mutant:
                break
        return all(results)

    def L9(self, mutant=False):
        fixture = self.driver_fixture("l9", "KEYS")
        self.fixture_locks(fixture)
        service, runtime = self.dummy_signer(fixture)
        job = fixture.job
        intent = dict(word.split("=", 1) for word in H.read(fixture.run / "keys-intent").split())
        job.inv = intent["inv"]
        job.fifo = intent["fifo"]
        job.sign_words = [
            ID,
            "76",
            "a" * 64,
            "b" * 64,
            intent["size"],
            intent["sha256"],
            intent["manifest"],
        ]
        job.archive = ARCHIVE.archive(ARCHIVE.dummy(fixture.token))[0]
        job.boot = H.boot()
        state = D.state_read(fixture.run)
        D.state_write(fixture.run, {**state, "state": "PROBE", "sub": "admitted"})
        for step in ("PROBE", "LOCK", "PREFLIGHT", "RESERVE", "PREP", "BUILD", "SIGN"):
            setattr(job, step, lambda: None)
        stream = job.stream

        def cut(*args):
            fixture.transport.unavailable = True
            return stream(*args)

        job.stream = cut
        start = time.monotonic()
        with H.flock(fixture.run / "run.lock") as fd:
            with redirect_stdout(io.StringIO()):
                assert job.run(fd) == 4
            if mutant:
                state = D.state_read(fixture.run)
                D.state_write(fixture.run, {**state, "kp": "done"})
        held = D.state_read(fixture.run)
        within = time.monotonic() - start < 600
        stayed = runtime.is_dir() and not fixture.host.empty(service)
        fixture.transport.unavailable = False
        status, report = self.operator(fixture, "hand", "delete-keys")
        fields = json.loads(report)
        return (
            within
            and stayed
            and held["at"] == "KEYS"
            and held["kp"] == "unknown"
            and status == 0
            and fields["key pathname"] == "absent"
            and fields["signer ended"] == fields["writer ended"] == "yes"
            and fixture.host.owner() == "held by T"
            and fixture.job.local_owner() == "held by T"
        )

    def prep_install(self, host, invocation, outcome):
        ident = ID
        stage = host.run / "stage"
        H.D1(stage, existing=True)
        H.D1(stage / ("rel-" + ident))
        (stage / ("rel-" + ident) / "fixture").write_text("published fixture")
        args = "a" * 64
        (host.run / "claim.sign").write_text(
            f"started {invocation} {host.cgroup_name('sign')} args={args}\n"
        )
        (host.run / "outcome.sign").write_text("publisher rc=0\n")
        if outcome is not None:
            (host.run / "final.sign").write_text(outcome)
        return ident, args

    def L4_witness(self, mutant=False):
        root = self.root / ("l4-" + secrets.token_hex(8))
        H.D1(root)
        helper = KIT / "host/key-archive.py"
        witness = (KIT / "requests/build-stage/publish-witness.py").read_text()
        if mutant:
            before = witness.index('    keys = Path(inputs["keys"])')
            after = witness.index('    with Path(inputs["signed_output"])', before)
            witness = witness[:before] + "    result = sign(**inputs)\n" + witness[after:]
        (root / "publish-witness.py").write_text(witness)
        (root / "sign_release.py").write_text(
            "def sign_target_files(**inputs):\n"
            " assert len(list(inputs['keys'].iterdir()))==136\n"
            " inputs['signed_output'].write_bytes(b'signed fixture')\n"
            " return True\n"
        )
        (root / "publisher.py").write_text(
            "import os,sys,time\nfrom pathlib import Path\nimport sign_release\n"
            "from importlib.util import spec_from_file_location,module_from_spec\n"
            "spec=spec_from_file_location('dummy',sys.argv[1]); keys=module_from_spec(spec); spec.loader.exec_module(keys)\n"
            "run=Path(os.environ['RUNTIME_DIRECTORY']); os.environ['R38_RUNTIME_DIR']=str(run)\n"
            "inv=os.environ['INVOCATION_ID']; os.environ['R38_INVOCATION']=inv\n"
            "directory=run/('keys-'+inv); directory.mkdir(mode=0o700)\n"
            "for name,(link,value) in keys.dummy('l4').items():\n"
            " path=directory/name\n"
            " if link: path.symlink_to(value)\n"
            " else: path.write_bytes(value)\n"
            "p=Path(__file__).parent; unsigned=p/'unsigned'; unsigned.write_bytes(b'unsigned fixture')\n"
            "sign_release.sign_target_files(keys=directory,target_files=unsigned,signed_output=p/'signed')\n"
            "(p/'witness-complete').write_text(str(directory))\n"
            "time.sleep(200)\n"
        )
        service, out = self.unit(
            "l4",
            [
                "/usr/bin/python3",
                "-I",
                "-B",
                root / "publish-witness.py",
                root / "publisher.py",
                helper,
            ],
            {
                "RuntimeDirectory": "$fixture",
                "RuntimeDirectoryMode": "0700",
                "RuntimeMaxSec": "220s",
            },
        )
        marker = root / "witness-complete"
        if out.returncode or not self.until(lambda: marker.is_file() and marker.stat().st_size, 10):
            raise RuntimeError("L4 witness failed to reach pause")
        keypath = Path(marker.read_text())
        runtime = self.runtime_dirs[-1]
        if keypath.parent != runtime or not runtime.is_dir():
            raise RuntimeError("L4 pause lacks a live fixture runtime directory")
        samples = {len(value): set() for link, value in ARCHIVE.dummy("l4").values() if not link}
        for link, value in ARCHIVE.dummy("l4").values():
            if not link:
                samples[len(value)].add(H.digest(value))
        try:
            before = H.path_state(keypath) == "absent" and not self.dummy_copies(root, samples)
            still_live = self.alive(H.show(service, "MainPID")["MainPID"], service)
        finally:
            self.stop(service)
        after = self.dummy_copies(root, samples)
        return before and still_live and H.path_state(runtime) == "absent" and not after

    def dummy_copies(self, root, samples, bound=75):
        if root.parent != self.root or root.is_symlink():
            raise RuntimeError("L4 scan must start in its own fixture root")
        expiry = time.monotonic() + bound
        uid = os.getuid()
        found = 0
        for here, _, files in os.walk(root, followlinks=False):
            if time.monotonic() > expiry:
                raise RuntimeError("dummy residue search exceeded its bound")
            for filename in files:
                if time.monotonic() > expiry:
                    raise RuntimeError("dummy residue search exceeded its bound")
                candidate = Path(here) / filename
                info = candidate.lstat()
                if (
                    info.st_uid != uid
                    or info.st_size not in samples
                    or not stat.S_ISREG(info.st_mode)
                ):
                    continue
                fd = os.open(candidate, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
                with os.fdopen(fd, "rb") as stream:
                    if not os.path.samestat(info, os.fstat(fd)):
                        raise RuntimeError("L4 fixture file changed while scanning")
                    data = stream.read(info.st_size + 1)
                found += H.digest(data) in samples[info.st_size]
        return found

    def L6_refused_start(self, mutant=False):
        fixture = self.driver_fixture("l6", "SIGN")
        marker = fixture.host.run / "streamed"
        _, _, tools = SIGNING.setup(H, ARCHIVE, fixture.root, fixture.token)
        SIGNING.pin(fixture.transport, tools)
        job = fixture.job
        job.receipt = job.unsigned = "0" * 64
        job.inv = "1" * 32
        job.fifo = "0:0"
        executed = []

        def local(argv, *args, **kwargs):
            words = list(map(str, argv))
            if "sign-request-check" in words:
                return b""
            return FixtureTransport.local(fixture.transport, argv, *args, **kwargs)

        real_ssh = fixture.transport.ssh

        def ssh(argv, *args, **kwargs):
            if list(argv[:4]) == ["python3", "-I", "-B", "-"]:
                return b"fixture target-key metadata\n"
            return real_ssh(argv, *args, **kwargs)

        def submit(step, words):
            assert step == "sign"
            _, result = self.unit(
                "l6", ["/usr/bin/touch", marker], {"RuntimeDirectoryMode": "garbage"}
            )
            if result.returncode == 0:
                raise RuntimeError("manager accepted deliberately invalid property")
            executed.append("refused")
            raise H.Refusal("invalid fixture property")

        def stream(*_args):
            marker.touch()
            raise H.Refusal("fixture captured an attempted stream")

        fixture.transport.login = {"uid": os.getuid(), "env": {}}
        with (
            patch.object(fixture.transport, "local", local),
            patch.object(fixture.transport, "ssh", ssh),
            patch.object(job, "begin", submit),
            patch.object(job, "stream", stream),
        ):
            try:
                job.SIGN()
            except H.Refusal:
                if mutant:
                    try:
                        job.KEYS()
                    except H.Refusal:
                        pass
            else:
                return False
        return (
            executed == ["refused"]
            and not marker.exists()
            and H.path_state(fixture.host.run / "sign.ready") == "absent"
            and H.path_state(fixture.run / "keys-intent") == "absent"
        )

    def L7_closed_claim(self, mutant=False):
        fixture = self.driver_fixture("l7")
        host = fixture.host
        marker = host.run / "payload"
        unit = H.unit_name("m-fixture-ambiguous", host.token)
        self.units.append(unit)
        props = {
            "ExitType": "main",
            "KillMode": "control-group",
            "SendSIGKILL": "yes",
            "TimeoutStopSec": "2s",
            "RuntimeMaxSec": "12s",
        }
        args = H.loader(
            fixture.transport.remote_helper,
            fixture.transport.hash,
            "fenced",
            str(host.work),
            host.token,
            "fixture",
            "--",
            "exec",
            str(host.work),
            "/bin/sleep",
            "7",
        )
        delayed = "import os,sys,time; time.sleep(1.25); os.execv(sys.argv[1],sys.argv[1:])"
        launch = H.systemd(
            unit, props, ["/usr/bin/python3", "-I", "-B", "-c", delayed, *args], "--wait"
        )
        wrapper = self.spawn(launch, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
        try:
            if not self.until(lambda: unit in host.units(), 3):
                raise RuntimeError("L7 submission not observed")
            wrapper.kill()
            wrapper.wait(timeout=5)
            status, report = self.operator(fixture, "hand", "stop")
            H.require(status == 0 and json.loads(report)["idle"], "L7 recovery")
            late = H.unit_name("m-fixture-late", host.token)
            self.units.append(late)
            args = H.loader(
                fixture.transport.remote_helper,
                fixture.transport.hash,
                "fenced",
                str(host.work),
                host.token,
                "fixture-late",
                "--",
                "exec",
                str(host.work),
                "/usr/bin/touch",
                str(marker),
            )
            if mutant:
                args = ["/usr/bin/touch", str(marker)]
            result = self.R(H.systemd(late, props, args, "--wait", "--pipe"), 18)
            return (
                result.returncode != 0
                and not marker.exists()
                and host.empty(unit)
                and host.empty(late)
            )
        finally:
            if wrapper.poll() is None:
                wrapper.kill()
                wrapper.wait(timeout=5)

    def L13(self, mutant=False):
        import contextlib
        from unittest.mock import patch

        invocation = "3" * 32
        other = "4" * 32
        _, timeout_result = self.unit(
            "l13", ["/bin/sleep", "4"], {"RuntimeMaxSec": "1s"}, wait=True
        )
        timeout = H.wait_result(timeout_result.stdout + timeout_result.stderr)
        if timeout is None or timeout[0] != "timeout":
            raise RuntimeError("L13 deadline not observed")
        wrong_loader = [*H.loader(KIT / "requests/unit-kit/unit.py", "0" * 64, "check-only")]
        failed_unit, loader_failure = self.unit(
            "l13", wrong_loader, {"RuntimeMaxSec": "2s"}, wait=True
        )
        if loader_failure.returncode == 0:
            raise RuntimeError("L13 bad loader unexpectedly passed")
        refusals = []
        for result in (
            f"inv={invocation} result=timeout main=killed/15 rc=124 end\n",
            None,
            H.final_record(
                loader_failure.stdout + loader_failure.stderr,
                loader_failure.returncode,
                failed_unit,
                None,
            ),
            f"inv={other} result=success main=exited/0 rc=0 end\n",
        ):
            host = self.fresh("l13")
            ident, args = self.prep_install(host, invocation, result)
            gate = patch.object(
                H,
                "G2",
                lambda ctx, *_: H.require(
                    "publisher rc=0" in H.read(ctx.run / "outcome.sign"), "mutant"
                ),
            )
            with gate if mutant else contextlib.nullcontext():
                try:
                    H.install(host, ident, invocation, args)
                except (H.Refusal, OSError):
                    refusals.append(not (host.work / ("rel-" + ident)).exists())
                else:
                    refusals.append(False)
        valid = self.fresh("l13")
        ident, args = self.prep_install(
            valid, invocation, f"inv={invocation} result=success main=exited/0 rc=0 end\n"
        )
        H.install(valid, ident, invocation, args)
        return all(refusals) and (valid.work / ("rel-" + ident) / "publish-receipt").is_file()

    def L13_holder(self, mutant=False):
        for phase in (
            "timeout",
            "before-record",
            "stale-loader",
            "wrong-invocation",
            "after-record",
        ):
            fixture = self.driver_fixture("l13-holder", "KEYS")
            job = self.native_shapes(fixture)
            host = fixture.host
            base = '        if step == "sign":\n            target_file ='
            payload = (
                '        if step=="sign":\n'
                '            if not (host.run/"outcome.sign").exists():\n'
                '                D2(host.run/"outcome.sign",b"publisher rc=0\\n")\n'
                + ("            time.sleep(12)\n" if phase == "timeout" else "")
                + "            return\n"
            )
            self.helper_variant(fixture, base, payload + base)
            sign_timeout = 5 if phase == "timeout" else 25
            self.helper_variant(fixture, '"sign": 8600', f'"sign": {sign_timeout}')
            receipt_line = '    D2(host.run / f"final.{step}", record.encode())'
            pause = (
                '    if step=="sign":\n'
                '        D2(host.run/"holder-paused",b"fixture\\n")\n'
                "        os.kill(os.getpid(),signal.SIGSTOP)"
            )
            if phase == "before-record":
                self.helper_variant(fixture, receipt_line, pause + "\n" + receipt_line)
            elif phase == "after-record":
                self.helper_variant(fixture, receipt_line, receipt_line + "\n" + pause)
            elif phase == "wrong-invocation":
                new = (
                    '    if step=="sign":\n'
                    '        record="inv="+("8"*32)+record[36:]\n' + receipt_line
                )
                self.helper_variant(fixture, receipt_line, new)
            elif phase == "stale-loader":
                H.D2(host.run / "outcome.sign", b"publisher rc=0\n")
                point = '    result = command(\n        systemd(expected["unit"], expected["properties"], expected["argv"], *flags)'
                changed = (
                    '    if step=="sign":\n'
                    '        offset=expected["argv"].index("/usr/bin/python3")\n'
                    '        expected["argv"][offset+7]="0"*64\n'
                ) + point
                self.helper_variant(fixture, point, changed)
            ident = f"rel-{ID}"
            H.D1(host.run / "stage" / ident)
            H.D2(host.run / "stage" / ident / "fixture", b"ready\n")
            sealed = [ID, "76", "a" * 64, "b" * 64, "0", "c" * 64, "d" * 64]
            holder = H.unit_name("sign", fixture.token, True)
            unit = H.unit_name("sign", fixture.token)
            with patch.dict(H.STEPS, {"sign": sign_timeout}):
                args = job.begin("sign", sealed)
            if phase in ("before-record", "after-record"):
                assert self.until(lambda host=host: (host.run / "holder-paused").is_file(), 12)
                assert (
                    self.R(
                        [
                            "systemctl",
                            "--user",
                            "kill",
                            "--kill-whom=main",
                            "--signal=SIGKILL",
                            holder,
                        ]
                    ).returncode
                    == 0
                )
            assert self.until(
                lambda holder=holder, host=host, unit=unit: host.idle([unit, holder]), 20
            )
            if phase == "stale-loader":
                assert not (host.run / "claim.sign").exists()
                inv = "1" * 32
            else:
                inv = H.claim_value(H.read(host.run / "claim.sign"))[0]

            def mutant_result(ctx, _inv):
                H.require("publisher rc=0" in H.read(ctx.run / "outcome.sign"), "mutant G2")

            accepted = False
            try:
                if mutant:
                    with patch.object(H, "G2", mutant_result):
                        H.install(host, ID, inv, args)
                else:
                    H.install(host, ID, inv, args)
                accepted = True
            except (H.Refusal, OSError):
                pass
            if accepted != (phase == "after-record") or accepted != (host.work / ident).is_dir():
                return False
            if phase == "timeout" and "result=timeout" not in H.read(host.run / "final.sign"):
                return False
        return True

    def L11_noexec(self, mutant=False):
        # The runner must distinguish a real EACCES from refusal to construct the unit.
        root = self.root / ("l11-" + secrets.token_hex(8))
        H.D1(root)
        program = (
            "import pathlib,sys;"
            "sys.path.insert(0,sys.argv[1]); import unit;"
            "root=pathlib.Path(sys.argv[2]);"
            "(root/'ran').touch();"
            "unit.exec_from_tmp(root,'fixture') if sys.argv[3]=='no' else None;"
            "(root/'accepted').touch()"
        )
        output = root / "output"
        _, result = self.unit(
            "l11",
            [
                "/usr/bin/python3",
                "-I",
                "-B",
                "-c",
                program,
                KIT / "requests/unit-kit",
                root,
                "yes" if mutant else "no",
            ],
            {
                "NoExecPaths": str(root),
                "RuntimeMaxSec": "20s",
                "StandardOutput": f"append:{output}",
                "StandardError": f"append:{output}",
            },
            wait=True,
        )
        if not (root / "ran").is_file():
            raise RuntimeError("L11 manager did not start the noexec fixture")
        if not mutant and "PermissionError" not in H.read(output):
            raise RuntimeError("L11 noexec was not the observed refusal")
        return result.returncode != 0 and not (root / "accepted").exists()

    def L12(self, mutant=False):
        # Refuse the mutant before generating a real core with an unbounded limit.
        checks = []
        for role in ("shape-sign", "shape-keys"):
            root = self.root / ("l12-" + role + "-" + secrets.token_hex(8))
            H.D1(root)
            marker = root / "pid"
            program = (
                "import os,pathlib,resource,signal,sys;"
                "pathlib.Path(sys.argv[1]).write_text(str(os.getpid())+'\\n');"
                "limit=resource.getrlimit(resource.RLIMIT_CORE);"
                "print('CORE '+str(limit),flush=True);"
                "sys.exit(79) if limit!=(0,0) else None;"
                "sys.path.insert(0,sys.argv[2]); import unit;"
                "unit.nodump() if sys.argv[3]=='shape-keys' else None;"
                "os.kill(os.getpid(),signal.SIGSEGV)"
            )
            output = root / "output"
            props = {
                "WorkingDirectory": str(root),
                "RuntimeMaxSec": "12s",
                "StandardOutput": f"append:{output}",
                "StandardError": f"append:{output}",
            }
            if mutant:
                props["LimitCORE"] = "infinity"
            _, result = self.unit(
                "l12",
                [
                    "/usr/bin/python3",
                    "-I",
                    "-B",
                    "-c",
                    program,
                    marker,
                    KIT / "requests/unit-kit",
                    role,
                ],
                props,
                wait=True,
            )
            pid = marker.read_text().strip()
            evidence = H.read(output).splitlines()
            if mutant:
                checks.append("CORE (0, 0)" in evidence)
                continue
            if not pid.isdecimal() or "CORE (0, 0)" not in evidence or not result.returncode:
                return False
            patterns = tuple(p for p in root.iterdir() if p not in (marker, output))
            if patterns:
                return False
            if shutil.which("coredumpctl"):
                dump = self.R(["coredumpctl", "--no-pager", "info", pid], 10)
                if dump.returncode == 0 and not any(
                    label in dump.stdout for label in ("none", "missing")
                ):
                    return False
            checks.append(True)
        return all(checks)

    def L23(self, mutant=False):
        fixture = self.driver_fixture("l23")
        job = fixture.job
        job.boot = H.boot()
        events = []
        actual_journal = D.journal
        actual_state = D.state_write

        def record_fact(run, line):
            actual_journal(run, line)
            if line.startswith("fact swap "):
                events.append("swap")

        def record_state(run, value):
            actual_state(run, value)
            if value["state"] == "LOCK":
                events.append("LOCK")

        with (
            patch.object(D, "journal", record_fact),
            patch.object(D, "state_write", record_state),
            H.flock(fixture.run / "run.lock"),
        ):
            if not mutant:
                job.P8()
            job.advance("LOCK", "entry")
            if mutant:
                job.P8()
        raw = H.read(fixture.run / "journal")
        fact = job.reported_facts().get("swap")
        expected = H.swap(Path("/proc/swaps").read_text())
        if events != ["swap", "LOCK"] or fact != expected or str(fixture.root) in raw:
            return False
        other = self.driver_fixture("l23-unreadable")
        self.helper_variant(
            other,
            '"swap": read_swap()',
            '"swap":swap((host.run/"fixture-swaps-unreadable").read_text())',
        )
        recovery = other.job
        D.state_write(other.run, {**D.state_read(other.run), "sub": "admitted"})
        with (
            patch.object(recovery, "PROBE", recovery.P8),
            H.flock(other.run / "run.lock") as fd,
            redirect_stdout(io.StringIO()),
        ):
            assert recovery.run(fd) == 4
        held = D.state_read(other.run)
        return held["at"] == "PROBE" and "swap" not in recovery.reported_facts()

    def L18(self, mutant=False):
        for separate in (False, True):
            for _trial in range(1 if mutant else 20):
                fixture = self.driver_fixture("l18", bootstrap=False)
                second = (
                    D.import_file("second_fixture_driver", KIT / "host/driver.py")
                    if separate
                    else D
                )
                root1 = fixture.root / "runs"
                root2 = fixture.root / "second-runs" if separate else root1
                if separate:
                    H.D1(root2)
                barrier = threading.Barrier(2)
                entering = threading.Barrier(2) if mutant else None
                installed = fixture.transport.install_H

                def installer(entering=entering, installed=installed):
                    if entering is not None:
                        entering.wait(5)
                    installed()

                real_lock = H.flock
                real_spawn = subprocess.Popen

                @contextmanager
                def lock(path, seconds=60, real_lock=real_lock):
                    if mutant and path.name == ".r38-admission":
                        yield
                    else:
                        with real_lock(path, seconds) as fd:
                            yield fd

                created = []
                path_for_thread = threading.local()

                def start_driver(
                    args,
                    created=created,
                    fixture=fixture,
                    path_for_thread=path_for_thread,
                    real_spawn=real_spawn,
                    **kwargs,
                ):
                    if "--driver" not in args:
                        return real_spawn(args, **kwargs)
                    current = path_for_thread.value
                    token = args[-2]
                    created.append(token)
                    host = H.Host(fixture.host.work, token)
                    host.parents()
                    H.D1(host.run)
                    state = D.state_read(current / token)
                    D.state_write(current / token, {**state, "sub": "driver"})
                    return None

                def attempt(
                    driver, root, barrier=barrier, fixture=fixture, path_for_thread=path_for_thread
                ):
                    path_for_thread.value = root
                    barrier.wait(5)
                    try:
                        return driver.admit(fixture.transport, "-")
                    except H.Refusal:
                        return 1

                with (
                    patch.object(D, "RUNS", root1),
                    patch.object(second, "RUNS", root2),
                    patch.object(D.datetime, "date", FixtureDate),
                    patch.object(H, "flock", lock),
                    patch.object(fixture.transport, "install_H", installer),
                    patch.object(subprocess, "Popen", start_driver),
                    ThreadPoolExecutor(max_workers=2) as workers,
                ):
                    one = workers.submit(attempt, D, root1)
                    two = workers.submit(attempt, second, root2)
                    admissions = [one.result(12), two.result(12)]
                if admissions.count(0) != 1 or len(created) != 1:
                    return False
        return True

    def L19(self, mutant=False):
        for defect in (
            (mutant,)
            if isinstance(mutant, str)
            else ("no-inherited-lock",)
            if mutant
            else ("none",)
        ):
            fixture = self.driver_fixture("l19", bootstrap=False)
            child = None
            ready = fixture.root / "before-handshake"
            script = (
                "import json,os,pathlib,runpy,signal,sys;"
                "script,kit,root,runs,bindings,seal,token,fd,mode=sys.argv[1:];"
                "sys.argv=[script,kit]; m=runpy.run_path(script);"
                "d=m['D']; h=m['H']; d.RUNS=pathlib.Path(runs);"
                "transport=m['FixtureTransport'](root,json.loads(bindings),seal);"
                "p=d.RUNS/token; job=d.Job(transport,p,d.token_read(p));"
                "fd=int(fd); os.close(fd) if mode=='no-inherited-lock' else None;"
                "pathlib.Path(root,'before-handshake').write_text(token+'\\n');"
                "os.kill(os.getpid(),signal.SIGSTOP);"
                "sys.exit(0) if mode=='skip-abort-write' else None;"
                "sys.exit(99) if mode=='no-inherited-lock' else None;"
                "sys.exit(job.run(fd))"
            )
            spawn = subprocess.Popen

            def fork_driver(
                args, defect=defect, fixture=fixture, script=script, spawn=spawn, **options
            ):
                nonlocal child
                if "--driver" not in args:
                    return spawn(args, **options)
                child = spawn(
                    [
                        sys.executable,
                        "-I",
                        "-B",
                        "-c",
                        script,
                        __file__,
                        KIT,
                        fixture.root,
                        fixture.run.parent,
                        json.dumps(fixture.transport.bindings),
                        fixture.transport.seal,
                        args[-2],
                        args[-1],
                        defect,
                    ],
                    **options,
                )
                return child

            try:
                printed = io.StringIO()
                with (
                    patch.object(D, "RUNS", fixture.run.parent),
                    patch.object(D.datetime, "date", FixtureDate),
                    patch.object(subprocess, "Popen", fork_driver),
                    redirect_stdout(printed),
                ):
                    admitted = D.admit(fixture.transport, "-")
                if not ready.is_file() or admitted != 6:
                    return False
                token = ready.read_text().strip()
                run = fixture.run.parent / token
                candidate = SimpleNamespace(run=run, transport=fixture.transport, token=token)
                if not printed.getvalue().splitlines()[-1].startswith(f"T {token} unknown"):
                    return False
                if not D.busy(run):
                    return False
                with ThreadPoolExecutor(max_workers=1) as worker:
                    abort = worker.submit(self.operator, candidate, "abort")
                    try:
                        assert self.until(lambda run=run: (run / "abort-request").is_file())
                    finally:
                        child.send_signal(signal.SIGCONT)
                    status, _ = abort.result(125)
                child.wait(timeout=10)
                state = D.state_read(run)
                host = H.Host(fixture.host.work, token)
                if not (
                    status == 4
                    and state["state"] == "HELD"
                    and state["at"] == "PROBE"
                    and state["at-sub"] == "admitted"
                    and state["reason"] == "abort"
                    and (run / "held.txt").is_file()
                    and not host.run.exists()
                    and not host.units()
                ):
                    return False
            finally:
                if child is not None and child.poll() is None:
                    child.kill()
                    child.wait(timeout=8)
        return True

    def L16_c(self, mutant=False):
        return all(self.L16_descendant(mutant, retain) for retain in (False, True))

    def L16_descendant(self, mutant, retain):
        # The helper is killed while its separate-session child still writes.
        # Starting outside a mutation unit makes the close scan miss the child.
        fixture = self.driver_fixture("l16-descendant")
        host = fixture.host
        name = H.unit_name("m-fixture", host.token)
        self.units.append(name)
        child_marker = host.run / "child.pid"
        heartbeat = host.run / "heartbeat"
        script = (
            "import os,pathlib,signal,sys,time;"
            "os.setsid(); signal.signal(signal.SIGTERM,signal.SIG_IGN);"
            "pathlib.Path(sys.argv[1]).write_text(str(os.getpid()));"
            "p=pathlib.Path(sys.argv[2])\nwhile True: p.write_text(str(time.monotonic())); time.sleep(.1)"
        )
        if retain:
            self.helper_variant(
                fixture,
                "        with host.fence():\n            state = path_state(host.closed)",
                '        with host.fence() as fxfd:\n            globals()["fixture_fence_fd"]=fxfd\n            state=path_state(host.closed)',
            )
            self.helper_variant(
                fixture,
                "        command(argv, 3600, stdin=sys.stdin.buffer)",
                "        command(argv,3600,stdin=sys.stdin.buffer,pass_fds=(fixture_fence_fd,))",
            )
        if mutant == "skip-drain":
            self.helper_variant(
                fixture,
                "        until = time.monotonic() + 90",
                '        return "closed drained"\n        until = time.monotonic() + 90',
            )
        words = H.loader(
            fixture.transport.remote_helper,
            fixture.transport.hash,
            "fenced",
            str(host.work),
            host.token,
            "fixture",
            "--",
            "exec",
            str(host.work),
            "/usr/bin/python3",
            "-I",
            "-B",
            "-c",
            script,
            str(child_marker),
            str(heartbeat),
        )
        if mutant is True:
            name2, submission = self.unit(
                "l16-mutant", words, {"KillMode": "process", "RuntimeMaxSec": "15s"}
            )
            name = name2
        else:
            props = {
                "ExitType": "main",
                "KillMode": "control-group",
                "SendSIGKILL": "yes",
                "TimeoutStopSec": "2s",
                "RuntimeMaxSec": "20s",
                "WorkingDirectory": str(host.work),
            }
            submission = self.R(H.systemd(name, props, words))
        if submission.returncode or not self.until(
            lambda: child_marker.is_file() and heartbeat.is_file()
        ):
            raise RuntimeError("L16 fixture did not start")
        pid = int(child_marker.read_text())
        self.leaves.append((pid, name))
        self.R(["systemctl", "--user", "kill", "--kill-whom=main", "--signal=SIGKILL", name])
        status, report = self.operator(fixture, "status", "--remote")
        closed = report.splitlines()[0]
        before = heartbeat.read_text()
        time.sleep(0.35)
        success = (
            status == 0
            and closed == "closed drained"
            and heartbeat.read_text() == before
            and not self.alive(pid, name)
        )
        self.clean_leaves()
        return success

    def L16_ab(self, mutant=False):
        for label in ("stage-upload", "producer-checkout", "build-receipt-write"):
            phases = (
                ("after",)
                if mutant == "early-unlock"
                else ("before",)
                if mutant
                else ("before", "after")
            )
            for phase in phases:
                fixture = self.driver_fixture("l16")
                host = fixture.host
                check = "        host.parents()\n        with host.fence():\n            state = path_state(host.closed)"
                call = "            invoke(host, action, rest)"

                def pause(indent):
                    return (
                        indent
                        + 'D2(host.run/"paused",str(os.getpid()).encode())\n'
                        + indent
                        + "os.kill(os.getpid(),signal.SIGSTOP)\n"
                    )

                if phase == "before":
                    if mutant:
                        self.helper_variant(
                            fixture,
                            check,
                            "        host.parents()\n        state=path_state(host.closed)\n"
                            + pause("        ")
                            + "        with host.fence():",
                        )
                    else:
                        self.helper_variant(
                            fixture,
                            check,
                            "        host.parents()\n"
                            + pause("        ")
                            + "        with host.fence():\n            state = path_state(host.closed)",
                        )
                elif mutant:
                    self.helper_variant(
                        fixture,
                        call,
                        pause("        ") + "        invoke(host, action, rest)",
                    )
                else:
                    self.helper_variant(fixture, call, pause("            ") + call)
                marker = host.run / "effect"
                command = H.loader(
                    fixture.transport.remote_helper,
                    fixture.transport.hash,
                    "fenced",
                    str(host.work),
                    host.token,
                    label,
                    "--",
                    "exec",
                    str(host.work),
                    "/usr/bin/touch",
                    str(marker),
                )
                service = H.unit_name("m-" + label, host.token)
                self.units.append(service)
                props = {
                    "RuntimeMaxSec": "45s",
                    "KillMode": "control-group",
                    "ExitType": "main",
                    "TimeoutStopSec": "5s",
                }
                assert self.R(H.systemd(service, props, command)).returncode == 0
                assert self.until(lambda host=host: (host.run / "paused").is_file())
                pid = int(H.read(host.run / "paused"))
                assert self.alive(pid, service)
                before_mark = False
                try:
                    with ThreadPoolExecutor(max_workers=1) as pool:
                        closing = pool.submit(host.close)
                        try:
                            if phase == "before" or mutant:
                                assert self.until(host.closed.is_file)
                            else:
                                before_mark = not self.until(host.closed.is_file, 0.5)
                        finally:
                            os.kill(pid, signal.SIGCONT)
                        assert closing.result(12) == "closed drained"
                    if phase == "after" and not before_mark:
                        return False
                    if marker.exists() != (phase == "after"):
                        return False
                finally:
                    self.stop(service)
        return True

    def L17_host(self, mutant=False):
        fixture = self.driver_fixture("l17")
        host = fixture.host
        H.D2(host.work / "u6-build.number", b"76\n")
        H.D2(host.work / "u6-build.done", b"rc=0\n")
        target = host.work / "target"
        H.D2(target, b"fixture target\n")
        inv = "7" * 32
        _, args = self.prep_install(host, inv, f"inv={inv} result=success main=exited/0 rc=0 end\n")
        staged = host.run / "stage"
        release = host.work / ("rel-" + ID)
        retired = host.state / ("retired-" + host.token)
        lock = host.state / "lock"
        receipt = host.state / "build-receipt"
        mutations = [
            (
                "acquire",
                ["fenced", "lock", "--", "lock-acquire", ID],
                lambda: lock.is_dir(),
                (host.state,),
            ),
            (
                "receipt",
                ["fenced", "receipt", "--", "receipt", str(target)],
                receipt.is_file,
                (host.state,),
            ),
            (
                "install",
                ["fenced", "install", "--", "install", ID, inv, args],
                lambda: release.is_dir() and not (staged / release.name).exists(),
                (host.work, staged),
            ),
            ("close", ["close"], host.closed.is_file, (host.runs,)),
            (
                "release",
                ["lock-release"],
                lambda: retired.is_dir() and not lock.exists(),
                (host.state,),
            ),
        ]

        def legacy_replace(path, data, **kwargs):
            if path == receipt:
                path.write_bytes(data)
            else:
                original_write(path, data, **kwargs)

        original_write = H.D2
        for tag, verb, transition, paths in mutations:
            overrides = {}
            if mutant == "old-receipt" and tag == "receipt":
                overrides["D2"] = legacy_replace
            elif mutant is True and tag == "acquire":
                overrides["D4"] = lambda _fd: None
            with patch.multiple(H, **overrides) if overrides else nullcontext():
                if not synced_after(
                    lambda verb=verb: H.invoke(host, verb[0], verb[1:]), transition, paths
                ):
                    if mutant:
                        return False
                    raise H.Refusal(f"L17 {tag} missing post-mutation directory sync")
        H.require(not lock.exists() and not retired.exists(), "L17 lock retirement")
        fixture.ledger.write_bytes(b"75\n7")
        if mutant == "old-ledger":
            with fixture.ledger.open("ab") as legacy:
                legacy.write(b"\n76 # reserved fixture\n")
        observe = self.R(
            [
                sys.executable,
                "-I",
                "-B",
                KIT / "host/reserve-number.py",
                "--observe",
                fixture.ledger,
                fixture.token,
            ]
        )
        return observe.stdout == "invalid\n" and fixture.ledger.read_bytes() == b"75\n7"

    def L22_closed(self, mutant=False):
        if not sys.platform.startswith("linux"):
            raise RuntimeError("L22 requires runtime tmpfs")
        from importlib.util import module_from_spec, spec_from_file_location

        spec = spec_from_file_location("dummy", KIT / "host/key-archive.py")
        dummy = module_from_spec(spec)
        spec.loader.exec_module(dummy)
        host = self.fresh("l22")
        inv = "5" * 32
        path = host.runtime / f"r38-sign-{host.token}"
        H.D1(path)
        self.runtime_dirs.append(path)
        keys = path / ("keys-" + inv)
        H.D1(keys)
        names = dummy.dummy(host.token)
        for name, (link, value) in names.items():
            if link:
                (keys / name).symlink_to(value)
            else:
                H.D2(keys / name, value)
        os.mkfifo(path / ("in-" + inv), 0o600)
        _, manifest = dummy.archive(names)
        H.D2(host.run / "keys-manifest", manifest)
        H.require(host.close() == "closed drained", "L22 close")
        if mutant:
            for name in names:
                (keys / name).unlink()
            keys.rmdir()
            (path / ("in-" + inv)).unlink()
        else:
            integrity = KIT / "requests/unit-kit/unit.py"
            result = self.R(
                H.loader(
                    integrity,
                    H.digest(integrity.read_bytes()),
                    "delete-keys",
                    str(host.work),
                    host.token,
                    ID,
                ),
                45,
            )
            if result.returncode != 0:
                raise RuntimeError("L22 recovery refused")
        observed = not path.exists()
        if path.is_dir():
            path.rmdir()
        return observed

    def L22_records(self, mutant=False):
        for variant in (
            "host-missing",
            "both-missing",
            "foreign",
            "parent-unreadable",
            "reader-open",
        ):
            fixture = self.driver_fixture("l22", "KEYS")
            host = fixture.host
            archive, manifest, sources = self.setup_dummy(fixture)
            inv = "6" * 32
            runtime = host.runtime / f"r38-sign-{fixture.token}"
            self.runtime_dirs.append(runtime)
            H.D1(runtime)
            keys = runtime / f"keys-{inv}"
            shutil.copytree(sources, keys, symlinks=True)
            fifo = runtime / f"in-{inv}"
            os.mkfifo(fifo, 0o600)
            info, keys_info = fifo.stat(), keys.stat()
            seal = H.digest(manifest)
            H.D2(
                host.run / "claim.sign",
                f"started {inv} {host.cgroup_name('sign')} args={'c' * 64}\n".encode(),
            )
            H.D2(
                host.run / "sign.ready",
                f"inv={inv} fifo={info.st_dev}:{info.st_ino} keys={keys_info.st_dev}:{keys_info.st_ino} manifest={seal} fingerprint=equal preflight=pass\n".encode(),
            )
            H.D2(
                fixture.run / "keys-intent",
                f"token={fixture.token} inv={inv} fifo={info.st_dev}:{info.st_ino} size={len(archive)} sha256={H.digest(archive)} manifest={seal}\n".encode(),
            )
            if variant not in ("host-missing", "both-missing"):
                H.D2(host.run / "keys-manifest", manifest)
            if variant != "both-missing":
                H.D2(fixture.run / "keys-manifest", manifest)
            if variant == "foreign":
                H.D2(runtime / "fixture-foreign-file", b"untouched\n")
                (keys / "fixture-foreign-link").symlink_to(fixture.run / "token")
            if mutant:
                self.helper_variant(
                    fixture, "names = verified(supplied) if supplied else {}", "names={}"
                )
            if variant == "parent-unreadable":
                pretend = host.run / "tmp"
                pretend.chmod(0)
                real_runtime = host.runtime
                try:
                    host.runtime = pretend
                    result = H.remove_keys(host, manifest)
                    if result["key pathname"] != "unknown":
                        return False
                finally:
                    pretend.chmod(0o700)
                    host.runtime = real_runtime
            if variant == "reader-open":
                assert host.close() == "closed drained"
                held = host.run / "opened"
                program = (
                    "import pathlib,sys,time;"
                    "fd=open(sys.argv[1],'rb'); pathlib.Path(sys.argv[2]).touch();"
                    "time.sleep(25)"
                )
                service = H.unit_name("sign", fixture.token)
                self.units.append(service)
                props = {
                    "RuntimeMaxSec": "35s",
                    "KillMode": "control-group",
                    "TimeoutStopSec": "5s",
                }
                status = self.R(
                    H.systemd(
                        service,
                        props,
                        [
                            "/usr/bin/python3",
                            "-I",
                            "-B",
                            "-c",
                            program,
                            keys / "releasekey.pk8",
                            held,
                        ],
                    )
                )
                assert status.returncode == 0 and self.until(held.is_file)
                with ThreadPoolExecutor(max_workers=1) as workers:
                    removing = workers.submit(H.remove_keys, host, manifest)
                    try:
                        assert self.until(lambda keys=keys: not (keys / "releasekey.pk8").exists())
                        if not runtime.is_dir() or not keys.is_dir() or host.empty(service):
                            return False
                    finally:
                        self.stop(service)
                    recovered = removing.result(25)
                if recovered["key pathname"] != "absent":
                    return False
                continue
            status, report = self.operator(fixture, "hand", "delete-keys")
            fields = json.loads(report)
            if variant == "foreign":
                if (
                    status != 0
                    or fields.get("foreign") != {"file": 1, "link": 1}
                    or fields["key pathname"] != "present"
                    or H.read(runtime / "fixture-foreign-file") != "untouched\n"
                    or not (keys / "fixture-foreign-link").is_symlink()
                ):
                    return False
                (runtime / "fixture-foreign-file").unlink()
                (keys / "fixture-foreign-link").unlink()
                status, report = self.operator(fixture, "hand", "delete-keys")
                fields = json.loads(report)
            if status != 0 or fields["key pathname"] != "absent" or runtime.exists():
                if mutant:
                    # A mutant leaves real dummy entries. Use the unmodified recovery for cleanup.
                    original = self.driver_fixture("l22-cleanup", bootstrap=False).transport
                    fixture.transport.helper_bytes = original.helper_bytes
                    fixture.transport.hash = original.hash
                    fixture.transport.remote_helper = (
                        fixture.transport.work / "r38-bin" / f"unit-{original.hash}.py"
                    )
                    H.D2(
                        fixture.run / "token",
                        D.encode(D.new_record(fixture.transport, fixture.token, "release", "-")),
                        replace=True,
                    )
                    self.operator(fixture, "hand", "delete-keys")
                return False
            status, _ = self.operator(fixture, "hand", "settled", "fixture")
            if status:
                return False
        return True

    def L24_bootstrap(self, mutant=False):
        for cut in ("admission", "mkrun", "removed"):
            fixture = self.driver_fixture(
                "l24", "PREP" if cut == "removed" else "PROBE", bootstrap=False
            )
            fixture.transport.install_H()
            if cut != "admission":
                fixture.host.parents()
                H.D1(fixture.host.run)
            if cut == "removed":
                self.fixture_locks(fixture)
            if mutant:
                if mutant == "helper-in-run":
                    fixture.transport.remote_helper = fixture.host.run / "unit.py"
                else:
                    self.helper_variant(
                        fixture,
                        "    def close(self):\n        self.parents()",
                        "    def close(self):\n        pass",
                    )
            try:
                status, report = self.operator(fixture, "abort")
                if status != 4 or (cut == "admission" and fixture.host.run.exists()):
                    return False
                if cut == "removed":
                    self.operator(fixture, "hand", "release-remote-lock")
                    self.operator(fixture, "hand", "release-local-lock")
                    self.operator(fixture, "hand", "remove-run")
                status, remote = self.operator(fixture, "status", "--remote")
                settled, _ = self.operator(fixture, "hand", "settled", "fixture")
            except H.Refusal:
                return False
            if (
                status != 0
                or settled != 0
                or "closed drained" not in remote
                or not (fixture.run / "settled").is_file()
                or not fixture.transport.remote_helper.is_file()
            ):
                return False
            if cut != "mkrun" and fixture.host.run.exists():
                return False
        return True

    def L25(self, mutant=False):
        lock_module = D.import_file("fixture_local_lock", KIT / "host/local-lock.py")
        reserve_module = D.import_file("fixture_reserve", KIT / "host/reserve-number.py")
        for operation in ("lock", "reserve"):
            for point in ("pending", "inside", "changed"):
                fixture = self.driver_fixture("l25", "LOCK" if operation == "lock" else "RESERVE")
                marker = fixture.run / "paused"
                local_lock = Path(fixture.transport.bindings["LOCAL_JOB_LOCK"])
                journal = fixture.run / "journal"
                H.D2(journal, b"intent fixture\n")
                parent = self.spawn(
                    [
                        sys.executable,
                        "-I",
                        "-B",
                        "-c",
                        "import fcntl,sys,time; fd=open(sys.argv[1]); fcntl.flock(fd,2); time.sleep(160)",
                        fixture.run / "run.lock",
                    ],
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                )
                child = None
                try:
                    assert self.until(lambda fixture=fixture: D.busy(fixture.run))
                    child = os.fork()
                    if child == 0:

                        def pause(marker=marker):
                            marker.touch()
                            os.kill(os.getpid(), signal.SIGSTOP)

                        real = H.flock

                        @contextmanager
                        def fenced(path, seconds=60, point=point, real=real):
                            if point == "pending":
                                pause()
                            if mutant and mutant != "skip-settlement-close":
                                yield None
                            else:
                                with real(path, seconds) as fd:
                                    yield fd

                        def pause_with(action, before):
                            def hooked(*args):
                                if before:
                                    pause()
                                answer = action(*args)
                                if not before:
                                    pause()
                                return answer

                            return hooked

                        try:
                            module = lock_module if operation == "lock" else reserve_module
                            with (
                                patch.object(module, "flock", fenced),
                                patch.object(
                                    module,
                                    "path_state",
                                    lambda path: (
                                        "absent"
                                        if mutant and mutant != "skip-settlement-close"
                                        else H.path_state(path)
                                    ),
                                ),
                            ):
                                if operation == "lock":
                                    with (
                                        patch.object(
                                            module,
                                            "D1",
                                            pause_with(module.D1, True)
                                            if point == "inside"
                                            else module.D1,
                                        ),
                                        patch.object(
                                            module,
                                            "noreplace",
                                            pause_with(module.noreplace, False)
                                            if point == "changed"
                                            else module.noreplace,
                                        ),
                                    ):
                                        module.mutate("acquire", local_lock, fixture.job.owner)
                                else:
                                    with (
                                        patch.object(
                                            module,
                                            "ledger",
                                            pause_with(module.ledger, True)
                                            if point == "inside"
                                            else module.ledger,
                                        ),
                                        patch.object(
                                            module,
                                            "D3",
                                            pause_with(module.D3, False)
                                            if point == "changed"
                                            else module.D3,
                                        ),
                                    ):
                                        module.reserve(
                                            local_lock.parent, fixture.ledger, ID[:8], fixture.token
                                        )
                        except (SystemExit, H.Refusal):
                            os._exit(73)
                        except (OSError, ValueError, KeyError, RuntimeError):
                            os._exit(99)
                        os._exit(0)
                    assert self.until(marker.is_file)
                    journal.chmod(0)
                    parent.kill()
                    parent.wait(timeout=8)
                    if point == "pending":
                        assert self.operator(fixture, "abort")[0] == 4
                        assert self.operator(fixture, "hand", "settled", "fixture")[0] == 0
                        H.D2(
                            fixture.transport.A / ".r38-last",
                            f"runs={fixture.run.parent} token={fixture.token}\n".encode(),
                        )
                        launch = subprocess.Popen

                        def follow_up(argv, fixture=fixture, launch=launch, **kwargs):
                            if "--driver" not in argv:
                                return launch(argv, **kwargs)
                            path = fixture.run.parent / argv[-2]
                            info = D.state_read(path)
                            D.state_write(path, {**info, "sub": "driver"})
                            return None

                        with (
                            patch.object(D, "RUNS", fixture.run.parent),
                            patch.object(D.datetime, "date", FixtureDate),
                            patch.object(subprocess, "Popen", follow_up),
                            redirect_stdout(io.StringIO()),
                        ):
                            assert D.admit(fixture.transport, "-") == 0
                    else:
                        # Settlement must refuse with the actual child paused under the Mac fence.
                        try:
                            if mutant == "skip-settlement-close":
                                with patch.object(D.Job, "close_mac"):
                                    self.operator(fixture, "hand", "settled", "fixture")
                            else:
                                self.operator(fixture, "hand", "settled", "fixture")
                        except H.Refusal:
                            pass
                        else:
                            return False
                    os.kill(child, signal.SIGCONT)
                    deadline = time.monotonic() + 8
                    while time.monotonic() < deadline:
                        ended, code = os.waitpid(child, os.WNOHANG)
                        if ended:
                            child = None
                            break
                        time.sleep(0.05)
                    else:
                        raise RuntimeError("L25 resumed child exceeded its bound")
                    if point == "pending":
                        if (
                            os.WEXITSTATUS(code) != 73
                            or local_lock.exists()
                            or fixture.ledger.read_bytes() != b"75\n"
                        ):
                            return False
                    else:
                        assert os.WEXITSTATUS(code) == 0
                        assert self.operator(fixture, "abort")[0] == 4
                        if operation == "lock":
                            self.operator(fixture, "hand", "release-local-lock")
                        assert self.operator(fixture, "hand", "settled", "fixture")[0] == 0
                    later = lock_module.path_state(local_lock)
                    reserved = reserve_module.ledger(fixture.ledger.read_bytes(), fixture.token)[1]
                    if later != "absent" or reserved not in (
                        "no-76",
                        "76-by-token " + fixture.token,
                    ):
                        return False
                finally:
                    journal.chmod(0o600)
                    if parent.poll() is None:
                        parent.kill()
                        parent.wait(timeout=8)
                    if child not in (None, 0):
                        os.kill(child, signal.SIGKILL)
                        os.waitpid(child, 0)
        return True

    def L26(self, mutant=False):
        fixture = self.driver_fixture("l26", bootstrap=False)
        fixture.transport.install_H()
        job = fixture.job
        validate = job.validate_unit
        exercised = False

        def legacy_stop(info, step, args, *outcome):
            nonlocal exercised
            validate(info, step, args, *outcome)
            if step == "probe-stop":
                exercised = True
                validate(info, step, args, "success", "killed/15", True)

        with (
            H.flock(fixture.run / "run.lock"),
            patch.object(job, "validate_unit", legacy_stop if mutant else validate),
        ):
            try:
                job.PROBE()
            except H.Refusal as error:
                if mutant and exercised and str(error) == "U2":
                    return False
                raise
        facts = job.reported_facts()
        H.require(
            all(facts.get(f"P{number}") == "passed" for number in range(1, 12))
            and job.local_owner() == fixture.host.owner() == "absent"
            and job.ledger() == "no-76"
            and H.path_state(fixture.run / "keys-intent") == "absent",
            "L26 production probe evidence or mutation outside PROBE",
        )
        print(
            "L26 production PROBE passed P1-P11 with no release lock, reservation, or signing transfer",
            flush=True,
        )
        return True

    def work_stage(self, fixture):
        root = fixture.root
        source = root / "source"
        producer = Path(fixture.transport.bindings["REMOTE_PRODUCER"])
        stage = root / "kit/requests/build-stage"
        stage.mkdir(parents=True)

        def git(*args):
            return self.R(
                ["env", "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_NOSYSTEM=1", "git", *args]
            )

        for args in (
            ("init", "-q", "--template=", source),
            ("init", "-q", "--template=", producer),
            ("-C", producer, "config", "--local", "core.hooksPath", "/dev/null"),
        ):
            result = git(*args)
            H.require(result.returncode == 0, "L27 fixture Git initialization")
        tree = git("-C", source, "hash-object", "-t", "tree", "-w", "--stdin")
        H.require(
            tree.returncode == 0 and re.fullmatch(r"[0-9a-f]{40}", tree.stdout.strip()),
            "L27 fixture Git tree",
        )
        commit = root / "fixture.commit"
        H.D2(
            commit,
            (
                f"tree {tree.stdout.strip()}\nauthor Fixture <fixture> 1000 +0000\n"
                "committer Fixture <fixture> 1000 +0000\n\nSynthetic fixture\n"
            ).encode(),
        )
        result = git("-C", source, "hash-object", "-t", "commit", "-w", commit)
        revision = result.stdout.strip()
        H.require(
            result.returncode == 0 and re.fullmatch(r"[0-9a-f]{40}", revision),
            "L27 fixture Git tip",
        )
        H.require(
            git("-C", source, "update-ref", "HEAD", revision).returncode == 0, "L27 fixture ref"
        )
        result = git("-C", source, "bundle", "create", stage / "u6.bundle", "HEAD")
        H.require(result.returncode == 0, "L27 fixture Git bundle")
        target = Path(fixture.job.target)
        target.parent.mkdir(parents=True)
        data = b"fixture target archive\n"
        H.D2(target, data)
        scripts = {
            "u6b-prep.sh": (
                'printf "%s\\n" "rc=0" > "$REMOTE_WORK/u6-prep.done"\n'
                f'printf "%s\\n" "producer={revision}" > "$REMOTE_WORK/stamp-prepared"\n'
            ),
            "u6b-build.sh": (
                'printf "%s\\n" "rc=0" > "$REMOTE_WORK/u6-build.done"\n'
                'printf "%s\\n" "$U6_BUILD_NUMBER" > "$REMOTE_WORK/u6-build.number"\n'
                f'printf "%s\\n" "target files: sha256 {H.digest(data)}" > "$REMOTE_WORK/u6-build.log"\n'
            ),
            "u6b-publish.sh": "exit 1\n",
        }
        for name, contents in scripts.items():
            H.D2(stage / name, contents.encode())
        self.stage_seal(stage)
        with patch.object(D, "ROOT", root / "kit"), patch.dict(D.PIN, PRODUCER=revision):
            fixture.job.PREP()
        fixture.job.BUILD()

    @staticmethod
    def stage_seal(path):
        H.D2(
            path / "SHA256SUMS",
            "".join(
                f"{H.digest(member.read_bytes())}  ./{member.name}\n"
                for member in sorted(path.iterdir())
            ).encode(),
        )

    def gate_stage(self, fixture):
        host = fixture.host
        job = fixture.job
        job.inv = "5" * 32
        _, job.sign_args = self.prep_install(
            host, job.inv, f"inv={job.inv} result=success main=exited/0 rc=0 end\n"
        )
        stage = host.run / "stage" / f"rel-{ID}"
        (stage / "fixture").unlink()
        release = stage / "releases" / f"lineage24-mainline6.18-4k-{ID}"
        release.mkdir(parents=True)
        manifest = b'{"android":{"build_number":76},"root":{}}\n'
        H.D2(release / "release-manifest.json", manifest)
        H.D2(stage / "release.sha256", f"{H.digest(manifest)}  ./release-manifest.json\n".encode())
        sha = "a" * 64
        for name, data in {
            "claim.keys": f"started {'6' * 32} {host.cgroup_name('keys')} for={job.inv}\n",
            "keys.out": "wrote 10\n",
            "outcome.sign": f"keys received size=10 sha256={sha} members=134+2 manifest={sha}\npublisher rc=0\n",
            "logs/sign.out": (
                f"target-files unsigned sha256 {job.unsigned}\ntarget-files signed sha256 {sha}\n"
                "keys deleted after signing\n"
            ),
        }.items():
            H.D2(host.run / name, data.encode(), replace=name == "outcome.sign")
        H.require(
            job.remote("gate", ID, job.inv, job.sign_args, "10", sha, sha, job.unsigned)
            == b"PASS G1 G2 G3 G4 G5 G6 G7\n",
            "L27 synthetic gate did not pass",
        )
        job.INSTALL()

    def verify_stage(self, fixture):
        job = fixture.job
        staged = fixture.root / "kit"
        compare = staged / "requests/cmp-stage"
        proof = staged / "proof75"
        for path in (compare, proof, staged / "host"):
            path.mkdir()
        H.D2(
            compare / "u6b-cmp.sh",
            b'[ -s "$2/SHA256SUMS" ] || [ "$1" = r40 ] || exit 1\n'
            b'[ -s "$3/release-manifest.json" ] || exit 1\n'
            b'printf "PASS %s partition and file comparison captured\\n" "$1"\n',
        )
        shutil.copyfile(KIT / "requests/cmp-stage/inventory-r40.py", compare / "inventory-r40.py")
        shutil.copyfile(KIT / "host/comparison-archive.py", staged / "host/comparison-archive.py")
        H.D2(proof / "fixture", b"synthetic comparison input\n")
        self.stage_seal(compare)
        self.stage_seal(proof)
        baseline_id = D.PIN["BASELINE_ID"]
        baseline = fixture.host.work / f"rel-{baseline_id}"
        release = baseline / "releases" / f"lineage24-mainline6.18-4k-{baseline_id}"
        release.mkdir(parents=True)
        H.D2(
            release / "release-manifest.json",
            H.canonical(
                {
                    "release_id": baseline_id,
                    "android": {"build_number": 74},
                    "acceptance": "accepted",
                }
            )
            + b"\n",
        )
        H.D2(baseline / "release.sha256", b"fixture\n")
        H.D2(baseline / "publish-receipt", b"fixture\n")

        def local(argv, *args, **kwargs):
            entry = Path(argv[1]).name
            if entry == "u6-fetch.sh" or any(
                Path(word).name == "verify-candidate.py" for word in argv
            ):
                return b""
            if argv[-1] == "comparison-fetch":
                return f"capture-seal={H.digest(b'fixture capture')}\n".encode()
            return FixtureTransport.local(fixture.transport, argv, *args, **kwargs)

        with patch.object(D, "ROOT", staged):
            H.D2(fixture.run / "baseline-before", job.inventory())
            with patch.object(fixture.transport, "local", local):
                job.VERIFY()

    def L27(self, mutant=False):
        fixture = self.driver_fixture("l27")
        job = self.native_shapes(fixture)
        with H.flock(fixture.run / "run.lock"):
            job.LOCK()
            job.RESERVE()
            self.work_stage(fixture)
            receipt = "0" * 64 if mutant else job.receipt
            try:
                job.remote("build-receipt-check", job.target, receipt)
            except H.Refusal:
                if mutant:
                    return False
                raise
            self.gate_stage(fixture)
            self.verify_stage(fixture)
            job.UNLOCK()
        H.require(
            job.local_owner() == fixture.host.owner() == "absent", "L27 fixture lock left held"
        )
        return True

    def clean_leaves(self):
        for pid, name in self.leaves:
            if self.alive(pid, name):
                try:
                    os.kill(pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass

    def cleanup(self):
        for child, argv, log in self.children:
            if child.poll() is None:
                child.kill()
                child.wait(timeout=8)
            if child.returncode and child.returncode != -signal.SIGKILL:
                with log.open("rb") as stderr:
                    stderr.seek(max(0, log.stat().st_size - 300))
                    self.failures.append(failure_text(argv, child.returncode, stderr.read(300)))
        tokens = self.tokens | {
            H.digest((token + "/probe3").encode())[:32] for token in self.tokens
        }
        groups = {name for token in tokens for name in H.Host(self.root, token).cgroups()}
        owned = set(self.units) | groups

        def belongs(name):
            return name in owned or any(H.unit_matches(name, token) for token in tokens)

        def manager_state():
            units = self.R(
                [
                    "systemctl",
                    "--user",
                    "list-units",
                    "--all",
                    "--no-pager",
                    "--plain",
                    "--no-legend",
                    "r38-*.service",
                ]
            )
            jobs = self.R(["systemctl", "--user", "list-jobs", "--no-pager", "--no-legend"])
            H.require(
                units.returncode == jobs.returncode == 0, "cannot enumerate fixture units and jobs"
            )
            states = {
                parts[0]: parts[2]
                for row in units.stdout.splitlines()
                if len(parts := row.split()) >= 3 and belongs(parts[0])
            }
            queued = {
                parts[0]: parts[1]
                for row in jobs.stdout.splitlines()
                if len(parts := row.split()) >= 2 and parts[0].isdigit() and belongs(parts[1])
            }
            return states, queued

        states, queued = manager_state()
        owned.update(states)
        owned.update(queued.values())
        if queued:
            self.R(["systemctl", "--user", "cancel", *queued], 10)
        if targets := sorted(groups | states.keys() | set(queued.values())):
            self.R(["systemctl", "--user", "stop", *targets], 25)
        self.clean_leaves()
        kernel = H.Host(self.root, "0" * 32)

        def idle():
            states, queued = manager_state()
            return (
                not queued
                and all(state in ("inactive", "failed") for state in states.values())
                and all(kernel.empty(name) for name in owned)
            )

        H.require(self.until(idle), "fixture units or jobs still active")
        remaining, _ = manager_state()
        if failed := sorted(name for name, state in remaining.items() if state == "failed"):
            self.R(["systemctl", "--user", "reset-failed", *failed], 10)
        for path in self.runtime_dirs:
            if path.is_dir() and not path.is_symlink():
                path.rmdir()


EXTRA_CONTROLS = {
    "L16_ab": ("early-unlock",),
    "L16_c": ("skip-drain",),
    "L17_host": ("old-receipt", "old-ledger"),
    "L19": ("skip-abort-write",),
    "L20": ("skip-step",),
    "L24_bootstrap": ("helper-in-run",),
    "L25": ("skip-settlement-close",),
}


class CleanupFailed(RuntimeError):
    pass


def run_attempt(live, case, mutant):
    original = H.command

    def observed(argv, bound=50, check=True, **kwargs):
        if "input" not in kwargs:
            kwargs.setdefault("stdin", subprocess.DEVNULL)
        try:
            result = original(argv, bound, check, **kwargs)
        except subprocess.TimeoutExpired as error:
            error.add_note(failure_text(argv, 124, error.stderr))
            raise
        except subprocess.CalledProcessError as error:
            error.add_note(failure_text(argv, error.returncode, error.stderr))
            raise
        if result.returncode:
            live.failures.append(failure_text(argv, result.returncode, result.stderr))
        return result

    failure = None
    try:
        with patch.object(H, "command", observed):
            result = case(mutant)
        H.require(
            result != bool(mutant), "negative control passed" if mutant else "acceptance failed"
        )
    except Exception as error:  # noqa: BLE001 - account for failed rows and continue
        failure = error
    finally:
        pending = sys.exception()
        try:
            tails = live.unit_tails(getattr(failure, "fixture_unit", None))
        except OSError:
            tails = "unit logs unavailable"
        try:
            live.cleanup()
        except Exception as error:  # noqa: BLE001 - retain scratch when teardown is unverified
            if isinstance(pending, (SystemExit, KeyboardInterrupt)):
                raise pending from error
            notes = getattr(failure, "__notes__", ())
            detail = " ".join(dict.fromkeys([*notes, *live.failures[-1:]]))
            prior = (
                f"; row failure: {failure or type(failure).__name__} at {error_location(failure)}"
                if failure is not None
                else ""
            )
            raise CleanupFailed(
                f"{case.__name__}: cleanup failed: {error} at {error_location(error)}{prior} {detail} {tails}".rstrip()
            ) from error
    if failure is not None:
        notes = getattr(failure, "__notes__", ())
        detail = notes[-1] if notes else live.failures[-1] if live.failures else ""
        where = "" if notes else f" at {error_location(failure)}"
        raise RuntimeError(
            f"{case.__name__}: {failure or type(failure).__name__}{where} {detail} {tails}".rstrip()
        ) from failure


def run_rows(root, alias, rows, make_live=Live, *, keep_failed=False, selected=False):
    failed = []
    for label, *cases in rows:
        row_root = root / label
        failure = None
        retain = False
        created = False
        try:
            row_root.mkdir(mode=0o700)
            created = True
            for name in cases:
                for number, mutant in enumerate((True, *EXTRA_CONTROLS.get(name, ()), False)):
                    case_root = row_root / f"{name}-{number}"
                    case_root.mkdir(mode=0o700)
                    live = make_live(case_root)
                    live.fixture_ssh = alias
                    with (
                        patch.dict(os.environ, TMPDIR=str(case_root)),
                        patch.object(tempfile, "tempdir", str(case_root)),
                    ):
                        run_attempt(live, getattr(live, name), mutant)
                    if mutant:
                        print(f"{label} {name}: negative control FAIL", flush=True)
        except (SystemExit, KeyboardInterrupt):
            raise
        except RuntimeError as error:
            failure = str(error)
            retain = isinstance(error, CleanupFailed)
        except OSError as error:
            failure = f"{error} at {error_location(error)}"
        finally:
            retain |= keep_failed and failure is not None
            if sys.exception() is None and created and not retain:
                try:
                    shutil.rmtree(row_root)
                except OSError as error:
                    retain = True
                    failure = f"{failure or 'cleanup failed'}; {error}"
        if failure is None:
            print(f"{label} PASS", flush=True)
        else:
            failed.append(label)
            reason = " ".join(failure.splitlines())
            if retain and created:
                reason += f"; retained row {row_root}"
            print(f"{label} FAIL {reason}", flush=True)
    passed = f"{len(rows) - len(failed)}/{len(rows)}"
    label = "R38 r4 LIVE SELECTED" if selected else "R38 r4 LIVE"
    if failed:
        print(f"{label} INCOMPLETE {passed}: {', '.join(failed)}", flush=True)
        return 1
    print(f"{label} COMPLETE {passed}", flush=True)
    return 0


def select_rows(rows, only):
    if only is None:
        return rows
    requested = only.split(",")
    labels = {row[0] for row in rows}
    if len(set(requested)) != len(requested) or not set(requested) <= labels:
        raise SystemExit("fixture --only needs distinct row names from L1 through L27")
    return tuple(row for row in rows if row[0] in requested)


def run_repeated(root, alias, rows, repeat, make_live=Live, *, keep_failed=False):
    labels = ",".join(row[0] for row in rows)
    for iteration in range(1, repeat + 1):
        started = time.monotonic()
        rc = run_rows(root, alias, rows, make_live, keep_failed=keep_failed, selected=True)
        elapsed = time.monotonic() - started
        status = "FAIL" if rc else "PASS"
        print(f"LIVE {labels} repeat {iteration}/{repeat} {status} {elapsed:.1f}s", flush=True)
        if rc:
            return rc
    print(f"R38 r4 LIVE REPEATED COMPLETE {repeat}/{repeat}", flush=True)
    return 0


def main(parent, ssh_alias, only=None, keep_failed=False, repeat=None):
    if sys.platform != "linux" or os.getuid() == 0:
        raise SystemExit("fixtures require the unprivileged build host user manager")
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", ssh_alias):
        raise SystemExit("invalid fixture SSH alias")
    check_tools(BOOTSTRAP_TOOLS)
    parent = Path(parent).resolve(strict=True)
    prefix = "design-r4-fixture-"
    root = Path(tempfile.mkdtemp(dir=parent, prefix=prefix))

    def interrupted(signum, _frame):
        raise SystemExit(128 + signum)

    for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(signum, interrupted)
    challenge = root / "challenge"
    try:
        value = secrets.token_hex(32) + "\n"
        H.D2(challenge, value.encode())
        query = ["/usr/bin/python3", "-I", "-B", "-c", LOGIN_QUERY, str(challenge), *LOGIN_ENV]
        echo = Live(root).R(
            [*SSH_CLIENT, ssh_alias, shlex.join(["/usr/bin/timeout", "-k", "2", "5", *query])], 14
        )
        if echo.returncode:
            raise H.Refusal(failure_text(["ssh"], echo.returncode, echo.stderr))
        sample = json.loads(echo.stdout)
        H.require(sample["challenge"] == value, "fixture SSH did not return the local challenge")
        rows = (
            ("L26", "L26"),
            ("L1", "L1"),
            ("L2", "L2"),
            ("L3", "L3"),
            ("L4", "L4_witness"),
            ("L5", "L5"),
            ("L6", "L6_refused_start"),
            ("L7", "L7_closed_claim"),
            ("L8", "L8"),
            ("L9", "L9"),
            ("L10", "L10"),
            ("L11", "L11_noexec"),
            ("L12", "L12"),
            ("L13", "L13", "L13_holder"),
            ("L14", "L14"),
            ("L15", "L15"),
            ("L16", "L16_ab", "L16_c"),
            ("L17", "L17_host"),
            ("L18", "L18"),
            ("L19", "L19"),
            ("L20", "L20_manager_environment", "L20"),
            ("L21", "L21"),
            ("L22", "L22_closed", "L22_records"),
            ("L23", "L23"),
            ("L24", "L24_bootstrap"),
            ("L25", "L25"),
            ("L27", "L27"),
        )

        with login_context(sample, root):
            check_tools(ROW_TOOLS)
            optional = "available" if shutil.which("coredumpctl") else "unavailable"
            print(
                f"PASS fixture executables: {' '.join(dict.fromkeys(ROW_TOOLS))}; coredumpctl optional ({optional})",
                flush=True,
            )
            selected = select_rows(rows, only)
            if repeat is not None:
                return run_repeated(root, ssh_alias, selected, repeat, keep_failed=keep_failed)
            return run_rows(
                root,
                ssh_alias,
                selected,
                keep_failed=keep_failed,
                selected=only is not None,
            )
    except (H.Refusal, ValueError, KeyError, OSError, subprocess.SubprocessError) as error:
        raise SystemExit(f"fixture login preflight: {error}") from None
    finally:
        challenge.unlink(missing_ok=True)
        if not any(root.iterdir()):
            root.rmdir()


if __name__ == "__main__":
    PREFLIGHT.check()
    sys.exit(main(ARGS.fixture_parent, ARGS.ssh_alias, ARGS.only, ARGS.keep_failed, ARGS.repeat))
