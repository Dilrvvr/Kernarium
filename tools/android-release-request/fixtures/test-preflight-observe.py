# SPDX-License-Identifier: GPL-2.0-or-later
"""Read-only preflight and publication floor with synthetic files and transport."""

import io
import json
import os
import subprocess
import sys
import tempfile
from contextlib import redirect_stdout
from datetime import date
from importlib import import_module
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

KIT, REPO = map(Path, sys.argv[1:3])
sys.path.insert(0, str(KIT / "host"))
D = import_module("driver")
OBSERVER = D.import_file("observe_test", KIT / "host/preflight-observe.py")
INVENTORY = D.import_file("inventory_test", KIT / "host/inventory.py")


class AdmissionDate(date):
    @classmethod
    def today(cls):
        day = D.PIN["RELEASE_ID"][:8]
        return cls.fromisoformat(f"{day[:4]}-{day[4:6]}-{day[6:]}")


def complete_bindings(model, authority):
    return {
        **model.bindings,
        "REMOTE_ALIAS": "fixture",
        "REMOTE_WORK": str(model.work),
        "REMOTE_CONVERTER": str(model.work / "converter"),
        "LOCAL_JOB_LOCK": str(authority / "lock"),
        "GLOBAL_BUILD_LEDGER": str(authority / "numbers"),
        "COORDINATOR_KEY_PARENT": str(authority / "signing"),
        "SIGNING_CERTIFICATE_INVENTORY": str(authority / "inventory"),
    }


def write_settings(path, bindings):
    put(path, "".join(f"{name}='{value}'\n" for name, value in bindings.items()))


def put(path, data, mode=0o600):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(data)
    path.chmod(mode)


def executable(path, text):
    put(path, "#!/bin/sh\n" + text, 0o700)


def prepare(root):
    work, tree, producer, sync, sdk, home, tools = (
        root / part for part in ("work", "aosp", "producer", "sync", "sdk", "login", "bin")
    )
    for path in (work, tree, producer, sync, sdk, home, tools, producer / ".git"):
        path.mkdir()
    base = D.PIN["BASELINE_PRODUCER"]
    rule = D.producer_source.git(REPO, "show", f"{base}:tools/android_instance.py")
    (tools / "rule").write_bytes(rule)
    executable(tools / "getent", 'printf "builder:x:5:5::%s:/bin/bash\\n" "$FIXTURE_LOGIN"\n')
    executable(
        tools / "git",
        'case "$3" in\n'
        'show) cat "$FIXTURE_RULE";;\n'
        'rev-parse) case "$4" in --absolute-git-dir) printf "%s/.git\\n" "$2";; '
        'HEAD) printf "%s\\n" "$FIXTURE_HEAD";; *) printf "%s\\n" "$FIXTURE_ROUTE";; esac;;\n'
        'status) printf "%s" "${FIXTURE_DIRTY:-}";;\n*) exit 3;; esac\n',
    )
    executable(
        tools / "df",
        """case "$1" in
-Pk) printf 'Filesystem 1024-blocks Used Available Capacity Mounted on\\nfs 900000000 0 800000000 1%% /\\n';;
-BG) printf 'Avail\\n800G\\n';;
*) exit 3;;
esac
""",
    )
    executable(tools / "repo", "exit 0\n")
    executable(tools / "ps", 'printf "%s" "${FIXTURE_BUILD:-}"\n')
    for tool in ("verify-aosp-patches", "verify-mesa-venus-source", "verify-accessibility-source"):
        put(producer / f"android/lineage-24/tools/{tool}.py", "raise SystemExit(0)\n")
    put(sync / "sync.done", "rc=0\n")
    put(work / "u6-prep.done", "rc=0\n")
    put(work / "u6-build.done", "rc=0\n")
    put(work / "u6-build.number", "74\n")
    put(work / "stamp-prepared", f"producer={base}\n")
    put(work / "prep-out/heads.txt", "fixture\n")
    for phase in ("check", "pin", "mesa", "access", "preflight", "apply", "port"):
        put(work / f"stamp-{phase}", "ok\n")
    put(tree / "out-andarium-user/.lineage24-build-variant", "user\n")
    put(
        tree / "out-andarium-user/.u6-lane-output",
        "u6b-build.sh output: delete the whole directory to start clean\n",
    )
    put(tree / ".repo/project.list", "fixture\n")
    put(tree / "build/envsetup.sh", "exit 88\n")
    put(sdk / "SDKSettings.json", "{}\n")
    for relative in (
        "prebuilts/clang/host/linux-x86/clang-r596125/bin/clang",
        "prebuilts/clang/host/linux-x86/clang-r596125/bin/ld.lld",
        "prebuilts/jdk/jdk21/linux-x86/bin/java",
    ):
        executable(tree / relative, "printf 'fixture version\\n'\n")
    baseline = work / f"rel-{D.PIN['BASELINE_ID']}"
    candidate = baseline / "releases" / f"lineage24-mainline6.18-4k-{D.PIN['BASELINE_ID']}"
    put(
        candidate / "release-manifest.json",
        json.dumps(
            {
                "release_id": D.PIN["BASELINE_ID"],
                "android": {"build_number": 74},
                "acceptance": "accepted",
            }
        ),
    )
    put(baseline / "release.sha256", "fixture\n")
    put(baseline / "publish-receipt", "fixture\n")
    for where, name, number in (
        (work, "old-a", 2026110817),
        (home / "u6-build-work", "old-b", 2026110822),
    ):
        put(
            where / f"rel-{name}/releases/fixture/release-manifest.json",
            json.dumps({"android": {"build_number": number}}),
        )
    env = {
        **os.environ,
        "PATH": str(tools) + os.pathsep + os.environ["PATH"],
        "FIXTURE_LOGIN": str(home),
        "FIXTURE_RULE": str(tools / "rule"),
        "FIXTURE_HEAD": base,
    }
    bindings = {
        "REMOTE_TREE": str(tree),
        "REMOTE_PRODUCER": str(producer),
        "REMOTE_SYNC": str(sync),
        "REMOTE_SDK": str(sdk),
    }
    return SimpleNamespace(env=env, work=work, bindings=bindings, repo=REPO, home=home)


