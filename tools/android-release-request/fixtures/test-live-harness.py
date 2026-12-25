# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline regression checks for the live fixture harness."""

import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
from contextlib import redirect_stderr, redirect_stdout
from importlib import import_module
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch


def import_live(kit):
    sys.argv[1] = str(kit)
    sys.path.insert(0, str(kit / "fixtures"))
    return import_module("live")


def fixture_kit(source, destination):
    """Supply a synthetic pin and minimal manifests to the checked-in kit sources."""
    shutil.copytree(source, destination)
    (destination / "REQUEST.env").write_text(
        "RELEASE_ID=20000102-los24-r44\n"
        "BASELINE_ID=20000101-los24-r43\n"
        f"PRODUCER={'1' * 40}\n"
        f"BASELINE_STAMP_SHA256={'2' * 64}\n"
    )
    (destination / "SHA256SUMS").write_text("fixture seal\n")
    helper = destination / "requests/unit-kit/unit.py"
    digest = hashlib.sha256(helper.read_bytes()).hexdigest()
    helper.with_name("SHA256SUMS").write_text(f"{digest}  ./unit.py\n")
    return destination


def login_and_clients(root):
    home = root / "home"
    home.mkdir()
    bin_dir = root / "bin"
    bin_dir.mkdir()
    executable = bin_dir / "systemd-run"
    executable.write_text(
        f"#!{sys.executable}\n"
        "import json,os,sys\n"
        "if sys.argv[1:]==['fail']:\n"
        " sys.stderr.write('old-prefix'+'x'*290+'final-tail'); sys.exit(19)\n"
        "print(json.dumps([os.getcwd(),os.environ.get('XDG_RUNTIME_DIR'),"
        "os.environ.get('DBUS_SESSION_BUS_ADDRESS'),os.umask(0),sys.stdin.read()]))\n"
    )
    executable.chmod(0o700)
    manager = bin_dir / "systemctl"
    manager.write_text(
        "#!/bin/sh\n"
        "printf '%s\\n' QT_ACCESSIBILITY=fixture GPG_AGENT_INFO=fixture SSH_AUTH_SOCK=fixture\n"
        "if [ -f ./polluted ]; then printf '%s\\n' Z_UNKNOWN=synthetic A_UNKNOWN=synthetic; fi\n"
    )
    manager.chmod(0o700)
    runtime = f"/run/user/{os.getuid()}"
    bus = f"unix:path={runtime}/bus"
    bindings = {key: str(root) for key in live.H.BIND}
    bindings["LOCAL_JOB_LOCK"] = str(root / "lock")
    sample = {
        "uid": os.getuid(),
        "cwd": str(home),
        "mask": 0o027,
        "env": {
            "PATH": str(bin_dir) + os.pathsep + os.environ["PATH"],
            "HOME": str(home),
            "DBUS_SESSION_BUS_ADDRESS": bus,
            "SSH_AUTH_SOCK": "not-part-of-the-fixture-login",
        },
    }
    account = SimpleNamespace(pw_dir=str(home))
    with patch.object(live.pwd, "getpwuid", return_value=account), live.login_context(sample, root):
        fixture = live.Live(root)
        transport = live.FixtureTransport(root, bindings, "f" * 64, fixture.failures)

        def expected(stdin):
            return [str(home), runtime, bus, 0o027, stdin]

        assert json.loads(transport.ssh(["systemd-run"], 10)) == expected("")
        assert json.loads(transport.ssh(["systemd-run"], 10, data=b"pipe")) == expected("pipe")
        with (root / "stream").open("w+b") as stream:
            stream.write(b"stream")
            stream.seek(0)
            assert json.loads(transport.ssh(["systemd-run"], 10, stream=stream)) == expected(
                "stream"
            )
        assert json.loads(fixture.R(["systemd-run"]).stdout) == expected("")
        proc = fixture.spawn(["systemd-run"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE)
        assert json.loads(proc.communicate(timeout=10)[0]) == expected("")
        try:
            transport.ssh(["systemd-run", "fail"], 10)
        except live.H.Refusal as failure:
            assert str(failure) == "command refused"
            assert failure.__notes__ == [f"systemd-run exit=19 stderr={'x' * 290 + 'final-tail'!r}"]
        else:
            raise AssertionError("failing command accepted")
        legacy = live.D.Transport(root, bindings, "f" * 64)
        assert json.loads(legacy.local(["systemd-run"], 10))[1:3] == [None, None]
        assert "SSH_AUTH_SOCK" not in transport.env
        argv = [
            sys.executable,
            "-I",
            "-B",
            str(kit / "requests/unit-kit/unit.py"),
            "manager-env",
            root,
            "a" * 32,
        ]
        assert transport.ssh(argv, 10) == b""
        (home / "polluted").touch()
        try:
            transport.ssh(argv, 10)
        except live.H.ManagerEnvironmentRefusal as failure:
            assert str(failure) == "manager environment refused: A_UNKNOWN Z_UNKNOWN"
        else:
            raise AssertionError("unknown manager names accepted")
    print(
        "PASS r4f login, cwd, umask, EOF/data/stream stdin, and fixture-only 300-byte stderr tail"
    )
    print("PASS r4g manager refusal relays names only through the driver")


def repeated_rows(root):
    class Row(live.Live):
        def __init__(self, path):
            super().__init__(path)
            self.path = path

        def scenario(self, mutant):
            label = self.path.parent.name
            (self.path / "owned").write_text("fixture data")
            if label == "L5" and not mutant:
                self.failures.append("systemd-run exit=1 stderr='bus unavailable'")
                return False
            if label == "L6":
                return True
            if label == "L8":
                raise FileExistsError(17, "File exists", "stage")
            return not mutant

        def cleanup(self):
            if self.path.parent.name == "L7":
                raise RuntimeError("cleanup unknown")

    rows = [(f"L{i}", "scenario") for i in range(1, 26)]
    out = io.StringIO()
    with redirect_stdout(out):
        rc = live.run_rows(root, "fixture", rows, Row)
    assert rc == 1
    lines = out.getvalue().splitlines()
    assert any(
        line.startswith("L5 FAIL scenario: acceptance failed")
        and line.endswith("systemd-run exit=1 stderr='bus unavailable'")
        for line in lines
    )
    assert any(line.startswith("L6 FAIL scenario: negative control passed") for line in lines)
    assert any(line.startswith("L7 FAIL scenario: cleanup failed") for line in lines)
    assert any(
        line.startswith(
            "L8 FAIL scenario: [Errno 17] File exists: 'stage' at test-live-harness.py:"
        )
        for line in lines
    )
    assert lines[-2:] == ["L25 PASS", "R38 r4 LIVE INCOMPLETE 21/25: L5, L6, L7, L8"]
    assert {p.name for p in root.iterdir()} == {"L7"}
    good = root / "good"
    good.mkdir()
    with redirect_stdout(out):
        assert live.run_rows(good, "fixture", [("L1", "scenario")], Row) == 0
    assert out.getvalue().splitlines()[-1] == "R38 r4 LIVE COMPLETE 1/1"
    print(
        "PASS r4f failed rows continue, negative controls stay fatal to their row, and unsafe cleanup retains only its row"
    )
    print("PASS r4g non-command row failure includes the last traceback frame")


def selected_repetitions(root):
    allocations = []
    cleaned = set()

    class Row(live.Live):
        def scenario(self, mutant):
            assert not list(self.root.iterdir())
            host = self.fresh("repeat")
            allocations.append(host.token)
            assert len(set(allocations)) == len(allocations)
            return not mutant

        def cleanup(self):
            cleaned.update(self.tokens)

    rows = [("L26", "scenario"), ("L27", "scenario")]
    out = io.StringIO()
    with redirect_stdout(out):
        assert live.run_repeated(root, "fixture", rows, 3, Row) == 0
    assert len(allocations) == 12 and set(allocations) == cleaned and not list(root.iterdir())
    lines = out.getvalue().splitlines()
    assert lines[-1] == "R38 r4 LIVE REPEATED COMPLETE 3/3"
    assert any(line.startswith("LIVE L26,L27 repeat 3/3 PASS ") for line in lines)

    class Failed(Row):
        def cleanup(self):
            raise RuntimeError("fixture not idle")

    out = io.StringIO()
    with redirect_stdout(out):
        assert live.run_repeated(root, "fixture", [rows[0]], 3, Failed) == 1
    assert (root / "L26").is_dir()
    assert any(line.startswith("LIVE L26 repeat 1/3 FAIL ") for line in out.getvalue().splitlines())
    assert "repeat 2/3" not in out.getvalue()
    print("PASS r4k selected repetitions use fresh tokens and stop on unverified teardown")


def failing_unit_logs(root):
    class Row(live.Live):
        def scenario(self, mutant):
            if mutant:
                return False
            run = self.root / "run"
            logs = run / "logs"
            logs.mkdir(parents=True)
            binding = "/fixture/long-private-value"
            self.unit_runs[run] = (binding,)
            (logs / "probe1.out").write_bytes(
                b"OLD" + binding.encode() + b"a" * 565 + b"unit hooks present or unreadable"
            )
            (logs / "probe1.final").write_text(f"{binding} holder failed\n")
            raise RuntimeError("U2")

        def cleanup(self):
            for run in self.unit_runs:
                for path in (run / "logs").iterdir():
                    path.write_text("TEARDOWN")

    rows = (("L1", "scenario"), ("L5", "scenario"))
    selected = live.select_rows(rows, "L5")
    assert selected == (rows[1],)
    for invalid in ("L5,L5", "L25", "L5,"):
        try:
            live.select_rows(rows, invalid)
        except SystemExit:
            pass
        else:
            raise AssertionError("invalid row selection accepted")
    out = io.StringIO()
    with redirect_stdout(out):
        assert live.run_rows(root, "fixture", selected, Row, keep_failed=True, selected=True) == 1
    lines = out.getvalue().splitlines()
    fail = next(line for line in lines if line.startswith("L5 FAIL"))
    assert "probe1.out=" in fail and "unit hooks present or unreadable" in fail
    assert "probe1.final='<binding> holder failed" in fail
    assert "TEARDOWN" not in fail and "OLD" not in fail and "private-value" not in fail
    assert "retained row " in fail and (root / "L5").is_dir()
    assert not (root / "L1").exists() and lines[-1] == "R38 r4 LIVE SELECTED INCOMPLETE 0/1: L5"
    print(
        "PASS r4h selected rows retain failed scratch and report redacted unit tails before teardown"
    )


def manager_readback(root):
    H = live.H
    host = H.Host(root, "a" * 32)
    log = host.run / "logs/probe1.out"
    log.parent.mkdir(parents=True)
    facts = {"env": {}, "limits": {"NOFILE": [1024, 524288], "AS": [-1, -1]}}
    expected = H.E(host, "probe1", ["probe"], facts, {}, root / "helper", "b" * 64)
    show = (
        "Type=exec\nRuntimeDirectory=r38-probe1-" + host.token + "\n"
        "ExitType=main\nKillMode=control-group\nSendSIGKILL=yes\n"
        "TimeoutStopUSec=30s\nRuntimeMaxUSec=2min\nRestart=no\nNice=10\nUMask=0077\n"
        f"WorkingDirectory={host.run}\n"
        "LimitCORE=0\nLimitCORESoft=0\nTasksMax=infinity\nOOMPolicy=stop\n"
        "UnsetEnvironment=SSH_AUTH_SOCK QT_ACCESSIBILITY ENV BASH_ENV "
        "GPG_AGENT_INFO LD_AUDIT GLIBC_TUNABLES LD_LIBRARY_PATH LD_PRELOAD\n"
        "LimitNOFILE=524288\nLimitNOFILESoft=1024\nLimitAS=infinity\nLimitASSoft=infinity\n"
        "StandardOutput=append\nStandardError=append\n"
        "RuntimeDirectoryMode=0700\nRuntimeDirectoryPreserve=no\n"
    )
    fields = H.expected_readback(expected["properties"])
    try:
        H.check_readback(fields, H.fields(show))
    except H.Refusal as error:
        assert str(error) == "incomplete unit property readback"
    else:
        raise AssertionError("71j omission control passed")

    native_fstat = os.fstat
    native_fcntl = H.fcntl.fcntl
    hooks = "a(sasbttttuii) 0\n" * 2
    with log.open("ab") as stream:

        def log_fd(fd):
            return stream.fileno() if fd in (1, 2) else fd

        with (
            patch.object(H, "systemctl", return_value=show) as manager,
            patch.object(H, "output", return_value=hooks) as bus,
            patch.object(H.os, "fstat", side_effect=lambda fd: native_fstat(log_fd(fd))),
            patch.object(
                H.fcntl, "fcntl", side_effect=lambda fd, how: native_fcntl(log_fd(fd), how)
            ),
        ):
            assert H.validate_properties(expected)["ExecStopPost"] == ""
            assert "--property=ExecStartPre" not in manager.call_args.args
            assert "--property=ExecStopPost" not in manager.call_args.args
            assert bus.call_args.args[0][-4:] == [
                "/org/freedesktop/systemd1/unit/r38_2dprobe1_2d" + host.token + "_2eservice",
                "org.freedesktop.systemd1.Service",
                "ExecStartPre",
                "ExecStopPost",
            ]
            for bad in ("", 'a(sasbttttuii) 1 "/bin/true"\na(sasbttttuii) 0\n'):
                bus.return_value = bad
                try:
                    H.validate_properties(expected)
                except H.Refusal as error:
                    assert str(error) == "unit hooks present or unreadable"
                else:
                    raise AssertionError("missing or nonempty typed hooks accepted")
            bus.return_value = hooks
            manager.return_value = show.replace("SSH_AUTH_SOCK ", "")
            try:
                H.validate_properties(expected)
            except H.Refusal as error:
                assert str(error) == "unit property mismatch: UnsetEnvironment"
            else:
                raise AssertionError("incomplete environment scrub accepted")
    inv = "1" * 32
    for rc, result, status in ((0, "success", "SUCCESS"), (1, "exit-code", "FAILURE")):
        output = (
            f"Running as unit: r38-fixture.service; invocation ID: {inv}\n"
            f"Finished with result: {result}\n"
            f"Main processes terminated with: code=exited, status={rc}/{status}\n"
            "Service runtime: 4ms\nCPU time consumed: 4ms\nMemory peak: 1.7M (swap: 0B)\n"
        )
        assert (
            H.final_record(output, rc, "r38-fixture.service", inv)
            == f"inv={inv} result={result} main=exited/{rc} rc={rc} end\n"
        )
    print(
        "PASS r4h systemd 257 readback, typed empty hooks, strict scrub and captured wait formats"
    )


def wait_without_invocation(root):
    H = live.H
    inv, other = "2" * 32, "3" * 32

    def held(step, header, claim, *, result="success", main="exited", status=0, rc=0):
        model = live.Live(root)
        host = model.fresh("wait")
        closed_token = H.digest((host.token + "/probe3").encode())[:32]
        words = [closed_token] if step == "probe3" else ["probe"]
        token = closed_token if step == "probe3" else host.token
        if step == "probe3":
            H.mark_closed(H.Host(host.work, token).closed)
        unit = H.unit_name(step, token)
        expected = {"unit": unit, "argv": ["/bin/true"], "properties": {}}
        args = H.digest(H.canonical(words))
        packed = json.dumps(
            {"args": args, "expected": H.digest(H.canonical(expected)), "words": words}
        )
        stdout = f"Running as unit: {unit}{header}\n"
        if result is not None:
            stdout += f"Finished with result: {result}\n"
        if main is not None:
            stdout += f"Main processes terminated with: code={main}, status={status}/fixture\n"

        def run(argv, *_args, **_kwargs):
            assert "--wait" in argv
            assert ("--collect" in argv) == (
                step in ("probe2", "probe3", "probe-containment", "probe-stop")
            )
            if claim is not None:
                assert H.unit_claim(host, step, words, claim, host.cgroup_name(step)) == (
                    step != "probe3"
                )
            return SimpleNamespace(stdout=stdout, returncode=rc)

        with (
            patch.object(H, "attach_expected", return_value=expected),
            patch.object(H, "command", side_effect=run) as launch,
            patch.object(H, "show", side_effect=AssertionError("queried the collected unit")),
        ):
            H.holder(host, step, packed)
            if claim is not None:
                try:
                    H.holder(host, step, packed)
                except H.Refusal as error:
                    assert str(error) == "work claim already occupied"
                else:
                    raise AssertionError("holder reused an old claim")
            launch.assert_called_once()
        return host, args, H.read(host.run / f"final.{step}")

    def refuses(check):
        try:
            check()
        except H.Refusal as error:
            assert str(error) == "U2"
        else:
            raise AssertionError("conflicting or absent invocation accepted")

    host, args, record = held("probe1", "", inv)
    H.U2(record, inv)
    assert record == f"inv={inv} result=success main=exited/0 rc=0 end\n"

    def probe1_gate(host, args, record):
        live.D.Job.validate_unit(
            SimpleNamespace(helper=host),
            {
                "claim": H.read(host.run / "claim.probe1"),
                "result": record,
                "probe_live": json.dumps({"InvocationID": inv, "Result": "success"}),
                "idle": True,
                "fp": "shared=equal step=valid\n",
            },
            "probe1",
            args,
        )

    probe1_gate(host, args, record)
    wrong_host, wrong_args, wrong_record = held("probe1", "", other)
    refuses(lambda: probe1_gate(wrong_host, wrong_args, wrong_record))
    assert held("probe1", f"; invocation ID: {other}", inv)[2] == "start-refused rc=0 end\n"
    assert held("probe1", f"; invocation ID: {inv}", None)[2] == "start-refused rc=0 end\n"
    assert held("probe1", "", None, rc=1)[2] == "start-refused rc=1 end\n"
    assert held("probe1", "", inv, result=None)[2] == "start-refused rc=0 end\n"
    assert held("probe1", "", inv, main=None)[2] == "start-refused rc=0 end\n"
    H.U2(held("probe3", "", inv)[2], inv)
    for step, result, signal, rc in (
        ("probe2", "timeout", 15, 1),
        ("probe-containment", "signal", 9, 1),
        ("probe-stop", "timeout", 15, 1),
    ):
        _, _, record = held(step, "", inv, result=result, main="killed", status=signal, rc=rc)
        H.U2(record, inv, result=result, main=f"killed/{signal}", rc_zero=rc == 0)
    print(
        "PASS r4i short wait bound to fresh claim; conflicting, stale and missing claims refuse; collect statuses preserved"
    )


def durability_without_tracer(root):
    fixture = live.Live(root)
    host = live.H.Host
    keys = {"key pathname": "absent", "signer ended": "yes", "writer ended": "yes"}
    with (
        patch.object(live.FixtureTransport, "install_H"),
        patch.object(host, "cgroups", return_value=[]),
        patch.object(host, "idle", return_value=True),
        patch.object(host, "key_fields", return_value=keys),
    ):
        assert fixture.L17_host()
        for mutant in (True, "old-receipt", "old-ledger"):
            assert fixture.L17_host(mutant) is False
    print("PASS r4h L17 real file operations and sync ordering; all three controls fail")


def stop_probe_contract(root):
    H, D = live.H, live.D
    inv, boot = "9" * 32, "b" * 16

    def attempt(control):
        with patch.object(live.FixtureTransport, "install_H"):
            fixture = live.Live(root).driver_fixture("stop", bootstrap=False)
        job, host = fixture.job, fixture.host
        job.boot = boot
        fixture.transport.login = {"uid": os.getuid()}
        args = H.digest(H.canonical([]))
        timepoint = [100]
        calls = []
        step = "probe-stop"
        unit = H.unit_name(step, fixture.token)
        claim = f"started {inv} {host.cgroup_name(step)} args={args}\n"

        def remote(verb, *_words, bound=50, **_kwargs):
            calls.append(verb)
            if verb == "probe-pids":
                return b"11:100 12:200\n"
            if verb == "probe-runtime-absent" and control == "runtime":
                raise H.Refusal("runtime did not disappear")
            if verb == "probe-pids-gone":
                return b"still running\n" if control == "survivor" else b"gone\n"
            if verb != "watch":
                return b""
            stopped = "stop" in calls
            if stopped and control == "late":
                timepoint[0] = 100 + H.STEPS[step]
            result, rc = ("success", 0) if control == "success" else ("timeout", 1)
            return H.canonical(
                {
                    "boot": boot,
                    "fp": "shared=equal step=valid\n",
                    "claim": claim,
                    "idle": stopped,
                    "result": f"inv={inv} result={result} main=killed/15 rc={rc} end\n"
                    if stopped
                    else None,
                }
            )

        def machine(*command):
            assert command == ("stop", "--no-block", unit)
            calls.append("stop")

        with (
            patch.object(job, "begin", return_value=args),
            patch.object(job, "machine", side_effect=machine),
            patch.object(job, "remote", side_effect=remote),
            patch.object(D.time, "monotonic", side_effect=lambda: timepoint[0]),
        ):
            expected = {
                "success": "U2",
                "survivor": "P2/P3 recorded processes remain",
                "runtime": "runtime did not disappear",
                "late": "bound",
            }.get(control)
            try:
                job.P3()
            except H.Refusal as error:
                assert str(error) == expected, (control, error)
            else:
                assert expected is None, f"stop accepted {control}"
                assert calls[-2:] == ["probe-runtime-absent", "probe-pids-gone"]

    for control in ("none", "success", "survivor", "runtime", "late"):
        attempt(control)
    print(
        "PASS r4j P3 accepts forced stop and refuses wrong outcome, surviving PID, leftover runtime and late completion"
    )


def missing_tools():
    err = io.StringIO()
    with redirect_stderr(err), patch.object(live.shutil, "which", return_value=None):
        try:
            live.check_tools(("busctl", "systemctl"))
        except SystemExit as error:
            assert error.code == 1
        else:
            raise AssertionError("missing tool accepted")
    assert err.getvalue().splitlines() == [
        "fixture preflight: missing executable busctl",
        "fixture preflight: missing executable systemctl",
    ]
    print("PASS r4h executable preflight reports one line per missing tool")


def unit_environments(root):
    fixture = live.Live(root)
    with patch.object(live.FixtureTransport, "install_H"):
        model = fixture.driver_fixture("unit-env")
    model.transport.login = {"env": {}, "limits": {}, "uid": os.getuid()}
    names = {"QT_ACCESSIBILITY", "GPG_AGENT_INFO", "SSH_AUTH_SOCK"}
    manager = {name: "fixture" for name in names}
    units = list(live.environment_units(model.host, model.transport))
    assert len(units) == 5
    for argv in units:
        first = argv.index("/usr/bin/env")
        (unset,) = [
            word.split("=", 2)[2]
            for word in argv[:first]
            if word.startswith("--property=UnsetEnvironment=")
        ]
        assert names <= set(unset.split())
        assert argv[first + 1] == "-i"
        probe = "import os,sys; print(sorted(set(sys.argv[1:]) & os.environ.keys()))"
        cmd = [sys.executable, "-I", "-B", "-c", probe, *sorted(names)]
        assignment_end = argv.index("/usr/bin/python3")
        result = subprocess.check_output(
            [*argv[first:assignment_end], *cmd], env=manager, timeout=10
        )
        assert result == b"[]\n"
    control = subprocess.check_output(cmd, env=manager, timeout=10)
    assert all(name.encode() in control for name in names)
    print(
        "PASS r4g five production unit descriptions unset manager extras and clear payload environment"
    )


def install_stage(root):
    fixture = live.Live(root)
    with patch.object(live.FixtureTransport, "install_H"):
        bootstrapped = fixture.driver_fixture("install")
    for host in (bootstrapped.host, fixture.fresh("install")):
        ident, _ = fixture.prep_install(host, "a" * 32, None)
        assert (host.run / "stage" / f"rel-{ident}" / "fixture").read_text() == "published fixture"
        try:
            fixture.prep_install(host, "b" * 32, None)
        except FileExistsError as error:
            assert error.filename == f"rel-{ident}"
        else:
            raise AssertionError("existing staged release accepted")
    print(
        "PASS r4g L17/L21 install fixture accepts bootstrapped parent and refuses an occupied release child"
    )


def verify_settlement(root):
    H = live.H
    fixture = live.Live(root)
    bind_local = live.FixtureTransport.local.__get__
    helper_calls = []

    def fixture_command(transport, argv, *args, **kwargs):
        words = list(map(str, argv))
        local = bind_local(transport)
        if words[0] == "/usr/bin/python3":
            # Run the actual helper installer with the fixture interpreter.
            assert words[5] == live.D.INSTALLER
            return local([sys.executable, *argv[1:]], *args, **kwargs)
        if words[0] == "env" and H.LOADER in words:
            # At the builder command boundary, substitute Linux's manager,
            # cgroups, login and boot observation. Keep the driver transport.
            loader = words.index(H.LOADER)
            path, digest, verb, work, token, *operands = words[loader + 1 :]
            assert Path(path) == transport.remote_helper
            assert H.digest(Path(path).read_bytes()) == digest == transport.hash
            helper_calls.append(verb)
            if verb == "login":
                return H.canonical({"uid": os.getuid(), "boot": H.boot()})
            host = H.Host(work, token)
            host.runtime = transport.work / "fixture-runtime"
            H.D1(host.runtime, existing=True)
            with redirect_stdout(io.StringIO()) as stdout:
                H.invoke(host, verb, operands)
            return stdout.getvalue().encode()
        # In particular, preflight goes to the actual shell with streamed stdin.
        return local(argv, *args, **kwargs)

    with (
        patch.object(live.FixtureTransport, "local", fixture_command),
        patch.object(H, "boot", return_value="b" * 16),
        patch.object(H.Host, "units", return_value={}),
        patch.object(H.Host, "jobs", return_value={}),
        patch.object(H.Host, "cgroups", return_value=[]),
        patch.object(H.Host, "empty", return_value=True),
    ):
        assert fixture.L21(), fixture.failures
        assert fixture.L21(True) is False
    assert helper_calls.count("build-receipt-check") == 1
    assert helper_calls.count("lock-release") >= 1
    print("PASS L21 offline: complete with real Bash; stamp, inventory and receipt refuse")


def token_cleanup(root):
    fixture = live.Live(root)
    token = "a" * 32
    name = live.H.unit_name("m-submit-probe1", token)
    stranger = live.H.unit_name("m-submit-probe1", "b" * 32)
    fixture.tokens.add(token)
    jobs = {"21": name, "22": stranger}
    units = {name: "activating", stranger: "active"}
    actions = []

    def manager(argv, _bound=30):
        operation, *arguments = argv[2:]
        output = ""
        if operation == "list-units":
            output = "".join(f"{unit} loaded {state} fixture\n" for unit, state in units.items())
        elif operation == "list-jobs":
            output = "".join(f"{job} {unit} start waiting\n" for job, unit in jobs.items())
        elif operation == "cancel":
            actions.append((operation, arguments))
            for job in arguments:
                jobs.pop(job)
        elif operation == "stop":
            actions.append((operation, arguments))
            for unit in arguments:
                units[unit] = "inactive"
        return SimpleNamespace(stdout=output, returncode=0)

    kernel = SimpleNamespace(cgroups=lambda: [], empty=lambda unit: units[unit] == "inactive")
    with (
        patch.object(fixture, "R", side_effect=manager),
        patch.object(live.H, "Host", return_value=kernel),
    ):
        fixture.cleanup()
    assert actions == [("cancel", ["21"]), ("stop", [name])]
    assert jobs == {"22": stranger} and units[stranger] == "active"
    print("PASS r4f row cleanup cancels its queued job and leaves foreign units and jobs alone")


if __name__ == "__main__":
    source = Path(sys.argv[1]).resolve()
    if sys.argv[2:] == ["--l21-only"]:
        with tempfile.TemporaryDirectory(prefix="release-l21-") as scratch:
            root = Path(scratch).resolve()
            kit = (
                source if (source / "REQUEST.env").is_file() else fixture_kit(source, root / "kit")
            )
            live = import_live(kit)
            verify_settlement(root)
        sys.exit(0)

    kit = source
    live = import_live(kit)
    live.PREFLIGHT.check()
    with tempfile.TemporaryDirectory(dir=source.parent, prefix="r4f-fixture-") as scratch:
        root = Path(scratch)
        commands = root / "commands"
        commands.mkdir()
        login_and_clients(commands)
        rows = root / "rows"
        rows.mkdir()
        repeated_rows(rows)
        failing_unit_logs(rows)
        repeat = root / "repeat"
        repeat.mkdir()
        selected_repetitions(repeat)
        token_cleanup(root)
        unit_environments(root)
        install_stage(root)
        verify_settlement(root)
        manager_readback(root)
        wait_without_invocation(root)
        durability_without_tracer(root)
        stop_probe_contract(root)
        missing_tools()
    with patch.object(os, "supports_dir_fd", set()):
        try:
            live.PREFLIGHT.check()
        except SystemExit as error:
            assert str(error).startswith("fixture preflight: Python needs os.mkfifo")
        else:
            raise AssertionError("missing Python feature accepted")
    print("PASS r4f missing dir_fd feature refuses in one line")
