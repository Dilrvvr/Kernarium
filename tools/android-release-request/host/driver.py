# SPDX-License-Identifier: GPL-2.0-or-later
"""Single writer for the design-r4 release state machine."""

import datetime
import importlib.util
import json
import os
import re
import secrets
import shlex
import signal
import subprocess
import sys
import tarfile
import time
import zipfile
from importlib import import_module
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HELPER = ROOT / "requests/unit-kit/unit.py"
sys.path[:0] = [str(ROOT / "host"), str(HELPER.parent)]
H = import_module("unit")

RUNS = Path(str(ROOT) + ".runs")
PIN = H.fields((ROOT / "REQUEST.env").read_text())
TERMINAL = {"COMPLETE", "HELD"}
RELEASE = (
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
VERIFY = ("PROBE", "LOCK", "PREFLIGHT", "VERIFY", "UNLOCK", "COMPLETE")
EVENTS = ("reboot", "unknown", "bound", "fail", "abort", "poll failed", "driver loss")
WATCH_STATES = {"PROBE", "PREP", "BUILD", "SIGN", "KEYS", "VERIFY"}
FACTS = {
    "boot": r"[0-9a-f]{16}",
    "base": r"[0-9a-f]{64}",
    "fs": r"[a-zA-Z0-9_.-]+",
    "core": r"limit=0 suid_dumpable=0",
    "swap": r"active=[0-9]+ kinds=[a-z,-]+ total-kib=[0-9]+",
    "baseline-before": r"sha256=[0-9a-f]{64}",
    "stamp-prepared": r"sha256=[0-9a-f]{64}",
    "producer": r"[0-9a-f]{40}",
    "build-receipt": r"[0-9a-f]{64}",
    "unsigned": r"[0-9a-f]{64}",
    "capture-seal": r"[0-9a-f]{64}",
    "publication": r"published by T",
    "login": r"[0-9a-f]{64}",
    "verified": r"yes",
}
EVENT_PRIORITY = ("reboot", "unknown", "bound", "fail", "abort")
FACT_RECORD = {
    "login": "<W_T>/probe/login",
    "boot": "host boot observation",
    "base": "<W_T>/probe/base",
    "fs": "<W_T>/probe/fs",
    "core": "P8",
    "swap": "P8",
    "baseline-before": "R/baseline-before",
    "producer": "<W>/stamp-prepared",
    "stamp-prepared": "<W>/stamp-prepared",
    "build-receipt": "<W>/kg-state/build-receipt",
    "unsigned": "the BUILD digest check",
    "capture-seal": "R/comparison",
    "publication": "<W>/rel-<ID>/publish-receipt",
    "verified": "VERIFY baseline and capture",
}
CHECKLIST = {
    "PROBE": (3, 7),
    "LOCK": (5, 7),
    "PREFLIGHT": (5, 7),
    "RESERVE": (5, 6, 7),
    "PREP": (3, 5, 6, 7, 8),
    "BUILD": (3, 5, 6, 7, 8),
    "SIGN": (3, 5, 6, 7, 8),
    "KEYS": (2, 3, 5, 6, 7, 8),
    "INSTALL": (3, 4, 5, 6, 7, 8),
    "VERIFY": (3, 4, 5, 6, 7, 8),
    "UNLOCK": (4, 5, 6, 8),
}
CHECKLIST_TEXT = {
    1: "observe with status --remote after the connection is available",
    2: "run hand delete-keys, then stop and observe again if a signer or writer may live",
    3: "run hand stop and observe every token cgroup and queued job",
    4: "observe publication and preserve any installed release",
    5: "release the remote lock, then the local lock, after observing keys and units",
    6: "check the number inventory before deciding whether a new build number is needed",
    7: "optionally run hand remove-run after the key path is absent and all units are drained",
    8: "inspect the builder tree left by this token",
    9: "run hand settled with a note after the required observations pass",
}
ERRORS = (OSError, ValueError, H.Refusal, subprocess.SubprocessError, KeyError)
FLAGS = 0

# The installer is independent of H. It only installs or verifies the input bytes.
INSTALLER = r"""
import hashlib
import os
from pathlib import PurePath
import re
import secrets
import stat
import sys

work, expected, size = sys.argv[1:]
size = int(size)
data = sys.stdin.buffer.read(size + 1)
if len(data) != size or not re.fullmatch(r"[0-9a-f]{64}", expected) or hashlib.sha256(data).hexdigest() != expected:
    sys.exit(65)

flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
work_path = PurePath(work)
if not work_path.is_absolute() or ".." in work_path.parts:
    sys.exit(65)

root = os.open("/", flags)
for part in work_path.parts[1:]:
    child = os.open(part, flags, dir_fd=root)
    os.close(root)
    root = child
try:
    os.mkdir("r38-bin", 0o700, dir_fd=root)
except FileExistsError:
    pass
parent = os.open("r38-bin", flags, dir_fd=root)
info = os.fstat(parent)
if info.st_uid != os.getuid() or stat.S_IMODE(info.st_mode) != 0o700:
    sys.exit(65)
os.fsync(parent)
os.fsync(root)
os.close(root)
name = f"unit-{expected}.py"

def present():
    try:
        fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=parent)
    except FileNotFoundError:
        return False
    with os.fdopen(fd, "rb") as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or stat.S_IMODE(info.st_mode) != 0o400 or stream.read(size + 1) != data:
            sys.exit(65)
    return True

if not present():
    temp = f".unit-{expected}.{secrets.token_hex(8)}"
    fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o400, dir_fd=parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        try:
            os.link(temp, name, src_dir_fd=parent, dst_dir_fd=parent, follow_symlinks=False)
        except FileExistsError:
            if not present():
                sys.exit(65)
        os.fsync(parent)
    finally:
        os.unlink(temp, dir_fd=parent)
        os.fsync(parent)
os.close(parent)
print(f"H {expected} present")
"""


def import_file(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


producer_source = import_file("producer_source", ROOT / "host/producer.py")


def encode(fields):
    return "".join(f"{key}={value}\n" for key, value in fields.items()).encode()


# I4: the self-checked token is independent of state and journal.
def token_read(run):
    data = H.file_bytes(run / "token")
    head, _, tail = data.rpartition(b"self=")
    H.require(tail == H.digest(head).encode() + b"\n", "invalid token record")
    record = H.fields(data.decode())
    names = {"token", "mode", "publisher", "id", "n", "binding", "request-seal", "helper", "self"}
    H.require(
        record.keys() == names
        and record["token"] == run.name
        and H.HEX.fullmatch(run.name)
        and record["n"] == "85"
        and H.ID.fullmatch(record["id"])
        and all(H.SHA.fullmatch(record[key]) for key in ("binding", "request-seal", "helper"))
        and (
            record["mode"] == "release"
            and record["publisher"] == "-"
            or record["mode"] == "verify"
            and H.HEX.fullmatch(record["publisher"])
        ),
        "token mismatch",
    )
    return record


def state_read(run):
    value = H.fields(H.read(run / "state"))
    mode, stage = value.get("mode"), value.get("state")
    fields = {"token", "mode", "state", "sub", "since", "boot"}
    states = RELEASE if mode == "release" else VERIFY
    H.require(
        mode in ("release", "verify")
        and value.get("token") == run.name
        and stage in (*states, "HELD"),
        "invalid state",
    )
    if stage == "COMPLETE":
        fields.update(("request-seal", "capture-seal", "swap"))
        H.require(
            all(H.SHA.fullmatch(value.get(key, "")) for key in ("request-seal", "capture-seal")),
            "invalid completed state",
        )
        H.require(re.fullmatch(FACTS["swap"], value.get("swap", "")), "missing completed swap fact")
        if mode == "verify":
            fields.add("publisher")
            H.require(H.HEX.fullmatch(value.get("publisher", "")), "invalid publication token")
    if stage == "HELD":
        fields.update(("at", "at-sub", "reason", "kp"))
        H.require(
            value.get("at") in (*RELEASE, "unknown")
            and value.get("kp") in ("done", "failed", "unknown", "not-needed"),
            "invalid held state",
        )
    H.require(value.keys() == fields and all(value.values()), "incomplete state")
    return value


def state_write(run, data):
    H.D2(run / "state", encode(data), replace=True)


def journal(run, line):
    if "\n" in line or "\r" in line:
        raise H.Refusal("invalid journal line")
    fd = os.open(run / "journal", os.O_WRONLY | os.O_CREAT | os.O_APPEND | os.O_NOFOLLOW, 0o600)
    try:
        H.D3(fd, (line + "\n").encode())
    finally:
        os.close(fd)


# I6: terminal states do not consume a late event. None denotes a cell the paper forbids.
def transition(state, mode, event):
    if state in TERMINAL:
        return state, False
    sequence = RELEASE if mode == "release" else VERIFY
    if state not in sequence:
        return None, False
    if event == "ok":
        return sequence[sequence.index(state) + 1], False
    if event in ("poll failed", "bound") and state not in WATCH_STATES:
        return None, False
    if event == "poll failed":
        return state, False
    if event == "driver loss":
        return "interrupted", state == "KEYS"
    H.require(event in EVENTS, "unknown event")
    return "HELD", state == "KEYS"


def prioritized_events(events):
    ordered = list(dict.fromkeys(events))
    priority = {event: rank for rank, event in enumerate(EVENT_PRIORITY)}
    return sorted(ordered, key=lambda event: priority.get(event, len(priority)))


class RunEvents(H.Refusal):
    def __init__(self, events):
        self.events = prioritized_events(events)
        super().__init__(self.events[0])


def reboot_events(info, step, expected_boot):
    if info.get("boot") == expected_boot:
        return []
    events = ["reboot"]
    final = info.get("result")
    if final is not None:
        expected = {
            "probe2": "timeout",
            "probe-stop": "timeout",
            "probe-containment": "signal",
        }.get(step, "success")
        result = re.search(r"\bresult=([a-z-]+)\b", final)
        if (
            result
            and result[1] != expected
            or final.startswith(("start-refused ", "closed ", "props-mismatch "))
        ):
            events.append("fail")
        elif result is None:
            events.append("unknown")
    return events


def check_row(label, observations, check):
    if any(evidence is None for evidence in observations):
        raise H.Unknown(label)
    try:
        return check()
    except (H.Unknown, OSError, subprocess.SubprocessError, ValueError, KeyError):
        raise H.Unknown(label) from None
    except H.Refusal:
        raise H.Refusal(label) from None


def checklist_rows(at, mode, keys):
    if at == "VERIFY" and mode == "verify":
        rows = (3, 5, 7)
    elif at == "UNLOCK" and mode == "verify":
        rows = (5,)
    else:
        rows = CHECKLIST.get(at, (3, 4, 5, 6, 7, 8))
    if keys and 2 not in rows:
        rows = (2, *rows)
    return (1, *rows, 9)


def bind(settings):
    result = subprocess.run(
        [sys.executable, "-I", "-B", str(ROOT / "host/parse-settings.py"), settings],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        text=True,
        check=True,
        timeout=15,
    )
    return H.fields(result.stdout)


def timestamp():
    return datetime.datetime.now(datetime.UTC).isoformat(timespec="seconds")


class Transport:
    def __init__(self, repo, bindings, seal):
        self.repo = Path(repo).resolve()
        self.bindings = bindings
        self.seal = seal
        self.work = Path(bindings["REMOTE_WORK"])
        self.A = Path(bindings["LOCAL_JOB_LOCK"]).parent.resolve()
        self.binding = H.digest(encode(bindings))
        self.helper_bytes = HELPER.read_bytes()
        self.hash = H.digest(self.helper_bytes)
        H.require(
            (HELPER.parent / "SHA256SUMS").read_text() == f"{self.hash}  ./unit.py\n",
            "invalid H manifest",
        )
        self.remote_helper = self.work / "r38-bin" / f"unit-{self.hash}.py"
        self.env = {
            k: v
            for k, v in os.environ.items()
            if k in ("PATH", "HOME", "LANG", "USER", "LOGNAME", "TERM", "TZ")
        }
        self.env.update(
            bindings,
            R38_BOUND="1",
            REPO=str(self.repo),
            GIT_NO_LAZY_FETCH="1",
            GIT_ALLOW_PROTOCOL="none",
        )
        self.bind_remote = {key: bindings[key] for key in H.BIND}

    def ssh(self, argv, bound=50, data=None, run=None, stream=None, mac_bound=None):
        return self.ssh_command(argv, bound, data, run, stream, mac_bound)

    def ssh_command(self, argv, bound, data, run, stream, mac_bound, *, observe=False):
        quoted = shlex.join(["timeout", "-k", "10", str(bound), *map(str, argv)])
        cap = mac_bound if mac_bound is not None else bound + 30
        options = ["-o", "BatchMode=yes", "-o", "ConnectTimeout=20"]
        if observe:
            options += [
                "-T",
                "-o",
                "StrictHostKeyChecking=yes",
                "-o",
                "UpdateHostKeys=no",
                "-o",
                "ClearAllForwardings=yes",
                "-o",
                "PermitLocalCommand=no",
                "-o",
                "RemoteCommand=none",
                "-o",
                "ForwardAgent=no",
                "-o",
                "ForwardX11=no",
            ]
        return self.local(
            [
                "ssh",
                *options,
                self.bindings["REMOTE_ALIAS"],
                quoted,
            ],
            cap,
            data,
            run,
            stream,
            remote=True,
        )

    def command_failed(self, argv, status, stderr):
        # Fixtures can retain subprocess evidence without changing release refusals.
        pass

    def local(self, argv, bound, data=None, run=None, stream=None, remote=False, env=None):
        arguments = ["timeout", "-k", "10", str(bound), *map(str, argv)]
        command_id = None
        if run is not None:
            command_id = secrets.token_hex(16)
            journal(run, f"child pending {command_id}")
        child = subprocess.Popen(
            arguments,
            stdin=subprocess.PIPE if data is not None else stream or subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            start_new_session=True,
            env=env or self.env,
        )
        try:
            if command_id is not None:
                start_time = child_start(child.pid)
                if start_time:
                    journal(run, f"child issued {command_id} pid={child.pid} start={start_time}")
                elif child.poll() is None:
                    raise H.Unknown("Mac child identity unavailable")
            deadline = time.monotonic() + bound + 12
            pending = data
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise H.Unknown("command reply unknown")
                try:
                    out, err = child.communicate(pending, timeout=min(1, remaining))
                    break
                except subprocess.TimeoutExpired:
                    pending = None
                    if run is not None and (
                        FLAGS or H.path_state(run / "abort-request") != "absent"
                    ):
                        raise H.Refusal("abort") from None
        except BaseException:
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait(timeout=5)
            raise
        finally:
            if command_id is not None and child.poll() is not None:
                journal(run, f"child ended {command_id}")
        if child.returncode != 0:
            self.command_failed(argv, child.returncode, err)
            if remote and child.returncode == 69 and out.startswith(b"inventory-refused "):
                message = (
                    out.removeprefix(b"inventory-refused ")
                    .decode("ascii", errors="replace")
                    .strip()
                )
                raise H.Refusal("inventory refused: " + message)
            diagnostic = re.fullmatch(rb"gate=(G[1-7]) result=(fail|unknown)\n", out)
            if remote and diagnostic:
                error = H.Unknown if diagnostic[2] == b"unknown" else H.Refusal
                raise error(diagnostic[1].decode())
            preflight = re.fullmatch(rb"preflight-refused check=([a-z0-9-]+)\n", out)
            if remote and preflight:
                raise H.Refusal("preflight-" + preflight[1].decode())
            if remote and child.returncode == 1 and out.endswith(b"\n"):
                message = out[:-1].decode("ascii", errors="replace")
                if H.MANAGER_REFUSAL.fullmatch(message):
                    raise H.ManagerEnvironmentRefusal(message)
            if child.returncode in (74, 124, 137, 255) or remote and child.returncode == 65:
                raise H.Unknown("command reply unknown")
            fifo = re.fullmatch(rb"fifo-target=(file|link|inode) rejected-before-read\n", out)
            if remote and child.returncode == 79 and fifo:
                raise H.FifoRefusal(fifo[1].decode())
            if remote and child.returncode == 78 and out == b"fence=closed result=refused\n":
                raise H.Closed("closed")
            raise H.Refusal("command refused")
        return out

    def check_producer(self):
        producer_source.check(self.repo, PIN["PRODUCER"], PIN["PRODUCER_TREE"])

    def producer_tools(self, run):
        return producer_source.tools_at(self.repo, PIN["PRODUCER"], PIN["PRODUCER_TREE"], run)

    def check_connection(self):
        self.local(["ssh", "-O", "check", self.bindings["REMOTE_ALIAS"]], 20)

    def install_H(self):
        self.check_connection()
        response = self.ssh(
            [
                "/usr/bin/python3",
                "-I",
                "-S",
                "-B",
                "-c",
                INSTALLER,
                self.work,
                self.hash,
                len(self.helper_bytes),
            ],
            30,
            self.helper_bytes,
            mac_bound=40,
        )
        H.require(response.decode() == f"H {self.hash} present\n", "H installation evidence")

    def remote(self, token, verb, *words, bound=50, data=None, run=None, stream=None):
        hostenv = ["env", *[f"{k}={v}" for k, v in self.bind_remote.items()]]
        return self.ssh(
            [
                *hostenv,
                *H.loader(
                    self.remote_helper, self.hash, verb, str(self.work), token, *map(str, words)
                ),
            ],
            bound,
            data,
            run,
            stream,
            mac_bound=bound + 10 if verb == "watch" else None,
        )

    def fenced(self, token, label, verb, *words, bound=300, data=None, run=None, stream=None):
        # The login uid is obtained by the bounded read-only login command.
        uid = self.login["uid"]
        props = {
            "ExitType": "main",
            "KillMode": "control-group",
            "SendSIGKILL": "yes",
            "TimeoutStopSec": "30s",
            "RuntimeMaxSec": f"{bound}s",
            "Restart": "no",
            "UMask": "0077",
            "WorkingDirectory": str(self.work),
            "LimitCORE": "0",
        }
        environment = {
            **self.login["env"],
            **self.bind_remote,
            "SHELL": "/bin/bash",
            "R38_T": token,
            "TMPDIR": str(self.work / "r38-runs" / token / "tmp"),
            "XDG_RUNTIME_DIR": f"/run/user/{uid}",
        }
        argv = [
            "/usr/bin/env",
            "-i",
            *[f"{k}={v}" for k, v in environment.items()],
            *H.loader(
                self.remote_helper,
                self.hash,
                "fenced",
                str(self.work),
                token,
                label,
                "--",
                verb,
                *map(str, words),
            ),
        ]
        flags = ["--pipe", "--wait", "--quiet"]
        if label in ("p6", "p6-submit"):
            flags.append("--collect")
        return self.ssh(
            H.systemd(H.unit_name("m-" + label, token), props, argv, *flags),
            bound + 40,
            data,
            run,
            stream,
            mac_bound=bound + 80,
        )

    def read_login(self, token):
        login = json.loads(self.remote(token, "login"))
        H.require(type(login["uid"]) is int and 0 < login["uid"] < 2**32 - 1, "remote login uid")
        self.login = login
        self.login["bindings"] = self.bind_remote
        self.login["stage-seal"] = H.digest((ROOT / "requests/build-stage/SHA256SUMS").read_bytes())
        return self.login

    def path(self, token):
        return self.work / "r38-runs" / token


class Job:
    def __init__(self, t, run, record):
        self.t = t
        self.r = run
        self.record = record
        self.binding_verified = True
        self.T = run.name
        self.mode = record["mode"]
        self.id = record["id"]
        self.owner = f"release {self.id} {self.T}"
        self.base = ""
        self.swap = ""
        self.state = state_read(run)
        self.sign_words = []
        self.archive = None
        current_boot = self.state.get("boot", "")
        self.boot = current_boot if re.fullmatch(FACTS["boot"], current_boot) else ""
        self.capture = ""
        self.target = (
            t.bindings["REMOTE_TREE"]
            + "/out-andarium-user/target/product/andarium/obj/PACKAGING/target_files_intermediates/lineage_andarium-target_files.zip"
        )

    def mac(self, script, *args, bound=75, record=True):
        return self.t.local(
            [sys.executable, "-I", "-B", ROOT / "host" / script, *args],
            bound,
            run=self.r if record else None,
        )

    def intent(self, name):
        self.check_abort()
        with H.flock(self.r / "advance.lock"):
            H.G8(self.r)
            journal(self.r, "intent " + name)

    def check_abort(self):
        with H.flock(self.r / "advance.lock"):
            request = H.path_state(self.r / "abort-request")
            if request == "unknown":
                raise H.Unknown("G8")
            if FLAGS and request == "absent":
                H.D2(self.r / "abort-request", encode({"seen": self.state["state"]}))
            if FLAGS or request == "present":
                raise H.Refusal("abort")

    def advance(self, state, sub):
        with H.flock(self.r / "advance.lock"):
            H.G8(self.r)
            if FLAGS:
                H.D2(self.r / "abort-request", encode({"seen": self.state["state"]}))
                raise H.Refusal("abort")
            values = {
                "token": self.T,
                "mode": self.mode,
                "state": state,
                "sub": sub,
                "since": timestamp(),
                "boot": self.boot or "-",
            }
            if state == "COMPLETE":
                values.update(
                    {"request-seal": self.t.seal, "capture-seal": self.capture, "swap": self.swap}
                )
                if self.mode == "verify":
                    values["publisher"] = self.record["publisher"]
            state_write(self.r, values)
            self.state = values

    def fact(self, name, value):
        journal(self.r, f"fact {name} {value}")

    def reported_facts(self):
        try:
            data = H.read(self.r / "journal")
        except ERRORS:
            return {}
        if not data.endswith("\n"):
            return {}
        result = {}
        for row in data.splitlines():
            match = re.fullmatch(r"fact ([a-zA-Z0-9-]+) (.+)", row)
            if not match:
                continue
            name, value = match.groups()
            allowed = FACTS.get(name)
            if name.startswith("E-") and name[2:] in H.STEPS:
                allowed = r"[0-9a-f]{64}"
            if name in H.STEPS:
                allowed = r"unit gate passed"
            if re.fullmatch(r"P(?:[1-9]|10|11)", name):
                allowed = r"passed"
            if allowed and re.fullmatch(allowed, value):
                result[name] = value
        return result

    def remote(self, verb, *words, bound=50, data=None, record=True):
        return self.t.remote(
            self.T, verb, *words, bound=bound, data=data, run=self.r if record else None
        )

    def mutate(self, label, verb, *words, bound=300, data=None, stream=None):
        self.intent(label)
        return self.t.fenced(
            self.T, label, verb, *words, bound=bound, data=data, run=self.r, stream=stream
        )

    @property
    def helper(self):
        return H.Host(self.t.work, self.T, uid=self.t.login["uid"])

    def expected(self, step, words):
        return H.E(
            self.helper,
            step,
            words,
            self.t.login,
            self.t.bind_remote,
            self.t.remote_helper,
            self.t.hash,
        )

    def begin(self, step, words):
        expectation = H.digest(H.canonical(self.expected(step, words)))
        args = H.digest(H.canonical(words))
        self.fact("E-" + step, expectation)
        self.mutate(
            "submit-" + step,
            "submit",
            step,
            json.dumps({"words": words, "expected": expectation, "args": args}),
        )
        return args

    def poll(self, step, condition, *, deadline=None):
        last = time.monotonic()
        limit = last + H.STEPS[step] + 330
        if deadline is not None:
            limit = min(limit, deadline)
        while time.monotonic() < limit:
            self.check_abort()
            remaining = limit - time.monotonic()
            if remaining <= 0:
                break
            try:
                info = json.loads(
                    self.remote("watch", step, bound=min(50, remaining), record=False)
                )
            except (H.Refusal, OSError, subprocess.SubprocessError, ValueError):
                if time.monotonic() - last >= 600:
                    raise H.Unknown("watch unavailable") from None
            else:
                events = reboot_events(info, step, self.boot)
                if events:
                    raise RunEvents(events)
                last = time.monotonic()
                if condition(info):
                    H.require(last < limit, "bound")
                    return info
            remaining = limit - time.monotonic()
            if remaining > 0:
                time.sleep(min(15, remaining))
        raise H.Refusal("bound")

    def validate_unit(self, info, step, args, result="success", main="exited/0", rc_zero=True):
        final = info.get("result")
        if H.final_refused(final):
            raise H.Refusal("U2")
        claim = info.get("claim")
        if step == "probe3":
            inv = check_row("U1", [claim], lambda: H.closed_claim(claim))
        else:
            inv = check_row("U1", [claim], lambda: H.U1(claim, args, self.helper.cgroup_name(step)))
        check_row(
            "U2",
            [final],
            lambda: H.U2(
                final, inv, info.get("live"), result, main, rc_zero, active=info.get("active")
            ),
        )
        if step == "probe1":
            live = info.get("probe_live")
            check_row("U2", [live], lambda: H.U2(final, inv, json.loads(live)))
        check_row(
            "U3", [info.get("idle")], lambda: H.require(info["idle"] is True, "work unit active")
        )
        if step == "probe3":
            check_row(
                "U4",
                [info.get("payload")],
                lambda: H.require(
                    info.get("fp") is None and info["payload"] is False, "closed probe ran payload"
                ),
            )
        else:
            fp = info.get("fp")
            check_row("U4", [fp], lambda: H.U4(fp))

    @staticmethod
    def work_finished(info, label):
        final = info["result"]
        if final is None:
            return False
        # Keep an attributable conflict even if the next poll could see the
        # unit collected. An idle sample is required to accept the final.
        check_row(
            label, [final], lambda: H.final_observation(final, info.get("live"), info.get("active"))
        )
        return info["idle"]

    def unit_gate(
        self, step, args, result="success", main="exited/0", rc_zero=True, *, deadline=None
    ):
        info = self.poll(
            step,
            lambda data: self.work_finished(data, "U2"),
            deadline=deadline,
        )
        self.validate_unit(info, step, args, result, main, rc_zero)
        self.fact(step, "unit gate passed")
        return info

    def unit(self, step, words):
        self.unit_gate(step, self.begin(step, words))

    def machine(self, *args):
        return self.t.ssh(["systemctl", "--user", *args], 50, run=self.r)

    def stream(self, step, words, payload):
        self.remote("manager-env")
        self.intent("stream-" + step)
        expected = self.expected(step, words)
        self.fact("E-" + step, H.digest(H.canonical(expected)))
        flags = ["--pipe", "--wait"]
        if step in ("shape-keys-file", "shape-keys-link", "shape-keys-inode"):
            flags.append("--collect")
        return self.t.ssh(
            H.systemd(expected["unit"], expected["properties"], expected["argv"], *flags),
            340,
            payload,
            run=self.r,
        )

    def P1(self):
        self.unit("probe1", ["probe"])
        self.fact(
            "base",
            self.t.ssh(["sha256sum", self.t.path(self.T) / "probe/base"]).decode().split()[0],
        )

    def descendant_probe(self, step, method):
        runtime_deadline = time.monotonic() + H.STEPS[step]
        args = self.begin(step, [])
        launched = self.poll(
            step,
            lambda data: data["fp"] is not None or data["result"] is not None,
            deadline=runtime_deadline,
        )
        H.require(launched["result"] is None, "probe ended before process observation")
        until = min(time.monotonic() + 30, runtime_deadline)
        while (remaining := until - time.monotonic()) > 0:
            reply = self.remote("probe-pids", step, bound=remaining)
            H.require(time.monotonic() < until, "bound")
            if reply != b"pending\n":
                identities = reply.decode().split()
                break
            time.sleep(min(1, remaining))
        else:
            raise H.Refusal("bound")
        H.require(
            len(identities) == 2
            and all(re.fullmatch(r"[1-9][0-9]*:[0-9]+", value) for value in identities),
            "P2/P3 process identity reply",
        )
        self.intent(method + "-" + step)
        if method == "kill":
            self.machine("kill", "--kill-whom=main", "--signal=SIGKILL", H.unit_name(step, self.T))
            self.unit_gate(step, args, "signal", "killed/9", False)
        else:
            # The descendants ignore SIGTERM. Require the forced stop to finish
            # before RuntimeMaxSec could have produced the same result unaided.
            H.require(time.monotonic() < runtime_deadline, "bound")
            self.machine("stop", "--no-block", H.unit_name(step, self.T))
            self.unit_gate(step, args, "timeout", "killed/15", False, deadline=runtime_deadline)
            self.remote("probe-runtime-absent", step)
        H.require(
            self.remote("probe-pids-gone", step, *identities) == b"gone\n",
            "P2/P3 recorded processes remain",
        )

    def P2(self):
        self.descendant_probe("probe-containment", "kill")

    def P3(self):
        self.descendant_probe("probe-stop", "stop")

    def P4(self):
        args = self.begin("probe2", ["probe-deadline"])
        report = self.unit_gate("probe2", args, "timeout", "killed/15", False)
        H.require(report["outcome"] == "ok\n", "P4 payload outcome")

    def P5(self):
        heartbeat = self.remote("probe-heartbeat")
        time.sleep(0.3)
        H.require(self.remote("probe-heartbeat") == heartbeat, "P5 heartbeat")

    def P6(self):
        Tp = H.digest((self.T + "/probe3").encode())[:32]
        self.intent("close-probe3")
        H.require(self.t.remote(Tp, "close", bound=155) == b"closed drained\n", "P6 close")
        for name, verb, words in (("p6", "boot", ()), ("p6-submit", "submit", ("probe3", "{}"))):
            try:
                self.t.fenced(Tp, name, verb, *words, run=self.r)
            except H.Closed:
                H.require(
                    self.t.remote(Tp, "close", bound=155) == b"closed drained\n",
                    "P6 mutation drain",
                )
            else:
                raise H.Refusal("P6 mutation accepted")
        self.unit("probe3", [Tp])
        self.remote("probe-close-drained")

    def P7(self):
        keys = import_file("archive", ROOT / "host/key-archive.py")
        archive, manifest = keys.archive(keys.dummy(self.T))
        checksum = H.digest(manifest)
        self.mutate("probe-keys-manifest", "probe-keys-manifest", checksum, data=manifest)
        args = self.begin(
            "shape-sign",
            [self.id, "85", "0" * 64, "0" * 64, str(len(archive)), H.digest(archive), checksum],
        )
        fields = self.sign_ready("shape-sign", args, checksum)
        shape = [fields["inv"], fields["fifo"], str(len(archive)), f"r38-shape-sign-{self.T}"]
        for case in ("file", "link", "inode"):
            wrong = [H.shape_identity(fields["inv"], case), *shape[1:]]
            try:
                self.stream("shape-keys-" + case, wrong, archive)
            except H.FifoRefusal as error:
                H.require(str(error) == case, "P7 wrong target refusal")
                self.fact("shape-keys-" + case, "refused before reading input")
            else:
                raise H.Refusal("P7 writer accepted malformed FIFO")
        self.stream("shape-keys", shape, archive)
        self.unit_gate("shape-sign", args)
        self.remote("probe-runtime-absent", "shape-sign")

    def P8(self):
        facts = json.loads(self.remote("checks"))
        self.swap = facts["swap"]
        self.fact("core", facts["core"])
        self.fact("swap", self.swap)

    def P9(self):
        try:
            fs = self.mutate("p9", "p9").decode().strip()
        except H.Refusal:
            fs = self.remote("probe-fs").decode().strip()
            self.fact("fs", fs)
            raise
        self.fact("fs", fs)

    def P10(self):
        self.remote("p10")

    def P11(self):
        self.unit("shape-prep", ["prep"])
        self.unit("shape-build", ["build"])
        self.unit("shape-cmp", self.comparison_words("proof83"))

    def PROBE(self):
        self.t.read_login(self.T)
        self.boot = self.t.login["boot"]
        self.fact("boot", self.boot)
        self.mutate("mkrun", "mkrun", json.dumps(self.t.login))
        self.fact("login", H.digest(H.canonical(self.t.login)))
        for number in (10, 9, 8, 1, 2, 3, 4, 5, 6, 7, 11):
            getattr(self, f"P{number}")()
            self.fact(f"P{number}", "passed")

    def LOCK(self):
        self.advance("LOCK", "local")
        self.intent("local-lock-acquire")
        self.mac("local-lock.py", "acquire", self.t.bindings["LOCAL_JOB_LOCK"], self.owner)
        H.require(self.local_owner() == "held by T", "Mac lock owner")
        self.advance("LOCK", "remote")
        self.mutate("lock-acquire", "lock-acquire", self.id)
        H.require(self.remote("lock-check") == b"held by T\n", "remote lock owner")

    def publisher_facts(self):
        publisher = RUNS / self.record["publisher"]
        raw = H.read(publisher / "journal")
        H.require(raw.endswith("\n"), "publisher journal truncated")
        results = {}
        for line in raw.splitlines():
            if line.startswith("fact "):
                _, name, value = line.split(" ", 2)
                if name in ("producer", "stamp-prepared", "baseline-before", "build-receipt"):
                    H.require(name not in results, "duplicate publisher fact")
                    results[name] = value
        H.require(results["producer"] == PIN["PRODUCER"], "producer mismatch")
        baseline = H.file_bytes(publisher / "baseline-before")
        H.require(
            results["baseline-before"] == "sha256=" + H.digest(baseline),
            "publisher inventory mismatch",
        )
        return results, baseline

    def inventory(self):
        return baseline_inventory(self.t, run=self.r)

    def PREFLIGHT(self):
        self.advance("PREFLIGHT", "builder")
        b = self.t.bindings
        if self.mode == "verify":
            facts, _ = self.publisher_facts()
            values = [
                facts["stamp-prepared"].removeprefix("sha256="),
                PIN["PRODUCER"],
                self.id,
                b["REMOTE_SDK"],
                "verify",
                "85",
                self.record["publisher"],
            ]
        else:
            values = baseline_preflight(b, "launch")
        builder_preflight(self.t, values, run=self.r)
        self.advance("PREFLIGHT", "units")
        self.remote("p10")
        if self.mode == "verify":
            self.advance("PREFLIGHT", "receipt")
            self.remote("build-receipt-check", self.target, facts["build-receipt"])
        else:
            self.advance("PREFLIGHT", "baseline")
            baseline = self.inventory()
            H.D2(self.r / "baseline-before", baseline)
            self.fact("baseline-before", "sha256=" + H.digest(baseline))

    def RESERVE(self):
        self.intent("reserve")
        loc = self.t.bindings["GLOBAL_BUILD_LEDGER"]
        self.mac("reserve-number.py", self.t.A, loc, self.id[:8], self.T)
        H.require(self.ledger() == "85-by-token " + self.T, "invalid reservation evidence")
        H.require(self.remote("boot").decode().strip() == self.boot, "reboot")

    def upload(self, label, directory, names, remote, bound):
        tar = self.r / (label + ".tar")
        with tarfile.open(tar, "x") as bundle:
            for name in names:
                bundle.add(directory / name, arcname=name, recursive=False)
        with tar.open("rb") as stream:
            self.mutate(
                label,
                "exec",
                self.t.work,
                "tar",
                "-C",
                remote,
                "-xf",
                "-",
                bound=bound,
                stream=stream,
            )

    def PREP(self):
        stage = ROOT / "requests/build-stage"
        names = [
            "SHA256SUMS",
            *[row.split("  ./")[1] for row in (stage / "SHA256SUMS").read_text().splitlines()],
        ]
        self.upload("stage-upload", stage, names, self.t.work, 3600)
        qs = shlex.quote(str(self.t.work))
        self.mutate(
            "stage-digests",
            "exec",
            self.t.work,
            "bash",
            "-ec",
            f"cd {qs}; sha256sum -c --strict --status SHA256SUMS; chmod +x u6b-prep.sh u6b-build.sh u6b-publish.sh",
        )
        producer = shlex.quote(self.t.bindings["REMOTE_PRODUCER"])
        revision = PIN["PRODUCER"]
        self.mutate(
            "producer-checkout",
            "exec",
            self.t.bindings["REMOTE_PRODUCER"],
            "bash",
            "-ec",
            f'export GIT_NO_LAZY_FETCH=1 GIT_ALLOW_PROTOCOL=file; git -C {producer} -c gc.auto=0 -c maintenance.auto=false fetch {qs}/u6.bundle HEAD; git -C {producer} checkout --detach {revision}; test -z "$(git -C {producer} status --porcelain --untracked-files=all)"',
        )
        self.unit("prep", ["prep"])
        H.require(self.t.ssh(["cat", self.t.work / "u6-prep.done"]) == b"rc=0\n", "prep evidence")
        stamp = self.t.ssh(["cat", self.t.work / "stamp-prepared"])
        H.require(f"producer={revision}\n".encode() in stamp, "prepared producer")
        self.fact("producer", revision)
        self.fact("stamp-prepared", "sha256=" + H.digest(stamp))

    def BUILD(self):
        self.mutate("build-chmod", "exec", self.t.work, "chmod", "+x", self.t.work / "u6b-build.sh")
        self.unit("build", ["build"])
        self.receipt = (
            self.mutate("build-receipt-write", "build-receipt-write", self.target).decode().strip()
        )
        self.unsigned = self.t.ssh(["sha256sum", self.target], 300).decode().split()[0]
        log = self.t.ssh(["grep", "target files: sha256", self.t.work / "u6-build.log"]).decode()
        H.require(
            H.SHA.fullmatch(self.unsigned)
            and H.SHA.fullmatch(self.receipt)
            and self.unsigned in log,
            "unsigned witness",
        )
        self.fact("build-receipt", self.receipt)
        self.fact("unsigned", self.unsigned)

    def sign_ready(self, step, args, manifest):
        def decided(info):
            return info["result"] is not None or (
                info["ready"] is not None
                and info["active"] == "active"
                and info["live"] is not None
            )

        reply = self.poll(step, decided)
        H.require(reply["result"] is None, "sign ended before transfer")
        # watch reads ready before these prerequisite records. Missing or
        # contradictory prerequisites after a ready observation are errors.
        inv = H.U1(reply["claim"] or "", args, self.helper.cgroup_name(step))
        H.U4(reply["fp"])
        ready = H.fields(reply["ready"].replace(" ", "\n"))
        H.require(
            reply["live"] == {"InvocationID": inv, "Result": "success"}
            and ready.get("inv") == inv
            and ready.get("manifest") == manifest
            and ready.get("fingerprint") == "equal"
            and ready.get("preflight") == "pass"
            and re.fullmatch(r"\d+:\d+", ready.get("fifo", "")),
            "sign not ready",
        )
        return ready

    def SIGN(self):
        self.t.check_producer()
        self.t.local(["bash", ROOT / "host/chain-io.sh", "sign-request-check"], 300, run=self.r)
        keys = import_file("archive", ROOT / "host/key-archive.py")
        source = Path(self.t.bindings["COORDINATOR_KEY_PARENT"]) / "lineage-24"
        bindings = (ROOT / "host/signing-metadata.py").read_bytes()
        metadata = self.t.ssh(["python3", "-I", "-B", "-", self.target], 90, bindings, run=self.r)
        metadata_path = self.r / "target-key-map"
        H.D2(metadata_path, metadata)
        with self.t.producer_tools(self.r) as tools:
            try:
                self.archive, manifest = keys.bound_archive(
                    tools,
                    metadata_path,
                    source,
                    Path(self.t.bindings["SIGNING_CERTIFICATE_INVENTORY"]),
                )
            except keys.SelectedKeyError as error:
                raise H.Refusal(str(error)) from error
            except (SystemExit, zipfile.BadZipFile, ValueError, KeyError) as error:
                raise H.Refusal(
                    "signing set or approved certificate inventory failed validation"
                ) from error
        seal = H.digest(manifest)
        D = H.path_state(self.r / "keys-manifest")
        H.require(
            D == "absent" or H.file_bytes(self.r / "keys-manifest") == manifest,
            "key manifest differs",
        )
        if D == "absent":
            H.D2(self.r / "keys-manifest", manifest)
        self.mutate("keys-manifest", "keys-manifest", seal, data=manifest)
        self.sign_words = [
            self.id,
            "85",
            self.receipt,
            self.unsigned,
            str(len(self.archive)),
            H.digest(self.archive),
            seal,
        ]
        self.sign_args = self.begin("sign", self.sign_words)
        ready = self.sign_ready("sign", self.sign_args, seal)
        self.inv, self.fifo = ready["inv"], ready["fifo"]
        H.require(
            b"PASS frozen publisher reached signing boundary without accessing keys\n"
            in self.t.ssh(
                [
                    "grep",
                    "-Fx",
                    "PASS frozen publisher reached signing boundary without accessing keys",
                    self.t.path(self.T) / "logs/sign.out",
                ]
            ),
            "preflight witness",
        )
        with H.flock(self.r / "advance.lock"):
            H.G8(self.r)
            H.D2(
                self.r / "keys-intent",
                f"token={self.T} inv={self.inv} fifo={self.fifo} size={len(self.archive)} sha256={self.sign_words[5]} manifest={seal}\n".encode(),
            )

    def KEYS(self):
        try:
            self.t.check_producer()
            self.stream(
                "keys",
                [self.inv, self.fifo, self.sign_words[4], f"r38-sign-{self.T}"],
                self.archive,
            )
        finally:
            self.archive = None
        try:
            self.poll("sign", lambda d: self.work_finished(d, "G2"))
            self.remote(
                "gate",
                self.id,
                self.inv,
                self.sign_args,
                *self.sign_words[4:],
                self.unsigned,
                bound=180,
            )
        except H.Refusal as error:
            if re.fullmatch(r"G[1-7]", str(error)):
                self.fact("failed-gate", str(error))
            raise

    def INSTALL(self):
        self.mutate("install", "install", self.id, self.inv, self.sign_args)
        facts = json.loads(self.remote("observe", self.id))
        H.require(facts["publication"] == "published by T", "publication unknown")
        self.fact("publication", "published by T")

    def VERIFY(self):
        publisher = self.T if self.mode == "release" else self.record["publisher"]
        self.advance("VERIFY", "fetch")
        H.D1(self.r / "candidate")
        env = {
            **self.t.env,
            "R38_RUN_DIR": str(self.r),
            "RELEASE_ID": self.id,
            "RUN_TOKEN": publisher,
            "N": "85",
            "ST": str(self.r / "logs/fetch.status"),
        }
        self.t.local(["bash", ROOT / "requests/u6-fetch.sh"], 4200, run=self.r, env=env)
        candidate = self.r / "candidate" / f"lineage24-mainline6.18-4k-{self.id}"
        self.advance("VERIFY", "candidate")
        self.t.local(
            [sys.executable, "-I", "-B", ROOT / "verify-candidate.py", self.t.repo, candidate],
            900,
            run=self.r,
        )
        self.advance("VERIFY", "upload")
        compare = self.t.path(self.T) / "compare"
        self.mutate("mkdir-compare", "mkdir-compare")
        stage = ROOT / "requests/cmp-stage"
        archive = self.r / "comparison-stage.tar"
        self.t.local(
            [sys.executable, "-I", "-B", ROOT / "host/comparison-archive.py", stage, archive],
            120,
            run=self.r,
        )
        with archive.open("rb") as stream:
            self.mutate(
                "compare-upload",
                "exec",
                self.t.work,
                "tar",
                "-C",
                compare,
                "-xf",
                "-",
                stream=stream,
            )
        proof = ROOT / "proof83"
        proof_members = [
            "SHA256SUMS",
            *[row.split("  ./")[1] for row in (proof / "SHA256SUMS").read_text().splitlines()],
        ]
        self.upload("proof-upload", proof, proof_members, compare / "proof", 2400)
        self.mutate(
            "compare-seal",
            "exec",
            self.t.work,
            "bash",
            "-ec",
            f"cd {compare}; sha256sum -c --strict --status SHA256SUMS; cd proof; sha256sum -c --strict --status SHA256SUMS",
        )
        for baseline in ("proof83", "r43"):
            self.advance("VERIFY", "cmp-" + baseline)
            self.unit("cmp-" + baseline, self.comparison_words(baseline))
            self.t.ssh(
                [
                    "grep",
                    "-Fx",
                    f"PASS {baseline} partition and file comparison captured",
                    self.t.path(self.T) / f"logs/cmp-{baseline}.out",
                ]
            )
        self.advance("VERIFY", "capture")
        H.D1(self.r / "comparison")
        compare_env = {**self.t.env, "R38_RUN_DIR": str(self.r), "R38_RUN_TOKEN": self.T}
        report = self.t.local(
            ["bash", ROOT / "host/chain-io.sh", "comparison-fetch"],
            1050,
            run=self.r,
            env=compare_env,
        )
        self.capture = re.search(r"capture-seal=([a-f0-9]{64})", report.decode())[1]
        self.fact("capture-seal", self.capture)
        self.advance("VERIFY", "baseline")
        before = (
            H.file_bytes(self.r / "baseline-before")
            if self.mode == "release"
            else self.publisher_facts()[1]
        )
        H.require(before == self.inventory(), "r43 inventory differs")
        self.fact("verified", "yes")

    def comparison_words(self, baseline):
        compare = self.t.path(self.T) / "compare"
        baseline_name = PIN["BASELINE_ID"]
        left = (
            compare / "proof"
            if baseline == "proof83"
            else self.t.work
            / f"rel-{baseline_name}"
            / "releases"
            / f"lineage24-mainline6.18-4k-{baseline_name}"
        )
        right = self.t.work / f"rel-{self.id}" / "releases" / f"lineage24-mainline6.18-4k-{self.id}"
        binary = Path(self.t.bindings["REMOTE_TREE"]) / "out-andarium-user/host/linux-x86/bin"
        tools = Path(self.t.bindings["REMOTE_PRODUCER"]) / "android/lineage-24/tools"
        return list(map(str, [baseline, left, right, binary, tools, self.T]))

    def UNLOCK(self):
        self.advance("UNLOCK", "remote")
        self.intent("remote-lock-release")
        H.require(
            self.remote("lock-release", bound=210).decode().strip()
            in ("absent", "held by another"),
            "remote lock release",
        )
        H.require(self.remote("boot").decode().strip() == self.boot, "reboot")
        self.advance("UNLOCK", "local")
        self.intent("local-lock-release")
        self.mac("local-lock.py", "release", self.t.bindings["LOCAL_JOB_LOCK"], self.owner)

    def local_owner(self):
        path = Path(self.t.bindings["LOCAL_JOB_LOCK"])
        entry = H.path_state(path)
        if entry != "present":
            return entry
        try:
            owner = H.read(path / "owner")
            if owner == self.owner + "\n":
                return "held by T"
            return (
                "held by another"
                if re.fullmatch(r"release [0-9]{8}-los24-r[0-9]+ [a-f0-9]{32}\n", owner)
                else "unknown"
            )
        except ERRORS:
            return "unknown"

    def owner_report(self, observation, remote_owner=None):
        local = self.local_owner()
        if local == "held by another":
            try:
                owner = H.read(Path(self.t.bindings["LOCAL_JOB_LOCK"]) / "owner").rstrip("\n")
                H.require(
                    re.fullmatch(r"release [0-9]{8}-los24-r[0-9]+ [a-f0-9]{32}", owner),
                    "invalid Mac owner",
                )
                local += f" ({owner})"
            except ERRORS:
                local = "unknown"
        remote = observation
        if remote == "held by another":
            if isinstance(remote_owner, str) and re.fullmatch(
                r"token=[a-f0-9]{32} id=(?:[0-9]{8}-los24-r[0-9]+|none) n=[1-9][0-9]*", remote_owner
            ):
                remote += f" ({remote_owner})"
            else:
                remote = "unknown"
        return local, remote

    def ledger(self):
        return (
            self.mac(
                "reserve-number.py",
                "--observe",
                self.t.bindings["GLOBAL_BUILD_LEDGER"],
                self.T,
                record=False,
            )
            .decode()
            .strip()
        )

    def close_mac(self):
        self.mac(
            "local-lock.py", "close", self.t.bindings["LOCAL_JOB_LOCK"], self.owner, record=False
        )

    def protection_manifest(self):
        try:
            data = H.file_bytes(self.r / "keys-manifest")
            H.manifest_rows(data)
        except ERRORS:
            try:
                keys = import_file("archive", ROOT / "host/key-archive.py")
                _, data = keys.archive(
                    keys.records(Path(self.t.bindings["COORDINATOR_KEY_PARENT"]) / "lineage-24")
                )
            except ERRORS:
                return b""
        try:
            intent = dict(word.split("=", 1) for word in H.read(self.r / "keys-intent").split())
            expected = intent["manifest"]
        except ERRORS:
            # An unavailable Mac record is not a reason to skip host-side protection.
            # H can verify the manifest against sign.ready or use its own copy.
            return data
        return data if H.digest(data) == expected else b""

    def HELD(self, reason, early=False, detail=None, related=(), local_children=None):
        when = timestamp()
        at = self.state.get("state", "unknown")
        subsection = self.state.get("sub", "unknown")
        closed_mac = "unknown; lsof <A>/.r38-fence shows the holder"
        closed_host = "unknown; status --remote closes and observes"
        observations = {}
        known = self.reported_facts()
        if self.boot:
            known["boot"] = self.boot
        try:
            self.close_mac()
            closed_mac = "complete"
        except ERRORS:
            pass
        key_protection = at == "KEYS" or H.path_state(self.r / "keys-intent") != "absent"
        kp = "unknown" if key_protection else "not-needed"
        remote_ready = not early
        if early:
            closed_host = "not yet attempted; checklist row 1 closes T on the host"
        elif reason == "interrupted":
            try:
                self.t.install_H()
            except ERRORS:
                remote_ready = False
        if remote_ready:
            try:
                result = self.remote("close", bound=155, record=False).decode().strip()
                closed_host = (
                    "closed drained" if result == "closed drained" else "closed not-drained"
                )
            except ERRORS:
                pass
            if key_protection:
                try:
                    observations = json.loads(
                        self.remote(
                            "protect-keys",
                            self.id,
                            bound=420,
                            data=self.protection_manifest(),
                            record=False,
                        )
                    )
                    fields = [
                        observations.get(k, "unknown")
                        for k in ("key pathname", "signer ended", "writer ended")
                    ]
                    kp = (
                        "done"
                        if fields == ["absent", "yes", "yes"]
                        else "unknown"
                        if "unknown" in fields
                        else "failed"
                    )
                except ERRORS:
                    pass
            try:
                observations.update(
                    json.loads(self.remote("observe", self.id, bound=50, record=False))
                )
            except ERRORS:
                pass
        observed_at = {name: when for name in (reason, *related)}
        if (
            self.boot
            and re.fullmatch(FACTS["boot"], observations.get("boot", ""))
            and observations["boot"] != self.boot
        ):
            observed_at.setdefault("reboot", timestamp())
        if (
            reason not in ("abort", "interrupted")
            and H.path_state(self.r / "abort-request") == "present"
        ):
            observed_at.setdefault("abort", timestamp())
        events = prioritized_events(observed_at)
        if reason not in ("invalid", "interrupted"):
            reason = events[0]
        lines = [
            f"T {self.T} HELD mode={self.mode} at={at} at-sub={subsection} reason={reason} kp={kp}",
            "Events: " + ", ".join(f"{event} at {observed_at[event]}" for event in events),
        ]
        if local_children is not None:
            lines.append(f"local children {local_children}")
        if not getattr(self, "binding_verified", True):
            lines.append("Binding unverified")
        if detail is not None and (
            re.fullmatch(r"[GU][1-8]|preflight-[a-z0-9-]+", detail)
            or H.MANAGER_REFUSAL.fullmatch(detail)
            or detail == "signing set or approved certificate inventory failed validation"
            or re.fullmatch(
                r"(?:signing member missing or linked|signing identity absent from r37 image|cannot verify signing member): [A-Za-z0-9_.-]+",
                detail,
            )
        ):
            lines.append(f"Failed check: {detail}")
        key_path = observations.get("key pathname", "absent" if early else "unknown")
        needs_keys = kp != "not-needed" or at == "KEYS" or at == "SIGN" and key_path != "absent"
        if needs_keys:
            lines.append("Keys:")
            lines.append("key pathname: " + key_path)
            for field in ("signer ended", "writer ended"):
                lines.append(f"{field}: {observations.get(field, 'unknown')}")
            if observations.get("key names") == "unknown":
                lines.append("Key names: unknown; run hand delete-keys with the checked manifest")
            foreign = observations.get("foreign")
            if isinstance(foreign, dict):
                counts = ", ".join(
                    f"{kind}={count}"
                    for kind, count in sorted(foreign.items())
                    if kind in ("directory", "file", "link", "fifo", "other") and type(count) is int
                )
                if counts:
                    lines.append("Foreign entries: " + counts)
        if at == "SIGN" and H.path_state(self.r / "keys-intent") == "absent":
            lines.append("No key byte was sent; the stream intent is absent")
        if early:
            lines.append("No remote action by T")
        lines.append("Known:")
        for key, value in known.items():
            lines.append(f"{key}: {value} ({FACT_RECORD.get(key, 'R/journal')})")
        lines.append("Unknown:")
        required = ["login", "boot", "base", "fs", "core", "swap"]
        if at in ("PREP", "BUILD", "SIGN", "KEYS", "INSTALL", "VERIFY", "UNLOCK"):
            required.append("baseline-before")
        if (
            at in ("PREP", "BUILD", "SIGN", "KEYS", "INSTALL", "VERIFY", "UNLOCK")
            and self.mode == "release"
        ):
            required.extend(("producer", "stamp-prepared"))
        if (
            at in ("BUILD", "SIGN", "KEYS", "INSTALL", "VERIFY", "UNLOCK")
            and self.mode == "release"
        ):
            required.extend(("build-receipt", "unsigned"))
        for key in required:
            if key not in known:
                if key == "baseline-before":
                    lines.append(
                        "baseline-before: inspect R/baseline-before or the verified publisher's baseline"
                    )
                else:
                    lines.append(f"{key}: run status --remote and inspect {FACT_RECORD[key]}")
        untouched = (
            "not attempted" if early or at == "LOCK" and subsection == "local" else "unknown"
        )
        local_owner, remote_owner = self.owner_report(
            observations.get("lock", untouched), observations.get("owner")
        )
        lines.extend(
            [
                f"Closed: Mac {closed_mac}; remote {closed_host}",
                f"Locks: Mac {local_owner}; remote {remote_owner}",
            ]
        )
        try:
            lines.append("Number 85: " + self.ledger())
        except ERRORS:
            lines.append("Number 85: unknown")
        lines.append("Publication: " + observations.get("publication", "unknown"))
        if at == "PROBE":
            units = observations.get("units")
            if units is None:
                lines.append("Probe units: unknown; run status --remote")
            else:
                observed = [
                    f"{name}={value}"
                    for name, value in units.items()
                    if re.fullmatch(r"r38-(?:probe|shape-)[a-z0-9-]+\.service", name)
                    and value
                    in ("active", "inactive", "activating", "deactivating", "failed", "reloading")
                ]
                lines.append("Probe units: " + (", ".join(observed) or "none observed"))
            lines.append(
                "Probe scratch <W>/.r38-probe-T: " + observations.get("probe scratch", "unknown")
            )
        if at == "PREFLIGHT":
            lines.append(
                f"Preflight stopped at {subsection}; baseline: {H.path_state(self.r / 'baseline-before')}"
            )
        if at in ("PREP", "BUILD", "SIGN") and not early:
            step = at.lower()
            units = observations.get("units")
            if units is None:
                lines.append(f"{step} unit: unknown; run status --remote")
            else:
                lines.append(f"{step} unit: " + units.get(H.unit_name(step, self.T), "not loaded"))
            try:
                if not remote_ready:
                    raise H.Unknown("remote unavailable")
                report_records = json.loads(self.remote("report-records", step, record=False))
                for label, (record, result) in report_records.items():
                    lines.append(f"{label}: {result} (<W_T>/{record})")
            except ERRORS:
                lines.append(f"{step} records: unknown; run status --remote")
        if at == "VERIFY":
            lines.append(f"Verification substep: {subsection}; per-token outputs are in R")
        if at == "UNLOCK":
            lines.append(
                "Verification: " + ("passed" if known.get("verified") == "yes" else "unknown")
            )
        lines.append(
            "Host facts: "
            + ", ".join(
                f"{name}={known.get(name, 'unknown')}" for name in ("boot", "fs", "core", "swap")
            )
        )
        if (
            at in ("PREP", "BUILD", "SIGN", "KEYS", "INSTALL", "VERIFY", "UNLOCK")
            and self.mode == "release"
        ):
            lines.append(f"Builder tree left as-is by run {self.T}")
        lines.append("Checklist:")
        lines.extend(
            f"{row}. {CHECKLIST_TEXT[row]}" for row in checklist_rows(at, self.mode, needs_keys)
        )
        report = "\n".join(lines) + "\n"
        try:
            H.D2(self.r / "held.txt", report.encode(), replace=True)
            state_write(
                self.r,
                {
                    "token": self.T,
                    "mode": self.mode,
                    "state": "HELD",
                    "sub": "terminal",
                    "since": when,
                    "boot": self.boot or "-",
                    "at": at,
                    "at-sub": subsection,
                    "reason": reason,
                    "kp": kp,
                },
            )
        except (OSError, H.Refusal):
            print("HELD report or state could not be recorded; status may still show interrupted")
        print(report, end="")
        return 4

    def run(self, lock_fd):
        os.set_inheritable(lock_fd, False)
        with H.flock(self.r / "advance.lock"):
            try:
                self.state = state_read(self.r)
            except ERRORS:
                self.state = {"state": "unknown", "sub": "unknown"}
            if self.state["state"] in TERMINAL:
                return 0
            if H.path_state(self.r / "abort-request") != "absent":
                self.state = {"state": "PROBE", "sub": "admitted"}
                return self.HELD("abort", early=True)
            if self.state["state"] != "PROBE" or self.state["sub"] != "admitted":
                self.state = {"state": "unknown", "sub": "unknown"}
                return self.HELD("invalid", early=True)
            self.state["sub"] = "driver"
            state_write(self.r, self.state)
        try:
            while self.state["state"] not in TERMINAL:
                step = self.state["state"]
                self.check_abort()
                getattr(self, step)()
                if step != "PROBE":
                    H.require(self.remote("boot").decode().strip() == self.boot, "reboot")
                upcoming, _ = transition(step, self.mode, "ok")
                self.advance(upcoming, "entry")
            return 0
        except ERRS as error:
            reasons = ("abort", "reboot", "bound")
            reason = (
                str(error)
                if str(error) in reasons
                else "unknown"
                if isinstance(error, (H.Unknown, OSError))
                else "fail"
            )
            if str(error) == "G8" and not isinstance(error, H.Unknown):
                reason = "abort"
            if FLAGS:
                try:
                    self.check_abort()
                except ERRS:
                    pass
            return self.HELD(
                reason,
                detail=str(error) if isinstance(error, H.Refusal) else None,
                related=error.events if isinstance(error, RunEvents) else (),
            )


ERRS = ERRORS


def install_signal_handlers():
    def pending(_signal, _frame):
        global FLAGS
        FLAGS = 1

    for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(signum, pending)


def new_record(t, token, mode, publisher):
    record = {
        "token": token,
        "mode": mode,
        "publisher": publisher,
        "id": PIN["RELEASE_ID"],
        "n": "85",
        "binding": t.binding,
        "request-seal": t.seal,
        "helper": t.hash,
    }
    return dict(record, self=H.digest(encode(record)))


def check_release_day():
    H.require(
        datetime.date.today().strftime("%Y%m%d") == PIN["RELEASE_ID"][:8], "release day changed"
    )


def check_previous_run(authority):
    last = authority / ".r38-last"
    if H.path_state(last) == "absent":
        return
    match = re.fullmatch(r"runs=(\S+) token=([a-f0-9]{32})\n", H.read(last))
    H.require(match, "invalid last run")
    previous = Path(match[1]) / match[2]
    try:
        state = state_read(previous)["state"]
    except ERRORS:
        state = "unreadable or incomplete"
    H.require(
        state == "COMPLETE" or state == "HELD" and H.path_state(previous / "settled") == "present",
        f"no run started; run {match[2]} is {state}",
    )


def baseline_inventory(transport, *, run=None, ssh=None):
    if ssh is None:
        ssh = transport.ssh
    return ssh(
        ["python3", "-B", "-", transport.work / f"rel-{PIN['BASELINE_ID']}"],
        285,
        (ROOT / "requests/cmp-stage/inventory-r43.py").read_bytes(),
        **({"run": run} if run is not None else {}),
    )


def baseline_preflight(bindings, mode):
    return [
        PIN["BASELINE_STAMP_SHA256"],
        PIN["BASELINE_PRODUCER"],
        PIN["RELEASE_ID"],
        bindings["REMOTE_SDK"],
        mode,
        PIN["BASELINE_BUILD_NUMBER"],
        "",
    ]


def builder_preflight(transport, values, *, run=None, ssh=None, extra=b""):
    bindings = transport.bindings
    argv = [
        "env",
        "-u",
        "BASH_ENV",
        "-u",
        "ENV",
        "bash",
        "--noprofile",
        "--norc",
        "-s",
        "--",
        transport.work,
        bindings["REMOTE_TREE"],
        bindings["REMOTE_PRODUCER"],
        bindings["REMOTE_SYNC"],
        *values,
    ]
    payload = (ROOT / "host/preflight.sh").read_bytes() + extra
    if ssh is None:
        return transport.ssh(argv, 900, payload, run=run)
    return ssh(argv, 1200, payload)


# I2: one admission across kit copies. I3: pass the acquired writer lock.
def admit(t, publisher):
    t.check_producer()
    mode = "verify" if publisher != "-" else "release"
    if mode == "release":
        check_release_day()
    try:
        with H.flock(t.A / ".r38-admission", 0):
            check_previous_run(t.A)
            last = t.A / ".r38-last"
            if mode == "verify":
                original = RUNS / publisher
                prior = token_read(original)
                H.require(
                    prior["mode"] == "release"
                    and prior["id"] == PIN["RELEASE_ID"]
                    and prior["binding"] == t.binding
                    and prior["request-seal"] == t.seal
                    and state_read(original)["state"] == "HELD"
                    and H.path_state(original / "settled") == "present",
                    "publisher not settled",
                )
                Job(t, original, {**prior, "publisher": publisher}).publisher_facts()
            try:
                t.install_H()
            except ERRORS:
                print("no run started: the host program is not installed")
                return 1
            token = secrets.token_hex(16)
            H.D1(RUNS, True)
            run = RUNS / token
            H.D1(run)
            H.D2(run / "token", encode(new_record(t, token, mode, publisher)))
            H.D2(run / "advance.lock", b"")
            H.D1(run / "logs")
            with H.flock(run / "run.lock") as lock:
                state_write(
                    run,
                    {
                        "token": token,
                        "mode": mode,
                        "state": "PROBE",
                        "sub": "admitted",
                        "since": timestamp(),
                        "boot": "-",
                    },
                )
                H.D2(last, f"runs={RUNS} token={token}\n".encode(), replace=True)
                print(f"T {token} admitted", flush=True)
                try:
                    with (run / "logs/driver.log").open("xb") as log:
                        subprocess.Popen(
                            [
                                sys.executable,
                                "-I",
                                "-B",
                                __file__,
                                "--driver",
                                str(t.repo),
                                t.seal,
                                token,
                                str(lock),
                            ],
                            stdin=subprocess.DEVNULL,
                            stdout=log,
                            stderr=subprocess.STDOUT,
                            start_new_session=True,
                            pass_fds=(lock,),
                            env={**t.env, "R38_DRIVER_BINDINGS": json.dumps(t.bindings)},
                        )
                except OSError:
                    print(f"T {token} unknown: driver start failed")
                    return 6
    except BlockingIOError:
        print("another start is in admission; no run started")
        return 75
    end = time.monotonic() + 30
    while time.monotonic() < end:
        try:
            state = state_read(run)
        except ERRORS:
            state = {}
        if state.get("sub") not in (None, "admitted"):
            print(
                f"T {token} running"
                if state["state"] not in TERMINAL
                else f"T {token} {state['state']}"
            )
            return 0
        time.sleep(0.1)
    print(f"T {token} unknown: the driver has not confirmed; status {token} or abort {token}")
    return 6


def busy(run):
    try:
        # Read-only status must never create the lock file.
        fd = os.open(run / "run.lock", os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        try:
            import fcntl

            try:
                fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
                return False
            except BlockingIOError:
                return True
        finally:
            os.close(fd)
    except FileNotFoundError:
        return False


def status(run):
    try:
        value = state_read(run)
    except (FileNotFoundError, ValueError, H.Refusal, KeyError):
        print(f"T {run.name} bootstrap incomplete")
        return 7
    except OSError:
        print(f"T {run.name} unreadable")
        return 8
    if value["state"] == "HELD":
        try:
            print(H.read(run / "held.txt"), end="")
        except OSError:
            print(f"T {run.name} HELD report unknown")
        return 4
    if value["state"] == "COMPLETE":
        print(f"T {run.name} COMPLETE")
        return 0
    active = busy(run)
    print(f"T {run.name} {value['state']} {'running' if active else 'interrupted'}")
    return 5 if active else 6


def restore_job(t, run, allow_lost):
    verified = True
    try:
        record = token_read(run)
    except ERRORS:
        H.require(allow_lost, "token record unavailable; explicit lost-record flag required")
        record = new_record(t, run.name, "release", "-")
        print(f"T {run.name} binding unverified")
        verified = False
    else:
        H.require(
            record["binding"] == t.binding
            and record["request-seal"] == t.seal
            and record["helper"] == t.hash
            and record["id"] == PIN["RELEASE_ID"],
            "binding mismatch",
        )
    try:
        job = Job(t, run, record)
    except ERRORS:
        job = Job.__new__(Job)
        job.t, job.r, job.record = t, run, record
        job.T, job.mode, job.id = run.name, record["mode"], record["id"]
        job.owner = f"release {job.id} {job.T}"
        job.state = {"state": "unknown", "sub": "unknown"}
        job.boot, job.swap = "", ""
    job.binding_verified = verified
    return job


def child_start(pid):
    result = subprocess.run(
        ["ps", "-p", str(pid), "-o", "lstart="],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=3,
    )
    if result.returncode == 1 and not result.stdout and not result.stderr:
        return None
    H.require(result.returncode == 0 and result.stdout.strip(), "Mac child identity unavailable")
    return result.stdout.strip()


def end_children(run):
    try:
        entries = H.read(run / "journal")
    except ERRORS:
        return "unknown"
    lines = entries.splitlines(keepends=True)
    children = {}
    outcome = "ended"
    try:
        for line in lines:
            H.require(line.endswith("\n"), "truncated journal")
            line = line[:-1]
            if not line.startswith("child "):
                continue
            match = re.fullmatch(
                r"child (pending|issued|ended) ([a-f0-9]{32})(?: pid=([0-9]+) start=(.+))?", line
            )
            H.require(match, "torn child record")
            phase, ident, pid, started = match.groups()
            if phase == "pending":
                H.require(not pid and ident not in children, "duplicate pending child")
                children[ident] = None
            elif phase == "issued":
                H.require(
                    pid and int(pid) > 1 and ident in children and children[ident] is None,
                    "unmatched issued child",
                )
                children[ident] = (int(pid), started)
            else:
                H.require(not pid and ident in children, "unmatched ended child")
                del children[ident]
    except ERRORS:
        outcome = "unknown"
    for child in children.values():
        if child is None:
            outcome = "unknown"
            continue
        pid, started = child
        try:
            if child_start(pid) != started:
                continue
            for sig, seconds in ((signal.SIGTERM, 10), (signal.SIGKILL, 5)):
                os.kill(pid, sig)
                until = time.monotonic() + seconds
                while time.monotonic() < until and child_start(pid) == started:
                    time.sleep(0.2)
                if child_start(pid) != started:
                    break
            else:
                outcome = "unknown"
        except ProcessLookupError:
            pass
        except ERRORS:
            outcome = "unknown"
    return outcome


def operate(action, t, token, words):
    run = RUNS / token
    H.require(H.HEX.fullmatch(token), "invalid token")
    allow = words[-1:] == ["--token-record-lost"] and (
        action != "hand" or words[:1] != ["settled"] or len(words) == 3
    )
    if allow:
        words = words[:-1]
    job = restore_job(t, run, allow)
    if action == "abort" and busy(run):
        with H.flock(run / "advance.lock"):
            try:
                state = state_read(run)["state"]
            except ERRORS:
                state = "unknown"
            if state not in TERMINAL and H.path_state(run / "abort-request") == "absent":
                H.D2(run / "abort-request", encode({"seen": state}))
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            try:
                if state_read(run)["state"] in TERMINAL:
                    return status(run)
            except ERRORS:
                pass
            time.sleep(0.2)
        return status(run)
    if action == "status" and busy(run):
        t.install_H()
        print("live; may change")
        print(job.remote("observe", job.id, "--live", record=False).decode(), end="")
        return 0
    H.require(not busy(run), "driver lives; use abort")
    with H.flock(run / "run.lock", 0):
        if action == "abort":
            if job.state["state"] in TERMINAL:
                return status(run)
            return job.HELD("interrupted", local_children=end_children(run))
        t.install_H()
        job.close_mac()
        if action == "hand":
            H.require(words, "missing hand action")
            verb = words[0]
            if verb in ("stop", "delete-keys"):
                # H can stop a unit which is holding the remote fence, then mark again.
                data = job.protection_manifest() if verb == "delete-keys" else None
                print(job.remote(verb, job.id, bound=420, data=data, record=False).decode(), end="")
                return 0
        close = job.remote("close", bound=155, record=False)
        if action == "status":
            print(close.decode(), end="")
            print(job.remote("observe", job.id, record=False).decode(), end="")
            return 0 if close == b"closed drained\n" else 1
        H.require(action == "hand", "unknown action")
        H.require(close == b"closed drained\n", "remote close incomplete")
        if verb in ("release-remote-lock", "remove-run"):
            remote = "lock-release" if verb == "release-remote-lock" else verb
            print(job.remote(remote, bound=210, record=False).decode(), end="")
        elif verb == "release-local-lock":
            job.mac(
                "local-lock.py", "release", t.bindings["LOCAL_JOB_LOCK"], job.owner, record=False
            )
        elif verb == "settled":
            H.require(
                len(words) == 2 and words[1] and not any(c in words[1] for c in "\r\n\x00"),
                "settlement note required",
            )
            facts = json.loads(job.remote("observe", job.id, record=False))
            H.require(
                job.local_owner() in ("absent", "held by another")
                and job.ledger() in ("no-85", "85-other", "85-by-token " + token)
                and facts["lock"] in ("absent", "held by another")
                and facts["idle"]
                and facts["key pathname"] == "absent",
                "settlement evidence incomplete",
            )
            H.D2(run / "settled", encode({"token": token, "note": words[1]}))
        else:
            raise H.Refusal("unknown hand command")
    return 0


def inventory_command(repo, settings, seal, artifact, local_release):
    transport = Transport(repo, bind(settings), seal)
    transport.check_producer()
    inv = import_file("inventory", ROOT / "host/inventory.py")
    pin = PIN["PRODUCER"]

    def tracked(path):
        return producer_source.git(transport.repo, "show", f"{pin}:{path}").decode()

    descriptor = tracked("android/lineage-24/metadata/accepted-aot.env")
    pins = inv.pins(descriptor, Path(artifact), Path(local_release), PIN["BASELINE_ID"])
    modules = {
        "android_image": tracked("android/lineage-24/tools/android_image.py"),
        "extract_image": tracked("tools/aot/extract_image.py"),
        "signing_identities": (ROOT / "host/signing_identities.py").read_text(),
    }
    layout = inv.read_layout(Path(local_release))
    request = inv.remote_program(modules, (ROOT / "host/inventory.py").read_text(), layout)
    release = (
        transport.work / f"rel-{pins[0]}" / "releases" / f"lineage24-mainline6.18-4k-{pins[0]}"
    )
    output = transport.ssh(
        ["python3", "-I", "-B", "-", transport.work, release, *pins], bound=1200, data=request
    ).decode("ascii")
    count, sep, rows = output.partition("\n")
    H.require(sep and count == inv.ARCHIVES, "unexpected r43 archive count by partition")
    identities = inv.parse_inventory(rows)
    target = Path(transport.bindings["SIGNING_CERTIFICATE_INVENTORY"])
    H.D2(target, rows.encode("ascii"))
    print(
        f"PASS L26 r43 partition inventory: system=86 vendor=23 product=49 system_ext=22 odm=0; 180 archives, {len(identities['cert'])} certificates, "
        f"{len(identities['payload'])} payload keys"
    )
    return 0


def validate_cli(action, words):
    """Public forms mirrored by the launcher before any sealed dispatch."""
    args = list(words)
    if action == "inventory":
        H.require(len(args) == 5 and H.SHA.fullmatch(args[2]), "invalid inventory command")
        return
    if action == "preflight-observe":
        H.require(len(args) == 3 and H.SHA.fullmatch(args[2]), "invalid preflight observation")
        return
    if action == "start" and args[:1] == ["--verify"]:
        H.require(len(args) == 5 and H.HEX.fullmatch(args[1]), "invalid verify start")
        args = args[2:]
    if action == "start":
        H.require(len(args) == 3 and H.SHA.fullmatch(args[2]), "invalid start")
        return
    if action == "status" and len(args) in (1, 2):
        H.require(len(args) == 1 or H.HEX.fullmatch(args[1]), "invalid local status")
        return
    H.require(
        action in ("status", "abort", "hand")
        and len(args) >= 4
        and H.SHA.fullmatch(args[2])
        and H.HEX.fullmatch(args[3]),
        "invalid release command",
    )
    tail = args[4:]
    if tail[-1:] == ["--token-record-lost"] and (
        action != "hand" or tail[:1] != ["settled"] or len(tail) == 3
    ):
        tail.pop()
    if action == "abort":
        H.require(not tail, "invalid abort")
    elif action == "status":
        H.require(tail == ["--remote"], "invalid remote status")
    else:
        verbs = ("delete-keys", "stop", "release-remote-lock", "release-local-lock", "remove-run")
        note = (
            len(tail) == 2
            and tail[0] == "settled"
            and tail[1]
            and not any(c in tail[1] for c in "\r\n\x00")
        )
        H.require(note or len(tail) == 1 and tail[0] in verbs, "invalid hand command")


def main(argv):
    action, *words = argv
    if action == "completed":
        token, seal = words
        H.require(H.HEX.fullmatch(token) and H.SHA.fullmatch(seal), "invalid completion identity")
        values = state_read(RUNS / token)
        H.require(
            values["state"] == "COMPLETE" and values["request-seal"] == seal,
            "completed run required",
        )
        print(values["capture-seal"])
        return 0
    if action == "--driver":
        repo, seal, token, lock = words
        install_signal_handlers()
        bindings = json.loads(os.environ.pop("R38_DRIVER_BINDINGS"))
        t = Transport(repo, bindings, seal)
        run = RUNS / token
        try:
            job = Job(t, run, token_read(run))
        except ERRORS:
            job = restore_job(t, run, False)
        return job.run(int(lock))
    validate_cli(action, words)
    if action == "inventory":
        return inventory_command(*words)
    if action == "preflight-observe":
        repo, settings, seal = words
        observer = import_file("preflight_observe", ROOT / "host/preflight-observe.py")
        return observer.run(sys.modules[__name__], Transport(repo, bind(settings), seal))
    if action == "status" and len(words) <= 2:
        if len(words) == 2:
            H.require(H.HEX.fullmatch(words[1]), "invalid token")
            return status(RUNS / words[1])
        if RUNS.is_dir():
            for child in sorted(RUNS.iterdir()):
                if H.HEX.fullmatch(child.name):
                    status(child)
        return 0
    if action == "start":
        publisher = "-"
        if words[:1] == ["--verify"]:
            publisher = words[1]
            H.require(H.HEX.fullmatch(publisher), "invalid publisher token")
            words = words[2:]
        repo, settings, seal = words
        return admit(Transport(repo, bind(settings), seal), publisher)
    repo, settings, seal, token, *rest = words
    H.require(action in ("status", "abort", "hand"), "unknown command")
    return operate(action, Transport(repo, bind(settings), seal), token, rest)


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except ERRORS as error:
        print(
            "request refused: " + str(error)
            if isinstance(error, H.Refusal)
            else "request evidence unavailable",
            file=sys.stderr,
        )
        sys.exit(1)
