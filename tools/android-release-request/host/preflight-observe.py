# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the sealed launch predicates and read-only admission checks."""

import io
import json
import os
import re
import secrets
import shutil
import tarfile
from pathlib import Path


def stage_members(stage):
    return [
        "SHA256SUMS",
        *[row.split("  ./", 1)[1] for row in (stage / "SHA256SUMS").read_text().splitlines()],
    ]


def planned_routes(driver, transport, stage):
    android = "android/lineage-24"
    old, new = (driver.PIN[key] for key in ("BASELINE_PRODUCER", "PRODUCER"))

    def git(*args):
        return driver.producer_source.git(transport.repo, *args).decode()

    prep = (stage / "u6b-prep.sh").read_text()
    (allowed,) = re.findall(r"^check_allowed='([^']+)'$", prep, re.M)
    changes = git(
        "diff",
        "--name-only",
        old,
        new,
        "--",
        android,
        "scripts/patch_series.py",
        "tools/rootfs/vulkan/patches",
    ).splitlines()
    driver.H.require(all(re.fullmatch(allowed, path) for path in changes), "incremental scope")

    def table(revision):
        data = git("show", f"{revision}:{android}/patches/projects.tsv")
        return {
            row[1]: row[2:] for line in data.splitlines() if (row := line.split("\t"))[0].isdigit()
        }

    before, after = table(old), table(new)
    plan = []
    for name, row in after.items():
        previous = before[name]
        # The frozen prep compares all fields except ordinal and final tree.
        driver.H.require(previous[:6] == row[:6] and previous[7:] == row[7:], "route identity")
        if previous[6] != row[6]:
            plan.append((row[2], previous[6], row[6]))
    return plan


def build_guard(stage):
    # Use the frozen production functions without sourcing its log setup.
    source = (stage / "u6b-common.sh").read_text()
    opening = "\nninja_in_tree() {\n"
    end = "\n# no_other_build, retried"
    _, marker, body = source.partition(opening)
    functions, closing, _ = body.partition(end)
    if not marker or not closing or "\nno_other_build_scan() {\n" not in functions:
        raise ValueError("sealed build guard shape differs")
    return (marker + functions + "\n").encode()


