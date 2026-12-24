#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make and accept the recording of an Android release's graphics pipelines.

    record.py build --work DIR              the tooling emulator with the recorder
    record.py record --work DIR --out FILE  boot, walk, write the recording
    record.py accept FILE                   replay it, install it, describe it
    record.py verify                        replay the accepted recording

tools/graphics-recording/README.md describes the steps.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
for _tools in (HERE, ROOT / "tools", ROOT / "kernel/common/artifacts"):
    if str(_tools) not in sys.path:
        sys.path.insert(0, str(_tools))
import contract_checks  # noqa: E402
import recording_contract  # noqa: E402
import walk  # noqa: E402

PATCH = HERE / "virglrenderer-recorder.patch"
SERIES = "dependencies/patches/virglrenderer/series.tsv"
PATCH_NAME = "tooling-graphics-recorder.patch"
RECORD_VARIABLE = "UML_GRAPHICS_RECORDING"
EMULATOR_TARGET = "uml-darwin-android17"
REPLAY_TARGET = "uml-pipeline-replay"
PRODUCT_PRESET = "macos-android17"
# What the clone borrows from this checkout's build folder; none is written.
SHARED_BUILD = (
    "dependencies",
    "cpm-cache",
    "dependency-cache",
    "gpu-tools-venv",
    "kernel",
    "kernel-cache",
)
# The lines the host's GPU stack writes when it lost work to a fault.
GPU_FAULT_LINES = ("Discarded (victim", "retired the Metal command queue")


class RecordError(Exception):
    pass


def note(text: str) -> None:
    print(f"{time.strftime('%H:%M:%S')} {text}", flush=True)


def run(command: list, **options) -> None:
    note("run " + " ".join(str(part) for part in command))
    subprocess.run([str(part) for part in command], check=True, **options)


def output(command: list) -> str:
    return subprocess.run(
        [str(part) for part in command], check=True, capture_output=True, text=True
    ).stdout.strip()


# --- the tooling build -------------------------------------------------------


def series_with_recorder(series: str, tree: str) -> str:
    """The series with the recorder as its last patch and the tree it then makes."""
    lines = series.splitlines()
    trees = [index for index, line in enumerate(lines) if line.startswith("tree\t")]
    if len(trees) != 1:
        raise RecordError(f"{SERIES} does not name one tree")
    lines[trees[0]] = f"tree\t{tree}"
    lines.append(f"patch\t{PATCH_NAME}")
    return "\n".join(lines) + "\n"


def build(work: Path, fetch: bool, jobs: int | None) -> Path:
    """The tooling prefix and emulator below `work`, from this checkout's commit.

    The prefix is built from a clone whose virglrenderer series ends with the
    recorder, so no product build accepts it."""
    clone, sources = work / "tree", work / "sources"
    for path in (clone, sources):
        if path.exists():
            raise RecordError(f"{path} exists: give an empty work folder")
    work.mkdir(parents=True, exist_ok=True)
    revision = output(["git", "-C", ROOT, "rev-parse", "HEAD"])
    run(["git", "clone", "--quiet", "--shared", "--no-checkout", ROOT, clone])
    run(["git", "-C", clone, "checkout", "--quiet", "--detach", revision])
    (clone / ".build").mkdir()
    for name in SHARED_BUILD:
        shared = ROOT / ".build" / name
        if shared.exists():
            (clone / ".build" / name).symlink_to(shared.resolve())
    run(
        [
            clone / "dependencies/prepare.sh",
            "--product",
            "apple-gpu-vulkan-experiment",
            "--root",
            sources,
            "--cache",
            (ROOT / ".build/dependency-cache").resolve(),
            *([] if fetch else ["--no-fetch"]),
        ]
    )
    virglrenderer = sources / "virglrenderer"
    run(
        [
            "git",
            "-C",
            virglrenderer,
            "-c",
            "user.name=tooling",
            "-c",
            "user.email=tooling@localhost",
            "-c",
            "commit.gpgsign=false",
            "am",
            "--quiet",
            PATCH,
        ]
    )
    tree = output(["git", "-C", virglrenderer, "rev-parse", "HEAD^{tree}"])
    series = clone / SERIES
    shutil.copyfile(PATCH, series.with_name(PATCH_NAME))
    series.write_text(series_with_recorder(series.read_text(), tree))
    prefix, emulator = work / "prefix", work / "emulator"
    run(
        [
            clone / "dependencies/build-apple-gpu.sh",
            "--platform",
            "macos",
            "--source-root",
            sources,
            "--prefix",
            prefix,
            "--work-root",
            work / "build-prefix",
            *(["--jobs", jobs] if jobs else []),
        ]
    )
    run(
        [
            "cmake",
            "--preset",
            PRODUCT_PRESET,
            "-B",
            emulator,
            f"-DUML_APPLE_GPU_DEPENDENCY_PREFIX={prefix}",
        ],
        cwd=clone,
    )
    run(
        [
            "cmake",
            "--build",
            emulator,
            "--target",
            EMULATOR_TARGET,
            *(["--parallel", jobs] if jobs else []),
        ]
    )
    return emulator / "bin" / EMULATOR_TARGET