def run_shell(model, mode, *, payload=None):
    values = D.baseline_preflight(model.bindings, mode)
    values[0] = D.H.digest((model.work / "stamp-prepared").read_bytes())
    argv = [
        "bash",
        "-s",
        "--",
        model.work,
        model.bindings["REMOTE_TREE"],
        model.bindings["REMOTE_PRODUCER"],
        model.bindings["REMOTE_SYNC"],
        *values,
    ]
    source = (KIT / "host/preflight.sh").read_bytes()
    return subprocess.run(
        argv,
        input=source if payload is None else payload,
        env=model.env,
        capture_output=True,
        timeout=30,
    )


def floor(model):
    source = (KIT / "host/preflight.sh").read_bytes()
    old = source.replace(
        b"if module.build_order(number) > module.build_order(75):", b"if number > 75:"
    )
    assert old != source
    baseline = run_shell(model, "launch")
    assert baseline.returncode == 0, baseline
    result = run_shell(model, "launch", payload=old)
    assert (
        result.returncode == 1 and result.stdout == b"preflight-refused check=publication-floor\n"
    )
    target = model.home / "u6-build-work/rel-old-b/releases/fixture/release-manifest.json"
    for record, accepted in (
        ('{"android":{"build_number":2026110800}}', True),
        ('{"android":{"build_number":2026110899}}', True),
        ('{"android":{"build_number":"2026110822"}}', False),
        ('{"android":{"build_number":"75"}}', False),
        ('{"android":{"build_number":75}}', True),
        ('{"android":{"build_number":76}}', False),
        ('{"android":{"build_number":2026110799}}', False),
        ('{"android":{"build_number":2026110900}}', False),
        ('{"android":{"build_number":75.0}}', False),
        ('{"android":{"build_number":true}}', False),
        ('{"android":{"build_number":"75.0"}}', False),
        ('{"android":{"build_number":" 75"}}', False),
        ('{"android":{"build_number":0}}', False),
        ('{"android":{"build_number":null}}', False),
        ('{"android":{"build_number":75,"build_number":64}}', False),
        ('{"android":{}}', False),
        ("not JSON", False),
    ):
        put(target, record)
        result = run_shell(model, "launch")
        assert (result.returncode == 0) == accepted, (record, result)
        if not accepted:
            assert result.stdout == b"preflight-refused check=publication-floor\n", result
    target.unlink()
    assert run_shell(model, "launch").stdout == b"preflight-refused check=publication-floor\n"
    put(target, '{"android":{"build_number":2026110822}}')
    print(
        "PASS r4l publication floor: both retired values, exact boundaries, malformed and current numbers; old check refuses"
    )


