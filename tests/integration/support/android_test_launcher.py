# SPDX-License-Identifier: GPL-2.0-or-later
"""Start an Android test guest with the row as the launcher process's parent."""

import importlib.util
import os
import subprocess
import time
from collections.abc import Callable
from pathlib import Path

REPOSITORY = Path(__file__).resolve().parents[3]
# Reuse the Android launcher's instance and command builders as the other Android runners do.
SPEC = importlib.util.spec_from_file_location("boot_android", REPOSITORY / "tools/boot_android.py")
assert SPEC is not None and SPEC.loader is not None
boot_android = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(boot_android)

import guest  # noqa: E402
from launcher_sample import sample_launcher  # noqa: E402


def launch(
    arguments: list[str],
    log: Path,
    wait_booted: Callable[[float, subprocess.Popen], None],
    *,
    replacement_boot: bool = False,
) -> tuple[subprocess.Popen, boot_android.android_instance.Release]:
    guest.refuse_beside_stuck_exit()
    options = boot_android.parse_arguments(arguments)
    deadline = time.monotonic() + options.boot_timeout
    release = boot_android.release_path(options.release)
    identity = boot_android.android_instance.read_release(release)
    decision = boot_android.plan_start(options, identity, options.instance)
    emulator = boot_android.resolve_executable(options.emulator)
    boot_android.android_instance.apply(options.instance, identity, decision)
    command = boot_android.emulator_command(
        options,
        release,
        options.instance / boot_android.android_instance.DATA_DISK,
        emulator,
        boot_android.data_capacity(options, identity),
    )
    boot_android.ensure_loopback_port_available(options.adb_port)
    adb = boot_android.resolve_executable(options.adb, sdk_fallback=True)
    serial = f"127.0.0.1:{options.adb_port}"
    boot_android.disconnect_adb(adb, serial)
    with log.open("a") as stream:
        print(f"Instance {options.instance}: {decision.action}.", file=stream, flush=True)
        process = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=stream,
            stderr=subprocess.STDOUT,
            start_new_session=True,
            env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
        )
    try:
        try:
            adb_budget = max(0, min(options.adb_timeout, deadline - time.monotonic()))
            boot_android.wait_for_adb(adb, serial, process, adb_budget)
            wait_booted(max(0, deadline - time.monotonic()), process)
        except RuntimeError:
            if replacement_boot:
                sample_launcher(process, log.with_suffix(".sample.txt"))
            raise
        boot_android.android_instance.booted(options.instance, identity)
    except BaseException:
        try:
            boot_android.stop_guest(process)
        finally:
            boot_android.disconnect_adb(adb, serial)
        raise
    return process, identity


def stop(
    process: subprocess.Popen,
    instance: Path,
    identity: boot_android.android_instance.Release,
    adb: str,
    serial: str,
) -> None:
    try:
        boot_android.stop_guest(process)
    finally:
        boot_android.disconnect_adb(adb, serial)
    if process.returncode == 0:
        boot_android.android_instance.complete(instance, identity)
