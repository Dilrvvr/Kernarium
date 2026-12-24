# SPDX-License-Identifier: GPL-2.0-or-later
"""Sealed host program H for the R38 release protocol."""

import contextlib
import ctypes
import errno
import fcntl
import hashlib
import io
import json
import os
import pwd
import re
import resource
import secrets
import select
import shlex
import signal
import stat
import subprocess
import sys
import tarfile
import time
from collections import Counter
from pathlib import Path

HEX = re.compile(r"[0-9a-f]{32}\Z")
SHA = re.compile(r"[0-9a-f]{64}\Z")
ID = re.compile(r"[0-9]{8}-los24-r44\Z")
DIR = os.O_RDONLY | os.O_NOFOLLOW | os.O_DIRECTORY
STEPS = {
    "probe1": 120,
    "probe2": 5,
    "probe3": 60,
    "probe-containment": 120,
    "probe-stop": 120,
    "shape-prep": 120,
    "shape-build": 120,
    "shape-sign": 120,
    "shape-cmp": 120,
    "shape-keys": 330,
    "prep": 4500,
    "build": 10500,
    "sign": 8600,
    "keys": 330,
    "cmp-proof83": 6750,
    "cmp-r43": 6750,
}
for case in ("file", "link", "inode"):
    STEPS["shape-keys-" + case] = 330
BIND = (
    "REMOTE_WORK",
    "REMOTE_TREE",
    "REMOTE_PRODUCER",
    "REMOTE_SYNC",
    "REMOTE_CONVERTER",
    "REMOTE_SDK",
)
MANAGER_EXTRAS = ("QT_ACCESSIBILITY", "GPG_AGENT_INFO", "SSH_AUTH_SOCK")
ENV_NAME = r"[A-Za-z_][A-Za-z0-9_]*"
MANAGER_REFUSAL = re.compile(rf"manager environment refused(?:: {ENV_NAME}(?: {ENV_NAME})*)?")
UNSET = "LD_PRELOAD LD_LIBRARY_PATH LD_AUDIT GLIBC_TUNABLES BASH_ENV ENV " + " ".join(
    MANAGER_EXTRAS
)
UNIT_ENDED = ("inactive", "failed")
LIMIT_ROWS = {
    "Max cpu time": "CPU",
    "Max file size": "FSIZE",
    "Max data size": "DATA",
    "Max stack size": "STACK",
    "Max core file size": "CORE",
    "Max resident set": "RSS",
    "Max processes": "NPROC",
    "Max open files": "NOFILE",
    "Max locked memory": "MEMLOCK",
    "Max address space": "AS",
    "Max file locks": "LOCKS",
    "Max pending signals": "SIGPENDING",
    "Max msgqueue size": "MSGQUEUE",
    "Max nice priority": "NICE",
    "Max realtime priority": "RTPRIO",
    "Max realtime timeout": "RTTIME",
}
STEP_PROPERTIES = {
    "RuntimeMaxSec",
    "TimeoutStopSec",
    "RuntimeDirectory",
    "RuntimeDirectoryMode",
    "RuntimeDirectoryPreserve",
    "StandardOutput",
    "StandardError",
}
STEP_VARIABLES = {"R38_STEP", "U6_RESUME", "U6_REDO", "U6_REDO_STAGES", "U6_BUILD_NUMBER"}


class Refusal(Exception):
    pass


class Unknown(Refusal):
    pass


class Closed(Refusal):
    pass


class FifoRefusal(Refusal):
    pass


class ManagerEnvironmentRefusal(Refusal):
    pass