# --- the recording -----------------------------------------------------------


def record(
    work: Path, out: Path, emulator: Path, release: Path | None, adb_name: str, port: int
) -> recording_contract.Recording:
    """Boots the release on the tooling emulator with a fresh instance, runs the
    walk and writes the recording to `out`."""
    import boot_android

    raw = work / "raw.jsonl"
    log = work / "emulator.log"
    instance = work / "instance"
    work.mkdir(parents=True, exist_ok=True)
    raw.unlink(missing_ok=True)
    shutil.rmtree(instance, ignore_errors=True)
    cache = work / "mesa-cache"
    shutil.rmtree(cache, ignore_errors=True)
    options = boot_android.parse_arguments(
        [
            *(["--release", str(release)] if release else []),
            "--emulator",
            str(emulator),
            "--instance",
            str(instance),
            "--adb",
            adb_name,
            "--adb-port",
            str(port),
            "--cpus",
            "4",
            "--memory",
            "4G",
            "--display",
            "offscreen",
            "--width",
            str(walk.WIDTH),
            "--height",
            str(walk.HEIGHT),
            "--audio-output",
            "null",
            "--engine",
            "jit",
        ]
    )
    release = boot_android.release_path(options.release)
    manifest = json.loads((release / "release-manifest.json").read_text())
    release_id = manifest["release_id"]
    identity = boot_android.android_instance.read_release(release)
    decision = boot_android.plan_start(options, identity, instance)
    adb = boot_android.resolve_executable(options.adb, sdk_fallback=True)
    emulator = boot_android.resolve_executable(options.emulator)
    boot_android.android_instance.apply(instance, identity, decision)
    command = boot_android.emulator_command(
        options,
        release,
        instance / boot_android.android_instance.DATA_DISK,
        emulator,
        boot_android.data_capacity(options, identity),
    )
    serial = f"127.0.0.1:{options.adb_port}"
    boot_android.ensure_loopback_port_available(options.adb_port)
    boot_android.disconnect_adb(adb, serial)
    boot_android.refuse_beside_stuck_exit()
    boot_android.install_shutdown_handlers()
    environment = {
        **os.environ,
        RECORD_VARIABLE: str(raw),
        "MESA_SHADER_CACHE_DIR": str(cache),
    }
    note(f"boot {release_id} with {emulator}")
    with log.open("wb") as stream:
        guest = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=stream,
            stderr=subprocess.STDOUT,
            env=environment,
            start_new_session=True,
        )
    note(f"emulator pid {guest.pid}")
    try:
        boot_android.wait_for_adb(adb, serial, guest, options.adb_timeout)
        if not boot_android.wait_for_boot_completed(adb, serial, guest, options.boot_timeout):
            raise RecordError(f"the guest did not boot: see {log}")
        boot_android.android_instance.booted(instance, identity)
        boot_android.provision_guest(adb, serial)
        walk.walk(walk.Guest(adb, serial, work / "pictures", note))
    finally:
        boot_android.stop_guest(guest)
        boot_android.disconnect_adb(adb, serial)
    faults = [
        line
        for line in log.read_text(errors="replace").splitlines()
        if any(mark in line for mark in GPU_FAULT_LINES)
    ]
    if faults:
        raise RecordError(f"the host's GPU faulted while recording: {faults[0]}")
    if not raw.is_file() or not raw.stat().st_size:
        raise RecordError("nothing was recorded: is --emulator the tooling build?")
    data = recording_contract.canonical(raw.read_bytes(), release_id)
    write_atomically(out, data)
    shutil.rmtree(instance, ignore_errors=True)
    shutil.rmtree(cache, ignore_errors=True)
    return recording_contract.read(data)