def observe(root, model):
    authority = root / "operator"
    authority.mkdir()
    model.A = authority
    model.helper_bytes = (KIT / "requests/unit-kit/unit.py").read_bytes()
    model.check_producer = model.check_connection = lambda: None
    model.local = lambda *_args, **_kwargs: b""
    bits = {
        "LOCAL_JOB_LOCK": authority / "lock",
        "GLOBAL_BUILD_LEDGER": authority / "numbers",
        "COORDINATOR_KEY_PARENT": authority / "signing",
        "SIGNING_CERTIFICATE_INVENTORY": authority / "inventory",
    }
    model.bindings.update({name: str(path) for name, path in bits.items()})
    model.bindings = complete_bindings(model, authority)
    settings = root / "observe-settings"
    write_settings(settings, model.bindings)
    seal = "e" * 64

    def transport(repo, bindings, digest):
        assert repo == str(REPO) and bindings == model.bindings and digest == seal
        return model

    put(bits["GLOBAL_BUILD_LEDGER"], "64\n75\n")
    put(
        bits["SIGNING_CERTIFICATE_INVENTORY"],
        f"{INVENTORY.TRUST}\ncert {'1' * 64}\npayload {'2' * 64}\n",
    )
    keys = bits["COORDINATOR_KEY_PARENT"] / "lineage-24"
    key_module = D.import_file("key_fixture", KIT / "host/key-archive.py")
    for name, (linked, value) in key_module.dummy("observation").items():
        if linked:
            (keys / name).symlink_to(value)
        else:
            put(keys / name, "fixture content must not be opened")
    keys.chmod(0o700)
    stages = KIT / "requests/build-stage"
    plan = OBSERVER.planned_routes(D, model, stages)
    assert all(old != new for _, old, new in plan)
    # Fixture git reports the planned old tree per project checkout.
    route_map = {path: old for path, old, _ in plan}
    executable(
        root / "bin/git",
        (root / "bin/git")
        .read_text()
        .removeprefix("#!/bin/sh\n")
        .replace(
            '*) printf "%s\\n" "$FIXTURE_ROUTE";;',
            '*) case "$2" in\n'
            + "".join(f'*/{path}) printf "%s\\n" "{old}";;\n' for path, old in route_map.items())
            + "*) exit 4;; esac;;",
        ),
    )
    observed = []

    def ssh(argv, bound, data, run, stream, mac_bound, *, observe=False):
        assert observe and run is stream is None
        words = list(map(str, argv))
        if words[0] == "python3" and "-" in words and len(words) >= 7:
            assert data == model.helper_bytes
            observed.append(words[4])
            return b"PASS P10\n" if words[4] == "p10" else b""
        result = subprocess.run(
            words, input=data, env=model.env, capture_output=True, timeout=min(bound, 30)
        )
        if result.returncode:
            raise D.H.Refusal("fixture command refused")
        return result.stdout

    model.ssh_command = ssh

    def snapshot():
        return {
            str(p.relative_to(root)): (p.lstat().st_mode, p.lstat().st_mtime_ns)
            for p in root.rglob("*")
        }

    def run():
        before = snapshot()
        original = os.open
        regular = {path.name for path in keys.iterdir() if not path.is_symlink()}

        def open_checked(path, *args, **kwargs):
            assert not (kwargs.get("dir_fd") is not None and os.fspath(path) in regular)
            return original(path, *args, **kwargs)

        with (
            patch.object(D, "RUNS", root / "kit.runs"),
            patch.object(D.datetime, "date", AdmissionDate),
            patch.dict(
                D.PIN,
                BASELINE_STAMP_SHA256=D.H.digest((model.work / "stamp-prepared").read_bytes()),
            ),
            patch.object(os, "open", open_checked),
            patch.object(D, "Transport", side_effect=transport),
            redirect_stdout(io.StringIO()) as output,
        ):
            rc = D.main(["preflight-observe", str(REPO), str(settings), seal])
        assert snapshot() == before
        return rc, output.getvalue().splitlines()

    rc, lines = run()
    assert rc == 0, lines
    for name in (
        "preflight-publication-floor",
        "preflight-units-and-residue",
        "preflight-baseline-inventory",
        "later-number-inventory",
        "later-key-layout-134-plus-2",
        "later-build-free-space",
    ):
        assert f"PASS {name}" in lines, lines
    total = lines[-1]
    put(model.work / "u6-build.number", "65\n")
    put(bits["GLOBAL_BUILD_LEDGER"], "75\n76\n")
    bits["LOCAL_JOB_LOCK"].mkdir()
    (root / "r36-proof-work").mkdir()
    (root / "r36-proof-work/request-abandoned").symlink_to("absent")
    (Path(model.bindings["REMOTE_SDK"]) / "SDKSettings.json").unlink()
    model.env["FIXTURE_BUILD"] = "another soong_ui process\n"
    rc, lines = run()
    assert rc == 1, lines
    for name in (
        "preflight-prior-build-number",
        "preflight-old-requests",
        "later-number-inventory",
        "later-mac-job-lock",
        "later-other-build",
        "later-sdk-settings",
    ):
        assert f"REFUSE {name}" in lines, lines
    assert "PASS preflight-baseline-inventory" in lines
    candidate = Path(model.bindings["REMOTE_PRODUCER"])
    model.env["FIXTURE_DIRTY"] = " M verifier"
    for tool in ("verify-aosp-patches", "verify-mesa-venus-source", "verify-accessibility-source"):
        # Running a verifier from the dirty checkout would mutate fixture state.
        put(
            candidate / f"android/lineage-24/tools/{tool}.py",
            f"from pathlib import Path\nPath({str(root / 'untrusted-ran')!r}).touch()\n",
        )
    rc, lines = run()
    assert rc == 1, lines
    for name in (
        "preflight-prior-producer-clean",
        "preflight-prepared-aosp",
        "preflight-prepared-mesa",
        "later-existing-accessibility",
    ):
        assert f"REFUSE {name}" in lines, lines
    assert observed == ["p10", "manager-env"] * 3
    print(total)
    print(
        "PASS r4l observation reports all rows, skips dirty checkout code and leaves both roots unchanged"
    )