def require(condition, message):
    if not condition:
        raise Refusal(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def D4(fd):
    if sys.platform == "darwin":
        fcntl.fcntl(fd, fcntl.F_FULLFSYNC)
    else:
        os.fsync(fd)


@contextlib.contextmanager
def directory(path):
    p = Path(path)
    require(p.is_absolute(), "absolute path required")
    fd = os.open("/", DIR)
    try:
        for name in p.parts[1:]:
            require(name != "..", "unsafe path")
            new = os.open(name, DIR, dir_fd=fd)
            os.close(fd)
            fd = new
        yield fd
    finally:
        os.close(fd)


def D1(path, existing=False):
    with directory(path.parent) as parent:
        try:
            os.mkdir(path.name, 0o700, dir_fd=parent)
        except FileExistsError:
            if not existing:
                raise
        fd = os.open(path.name, DIR, dir_fd=parent)
        try:
            info = os.fstat(fd)
            require(
                info.st_uid == os.getuid() and stat.S_IMODE(info.st_mode) == 0o700,
                "unsafe directory",
            )
            D4(fd)
            D4(parent)
        finally:
            os.close(fd)


def file_bytes(path, limit=1 << 22):
    with directory(path.parent) as parent:
        fd = os.open(path.name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=parent)
        with os.fdopen(fd, "rb") as stream:
            require(stat.S_ISREG(os.fstat(fd).st_mode), "not a regular record")
            raw = stream.read(limit + 1)
            require(len(raw) <= limit, "oversized record")
            return raw


def D2(path, data, replace=False, mode=0o600):
    with directory(path.parent) as parent:
        name = "." + path.name + "." + secrets.token_hex(8)
        fd = os.open(
            name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, mode, dir_fd=parent
        )
        try:
            with os.fdopen(fd, "wb") as stream:
                stream.write(data)
                stream.flush()
                D4(stream.fileno())
            if replace:
                os.replace(name, path.name, src_dir_fd=parent, dst_dir_fd=parent)
            else:
                os.link(
                    name, path.name, src_dir_fd=parent, dst_dir_fd=parent, follow_symlinks=False
                )
        finally:
            try:
                os.unlink(name, dir_fd=parent)
            except FileNotFoundError:
                pass
        D4(parent)


def D3(fd, line):
    require(line.endswith(b"\n") and line.count(b"\n") == 1, "invalid append")
    if os.write(fd, line) != len(line):
        raise Unknown("short record append")
    D4(fd)


def mark_closed(path):
    # An empty tombstone has no partial-record state. Recheck and sync it on a retry.
    with directory(path.parent) as parent:
        try:
            fd = os.open(
                path.name,
                os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW,
                0o600,
                dir_fd=parent,
            )
        except FileExistsError:
            fd = os.open(path.name, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW, dir_fd=parent)
        try:
            info = os.fstat(fd)
            require(
                stat.S_ISREG(info.st_mode)
                and info.st_size == 0
                and info.st_uid == os.getuid()
                and stat.S_IMODE(info.st_mode) == 0o600,
                "unsafe tombstone",
            )
            D4(fd)
            D4(parent)
        finally:
            os.close(fd)


def path_state(path):
    try:
        with directory(path.parent) as parent:
            try:
                os.stat(path.name, dir_fd=parent, follow_symlinks=False)
                return "present"
            except FileNotFoundError:
                return "absent"
    except OSError:
        return "unknown"


def read(path):
    return file_bytes(path).decode()


def fields(raw):
    require(raw.endswith("\n") and "\x00" not in raw, "torn record")
    pairs = [line.split("=", 1) for line in raw.splitlines()]
    require(all(len(p) == 2 and p[0] for p in pairs), "malformed record")
    values = dict(pairs)
    require(len(values) == len(pairs), "duplicate field")
    return values


@contextlib.contextmanager
def flock(path, seconds=60):
    with directory(path.parent) as parent:
        fd = os.open(
            path.name, os.O_CREAT | os.O_NOFOLLOW | os.O_RDWR | os.O_NONBLOCK, 0o600, dir_fd=parent
        )
    try:
        require(stat.S_ISREG(os.fstat(fd).st_mode), "invalid fence")
        stop = time.monotonic() + seconds
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= stop:
                    raise
                time.sleep(0.05)
        yield fd
    finally:
        os.close(fd)


def noreplace(src, dst, source, target):
    lib = ctypes.CDLL(None, use_errno=True)
    rc = (
        lib.renameatx_np(src, os.fsencode(source), dst, os.fsencode(target), 4)
        if sys.platform == "darwin"
        else lib.renameat2(src, os.fsencode(source), dst, os.fsencode(target), 1)
    )
    if rc:
        code = ctypes.get_errno()
        raise OSError(code, os.strerror(code))


def command(argv, bound=50, check=True, **kwargs):
    return subprocess.run(argv, timeout=bound, check=check, **kwargs)


def output(argv, bound=50):
    return command(
        argv,
        bound,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    ).stdout


def systemctl(*args):
    return output(["env", f"XDG_RUNTIME_DIR=/run/user/{os.getuid()}", "systemctl", "--user", *args])


def show(name, *properties):
    return fields(systemctl("show", name, *[f"--property={p}" for p in properties]))


def unit_observation(host, name):
    if name not in host.units():
        return None, None
    try:
        data = show(name, "LoadState", "ActiveState", "InvocationID", "Result")
    except subprocess.CalledProcessError:
        if name not in host.units():
            return None, None
        raise
    # list-units and show are separate calls. A collected unit can be returned
    # by name as an unloaded stub, which provides no evidence about RUN's unit.
    if data.get("LoadState") == "not-found":
        return None, None
    if data.get("LoadState") != "loaded":
        raise Unknown("unit load state")
    active, inv = data.get("ActiveState"), data.get("InvocationID", "")
    if not active:
        raise Unknown("incomplete unit status")
    if inv in ("", "0" * 32):
        return active, None
    require(HEX.fullmatch(inv), "unit invocation ID")
    return active, {"InvocationID": inv, "Result": data.get("Result", "")}


def unit_observation_ended(active, live):
    return active is None or (active in UNIT_ENDED and bool(live and live["Result"]))


def unit_name(step, token, final=False):
    return "r38-" + step + "-" + token + ("-final" if final else "") + ".service"


def unit_matches(name, token):
    return name.startswith("r38-") and name.endswith(
        (f"-{token}.service", f"-{token}-final.service")
    )


def boot():
    return digest(Path("/proc/sys/kernel/random/boot_id").read_bytes())[:16]


def swap(raw):
    rows = raw.rstrip("\n").split("\n")
    require(
        rows and rows[0].split() == ["Filename", "Type", "Size", "Used", "Priority"],
        "invalid swap table",
    )
    kinds = set()
    total = 0
    for row in rows[1:]:
        parts = row.rsplit(None, 3)
        require(len(parts) == 4 and len(parts[0].split(None, 1)) == 2, "invalid swap row")
        _, kind = parts[0].split(None, 1)
        size, used, priority = parts[1:]
        require(
            size.isdecimal() and used.isdecimal() and re.fullmatch(r"-?[0-9]+", priority),
            "invalid swap values",
        )
        kinds.add(kind if kind in ("partition", "file") else "other")
        total += int(size)
    return f"active={len(rows) - 1} kinds={','.join(sorted(kinds)) or '-'} total-kib={total}"


class Host:
    def __init__(self, work, token, *, uid=None):
        require(HEX.fullmatch(token), "invalid token")
        self.work = Path(work)
        self.token = token
        self.probe_close_token = digest((token + "/probe3").encode())[:32]
        self.state = self.work / "kg-state"
        self.runs = self.work / "r38-runs"
        self.run = self.runs / token
        self.closed = self.runs / (token + ".closed")
        uid = os.getuid() if uid is None else uid
        self.runtime = Path(f"/run/user/{uid}")
        self.slice = Path(
            f"/sys/fs/cgroup/user.slice/user-{uid}.slice/user@{uid}.service/r38.slice"
        )

    def parents(self):
        D1(self.state, True)
        D1(self.runs, True)

    def fence(self):
        return flock(self.state / "fence")

    def cgroup_name(self, step):
        return "/" + str((self.slice / unit_name(step, self.token)).relative_to("/sys/fs/cgroup"))

    def owns_unit(self, name):
        return unit_matches(name, self.token) or name in {
            unit_name(step, self.probe_close_token) for step in ("probe3", "m-p6", "m-p6-submit")
        }

    def cgroups(self, mutation=False):
        try:
            with directory(self.slice) as fd:
                return [
                    name
                    for name in os.listdir(fd)
                    if self.owns_unit(name) and (not mutation or name.startswith("r38-m-"))
                ]
        except FileNotFoundError:
            require(Path("/sys/fs/cgroup/cgroup.controllers").is_file(), "cgroup mount unknown")
            return []

    def empty(self, name):
        base = self.slice / name
        require(Path("/sys/fs/cgroup/cgroup.controllers").is_file(), "cgroup mount unknown")
        try:
            with directory(base) as group:
                with os.fdopen(
                    os.open("cgroup.events", os.O_RDONLY | os.O_NOFOLLOW, dir_fd=group), "r"
                ) as stream:
                    data = stream.read()
        except FileNotFoundError:
            try:
                base.lstat()
            except FileNotFoundError:
                return True
            raise
        bits = {line for line in data.splitlines() if line.startswith("populated ")}
        require(bits in ({"populated 0"}, {"populated 1"}), "cgroup occupancy unknown")
        return bits == {"populated 0"}

    # I7: mark under the fence, then drain every mutation cgroup for T.
    def close(self):
        self.parents()
        with self.fence():
            mark_closed(self.closed)
        until = time.monotonic() + 90
        while True:
            live = [name for name in self.cgroups(True) if not self.empty(name)]
            if not live:
                return "closed drained"
            if time.monotonic() >= until:
                return "closed not-drained " + " ".join(live)
            time.sleep(1)

    def units(self):
        listing = systemctl(
            "list-units", "--all", "--no-pager", "--plain", "--no-legend", "r38-*.service"
        )
        return {
            parts[0]: parts[2]
            for row in listing.splitlines()
            if len(parts := row.split()) >= 3 and self.owns_unit(parts[0])
        }

    def jobs(self):
        listing = systemctl("list-jobs", "--no-pager", "--no-legend")
        return {
            parts[0]: parts[1]
            for row in listing.splitlines()
            if len(parts := row.split()) >= 2 and parts[0].isdigit() and self.owns_unit(parts[1])
        }

    def idle(self, names=None):
        active = {u for u, state in self.units().items() if state not in UNIT_ENDED}
        pending = set(self.jobs().values())
        selected = set(self.cgroups()) if names is None else set(names)
        return not ((active | pending) if names is None else (active | pending) & selected) and all(
            self.empty(name) for name in selected
        )

    def owner(self):
        return self.lock_record()[0]

    def lock_record(self):
        path = self.state / "lock"
        present = path_state(path)
        if present != "present":
            return present, None
        try:
            info = fields(read(path / "owner"))
            identity = info.get("id", "")
            count = info.get("n", "")
            value = info.get("token", "")
            require(
                HEX.fullmatch(value)
                and re.fullmatch(r"(?:[0-9]{8}-los24-r[0-9]+|none)", identity)
                and re.fullmatch(r"[1-9][0-9]*", count),
                "invalid remote owner",
            )
            return (
                "held by T" if value == self.token else "held by another",
                f"token={value} id={identity} n={count}",
            )
        except (OSError, Refusal):
            return "unknown", None

    def key_fields(self):
        pathname = path_state(self.runtime / f"r38-sign-{self.token}")
        signed = [unit_name("sign", self.token), unit_name("sign", self.token, True)]
        sent = [unit_name("keys", self.token)]

        def ended(names, closed):
            try:
                empty = all(self.empty(name) for name in names)
            except (OSError, Refusal):
                return "unknown"
            if not empty or not closed:
                return "no"
            try:
                return "yes" if self.idle(names) else "no"
            except (OSError, Refusal, subprocess.SubprocessError):
                return "unknown"

        return {
            "key pathname": pathname,
            "signer ended": ended(signed, True),
            "writer ended": ended(sent, path_state(self.closed) == "present"),
        }

    def observe(self, ident):
        require(ID.fullmatch(ident), "invalid observation release")
        stage = self.run / "stage" / f"rel-{ident}"
        dest = self.work / f"rel-{ident}"
        stage_state, dest_state = path_state(stage), path_state(dest)
        published = "unknown"
        if dest_state == "present":
            try:
                receipt = read(dest / "publish-receipt")
                published = (
                    "published by T"
                    if receipt == publication(self.token, ident).decode()
                    and stage_state == "absent"
                    else "foreign"
                    if receipt != publication(self.token, ident).decode()
                    else "unknown"
                )
            except FileNotFoundError:
                published = "foreign"
            except (OSError, Refusal):
                pass
        elif dest_state == "absent" and stage_state == "present":
            try:
                check_release_digests(stage)
                published = "not published"
            except (OSError, Refusal, subprocess.SubprocessError):
                pass
        lock, owner = self.lock_record()
        try:
            units, jobs = self.units(), self.jobs()
            cgroups = {
                name: "empty" if self.empty(name) else "populated" for name in self.cgroups()
            }
            idle = (
                all(value in UNIT_ENDED for value in units.values())
                and not jobs
                and all(result == "empty" for result in cgroups.values())
            )
        except (OSError, Refusal, subprocess.SubprocessError):
            units, jobs, cgroups, idle = None, None, None, None
        return {
            "boot": boot(),
            "lock": lock,
            "owner": owner,
            "publication": published,
            "stage": stage_state,
            "units": units,
            "jobs": jobs,
            "cgroups": cgroups,
            "idle": idle,
            "probe scratch": path_state(self.work / f".r38-probe-{self.token}"),
            **self.key_fields(),
        }

    def records(self, step):
        require(step in ("prep", "build", "sign"), "invalid report step")
        specs = {
            "claim": (
                f"claim.{step}",
                r"(?:started [a-f0-9]{32} \S+ args=[a-f0-9]{64}|closed inv=[a-f0-9]{32})\n",
            ),
            "final": (
                f"final.{step}",
                r"(?:inv=[a-f0-9]{32} result=[a-z-]+ main=[a-z]+/[0-9]+ rc=[0-9]+|start-refused rc=[0-9]+|closed|props-mismatch) end\n",
            ),
            "fingerprint": (f"probe/fp.{step}", r"shared=equal step=valid\n"),
        }
        if step == "sign":
            specs["ready"] = (
                "sign.ready",
                r"inv=[a-f0-9]{32} fifo=\d+:\d+ keys=\d+:\d+ manifest=[a-f0-9]{64} fingerprint=equal preflight=pass\n",
            )
        facts = {}
        for label, (name, pattern) in specs.items():
            path = self.run / name
            presence = path_state(path)
            facts[label] = [name, presence]
            if presence == "present":
                try:
                    value = read(path)
                    require(re.fullmatch(pattern, value), "invalid observed record")
                    if label == "claim" and value.startswith("started"):
                        inv, _, args = claim_value(value)
                        value = f"started {inv} args={args}\n"
                    facts[label] = [name, value.rstrip("\n")]
                except (OSError, Refusal, ValueError):
                    facts[label] = [name, "unknown"]
        return facts


def publication(token, ident):
    return f"run={token} id={ident} n=85 rc=0\n".encode()


LOADER = (
    "import hashlib,os,stat,sys; p,d=sys.argv[1:3]; "
    "fd=os.open(p,os.O_RDONLY|os.O_NOFOLLOW|os.O_NONBLOCK); "
    'stat.S_ISREG(os.fstat(fd).st_mode) or sys.exit(65); data=os.fdopen(fd,"rb").read(); '
    "hashlib.sha256(data).hexdigest()==d or sys.exit(65); "
    'sys.argv=[p,*sys.argv[3:]]; exec(compile(data,p,"exec"),{"__name__":"__main__","__file__":p})'
)


def loader(path, sha, *argv):
    return ["/usr/bin/python3", "-I", "-S", "-B", "-c", LOADER, str(path), sha, *argv]


def proc_limits():
    raw = Path("/proc/self/limits").read_text()
    lines = raw.splitlines()
    require(
        lines and lines[0].split() == ["Limit", "Soft", "Limit", "Hard", "Limit", "Units"],
        "limits header",
    )
    limits = {}
    for line in lines[1:]:
        match = re.fullmatch(
            r"(Max [a-z ]+?)\s{2,}(unlimited|\d+)\s+(unlimited|\d+)(?:\s+[a-z]+)?\s*", line
        )
        require(match and match[1] in LIMIT_ROWS, "unrecognized limit row")
        key = LIMIT_ROWS[match[1]]
        require(key not in limits, "duplicate limit row")
        limits[key] = [-1 if value == "unlimited" else int(value) for value in match.group(2, 3)]
    require(limits.keys() == set(LIMIT_ROWS.values()), "incomplete limits")
    return raw, limits


def login():
    account = pwd.getpwuid(os.getuid())
    limits_raw, limits = proc_limits()
    return {
        "boot": boot(),
        "env": {
            "PATH": os.environ["PATH"],
            "LANG": os.environ.get("LANG", "C"),
            "HOME": account.pw_dir,
            "USER": account.pw_name,
            "LOGNAME": account.pw_name,
        },
        "limits": limits,
        "limits-raw": limits_raw,
        "uid": os.getuid(),
        "gid": os.getgid(),
        "groups": os.getgroups(),
    }


def E(host, step, words, facts, bindings, helper, sha):
    token = host.token
    actual = words[0] if step == "probe3" else token
    runtime = f"r38-{step}-{actual}"
    writer = step == "keys" or step.startswith("shape-keys")
    has_runtime = step in ("probe1", "probe-stop", "shape-sign", "sign")
    env = {
        **facts["env"],
        **bindings,
        "SHELL": "/bin/bash",
        "TMPDIR": str(host.run / "tmp"),
        "R38_T": actual,
        "R38_STEP": step,
    }
    if step in ("prep", "shape-prep"):
        env.update(U6_RESUME="1", U6_REDO="0", U6_REDO_STAGES="overlay,routes,final,collect")
    if step in ("build", "shape-build"):
        env["U6_BUILD_NUMBER"] = "85"
    props = {
        "ExitType": "main",
        "KillMode": "control-group",
        "SendSIGKILL": "yes",
        "TimeoutStopSec": "10s" if writer else "30s",
        "RuntimeMaxSec": f"{STEPS[step]}s",
        "Restart": "no",
        "Nice": "10",
        "UMask": "0077",
        "WorkingDirectory": str(host.run),
        "LimitCORE": "0:0",
        "TasksMax": "infinity",
        "OOMPolicy": "stop",
        "UnsetEnvironment": UNSET,
    }
    for key, pair in facts["limits"].items():
        if key != "CORE":
            props["Limit" + key] = ":".join("infinity" if n == -1 else str(n) for n in pair)
    if not writer:
        props.update(
            StandardOutput=f"append:{host.run}/logs/{step}.out",
            StandardError=f"append:{host.run}/logs/{step}.out",
        )
    if has_runtime:
        props.update(
            RuntimeDirectory=runtime, RuntimeDirectoryMode="0700", RuntimeDirectoryPreserve="no"
        )
    argv = [
        "/usr/bin/env",
        "-i",
        *[f"{k}={v}" for k, v in sorted(env.items())],
        "R38_INVOCATION=${INVOCATION_ID}",
    ]
    if has_runtime:
        argv += ["R38_RUNTIME_DIR=${RUNTIME_DIRECTORY}"]
    verb = "write-keys" if writer else "shape" if step.startswith("shape-") else "run"
    argv += loader(helper, sha, verb, str(host.work), token, step, *words)
    return {
        "unit": unit_name(step, actual),
        "properties": props,
        "argv": argv,
        "env": env,
        "runtime": runtime if has_runtime else "",
    }


def manager_environment(raw):
    unknown = set()
    for line in raw.splitlines():
        name, sep, _ = line.partition("=")
        if not sep or not re.fullmatch(ENV_NAME, name):
            raise ManagerEnvironmentRefusal("manager environment refused")
        if name not in (
            "PATH",
            "HOME",
            "LANG",
            "USER",
            "LOGNAME",
            "SHELL",
            "XDG_RUNTIME_DIR",
            "XDG_DATA_DIRS",
            "XDG_CONFIG_DIRS",
            "DBUS_SESSION_BUS_ADDRESS",
            "MANAGERPID",
            *MANAGER_EXTRAS,
        ) and not re.fullmatch(r"LC_[A-Z_]+", name):
            unknown.add(name)
    if unknown:
        raise ManagerEnvironmentRefusal("manager environment refused: " + " ".join(sorted(unknown)))


def systemd(unit, props, argv, *flags):
    # Also clear these before the first executable (/usr/bin/env) starts.
    unset = dict.fromkeys([*props.get("UnsetEnvironment", UNSET).split(), *MANAGER_EXTRAS])
    props = {**props, "UnsetEnvironment": " ".join(unset)}
    return [
        "systemd-run",
        "--user",
        "--slice=r38.slice",
        "--service-type=exec",
        f"--unit={unit}",
        *flags,
        *[f"--property={k}={v}" for k, v in props.items()],
        *argv,
    ]


def wait_result(raw):
    result = re.findall(r"^Finished with result: ([a-z-]+)$", raw, re.M)
    main = re.findall(
        r"^Main processes terminated with: code=([a-z]+), status=(\d+)/[^\n]+$", raw, re.M
    )
    if len(result) == len(main) == 1:
        return result[0], "/".join(main[0])
    return None


def final_record(raw, rc, unit, inv):
    titles = re.findall(r"^Running as unit: (.+)$", raw, re.M)
    status = wait_result(raw)
    if inv is None or titles not in ([unit], [f"{unit}; invocation ID: {inv}"]) or status is None:
        return f"start-refused rc={rc} end\n"
    result, main = status
    return f"inv={inv} result={result} main={main} rc={rc} end\n"


def claim_value(raw):
    match = re.fullmatch(r"started ([a-f0-9]{32}) (\S+) args=([a-f0-9]{64})\n", raw)
    if not match:
        if re.fullmatch(r"closed inv=[a-f0-9]{32}\n", raw):
            raise Refusal("closed work claim")
        raise Unknown("invalid started claim")
    return match.groups()


def U1(raw, expected_args, expected_cgroup=None):
    inv, cgroup, args = claim_value(raw)
    require(args == expected_args and (expected_cgroup is None or cgroup == expected_cgroup), "U1")
    return inv


def closed_claim(raw):
    match = re.fullmatch(r"closed inv=([a-f0-9]{32})\n", raw)
    require(match, "closed probe claim")
    return match[1]


def final_refused(raw):
    return raw is not None and re.fullmatch(
        r"(?:start-refused rc=[0-9]+|closed|props-mismatch) end\n", raw
    )


def final_observation(raw, manager, active=None):
    match = re.fullmatch(
        r"inv=([a-f0-9]{32}) result=([a-z-]+) main=([a-z]+/\d+) rc=(\d+) end\n", raw
    )
    if not match:
        if final_refused(raw):
            raise Refusal("U2")
        raise Unknown("U2")
    if manager is not None:
        require(
            isinstance(manager, dict)
            and manager.keys() == {"InvocationID", "Result"}
            and manager["InvocationID"] == match[1],
            "U2 manager",
        )
        if active is None or (active in UNIT_ENDED and manager["Result"]):
            require(manager["Result"] == match[2], "U2 manager")
    return match


def U2(raw, inv, manager=None, result="success", main="exited/0", rc_zero=True, *, active=None):
    match = final_observation(raw, manager, active)
    require(match.group(1, 2, 3) == (inv, result, main) and (match[4] == "0") == rc_zero, "U2")


def U3(host, names):
    deadline = time.monotonic() + 25
    while not host.idle(names):
        require(time.monotonic() < deadline, "U3")
        time.sleep(0.25)


def U4(raw):
    require(raw == "shared=equal step=valid\n", "U4")


def G1(host, args, inv):
    require(U1(read(host.run / "claim.sign"), args, host.cgroup_name("sign")) == inv, "G1")


def G2(host, inv, live=None, active=None):
    U2(read(host.run / "final.sign"), inv, live, active=active)


def G3(host):
    U3(
        host,
        [
            unit_name("sign", host.token),
            unit_name("sign", host.token, True),
            unit_name("keys", host.token),
        ],
    )


def G4(host):
    wait_runtime_absent(host.runtime / f"r38-sign-{host.token}", "G4")


def wait_runtime_absent(path, label):
    deadline = time.monotonic() + 25
    while True:
        state = path_state(path)
        if state == "unknown":
            raise Unknown(label)
        if state == "absent":
            return
        require(time.monotonic() < deadline, label)
        time.sleep(0.25)


def G5(host, inv, size, archive, manifest):
    require(
        re.fullmatch(
            r"started [a-f0-9]{32} " + re.escape(host.cgroup_name("keys")) + r" for=" + inv + r"\n",
            read(host.run / "claim.keys"),
        )
        and read(host.run / "keys.out") == f"wrote {size}\n"
        and f"keys received size={size} sha256={archive} members=134+2 manifest={manifest}"
        in read(host.run / "outcome.sign").splitlines(),
        "G5",
    )


def G6(host, ident, unsigned):
    required = {f"target-files unsigned sha256 {unsigned}", "keys deleted after signing"}
    signed = False
    logfile = host.run / "logs/sign.out"
    with directory(logfile.parent) as parent:
        fd = os.open(logfile.name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=parent)
        with os.fdopen(fd, "rb") as stream:
            require(stat.S_ISREG(os.fstat(stream.fileno()).st_mode), "G6 publisher log type")
            continuation = False
            while chunk := stream.readline(256):
                end = chunk.endswith(b"\n")
                if end and not continuation:
                    line = chunk[:-1].decode("ascii", errors="replace")
                    required.discard(line)
                    signed |= (
                        re.fullmatch("target-files signed sha256 [a-f0-9]{64}", line) is not None
                    )
                continuation = not end
    require(
        not required
        and signed
        and "publisher rc=0" in read(host.run / "outcome.sign").splitlines(),
        "G6",
    )
    staged = host.run / "stage" / f"rel-{ident}" / "releases" / f"lineage24-mainline6.18-4k-{ident}"
    manifest = json.loads(read(staged / "release-manifest.json"))
    require(
        str(manifest.get("android", {}).get("build_number")) == "85"
        and isinstance(manifest.get("root"), dict),
        "G6 release manifest",
    )


def check_release_digests(folder):
    with directory(folder / "releases") as parent:
        roots = os.listdir(parent)
    require(len(roots) == 1, "invalid release inventory")
    root = folder / "releases" / roots[0]
    with directory(root):
        rows = read(folder / "release.sha256").splitlines()
        require(rows, "empty release digests")
        covered = set()
        for row in rows:
            match = re.fullmatch(r"([a-f0-9]{64})  \./([A-Za-z0-9_./-]+)", row)
            require(
                match
                and match[2] not in covered
                and all(part not in ("", ".", "..") for part in match[2].split("/")),
                "unsafe release digest row",
            )
            file = root / match[2]
            with directory(file.parent) as parent:
                fd = os.open(file.name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=parent)
                with os.fdopen(fd, "rb") as stream:
                    require(
                        stat.S_ISREG(os.fstat(stream.fileno()).st_mode)
                        and hashlib.file_digest(stream, "sha256").hexdigest() == match[1],
                        "release digest differs",
                    )
            covered.add(match[2])
        actual = set()

        def traversal_failed(error):
            raise error

        for here, dirs, files in os.walk(root, followlinks=False, onerror=traversal_failed):
            for name in dirs:
                require(not (Path(here) / name).is_symlink(), "linked release directory")
            actual.update((Path(here) / name).relative_to(root).as_posix() for name in files)
        require(actual == covered, "release digest membership")


def G7(host, ident):
    stage = host.run / "stage" / f"rel-{ident}"
    with directory(stage) as fd:
        with directory(stage / "releases") as releases:
            names = os.listdir(fd) + os.listdir(releases)
        require(
            os.fstat(fd).st_uid == os.getuid()
            and not any(
                name in ("publish-receipt", "signed-disk")
                or name.startswith((".signing-work.", f".lineage24-mainline6.18-4k-{ident}."))
                for name in names
            ),
            "G7",
        )
    check_release_digests(stage)


def G8(run):
    state = path_state(run / "abort-request")
    if state == "unknown":
        raise Unknown("G8")
    require(state == "absent", "G8")


def mount_id(fd):
    if sys.platform.startswith("linux"):
        match = re.search(r"^mnt_id:\s*(\d+)$", Path(f"/proc/self/fdinfo/{fd}").read_text(), re.M)
        require(match, "mount identity unavailable")
        return int(match[1])
    return os.fstat(fd).st_dev


def sync_tree(fd, device, mount=None):
    if mount is None:
        mount = mount_id(fd)
    for name in os.listdir(fd):
        mode = os.stat(name, dir_fd=fd, follow_symlinks=False).st_mode
        require(stat.S_ISDIR(mode) or stat.S_ISREG(mode), "unsafe install tree")
        child = os.open(name, DIR if stat.S_ISDIR(mode) else os.O_RDONLY | os.O_NOFOLLOW, dir_fd=fd)
        try:
            require(os.fstat(child).st_dev == device and mount_id(child) == mount, "mount boundary")
            if stat.S_ISDIR(mode):
                sync_tree(child, device, mount)
            D4(child)
        finally:
            os.close(child)


# I5: install only by descriptor-relative NOREPLACE.
def install(host, ident, inv, args):
    require(ID.fullmatch(ident) and HEX.fullmatch(inv), "invalid install identity")
    G1(host, args, inv)
    G2(host, inv)
    stage = host.run / "stage"
    name = f"rel-{ident}"
    with directory(stage / name) as fd:
        sync_tree(fd, os.fstat(fd).st_dev)
        receipt = os.open(
            ".publish-receipt.tmp",
            os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW,
            0o600,
            dir_fd=fd,
        )
        try:
            D3(receipt, publication(host.token, ident))
        finally:
            os.close(receipt)
        noreplace(fd, fd, ".publish-receipt.tmp", "publish-receipt")
        D4(fd)
    with directory(stage) as src, directory(host.work) as dst:
        noreplace(src, dst, name, name)
        D4(dst)
        D4(src)
    print("installed")


def manifest_rows(data):
    head, _, footer = data.rpartition(b"self=")
    require(footer == digest(head).encode() + b"\n", "key manifest digest")
    members = {}
    for row in head.decode().splitlines():
        kind, sep, name = row.partition(" ")
        require(
            sep
            and kind in ("f", "l")
            and re.fullmatch(r"[A-Za-z0-9_.-]+", name)
            and name not in (".", "..")
            and name not in members,
            "key manifest row",
        )
        members[name] = kind
    require(
        list(members) == sorted(members)
        and list(members.values()).count("f") == 134
        and list(members.values()).count("l") == 2,
        "key manifest shape",
    )
    return members


def archive_rows(data, members):
    result = {}
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:") as bundle:
        for member in bundle:
            name = member.name
            require(name in members and name not in result, "foreign archive member")
            if (
                member.type in (tarfile.REGTYPE, tarfile.AREGTYPE)
                and 0 < member.size <= len(data)
                and member.mode == 0o600
                and members[name] == "f"
            ):
                result[name] = (False, bundle.extractfile(member).read())
            elif member.issym() and members[name] == "l" and members.get(member.linkname) == "f":
                result[name] = (True, member.linkname)
            else:
                raise Refusal("invalid archive member")
    require(result.keys() == members.keys(), "archive inventory")
    return result


def verified_delivery(data, size, checksum, members, end_of_stream):
    require(end_of_stream and len(data) == size and digest(data) == checksum, "key delivery digest")
    return archive_rows(data, members)


def nodump():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    if sys.platform.startswith("linux"):
        require(ctypes.CDLL(None, use_errno=True).prctl(4, 0, 0, 0, 0) == 0, "cannot disable dumps")


def owned(fd, kind, mode, parent=None):
    info = os.fstat(fd)
    require(
        kind(info.st_mode)
        and info.st_uid == os.getuid()
        and stat.S_IMODE(info.st_mode) == mode
        and (
            parent is None
            or info.st_dev == os.fstat(parent).st_dev
            and mount_id(fd) == mount_id(parent)
        ),
        "unsafe key descriptor",
    )
    return info


def tmpfs(fd):
    class Buffer(ctypes.Structure):
        _fields_ = [("type", ctypes.c_long), ("padding", ctypes.c_long * 31)]

    buf = Buffer()
    require(
        ctypes.CDLL(None, use_errno=True).fstatfs(fd, ctypes.byref(buf)) == 0
        and buf.type == 0x01021994,
        "key parent is not tmpfs",
    )


def fifo_open(parent, name, identity):
    try:
        fd = os.open(name, os.O_WRONLY | os.O_NONBLOCK | os.O_NOFOLLOW, dir_fd=parent)
    except OSError as error:
        if error.errno == errno.ELOOP:
            raise FifoRefusal("link") from error
        raise
    try:
        if stat.S_ISREG(os.fstat(fd).st_mode):
            raise FifoRefusal("file")
        info = owned(fd, stat.S_ISFIFO, 0o600, parent)
        if f"{info.st_dev}:{info.st_ino}" != identity:
            raise FifoRefusal("inode")
    except BaseException:
        os.close(fd)
        raise
    return fd


def stream_keys(host, step, words, invocation):
    inv, inode, size, runtime = words
    require(
        HEX.fullmatch(inv)
        and re.fullmatch(r"[0-9]+:[0-9]+", inode)
        and runtime in (f"r38-sign-{host.token}", f"r38-shape-sign-{host.token}"),
        "invalid writer identity",
    )
    nodump()
    with directory(host.runtime / runtime) as parent:
        owned(parent, stat.S_ISDIR, 0o700)
        tmpfs(parent)
        fd = fifo_open(parent, "in-" + inv, inode)
        count = 0
        stop = time.monotonic() + 320
        try:
            while count < int(size):
                block = sys.stdin.buffer.read(min(65536, int(size) - count))
                if not block:
                    break
                view = memoryview(block)
                while view:
                    require(time.monotonic() < stop, "writer deadline")
                    if select.select([], [fd], [], 0.25)[1]:
                        try:
                            view = view[os.write(fd, view) :]
                        except BlockingIOError:
                            continue
                count += len(block)
            require(sys.stdin.buffer.read(1) == b"", "oversized key stream")
        finally:
            os.close(fd)
        D2(
            host.run / (step + ".out"),
            (f"wrote {count}\n" if count == int(size) else f"short {count}\n").encode(),
        )
        require(count == int(size), "short key stream")


def shape_identity(inv, case):
    return digest((inv + "/" + case).encode())[:32]


# I1: receive once from the invocation-bound FIFO into the runtime directory.
def receive_keys(host, step, runtime, inv, size, expected, manifest):
    data = file_bytes(
        host.run / ("probe/keys-manifest" if step == "shape-sign" else "keys-manifest")
    )
    require(digest(data) == manifest, "key manifest seal")
    members = manifest_rows(data)
    keyname, fifoname = "keys-" + inv, "in-" + inv
    with directory(runtime) as parent:
        owned(parent, stat.S_ISDIR, 0o700)
        tmpfs(parent)
        require(not os.listdir(parent), "runtime directory not empty")
        os.mkdir(keyname, 0o700, dir_fd=parent)
        keys = os.open(keyname, DIR, dir_fd=parent)
        fd = None
        fixture_reader = None
        buf = bytearray()
        try:
            directory_info = owned(keys, stat.S_ISDIR, 0o700, parent)
            os.mkfifo(fifoname, 0o600, dir_fd=parent)
            fd = os.open(fifoname, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW, dir_fd=parent)
            info = owned(fd, stat.S_ISFIFO, 0o600, parent)
            if step == "shape-sign":
                test_file = "in-" + shape_identity(inv, "file")
                os.close(
                    os.open(
                        test_file,
                        os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_WRONLY,
                        0o600,
                        dir_fd=parent,
                    )
                )
                os.symlink(test_file, "in-" + shape_identity(inv, "link"), dir_fd=parent)
                wrong = "in-" + shape_identity(inv, "inode")
                os.mkfifo(wrong, 0o600, dir_fd=parent)
                fixture_reader = os.open(
                    wrong, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW, dir_fd=parent
                )
            nodump()
            ready = f"inv={inv} fifo={info.st_dev}:{info.st_ino} keys={directory_info.st_dev}:{directory_info.st_ino} manifest={manifest} fingerprint=equal preflight=pass\n"
            D2(host.run / (step + ".ready"), ready.encode())
            until = time.monotonic() + 300
            end_of_stream = False
            while time.monotonic() < until:
                if not select.select([fd], [], [], 0.2)[0]:
                    continue
                block = os.read(fd, min(65536, size + 1 - len(buf)))
                if not block:
                    if buf:
                        end_of_stream = True
                        break
                    time.sleep(0.1)
                    continue
                buf.extend(block)
                require(len(buf) <= size, "oversized key archive")
            for name, (link, value) in verified_delivery(
                buf, size, expected, members, end_of_stream
            ).items():
                if link:
                    os.symlink(value, name, dir_fd=keys)
                else:
                    with os.fdopen(
                        os.open(
                            name,
                            os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW,
                            0o600,
                            dir_fd=keys,
                        ),
                        "wb",
                    ) as stream:
                        stream.write(value)
        finally:
            buf[:] = bytes(len(buf))
            if fixture_reader is not None:
                os.close(fixture_reader)
            if fd is not None:
                os.close(fd)
                os.unlink(fifoname, dir_fd=parent)
            os.close(keys)
    return runtime / keyname


KEY_KINDS = {
    stat.S_IFREG: "file",
    stat.S_IFLNK: "link",
    stat.S_IFDIR: "directory",
    stat.S_IFIFO: "fifo",
}


def key_child(name, prefix, inv):
    return name == prefix + inv if inv else bool(re.fullmatch(prefix + r"[a-f0-9]{32}", name))


def unlink_key_members(parent, inv, names):
    foreign = Counter()
    for child in os.listdir(parent):
        entry = os.stat(child, dir_fd=parent, follow_symlinks=False)
        if key_child(child, "keys-", inv) and stat.S_ISDIR(entry.st_mode):
            keydir = os.open(child, DIR, dir_fd=parent)
            try:
                owned(keydir, stat.S_ISDIR, 0o700, parent)
                for member in os.listdir(keydir):
                    mode = os.stat(member, dir_fd=keydir, follow_symlinks=False).st_mode
                    match = (
                        names.get(member) == "f"
                        and stat.S_ISREG(mode)
                        or names.get(member) == "l"
                        and stat.S_ISLNK(mode)
                    )
                    if match:
                        os.unlink(member, dir_fd=keydir)
                    else:
                        foreign[KEY_KINDS.get(stat.S_IFMT(mode), "other")] += 1
            finally:
                os.close(keydir)
        elif not (
            key_child(child, "in-", inv)
            and stat.S_ISFIFO(entry.st_mode)
            and entry.st_uid == os.getuid()
        ):
            foreign[KEY_KINDS.get(stat.S_IFMT(entry.st_mode), "other")] += 1
    return foreign


def remove_keys(host, supplied):
    parent_path = host.runtime
    parent_checked = False
    foreign = Counter()
    names_status = "unknown"
    try:
        with directory(parent_path) as parent:
            owned(parent, stat.S_ISDIR, 0o700)
            tmpfs(parent)
            parent_checked = True
            name = f"r38-sign-{host.token}"
            try:
                fd = os.open(name, DIR, dir_fd=parent)
            except FileNotFoundError:
                return host.key_fields()
            try:
                info = owned(fd, stat.S_ISDIR, 0o700, parent)
                try:
                    ready = dict(
                        pair.split("=", 1) for pair in read(host.run / "sign.ready").split()
                    )
                except (ValueError, OSError, Refusal):
                    ready = {}
                try:
                    inv = claim_value(read(host.run / "claim.sign"))[0]
                except (OSError, Refusal):
                    inv = ready.get("inv")
                    if not HEX.fullmatch(inv or ""):
                        inv = None

                def verified(data):
                    expected = ready.get("manifest")
                    require(not expected or digest(data) == expected, "recovery manifest digest")
                    return manifest_rows(data)

                try:
                    names = verified(file_bytes(host.run / "keys-manifest"))
                except (OSError, Refusal):
                    try:
                        names = verified(supplied) if supplied else {}
                    except (Refusal, ValueError):
                        names = {}
                names_status = "known" if names else "unknown"
                foreign = unlink_key_members(fd, inv, names)
                until = time.monotonic() + 60
                while time.monotonic() < until:
                    facts = host.key_fields()
                    if facts["signer ended"] == facts["writer ended"] == "yes":
                        break
                    time.sleep(5)
                else:
                    return {
                        **host.key_fields(),
                        "foreign": dict(foreign),
                        "key names": names_status,
                    }
                for child in os.listdir(fd):
                    item = os.stat(child, dir_fd=fd, follow_symlinks=False)
                    if (
                        key_child(child, "in-", inv)
                        and stat.S_ISFIFO(item.st_mode)
                        and item.st_uid == os.getuid()
                    ):
                        os.unlink(child, dir_fd=fd)
                    elif key_child(child, "keys-", inv) and stat.S_ISDIR(item.st_mode):
                        try:
                            os.rmdir(child, dir_fd=fd)
                        except OSError as error:
                            if error.errno != errno.ENOTEMPTY:
                                raise
                actual = os.stat(name, dir_fd=parent, follow_symlinks=False)
                require(
                    (actual.st_dev, actual.st_ino) == (info.st_dev, info.st_ino),
                    "runtime directory changed",
                )
                remaining = os.listdir(fd)
                if not remaining:
                    os.rmdir(name, dir_fd=parent)
            finally:
                os.close(fd)
    except (OSError, Refusal):
        facts = host.key_fields()
        if not parent_checked:
            facts["key pathname"] = "unknown"
        return {**facts, "foreign": dict(foreign), "key names": names_status}
    return {**host.key_fields(), "foreign": dict(foreign), "key names": names_status}


def erase_tree(fd, device, mount=None):
    if mount is None:
        mount = mount_id(fd)
    for name in os.listdir(fd):
        info = os.stat(name, dir_fd=fd, follow_symlinks=False)
        require(info.st_dev == device, "mount boundary")
        if stat.S_ISDIR(info.st_mode):
            child = os.open(name, DIR, dir_fd=fd)
            try:
                require(
                    os.fstat(child).st_dev == device and mount_id(child) == mount, "mount boundary"
                )
                erase_tree(child, device, mount)
            finally:
                os.close(child)
            os.rmdir(name, dir_fd=fd)
        else:
            os.unlink(name, dir_fd=fd)
    D4(fd)


def publisher_cleanup(stage, ident):
    prefix = (".signing-work.", f".lineage24-mainline6.18-4k-{ident}.")
    with directory(stage) as root:
        releases = os.open("releases", DIR, dir_fd=root)
        try:
            mount = mount_id(root)
            for parent in (root, releases):
                require(mount_id(parent) == mount, "mount boundary")
                for name in os.listdir(parent):
                    if name == "signed-disk" or name.startswith(prefix):
                        child = os.open(name, DIR, dir_fd=parent)
                        try:
                            require(mount_id(child) == mount, "mount boundary")
                            erase_tree(child, os.fstat(parent).st_dev, mount)
                        finally:
                            os.close(child)
                        os.rmdir(name, dir_fd=parent)
                D4(parent)
        finally:
            os.close(releases)


def stopped(host):
    names = list(host.units())
    if names:
        command(
            ["systemctl", "--user", "stop", *names],
            60,
            check=False,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    for job in host.jobs():
        command(
            ["systemctl", "--user", "cancel", job],
            10,
            check=False,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )


def release_remote(host):
    require(host.close() == "closed drained", "remote close incomplete")
    with host.fence():
        require(
            host.owner() == "held by T"
            and host.idle()
            and host.key_fields()
            == {"key pathname": "absent", "signer ended": "yes", "writer ended": "yes"},
            "remote release refused",
        )
        with directory(host.state) as parent:
            name = "retired-" + host.token
            noreplace(parent, parent, "lock", name)
            D4(parent)
            retired = os.open(name, DIR, dir_fd=parent)
            try:
                os.unlink("owner", dir_fd=retired)
                D4(retired)
            finally:
                os.close(retired)
            os.rmdir(name, dir_fd=parent)
            D4(parent)
    print(host.owner())


def lock_acquire(host, ident):
    require(ID.fullmatch(ident), "invalid release ID")
    temp = host.state / ("pending-" + host.token)
    D1(temp)
    D2(temp / "owner", f"token={host.token}\nid={ident}\nn=85\n".encode())
    with directory(host.state) as parent:
        noreplace(parent, parent, temp.name, "lock")
        D4(parent)
    require(host.owner() == "held by T", "owner mismatch")
    print("held by T")


def build_receipt(host, target):
    require(
        read(host.work / "u6-build.number") == "85\n"
        and read(host.work / "u6-build.done") == "rc=0\n",
        "build incomplete",
    )
    info = Path(target).stat()
    return f"n=85 done={(host.work / 'u6-build.done').stat().st_mtime_ns} tf={info.st_size}:{info.st_mtime_ns}:{info.st_ino}\n".encode()


def lock_check(host):
    require(host.owner() == "held by T", "remote lock")
    print("held by T")


def build_receipt_write(host, target):
    require(host.owner() == "held by T", "remote lock")
    data = build_receipt(host, target)
    D2(host.state / "build-receipt", data, replace=True)
    print(digest(data))


def build_receipt_check(host, target, expected):
    data = file_bytes(host.state / "build-receipt")
    require(
        host.owner() == "held by T"
        and data == build_receipt(host, target)
        and digest(data) == expected,
        "build receipt check",
    )


def duration_seconds(value):
    terms = re.findall(r"([0-9]+)(h|min|s)", value)
    require(
        terms and " ".join(n + unit for n, unit in terms) == value, "unrecognized manager duration"
    )
    units = {"h": 3600, "min": 60, "s": 1}
    return sum(int(n) * units[unit] for n, unit in terms)


def expected_readback(properties):
    fields = {"Type": "exec", "ExecStartPre": "", "ExecStopPost": "", "RuntimeDirectory": ""}
    for name, value in properties.items():
        if name in ("RuntimeMaxSec", "TimeoutStopSec"):
            fields[name.replace("Sec", "USec")] = value
        elif name.startswith("Limit"):
            fields[name + "Soft"], fields[name] = value.split(":")
        elif name in ("StandardOutput", "StandardError"):
            fields[name] = value.split(":", 1)[0]
        else:
            fields[name] = value
    return fields


def readback(unit, fields):
    hooks = ("ExecStartPre", "ExecStopPost")
    observed = show(unit, *(name for name in fields if name not in hooks))
    # systemctl show omits empty Exec* arrays even when explicitly requested.
    label = "".join(
        chr(byte) if chr(byte).isalnum() and byte < 128 else f"_{byte:02x}"
        for byte in unit.encode("ascii")
    )
    raw = output(
        [
            "env",
            f"XDG_RUNTIME_DIR=/run/user/{os.getuid()}",
            "busctl",
            "--user",
            "--no-pager",
            "get-property",
            "org.freedesktop.systemd1",
            "/org/freedesktop/systemd1/unit/" + label,
            "org.freedesktop.systemd1.Service",
            *hooks,
        ]
    )
    require(raw == "a(sasbttttuii) 0\n" * len(hooks), "unit hooks present or unreadable")
    observed.update(dict.fromkeys(hooks, ""))
    return observed


def validate_properties(expected):
    wanted = expected["properties"]
    fields = expected_readback(wanted)
    observed = readback(expected["unit"], fields)
    check_readback(fields, observed)
    for name, fd in (("StandardOutput", 1), ("StandardError", 2)):
        if name in wanted:
            # The manager exports the append mode. The live descriptor supplies the file identity.
            logfile = Path(wanted[name].split(":", 1)[1])
            with directory(logfile.parent) as parent:
                target = os.stat(logfile.name, dir_fd=parent, follow_symlinks=False)
            require(
                stat.S_ISREG(target.st_mode)
                and os.path.samestat(target, os.fstat(fd))
                and fcntl.fcntl(fd, fcntl.F_GETFL) & os.O_APPEND,
                "unit log descriptor mismatch",
            )
    return observed


def check_readback(fields, observed):
    require(observed.keys() == fields.keys(), "incomplete unit property readback")
    for name, value in fields.items():
        readback = observed[name]
        if name in ("RuntimeMaxUSec", "TimeoutStopUSec"):
            same = duration_seconds(readback) == duration_seconds(value)
        elif name == "UnsetEnvironment":
            same = sorted(readback.split()) == sorted(value.split())
        else:
            same = readback == value
        require(same, "unit property mismatch: " + name)


def check_environment(actual, expected):
    require(actual == expected, "fingerprint environment")


def check_base(shared, baseline):
    require(baseline == shared, "fingerprint base")


def exec_from_tmp(root, step):
    where = root / f"exec-{step}"
    D1(where)
    executable = where / "true"
    D2(executable, Path("/bin/true").read_bytes(), mode=0o700)
    command([str(executable)], 10, stdin=subprocess.DEVNULL)


def fingerprint(host, step, expected):
    observed = validate_properties(expected)
    environment = {
        key: value
        for key, value in os.environ.items()
        if key not in ("R38_INVOCATION", "R38_RUNTIME_DIR")
    }
    check_environment(environment, expected["env"])
    require(Path.cwd() == host.run and os.nice(0) == 10, "fingerprint cwd or nice")
    mask = os.umask(0o077)
    require(mask == 0o077, "fingerprint umask")
    raw_limits, limits = proc_limits()
    identity = {"uid": os.getuid(), "gid": os.getgid(), "groups": os.getgroups(), "limits": limits}
    facts = json.loads(read(host.run / "probe/login"))
    baseline = {key: facts[key] for key in identity}
    baseline["limits"]["CORE"] = [0, 0]
    require(identity == baseline, "fingerprint limits or identity")
    argv = Path("/proc/self/cmdline").read_bytes()
    loader_at = expected["argv"].index("/usr/bin/python3")
    want_argv = b"\0".join(map(os.fsencode, expected["argv"][loader_at:])) + b"\0"
    require(argv == want_argv, "fingerprint payload argv")
    runtime = os.environ.get("R38_RUNTIME_DIR")
    planned = str(host.runtime / expected["runtime"]) if expected["runtime"] else None
    require(runtime == planned, "runtime fingerprint")
    exec_from_tmp(host.run / "tmp", step)
    properties = {
        key: value for key, value in expected["properties"].items() if key not in STEP_PROPERTIES
    }
    shared = {
        "identity": identity,
        "cwd": str(Path.cwd()),
        "umask": mask,
        "nice": os.nice(0),
        "environment": {
            key: value for key, value in environment.items() if key not in STEP_VARIABLES
        },
        "properties": properties,
        "exec": "pass",
    }
    record = {
        "shared": shared,
        "step": {
            "properties": observed,
            "environment": environment,
            "unit": expected["unit"],
            "argv": expected["argv"],
            "invocation": os.environ["R38_INVOCATION"],
            "runtime": runtime,
        },
        "limits-raw": raw_limits,
    }
    D2(host.run / "probe" / f"fingerprint.{step}", canonical(record) + b"\n")
    if step == "probe1":
        D2(host.run / "probe/base", canonical(shared) + b"\n")
    else:
        check_base(shared, json.loads(read(host.run / "probe/base")))
    D2(host.run / "probe" / f"fp.{step}", b"shared=equal step=valid\n")


def fit_cgroup(host, step, words):
    inv = os.environ.get("R38_INVOCATION", "")
    token = words[0] if step == "probe3" else host.token
    unit = unit_name(step, token)
    cgroup = Path("/proc/self/cgroup").read_text().strip().removeprefix("0::")
    require(
        HEX.fullmatch(inv)
        and show(unit, "InvocationID") == {"InvocationID": inv}
        and "/sys/fs/cgroup" + cgroup == str(host.slice / unit),
        "invocation or cgroup mismatch",
    )
    return inv, cgroup


def attach_expected(host, step, words):
    path = Path(__file__)
    sha = digest(path.read_bytes())
    facts = json.loads(read(host.run / "probe/login"))
    binds = facts["bindings"]
    return E(host, step, words, facts, binds, path, sha)


def process_start(pid):
    require(re.fullmatch(r"[1-9][0-9]*", pid), "invalid probe pid")
    try:
        raw = Path("/proc", pid, "stat").read_text()
    except FileNotFoundError:
        return None
    fields = raw.rsplit(")", 1)[-1].split()
    require(
        raw.startswith(pid + " (") and len(fields) >= 20 and fields[19].isdecimal(),
        "invalid proc identity",
    )
    return fields[19]


def write_heartbeat(path, data):
    # The manager can kill the writer at any instruction. A reader sees the
    # last complete sample even if a later write never reaches the rename.
    with directory(path.parent) as parent:
        pending = "." + path.name
        fd = os.open(
            pending, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=parent
        )
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
        os.replace(pending, path.name, src_dir_fd=parent, dst_dir_fd=parent)


def heartbeat_sample(host):
    sample = file_bytes(host.run / "probe/probe2.heartbeat")
    require(re.fullmatch(rb"[0-9]+(?:\.[0-9]+)?\n", sample), "invalid probe heartbeat")
    return digest(sample)


def pulse_payload(host, step):
    child = os.fork()
    if child == 0:
        os.setsid()
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        second = os.fork()
        if second == 0:
            while True:
                time.sleep(1)
        path = host.run / "probe" / (step + ".pids")
        pids = [str(os.getpid()), str(second)]
        identities = [process_start(pid) for pid in pids]
        require(all(identities), "probe process identity unavailable")
        D2(
            path,
            (
                " ".join(f"{pid}:{start}" for pid, start in zip(pids, identities, strict=True))
                + "\n"
            ).encode(),
        )
        heartbeat = host.run / "probe" / (step + ".heartbeat")
        while True:
            write_heartbeat(heartbeat, f"{time.monotonic():.9f}\n".encode())
            time.sleep(0.1)
    while True:
        time.sleep(1)


def unit_claim(host, step, words, inv, cgroup):
    target = Host(host.work, words[0]) if step == "probe3" else host
    writer = step == "keys" or step.startswith("shape-keys")
    claim = host.run / f"claim.{step}"
    with host.fence():
        closed = path_state(target.closed)
        if closed == "present":
            D2(claim, f"closed inv={inv}\n".encode())
            return False
        if closed != "absent":
            raise Unknown("close state unknown")
        suffix = f"for={words[0]}" if writer else f"args={digest(canonical(words))}"
        D2(claim, f"started {inv} {cgroup} {suffix}\n".encode())
    return True


def unit_run(host, step, words):
    inv, cgroup = fit_cgroup(host, step, words)
    if not unit_claim(host, step, words, inv, cgroup):
        return
    writer = step == "keys" or step.startswith("shape-keys")
    actual = attach_expected(host, step, words)
    runtime = host.runtime / actual["runtime"]
    fingerprint(host, step, actual)
    if writer:
        stream_keys(host, step, words, inv)
    elif step in ("probe2", "probe-containment", "probe-stop"):
        if step == "probe2":
            D2(host.run / "outcome.probe2", b"ok\n")
        pulse_payload(host, step)
    elif step == "probe1":
        require(resource.getrlimit(resource.RLIMIT_CORE) == (0, 0), "core limit")
        live = show(actual["unit"], "InvocationID", "Result")
        require(live == {"InvocationID": inv, "Result": "success"}, "probe1 live result")
        D2(host.run / "probe/live.probe1", canonical(live) + b"\n")
        print("probe1 ok")
    elif step in ("prep", "build"):
        os.execv("/bin/bash", ["bash", "--noprofile", "--norc", str(host.work / f"u6b-{step}.sh")])
    elif step in ("cmp-proof83", "cmp-r43"):
        os.execv(
            "/bin/bash",
            ["bash", "--noprofile", "--norc", str(host.run / "compare/u6b-cmp.sh"), *words],
        )
    elif step in ("sign", "shape-sign"):
        ident, number, receipt, unsigned, size, archive, manifest = words
        if step == "sign":
            target_file = (
                os.environ["REMOTE_TREE"]
                + "/out-andarium-user/target/product/andarium/obj/PACKAGING/target_files_intermediates/lineage_andarium-target_files.zip"
            )
            pinned = json.loads(read(host.run / "probe/login"))["stage-seal"]
            require(
                digest(file_bytes(host.work / "SHA256SUMS")) == pinned,
                "build stage manifest changed",
            )
            command(["sha256sum", "-c", "--strict", "--status", "SHA256SUMS"], 90, cwd=host.work)
            require(
                host.owner() == "held by T"
                and digest(build_receipt(host, target_file)) == receipt
                and digest(file_bytes(host.state / "build-receipt")) == receipt,
                "build receipt changed",
            )
            with open(target_file, "rb") as target_stream:
                require(
                    hashlib.file_digest(target_stream, "sha256").hexdigest() == unsigned,
                    "unsigned changed",
                )
            require(path_state(host.work / f"rel-{ident}") == "absent", "publication occupied")
            command(
                [
                    "bash",
                    str(host.work / "u6b-publish.sh"),
                    "preflight",
                    str(runtime / ("keys-" + inv)),
                    ident,
                    host.token,
                    number,
                ],
                740,
            )
            print(
                "PASS frozen publisher reached signing boundary without accessing keys", flush=True
            )
        keys = receive_keys(host, step, runtime, inv, int(size), archive, manifest)
        line = f"keys received size={size} sha256={archive} members=134+2 manifest={manifest}\n"
        if step == "sign":
            command(
                [
                    "bash",
                    str(host.work / "u6b-publish.sh"),
                    "signed",
                    str(keys),
                    ident,
                    host.token,
                    number,
                ],
                7560,
            )
            publisher_cleanup(host.run / "stage" / f"rel-{ident}", ident)
            D2(host.run / "outcome.sign", (line + "publisher rc=0\n").encode())
        else:
            D2(host.run / "outcome.shape-sign", line.encode())
    elif step.startswith("shape-"):
        print("shape ok")


def holder(host, step, packed):
    payload = json.loads(packed)
    words = payload["words"]
    claim_path = host.run / f"claim.{step}"
    with host.fence():
        if step != "probe3" and path_state(host.closed) != "absent":
            D2(host.run / f"final.{step}", b"closed end\n")
            return
        require(path_state(claim_path) == "absent", "work claim already occupied")
    expected = attach_expected(host, step, words)
    if (
        digest(canonical(expected)) != payload["expected"]
        or digest(canonical(words)) != payload["args"]
    ):
        D2(host.run / f"final.{step}", b"props-mismatch end\n")
        return
    flags = ["--wait"]
    if step in ("probe2", "probe3", "probe-containment", "probe-stop"):
        flags.append("--collect")
    result = command(
        systemd(expected["unit"], expected["properties"], expected["argv"], *flags),
        STEPS[step] + 360,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )
    # The fresh claim was written after the work unit verified its live InvocationID.
    # It survives collection, and the same name cannot start twice within this holder.
    try:
        claim = read(claim_path)
    except FileNotFoundError:
        inv = None
    else:
        inv = (
            closed_claim(claim)
            if step == "probe3"
            else U1(claim, payload["args"], host.cgroup_name(step))
        )
    record = final_record(result.stdout, result.returncode, expected["unit"], inv)
    D2(host.run / f"final.{step}", record.encode())


def F(host, step, packed, data, helper, sha):
    props = {
        "ExitType": "main",
        "KillMode": "control-group",
        "SendSIGKILL": "yes",
        "TimeoutStopSec": "30s",
        "RuntimeMaxSec": f"{STEPS[step] + 400}s",
        "Restart": "no",
        "UMask": "0077",
        "LimitCORE": "0",
        "WorkingDirectory": str(host.run),
        "StandardOutput": f"append:{host.run}/logs/{step}.final",
        "StandardError": f"append:{host.run}/logs/{step}.final",
    }
    env = {
        **data,
        "XDG_RUNTIME_DIR": str(host.runtime),
        "R38_T": host.token,
        "R38_STEP": "final-" + step,
    }
    argv = [
        "/usr/bin/env",
        "-i",
        *[f"{k}={v}" for k, v in env.items()],
        *loader(helper, sha, "final", str(host.work), host.token, step, packed),
    ]
    return systemd(unit_name(step, host.token, True), props, argv)


def submit(host, step, packed):
    manager_environment(systemctl("show-environment"))
    data = json.loads(read(host.run / "probe/login"))["env"]
    helper = Path(__file__)
    command(
        F(host, step, packed, data, helper, digest(helper.read_bytes())),
        50,
        stdin=subprocess.DEVNULL,
    )


def watch(host, step):
    def maybe(path):
        try:
            return read(path)
        except FileNotFoundError:
            return None

    # Sample the publication markers before anything they attest. In particular,
    # a manager sample taken before final cannot describe the terminal invocation.
    final_path = host.run / f"final.{step}"
    final = maybe(final_path)
    ready = maybe(host.run / f"{step}.ready") if final is None else None
    claim = maybe(host.run / f"claim.{step}")
    fp = maybe(host.run / "probe" / f"fp.{step}")
    actual = host.probe_close_token if step == "probe3" else host.token
    unit, holder = unit_name(step, actual), unit_name(step, host.token, True)
    active, live = unit_observation(host, unit)
    idle = unit_observation_ended(active, live) and host.idle([unit, holder])
    if ready is not None and maybe(final_path) is not None:
        # A finished sign invocation supersedes readiness. Resample its final
        # record and prerequisites together on the next watch.
        ready = None
    log = host.run / "logs" / "probe3.out"
    payload = None
    if step == "probe3" and final is not None:
        try:
            payload = bool(file_bytes(log))
        except FileNotFoundError:
            payload = False
    print(
        json.dumps(
            {
                "boot": boot(),
                "claim": claim,
                "result": final,
                "fp": fp,
                "ready": ready,
                "active": active,
                "live": live,
                "payload": payload,
                "probe_live": maybe(host.run / "probe/live.probe1") if step == "probe1" else None,
                "outcome": maybe(host.run / "outcome.probe2") if step == "probe2" else None,
                "idle": idle,
            }
        )
    )


def read_swap():
    try:
        data = Path("/proc/swaps").read_text()
    except OSError as error:
        raise Unknown("P8 swap state unreadable") from error
    return swap(data)


def invoke(host, verb, words):
    if verb == "fenced":
        label, sep, action, *rest = words
        require(sep == "--", "invalid fenced command")
        host.parents()
        with host.fence():
            state = path_state(host.closed)
            if state == "present":
                raise Closed("closed")
            require(state == "absent", "tombstone state unknown")
            invoke(host, action, rest)
    elif verb == "mkrun":
        D1(host.run)
        for child in ("probe", "logs", "tmp", "stage"):
            D1(host.run / child)
        D2(host.run / "probe/login", words[0].encode() + b"\n")
    elif verb == "p9":
        fs = output(["findmnt", "-n", "-o", "FSTYPE", "-T", str(host.work)]).strip()
        require(re.fullmatch(r"[A-Za-z0-9_.-]+", fs), "P9 filesystem type unknown")
        D2(host.run / "probe/fs", (fs + "\n").encode())
        require(fs in ("ext4", "xfs"), "P9 filesystem refused")
        try:
            with flock(host.state / "fence", 0):
                raise Refusal("P9 fence admitted another file description")
        except BlockingIOError:
            pass
        with directory(host.run / "probe") as src, directory(host.work) as dst:
            os.mkdir("x", 0o700, dir_fd=src)
            name = ".r38-probe-" + host.token
            noreplace(src, dst, "x", name)
            os.mkdir("x", 0o700, dir_fd=src)
            try:
                noreplace(src, dst, "x", name)
            except FileExistsError:
                pass
            else:
                raise Refusal("P9 NOREPLACE")
            os.rmdir("x", dir_fd=src)
            noreplace(dst, src, name, "x")
            D4(dst)
            D4(src)
        print(fs)
    elif verb == "p10":
        with directory(host.runtime) as fd:
            require(
                not any(
                    name.startswith("r38-") and not name.endswith(host.token)
                    for name in os.listdir(fd)
                ),
                "P10 foreign runtime residue",
            )
        require(
            not any(
                not unit_matches(row.split()[0], host.token)
                for row in systemctl(
                    "list-units", "--all", "--plain", "--no-legend", "r38-*.service"
                ).splitlines()
                if row.strip()
            ),
            "P10 foreign loaded unit",
        )
        jobs = [
            row.split() for row in systemctl("list-jobs", "--no-legend", "--no-pager").splitlines()
        ]
        require(
            not any(
                len(row) > 1
                and row[0].isdigit()
                and row[1].startswith("r38-")
                and not unit_matches(row[1], host.token)
                for row in jobs
            ),
            "P10 foreign queued job",
        )
        try:
            with directory(host.slice) as cgroups:
                require(
                    all(
                        unit_matches(name, host.token) or host.empty(name)
                        for name in os.listdir(cgroups)
                        if name.startswith("r38-")
                    ),
                    "P10 foreign populated cgroup",
                )
        except FileNotFoundError:
            require(Path("/sys/fs/cgroup/cgroup.controllers").is_file(), "P10 cgroup mount unknown")
        for base in {host.runtime, Path(pwd.getpwuid(os.getuid()).pw_dir), Path("/dev/shm")}:
            with directory(base) as fd:
                require(
                    not any(name.startswith("kk-sign.") for name in os.listdir(fd)),
                    "P10 legacy residue",
                )
        print("PASS P10")
    elif verb == "close":
        print(host.close())
    elif verb == "login":
        print(json.dumps(login()))
    elif verb == "boot":
        print(boot())
    elif verb == "checks":
        pattern = Path("/proc/sys/kernel/core_pattern").read_text().strip()
        core_command = pattern[1:].split() if pattern.startswith("|") else []
        require(
            pattern
            and (
                not pattern.startswith("|")
                or core_command
                and Path(core_command[0]).name == "systemd-coredump"
            )
            and Path("/proc/sys/fs/suid_dumpable").read_text().strip() == "0",
            "P8 core policy",
        )
        require(
            output(["loginctl", "show-user", str(os.getuid()), "-p", "Linger", "--value"]).strip()
            == "yes",
            "P1 linger",
        )
        manager_environment(systemctl("show-environment"))
        print(json.dumps({"core": "limit=0 suid_dumpable=0", "swap": read_swap()}))
    elif verb == "submit":
        submit(host, *words)
    elif verb == "final":
        holder(host, *words)
    elif verb in ("run", "write-keys", "shape"):
        unit_run(host, words[0], words[1:])
    elif verb == "watch":
        watch(host, *words)
    elif verb in ("keys-manifest", "probe-keys-manifest"):
        data = sys.stdin.buffer.read(20000)
        require(digest(data) == words[0], "key manifest transfer")
        manifest_rows(data)
        D2(
            host.run
            / ("probe/keys-manifest" if verb == "probe-keys-manifest" else "keys-manifest"),
            data,
        )
    elif verb == "probe-closed-submit":
        submit(host, "probe3", words[0])
    elif verb == "exec":
        path, *argv = words
        command(argv, 3600, stdin=sys.stdin.buffer)
        with directory(Path(path)) as fd:
            require(ctypes.CDLL(None, use_errno=True).syncfs(fd) == 0, "syncfs")
    elif verb == "lock-acquire":
        lock_acquire(host, *words)
    elif verb == "lock-check":
        lock_check(host)
    elif verb == "lock-show":
        print(host.owner())
    elif verb == "lock-release":
        release_remote(host)
    elif verb in ("receipt", "build-receipt-write"):
        build_receipt_write(host, *words)
    elif verb == "build-receipt-check":
        build_receipt_check(host, *words)
    elif verb == "install":
        install(host, *words)
    elif verb == "observe":
        context = (
            contextlib.nullcontext()
            if len(words) > 1 and words[1] == "--live" or path_state(host.closed) != "present"
            else host.fence()
        )
        with context:
            print(json.dumps(host.observe(words[0])))
    elif verb == "report-records":
        print(json.dumps(host.records(*words)))
    elif verb in ("stop", "protect-keys", "delete-keys"):
        try:
            closed = host.close()
        except BlockingIOError:
            closed = "unknown"
        try:
            stopped(host)
        except (OSError, subprocess.SubprocessError):
            if verb == "stop":
                raise
        if closed != "closed drained":
            closed = host.close()
        require(closed == "closed drained", "host drain unknown")
        if verb == "stop":
            print(json.dumps(host.observe(words[0])))
        else:
            print(json.dumps(remove_keys(host, sys.stdin.buffer.read(20000))))
    elif verb == "remove-run":
        require(
            host.close() == "closed drained"
            and host.idle()
            and path_state(host.runtime / f"r38-sign-{host.token}") == "absent",
            "remove-run refused",
        )
        with host.fence():
            with directory(host.runs) as parent:
                fd = os.open(host.token, DIR, dir_fd=parent)
                try:
                    require(mount_id(fd) == mount_id(parent), "mount boundary")
                    erase_tree(fd, os.fstat(parent).st_dev, mount_id(parent))
                finally:
                    os.close(fd)
                os.rmdir(host.token, dir_fd=parent)
                D4(parent)
    elif verb == "gate":
        ident, inv, args, size, archive, manifest, unsigned = words

        def second():
            name = unit_name("sign", host.token)
            deadline = time.monotonic() + 25
            while True:
                active, manager = unit_observation(host, name)
                G2(host, inv, manager, active)
                if unit_observation_ended(active, manager):
                    return
                if time.monotonic() >= deadline:
                    raise Unknown("G2")
                time.sleep(0.25)

        checks = (
            ("G1", lambda: G1(host, args, inv)),
            ("G2", second),
            ("G3", lambda: G3(host)),
            ("G4", lambda: G4(host)),
            ("G5", lambda: G5(host, inv, size, archive, manifest)),
            ("G6", lambda: G6(host, ident, unsigned)),
            ("G7", lambda: G7(host, ident)),
        )
        for label, check in checks:
            try:
                check()
            except Unknown:
                print(f"gate={label} result=unknown")
                raise
            except Refusal:
                print(f"gate={label} result=fail")
                raise
            except (OSError, subprocess.SubprocessError, ValueError):
                print(f"gate={label} result=unknown")
                raise Unknown(label) from None
        print("PASS G1 G2 G3 G4 G5 G6 G7")
    elif verb == "mkdir-compare":
        D1(host.run / "compare")
        D1(host.run / "compare/proof")
    elif verb in ("probe-pids", "probe-pids-gone"):
        step, *expected = words
        require(step in ("probe-containment", "probe-stop"), "invalid probe")
        try:
            identities = read(host.run / "probe" / f"{step}.pids").split()
        except FileNotFoundError:
            if verb == "probe-pids":
                print("pending")
                return
            raise
        require(
            len(identities) == 2
            and all(re.fullmatch(r"[1-9][0-9]*:[0-9]+", entry) for entry in identities),
            "P2/P3 recorded identities",
        )
        pairs = [entry.split(":") for entry in identities]
        require(pairs[0][0] != pairs[1][0], "P2/P3 duplicate process")
        if verb == "probe-pids":
            unit = unit_name(step, host.token)
            group = set(read(host.slice / unit / "cgroup.procs").split())
            require(
                not expected
                and all(pid in group and process_start(pid) == start for pid, start in pairs),
                "P2/P3 cgroup members",
            )
            print(" ".join(identities))
        else:
            require(expected == identities, "P2/P3 process record changed")
            deadline = time.monotonic() + 25
            while time.monotonic() < deadline:
                if all(process_start(pid) != start for pid, start in pairs):
                    print("gone")
                    break
                time.sleep(0.25)
            else:
                raise Refusal("P2/P3 recorded process still exists")
    elif verb == "probe-fs":
        print(read(host.run / "probe/fs").strip())
    elif verb == "probe-close-drained":
        require(not words, "invalid close probe")
        derived = Host(host.work, host.probe_close_token)
        require(path_state(derived.closed) == "present", "P6 closed marker")
        deadline = time.monotonic() + 25
        while derived.units() or not derived.idle():
            require(time.monotonic() < deadline, "P6 derived token did not drain")
            time.sleep(0.25)
    elif verb == "probe-runtime-absent":
        (step,) = words
        require(step in ("probe-stop", "shape-sign"), "invalid runtime probe")
        wait_runtime_absent(host.runtime / f"r38-{step}-{host.token}", "runtime did not disappear")
    elif verb == "manager-env":
        manager_environment(systemctl("show-environment"))
    elif verb == "probe-heartbeat":
        print(heartbeat_sample(host))
    else:
        raise Refusal("unknown H verb")


def main(argv):
    verb, *words = argv
    if verb == "check-only":
        require(
            not any(name.startswith("R38_TEST_") for name in os.environ), "fixture override refused"
        )
        fake = Host("/fixture", "0" * 32)
        with __import__("tempfile").TemporaryDirectory() as scratch:
            directory_path = Path(scratch).resolve()
            with directory(directory_path) as fd:
                os.mkfifo("in-fixture", 0o600, dir_fd=fd)
                try:
                    fifo_open(fd, "in-fixture", "0:0")
                except OSError as error:
                    require(error.errno == errno.ENXIO, "FIFO no-reader refusal")
                else:
                    raise Refusal("FIFO without reader accepted")
        for step in STEPS:
            template = E(
                fake,
                step,
                ["1" * 32] if step == "probe3" else [],
                {"env": {}, "limits": {}},
                {key: "/fixture" for key in BIND},
                Path(__file__),
                digest(Path(__file__).read_bytes()),
            )
            stamp = digest(canonical(template))
            writer = step == "keys" or step.startswith("shape-keys")
            flags = ("--pipe", "--wait") if writer else ("--wait",)
            print(
                step,
                stamp,
                shlex.join(
                    systemd(template["unit"], template["properties"], template["argv"], *flags)
                ),
            )
            if not writer:
                words = ["1" * 32] if step == "probe3" else []
                packed = json.dumps(
                    {"expected": stamp, "args": digest(canonical(words)), "words": words}
                )
                print(
                    "holder",
                    step,
                    shlex.join(
                        F(
                            fake,
                            step,
                            packed,
                            {},
                            Path(__file__),
                            digest(Path(__file__).read_bytes()),
                        )
                    ),
                )
        print("PASS H unit descriptions and dummy FIFO refusal")
        return
    work, token, *args = words
    invoke(Host(work, token), verb, args)


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except FifoRefusal as error:
        print(f"fifo-target={error} rejected-before-read", flush=True)
        sys.exit(79)
    except Closed:
        print("fence=closed result=refused")
        sys.exit(78)
    except ManagerEnvironmentRefusal as error:
        print(error, flush=True)
        sys.exit(1)
    except Unknown as error:
        print(str(error), file=sys.stderr)
        sys.exit(74)
    except (Refusal, OSError, ValueError, subprocess.SubprocessError) as error:
        print(str(error), file=sys.stderr)
        sys.exit(1)