def archive_space(stage, members, location):
    size = 2 * tarfile.BLOCKSIZE
    # gettarinfo and tobuf mirror the headers of the real uncompressed upload.
    block = tarfile.BLOCKSIZE
    record = tarfile.RECORDSIZE
    with tarfile.TarFile(mode="w", fileobj=io.BytesIO()) as archive:
        for name in members:
            path = stage / name
            info = archive.gettarinfo(str(path), arcname=name)
            size += len(info.tobuf()) + ((info.size + block - 1) // block) * block
    return shutil.disk_usage(location).free >= ((size + record - 1) // record) * record


def run(driver, transport):
    root, H, bindings = driver.ROOT, driver.H, transport.bindings
    stage = root / "requests/build-stage"
    counts = {"preflight": [0, 0], "later": [0, 0]}
    token = secrets.token_hex(16)

    def row(group, name, ok):
        total = counts[group]
        if name != "builder-report":
            total[0] += 1
        total[1] += not ok
        print(f"{'PASS' if ok else 'REFUSE'} {group}-{name}", flush=True)
        return ok

    def check(group, name, predicate):
        try:
            passed = predicate() is not False
        except (*driver.ERRORS, AttributeError, IndexError):
            passed = False
        return row(group, name, passed)

    def later(name, predicate):
        return check("later", name, predicate)

    def ssh(argv, bound, data=None):
        return transport.ssh_command(argv, bound, data, None, None, None, observe=True)

    def helper(verb):
        return ssh(
            ["python3", "-I", "-B", "-", verb, transport.work, token], 65, transport.helper_bytes
        )

    def import_host(name):
        return driver.import_file(name.replace("-", "_"), root / "host" / f"{name}.py")

    def writable_directory(path):
        with H.directory(path):
            return os.access(path, os.W_OK | os.X_OK)

    def run_parent():
        location = driver.RUNS if driver.RUNS.exists() else driver.RUNS.parent
        if location == driver.RUNS:
            with H.directory(location) as fd:
                info = os.fstat(fd)
                if info.st_uid != os.getuid() or info.st_mode & 0o777 != 0o700:
                    return False
        return writable_directory(location)

    def ledger_ready():
        path = Path(bindings["GLOBAL_BUILD_LEDGER"])
        import_host("reserve-number").check_reservation(H.file_bytes(path), token)
        return os.access(path, os.W_OK)

    def key_layout():
        archive = import_host("key-archive")
        keys = Path(bindings["COORDINATOR_KEY_PARENT"]) / "lineage-24"
        with H.directory(keys.parent):
            archive.validate_members(archive.records(keys, metadata_only=True))

    def scratch_lock_shape():
        for name in (".r38-fence", ".r38-admission"):
            path = transport.A / name
            if H.path_state(path) != "absent":
                H.file_bytes(path)
                if not os.access(path, os.W_OK):
                    return False
        return True

    def stage_check(name):
        stage_seal = H.digest((stage / "SHA256SUMS").read_bytes())
        transport.local(
            ["bash", root / f"requests/u6-{name}.sh"],
            300,
            env={
                **transport.env,
                "CHECK_ONLY": "1",
                "STAGE_SHA256": stage_seal,
                "N": driver.PIN["BUILD_NUMBER"],
                "FLOOR": driver.PIN["USED_AND_RESERVED_FLOOR"],
                **({"TMPDIR": os.environ["TMPDIR"]} if "TMPDIR" in os.environ else {}),
            },
        )

    clean = later("operator-producer", transport.check_producer)
    later("release-day", driver.check_release_day)
    later("settled-predecessor", lambda: driver.check_previous_run(transport.A))
    later("mac-authority-writable", lambda: writable_directory(transport.A))
    later("mac-job-lock", lambda: H.path_state(Path(bindings["LOCAL_JOB_LOCK"])) == "absent")
    later("mac-fence-files", scratch_lock_shape)
    later("mac-run-parent", run_parent)
    later("number-inventory", ledger_ready)
    later(
        "certificate-inventory",
        lambda: import_host("key-archive").private_inventory(
            Path(bindings["SIGNING_CERTIFICATE_INVENTORY"])
        ),
    )
    later("key-layout-134-plus-2", key_layout)
    later("ssh-master", transport.check_connection)
    later("sealed-prep-inputs", lambda: stage_check("prep"))
    later("sealed-build-inputs", lambda: stage_check("build"))
    later(
        "sealed-kernel",
        lambda: (
            clean
            and transport.local(
                [
                    "python3",
                    "-B",
                    transport.repo / "kernel/common/artifacts/verify-kernel-artifact.py",
                    "--artifact",
                    stage / driver.PIN["KERNEL"],
                    "--common-root",
                    transport.repo / "kernel/common",
                    "--kernel-metadata",
                    transport.repo / "kernel/mainline-6.18/patches/metadata.env",
                    "--abi-metadata",
                    transport.repo / "kernel/common/abi/identity.env",
                ],
                90,
            )
            is not None
        ),
    )
    members = stage_members(stage)
    later("mac-upload-free-space", lambda: archive_space(stage, members, root.parent))
    later(
        "overlay-policy",
        lambda: (
            clean
            and transport.local(
                [
                    "python3",
                    "-B",
                    transport.repo / "android/lineage-24/tools/check-overlay-sepolicy.py",
                    "--overlay",
                    transport.repo / "android/lineage-24/overlay",
                ],
                60,
            )
            is not None
        ),
    )

    plan = None

    def transition():
        nonlocal plan
        plan = planned_routes(driver, transport, stage)

    later("incremental-transition", transition)

    def report():
        values = [
            *driver.baseline_preflight(bindings, "observe"),
            json.dumps(members),
            json.dumps(plan),
        ]
        payload = b"\n" + build_guard(stage) + (root / "host/preflight-later.sh").read_bytes()
        text = driver.builder_preflight(transport, values, ssh=ssh, extra=payload).decode("ascii")
        footers = []
        seen = set()
        for line in text.splitlines():
            if line in ("OBSERVE builder complete", "OBSERVE later complete"):
                footers.append(line)
                continue
            match = re.fullmatch(r"(PASS|REFUSE) (later-)?([a-z0-9-]+)", line)
            H.require(match and (match[2], match[3]) not in seen, "invalid observation output")
            seen.add((match[2], match[3]))
            row("later" if match[2] else "preflight", match[3], match[1] == "PASS")
        H.require(
            footers == ["OBSERVE builder complete", "OBSERVE later complete"],
            "incomplete observation output",
        )

    try:
        report()
    except (*driver.ERRORS, UnicodeError):
        row("preflight", "builder-report", False)
    check("preflight", "units-and-residue", lambda: helper("p10") == b"PASS P10\n")
    check(
        "preflight",
        "baseline-inventory",
        lambda: bool(driver.baseline_inventory(transport, ssh=ssh)),
    )
    later("manager-environment", lambda: helper("manager-env") == b"")
    failures = sum(refused for _, refused in counts.values())
    print(
        f"R38 PREFLIGHT OBSERVE {'REFUSE' if failures else 'PASS'} "
        f"preflight={counts['preflight'][0]} later={counts['later'][0]} refused={failures}",
        flush=True,
    )
    return int(bool(failures))