def release_preflights(root, model):
    """Real CLI, admission, transport, Bash and receipt checks on a local fixture."""
    H = D.H
    authority, runs = root / "authority", root / "runs"
    H.D1(authority)
    H.D1(runs)
    settings = root / "settings"
    bindings = complete_bindings(model, authority)
    write_settings(settings, bindings)
    put(authority / "numbers", "75\n")
    seal = "e" * 64
    # Exercise the actual SSH argument construction and command-result parser
    # without any network connection. Allow only these fixture operations.
    put(
        root / "bin/ssh",
        f"#!{sys.executable}\n"
        "import os, shlex, sys\n"
        "args = sys.argv[1:]\n"
        "if args == ['-O', 'check', 'fixture']:\n"
        "    sys.exit(0)\n"
        "assert args[-2] == 'fixture'\n"
        "words = shlex.split(args[-1])\n"
        "assert words[:2] == ['timeout', '-k']\n"
        "assert words[4] in ('env', 'python3', '/usr/bin/python3')\n"
        "os.execvp(words[0], words)\n",
        0o700,
    )
    transport_type = D.Transport
    transport = transport_type(REPO, bindings, seal)
    transport.login = {"uid": os.getuid()}
    transport.env.update(
        {
            key: value
            for key, value in model.env.items()
            if key == "PATH" or key.startswith("FIXTURE_")
        }
    )
    startup = root / "would-run-on-shell-start"
    put(startup, "exit 86\n")
    transport.env["BASH_ENV"] = str(startup)
    reads = []

    def remote(token, action, *words, **_kwargs):
        reads.append(action)
        if action == "p10":
            return b"PASS P10\n"
        assert action == "build-receipt-check"
        H.build_receipt_check(H.Host(model.work, token), *words)
        return b""

    real_popen = subprocess.Popen
    admitted = []

    def spawn(argv, *args, **kwargs):
        if len(argv) > 4 and argv[4] == "--driver":
            token = argv[-2]
            admitted.append(token)
            run = runs / token
            D.state_write(run, {**D.state_read(run), "sub": "driver"})
            return None
        return real_popen(argv, *args, **kwargs)

    def bind_fixture(repo, supplied, digest):
        assert (repo, supplied, digest) == (str(REPO), bindings, seal)
        return transport

    def start(*arguments):
        with (
            patch.object(D, "Transport", side_effect=bind_fixture),
            patch.object(transport, "check_producer"),
            patch.object(D.subprocess, "Popen", spawn),
            redirect_stdout(io.StringIO()),
        ):
            assert D.main(["start", *arguments, str(REPO), str(settings), seal]) == 0
        run = runs / admitted[-1]
        return D.Job(transport, run, D.token_read(run))

    stamp = model.work / "stamp-prepared"
    with (
        patch.object(D, "RUNS", runs),
        patch.object(transport, "remote", remote),
        patch.dict(D.PIN, BASELINE_STAMP_SHA256=H.digest(stamp.read_bytes())),
    ):
        with patch.object(D.datetime, "date", AdmissionDate):
            publisher = start()
        assert transport.remote_helper.read_bytes() == transport.helper_bytes
        publisher.PREFLIGHT()
        assert b"release-manifest.json" in (publisher.r / "baseline-before").read_bytes()
        assert reads == ["p10"]
        values = D.baseline_preflight(bindings, "observe")
        report = D.builder_preflight(
            transport,
            values,
            ssh=lambda argv, bound, data: transport.ssh_command(
                argv, bound, data, None, None, None, observe=True
            ),
        )
        assert b"PASS publication-floor\n" in report
        assert report.endswith(b"OBSERVE builder complete\n")

        # Model a finished publication settled before a verify-only start.
        completed = {
            **D.state_read(publisher.r),
            "state": "HELD",
            "sub": "terminal",
            "at": "INSTALL",
            "at-sub": "driver",
            "reason": "interrupted",
            "kp": "not-needed",
        }
        D.state_write(publisher.r, completed)
        H.D2(publisher.r / "settled", b"fixture settlement\n")
        transport.env["FIXTURE_HEAD"] = D.PIN["PRODUCER"]
        put(stamp, f"producer={D.PIN['PRODUCER']}\n")
        put(model.work / "u6-build.number", "76\n")
        put(Path(publisher.target), "fixture target files\n")
        published = model.work / f"rel-{D.PIN['RELEASE_ID']}"
        receipt = H.publication(publisher.T, publisher.id)
        put(published / "publish-receipt", receipt.decode())
        put(published / "release.sha256", "fixture release digests\n")
        build = H.build_receipt(publisher.helper, publisher.target)
        publisher.helper.parents()
        H.D2(publisher.helper.state / "build-receipt", build)
        publisher.fact("producer", D.PIN["PRODUCER"])
        publisher.fact("stamp-prepared", "sha256=" + H.digest(stamp.read_bytes()))
        publisher.fact("build-receipt", H.digest(build))
        with patch.object(D, "check_release_day", side_effect=AssertionError("verify day check")):
            verification = start("--verify", publisher.T)
        H.lock_acquire(verification.helper, verification.id)
        verification.PREFLIGHT()
        assert reads == ["p10", "p10", "build-receipt-check"]

        def refused(label):
            try:
                verification.PREFLIGHT()
            except H.Refusal as error:
                assert str(error) == label, error
                return str(error)
            raise AssertionError(f"accepted invalid {label}")

        # Change one verify-specific publication predicate at a time.
        parked = root / "parked-fixture-publication"
        published.rename(parked)
        refused("preflight-published-directory")
        published.symlink_to(parked)
        refused("preflight-published-directory-unlinked")
        published.unlink()
        parked.rename(published)
        record = published / "publish-receipt"
        digests = published / "release.sha256"
        record.unlink()
        refused("preflight-published-receipt")
        record.symlink_to(digests.name)
        refused("preflight-published-receipt-unlinked")
        record.unlink()
        put(record, receipt.decode())
        digests.unlink()
        refused("preflight-published-digests")
        put(digests, "fixture release digests\n")
        put(record, H.publication("f" * 32, publisher.id).decode())
        detail = refused("preflight-published-receipt-identity")
        with redirect_stdout(io.StringIO()):
            verification.HELD("fail", early=True, detail=detail)
        assert "Failed check: preflight-published-receipt-identity" in H.read(
            verification.r / "held.txt"
        )
        assert reads == ["p10", "p10", "build-receipt-check"]
        assert H.read(authority / "numbers") == "75\n"
    print("PASS r4m real Bash launch and verify preflight through CLI, admission and transport")
    print(
        "PASS r4m six invalid publication predicates refuse before units and preserve the HELD diagnostic"
    )


def main():
    with tempfile.TemporaryDirectory(dir=KIT.parent, prefix="preflight-observe-") as scratch:
        root = Path(scratch)
        model = prepare(root)
        floor(model)
        observe(root, model)
        release_root = root / "release-modes"
        H = D.H
        H.D1(release_root)
        release_preflights(release_root, prepare(release_root))


if __name__ == "__main__":
    main()