def write_atomically(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    handle, name = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    with os.fdopen(handle, "wb") as stream:
        stream.write(data)
    os.chmod(name, 0o644)
    os.replace(name, path)


# --- accepting ---------------------------------------------------------------


def product_replay_tool() -> Path:
    """The replay built against the product's GPU prefix."""
    run(["cmake", "--preset", PRODUCT_PRESET], cwd=ROOT)
    run(["cmake", "--build", "--preset", PRODUCT_PRESET, "--target", REPLAY_TARGET], cwd=ROOT)
    return ROOT / ".build/presets" / PRODUCT_PRESET / "bin" / REPLAY_TARGET


def replay(tool: Path, file: Path, recording: recording_contract.Recording) -> str:
    """Replays the file on this host with an empty shader cache; every pipeline
    must be made."""
    with tempfile.TemporaryDirectory() as cache:
        result = subprocess.run(
            [str(tool), str(file), recording.release_id],
            capture_output=True,
            text=True,
            errors="replace",
            timeout=600,
            check=False,
            env={**os.environ, "MESA_SHADER_CACHE_DIR": cache},
        )
    wanted = (
        f"pipelines {recording.pipelines} replayed {recording.pipelines} failed 0 unused lines 0"
    )
    if result.returncode != 0 or wanted not in result.stdout.splitlines():
        detail = (result.stdout + result.stderr).strip().splitlines()[-5:]
        raise RecordError("the replay did not make every pipeline:\n" + "\n".join(detail))
    return wanted


def accept(file: Path, tool: Path | None, install_root: Path, descriptor: Path) -> None:
    data = file.read_bytes()
    recording = recording_contract.read(data)
    if recording.walk != recording_contract.WALK:
        raise RecordError(f"the recording is of walk {recording.walk}: record it again")
    note(replay(tool or product_replay_tool(), file, recording))
    installed = recording_contract.installed_path(install_root, recording.release_id)
    write_atomically(installed, data)
    digest = recording_contract.sha256_of(data)
    write_atomically(
        descriptor,
        recording_contract.descriptor_text(recording.release_id, digest).encode("utf-8"),
    )
    note(f"accepted {recording.release_id}: {recording.pipelines} pipelines, sha256 {digest}")
    note(f"installed {installed}")


def verify(file: Path | None, tool: Path | None, install_root: Path, descriptor: Path) -> None:
    """The accepted recording still replays on this host, for a new driver set."""
    accepted = recording_contract.descriptor_of(contract_checks.parse_assignments(descriptor))
    file = file or recording_contract.installed_path(install_root, accepted.release_id)
    data = file.read_bytes()
    if recording_contract.sha256_of(data) != accepted.sha256:
        raise RecordError(f"{file} is not the accepted recording")
    note(replay(tool or product_replay_tool(), file, recording_contract.read(data)))


def parser() -> argparse.ArgumentParser:
    top = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = top.add_subparsers(dest="command", required=True)
    one = commands.add_parser("build", help="build the tooling emulator with the recorder")
    one.add_argument("--work", type=Path, required=True)
    one.add_argument("--no-fetch", action="store_true", help="use only cached dependency commits")
    one.add_argument("--jobs", type=int)
    one = commands.add_parser("record", help="boot, walk and write a release's recording")
    one.add_argument("--work", type=Path, required=True)
    one.add_argument("--out", type=Path, required=True)
    one.add_argument("--emulator", type=Path, help="default: the one `build` made below --work")
    one.add_argument("--release", type=Path, help="default: the accepted release")
    one.add_argument("--adb", default="adb")
    one.add_argument("--adb-port", type=int, default=5555)
    for name, text in (("accept", "replay, install and describe a recording"),
                       ("verify", "replay the accepted recording")):  # fmt: skip
        one = commands.add_parser(name, help=text)
        if name == "accept":
            one.add_argument("file", type=Path)
        else:
            one.add_argument("--file", type=Path)
        one.add_argument("--replay-tool", type=Path, help=f"default: build {REPLAY_TARGET}")
        one.add_argument("--install-root", type=Path, default=ROOT)
        one.add_argument("--descriptor", type=Path, default=ROOT / recording_contract.DESCRIPTOR)
    return top


def main(argv: list[str] | None = None) -> int:
    options = parser().parse_args(argv)
    try:
        if options.command == "build":
            emulator = build(options.work.resolve(), not options.no_fetch, options.jobs)
            note(f"built {emulator}")
        elif options.command == "record":
            work = options.work.resolve()
            recording = record(
                work,
                options.out.resolve(),
                options.emulator or work / "emulator/bin" / EMULATOR_TARGET,
                options.release,
                options.adb,
                options.adb_port,
            )
            note(f"recorded {recording.pipelines} pipelines, {recording.sources} sources")
        elif options.command == "accept":
            accept(
                options.file.resolve(),
                options.replay_tool,
                options.install_root.resolve(),
                options.descriptor.resolve(),
            )
        else:
            verify(
                options.file,
                options.replay_tool,
                options.install_root.resolve(),
                options.descriptor.resolve(),
            )
    except Exception as error:  # noqa: BLE001 - every failure is one line and status 1
        print(f"record.py: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
