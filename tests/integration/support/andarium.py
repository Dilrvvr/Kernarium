# SPDX-License-Identifier: GPL-2.0-or-later
"""Host side of an Android run in Andarium on a connected iOS device.

Andarium carries the Android guests that Kernarium used to run on a device
(Andarium/README.md#automation). A harness launches it through
tests/integration/support/ios_device.py with the settings ``settings_for``
builds: ``ANDARIUM_START`` starts the guest without Home, the runtime's own
``KERNARIUM_*`` settings size it, and a loopback forward publishes the
guest's adbd for ``iproxy``. The guest boots the system the application
carries, and nothing is written into the container. The module also reads
the console lines a run is judged by: the runtime's result, the thermal
state at the start and the end, and whether the ahead-of-time component was
entered (a run that asks for it with ``ANDARIUM_AOT=1`` and does not get it
fails, with the reason the emulator gave).

A device run keeps the phone silent: ``settings_for`` states
``ANDARIUM_HAPTICS=0``, so the application plays none of the guest's haptics
for that launch, and only a run that tests haptics (``haptics=True``, the
runners' ``--haptics``) leaves the person's own Haptics switch in charge.
"""

from __future__ import annotations

# Imported support must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

from collections.abc import Mapping
from dataclasses import dataclass
import pathlib
import plistlib  # noqa: E402
import re
from xml.parsers.expat import ExpatError  # noqa: E402

import aot_start
import ios_device
import slot_ports


BUNDLE_ID = "com.imxieyi.andarium"
# The guest's adbd listens here; the forward publishes it on the device.
GUEST_ADB_PORT = 5555
# The runtime's own lines keep their Kernarium prefix.
RUNTIME_RESULT = re.compile(r"Andarium: runtime returned (-?[0-9]+)")
THERMAL_STATE = re.compile(
    r"Andarium thermal state: phase=(start|change|finish) "
    r"state=(nominal|fair|serious|critical) uptime=([0-9]+(?:\.[0-9]+)?)"
)
ADB_AUTH_OFF_LINE = "Kernarium: ADB authorization is off for this launch"
# The translated libraries for a launch (Andarium/Andarium/Live/LaunchEnvironment.swift):
# they are always on, "0" keeps them out of the run and "1" changes no start but
# makes the runner insist that the run entered them; the launch states the
# release it boots and the emulator's selection stays `automatic`, which falls
# back to the engine, with the line aot_start reads, when the blob does not fit it.
AOT_SETTING = "ANDARIUM_AOT"
# The application reports losing and regaining focus, which a system alert
# (iOS asking for local network access) causes until a person answers it.
APPLICATION_ACTIVE_LINE = "Andarium: application active"
APPLICATION_INACTIVE_LINE = "Andarium: application inactive"
# Only the automation runtime reads the authorization setting, so its name in
# the Android runtime's binary identifies that build.
ADB_AUTH_SETTING = "KERNARIUM_ANDROID_ADB_AUTH"
AUTOMATION_SYMBOL = ADB_AUTH_SETTING.encode()
# "1", and nothing else, erases the test guest before its start
# (LaunchOverrides in Andarium/AndariumCore/Sources/AndariumCore/Launch.swift).
ERASE_SETTING = "ANDARIUM_ERASE"
ANDROID_RUNTIME_FRAMEWORKS = ("KRuntime_Android_6_18_4K",)
# Limits.runtimeMemoryRangeMiB caps requests at 1 TiB. The device may offer
# less, in which case Andarium refuses an explicit size above its ceiling.
MEMORY_MIB_RANGE = (1024, 1 << 20)
MEMORY_MIB_STEP = 64
START_MODES = ("normal", "recovery")
SETTING_NAME = re.compile(r"(?:KERNARIUM|ANDARIUM)_[A-Z0-9_]+")
# "0" runs the launch as if the person's Haptics switch were off; the
# application's own switch is the setting's absence.
HAPTICS_SETTING = "ANDARIUM_HAPTICS"
HAPTICS_OFF = "0"
# What tells a Debug build that the debugger attached to it serves the JIT's
# request: lldb would stop at the request and never serve it, so a Debug build
# asks only when this says "1" (a Release build asks unless it says "0").
JIT_DEBUGGER_SETTING = "ANDARIUM_JIT_DEBUGGER"
# The JIT policy a launch states: "1" requires the JIT and "0" keeps the
# gadgets. A launch that states none (any other value, such as "auto") meets
# the start question and the greyed Start of a person's launch.
JIT_SETTING = "ANDARIUM_JIT"
# The test guest a harness launch uses, under Library/TestGuests
# (Andarium/README.md#automation), and the names the application takes.
INSTANCE_SETTING = "ANDARIUM_GUEST_INSTANCE"
INSTANCE_NAME = re.compile(r"[A-Za-z0-9_-]{1,64}")
SLOT_PORT_VARIABLE = slot_ports.SLOT_PORT_VARIABLE

# A launch clears every inherited setting of either family, because one would
# select a different guest.
APPLICATION = ios_device.Application(
    BUNDLE_ID, ("KERNARIUM_", "ANDARIUM_"), RUNTIME_RESULT, "Andarium"
)


class AndariumError(ios_device.DeviceError):
    pass


def require_automation_app(app: pathlib.Path) -> None:
    """Refuse an application whose Android runtime asks for authorization."""
    for name in ANDROID_RUNTIME_FRAMEWORKS:
        binary = app / "Frameworks" / f"{name}.framework" / name
        if not binary.is_file():
            raise AndariumError(f"{app} carries no {name} runtime")
        if AUTOMATION_SYMBOL not in binary.read_bytes():
            raise AndariumError(
                f"{binary} is the release runtime; package the "
                "kernarium-ios-device-android-automation preset with "
                "Kernarium/scripts/package-ios-frameworks.sh "
                "--android-automation"
            )


def require_launched_identifier(app: pathlib.Path) -> None:
    """Refuse an application the run would not launch: one of another
    identifier installs beside the one the runner launches, and the run would
    measure that one."""
    try:
        with (app / "Info.plist").open("rb") as stream:
            identifier = plistlib.load(stream).get("CFBundleIdentifier")
    except (OSError, ValueError, ExpatError, AttributeError) as error:
        raise AndariumError(f"cannot read the Info.plist of {app}: {error}") from None
    if identifier != BUNDLE_ID:
        raise AndariumError(f"{app} is {identifier!r}, but the runner launches {BUNDLE_ID!r}")


def application_is_active(transcript: str) -> bool:
    """Whether the console's last word on focus is that it is active (or it
    has said nothing, as a launch that never lost focus does)."""
    return transcript.rfind(APPLICATION_INACTIVE_LINE) <= transcript.rfind(APPLICATION_ACTIVE_LINE)


def require_adb_authorization_off(transcript: str) -> None:
    """Refuse a run whose runtime waits for the USB debugging prompt."""
    if ADB_AUTH_OFF_LINE not in transcript:
        raise AndariumError(
            "the application did not report ADB authorization off; the "
            "installed build is the release runtime, whose first adb "
            "connection waits for a prompt nobody answers"
        )


def aot_asked(settings: Mapping[str, str]) -> bool | None:
    """Whether the launch asks for the translated libraries (True), for none
    (False) or leaves it to the application's own switch (None)."""
    return aot_start.asked(settings.get(AOT_SETTING))


def aot_record(
    settings: Mapping[str, str], transcript: str, final: bool = True, booted: str = ""
) -> dict[str, object]:
    """What a run asked of the ahead-of-time component and what the console
    says it got at each start (a restart is another start), so that every
    result records whether it was entered. `final` is for a console that will
    not grow: every start it shows then needs its own complete line. `booted`
    is the console as the run read it when the guest had booted: a boot after
    it is another start."""
    return aot_start.record(aot_asked(settings), transcript, final, booted)


def aot_problem(record: Mapping[str, object]) -> str | None:
    """The message of a run that asked for the translated libraries and did
    not enter them at every start: it measures nothing of what it asked to
    measure, so it fails. A run that asked for none, or left it to the
    application, is not judged by the line."""
    return aot_start.problem(record, f"{AOT_SETTING}=1")


def host_port_from_slot(environment: Mapping[str, str]) -> int:
    """The guest slot's first port, the one the adb forward uses."""
    value = environment.get(SLOT_PORT_VARIABLE)
    if value is None or not value.isdecimal():
        raise AndariumError(
            f"{SLOT_PORT_VARIABLE} is not set (the guest-slot wrapper "
            "exports it); run under the wrapper or pass --host-port"
        )
    return validate_port(int(value))


def validate_port(port: int) -> int:
    if not 1024 <= port <= 65535 - 100:
        raise AndariumError(f"not a usable port: {port}")
    return port


def host_forward(port: int) -> str:
    """The forward setting: the guest's adbd on the device's loopback."""
    return f"tcp:127.0.0.1:{validate_port(port)}-{GUEST_ADB_PORT}"


def launches_andarium(bundle_id: str, process_name: str) -> bool:
    """Whether a launch is Andarium's: it names Andarium's identifier, or what
    it launches is Andarium.app, which a copy signed under another identifier
    still is. The case of either name does not matter."""
    return (
        bundle_id.casefold() == BUNDLE_ID.casefold()
        or process_name.casefold() == APPLICATION.process_name.casefold()
    )


def require_test_instance(settings: Mapping[str, str], option: str) -> None:
    """Refuse a harness launch that names no test guest, ``option`` being how
    the caller's tool states a setting: such a launch opens the device's
    ordinary virtual machine."""
    if INSTANCE_NAME.fullmatch(settings.get(INSTANCE_SETTING, "")) is None:
        raise AndariumError(
            "a harness launch of Andarium uses a test guest, never the "
            f"ordinary virtual machine: give {option} {INSTANCE_SETTING}=NAME "
            "(1 to 64 letters, digits, - or _)"
        )


def settings_for(
    *,
    start: str = "normal",
    erase: bool = False,
    cpus: int,
    memory_mib: int,
    engine: str,
    host_port: int,
    disk_size_gib: int | None = None,
    haptics: bool = False,
    jit_debugger: bool = False,
    adb_authorized: bool = False,
    extra: Mapping[str, str] | None = None,
) -> dict[str, str]:
    """The application settings for one run, without the child prefix.

    ``jit_debugger`` says the run's debugger is the stand-in that serves the
    JIT's request: a Debug build then asks it (``JIT_DEBUGGER_SETTING``)
    unless the caller's own ``extra`` setting says otherwise.

    The runtime's authorization setting is off because nobody is at the
    screen to answer the prompt; ``host_forward`` keeps that on loopback.
    ``adb_authorized`` says the guest's data already trusts the adb server's
    key (the prompt was answered once with "Always allow"): the launch then
    states no authorization setting, which is how a release runtime, the only
    one a published package carries, is started. An erase would remove that
    trust, so the two are refused together.
    An automated run keeps the phone silent: the guest's haptics are off for
    it (``HAPTICS_SETTING``) unless ``haptics`` says the run tests them.
    """
    if start not in START_MODES:
        raise AndariumError(f"not a start mode: {start!r}")
    low, high = MEMORY_MIB_RANGE
    if not low <= memory_mib <= high or memory_mib % MEMORY_MIB_STEP:
        raise AndariumError(
            f"guest memory is {low} to {high} MiB in {MEMORY_MIB_STEP} MiB steps, not {memory_mib}"
        )
    if cpus < 1:
        raise AndariumError(f"not a vCPU count: {cpus}")
    settings = {
        "ANDARIUM_START": start,
        "KERNARIUM_VCPU_COUNT": str(cpus),
        "KERNARIUM_GUEST_MEMORY_MIB": str(memory_mib),
        "KERNARIUM_EXECUTION_ENGINE": engine,
        "KERNARIUM_HOST_FORWARD": host_forward(host_port),
    }
    if not adb_authorized:
        settings[ADB_AUTH_SETTING] = "0"
    if engine == "jit":
        # A device's engine is Andarium's JIT setting: the JIT where a debugger
        # prepared its memory and the gadgets otherwise, so the runtime's own
        # selection stays "auto".
        settings["KERNARIUM_EXECUTION_ENGINE"] = "auto"
        settings[JIT_SETTING] = "1"
    else:
        # Andarium turns the JIT on by itself when a debugger is attached, so a
        # run that measures the gadgets says so and keeps them whatever is
        # attached; the application tells an attached debugger to leave.
        settings[JIT_SETTING] = "0"
    if erase:
        settings[ERASE_SETTING] = "1"
    if disk_size_gib is not None:
        settings["KERNARIUM_ANDROID_DISK_SIZE_GIB"] = str(disk_size_gib)
    if not haptics:
        settings[HAPTICS_SETTING] = HAPTICS_OFF
    for name, value in (extra or {}).items():
        if SETTING_NAME.fullmatch(name) is None:
            raise AndariumError(f"not an application setting: {name!r}")
        if name == HAPTICS_SETTING:
            raise AndariumError(f"{name} is the runner's haptics option, not a setting")
        if name == ADB_AUTH_SETTING:
            raise AndariumError(f"{name} is the runner's authorized-adb option, not a setting")
        if name in settings:
            raise AndariumError(f"{name} is set by the runner's own options")
        settings[name] = value
    if adb_authorized and settings.get(ERASE_SETTING) == "1":
        raise AndariumError(
            f"--authorized-adb cannot erase the test guest (--erase or {ERASE_SETTING}=1): "
            "the erase removes the trust the run relies on"
        )
    if jit_debugger:
        settings.setdefault(JIT_DEBUGGER_SETTING, "1")
    return settings


def runtime_result(transcript: str) -> int | None:
    return ios_device.runtime_result(APPLICATION, transcript)


@dataclass(frozen=True)
class ThermalSample:
    phase: str
    state: str
    uptime_seconds: float


def thermal_samples(transcript: str) -> list[ThermalSample]:
    return [
        ThermalSample(phase, state, float(uptime))
        for phase, state, uptime in THERMAL_STATE.findall(transcript)
    ]


def thermal_record(transcript: str) -> dict[str, object]:
    """The thermal state at the start and the finish, and every change.

    A run without both is incomplete: its record says so rather than leaving
    a reader to infer a nominal device.
    """
    samples = thermal_samples(transcript)
    first = {}
    for sample in samples:
        first.setdefault(sample.phase, sample)

    def row(sample: ThermalSample | None) -> dict[str, object] | None:
        if sample is None:
            return None
        return {"state": sample.state, "uptime_seconds": sample.uptime_seconds}

    finishes = [sample for sample in samples if sample.phase == "finish"]
    return {
        "start": row(first.get("start")),
        "finish": row(finishes[-1] if finishes else None),
        "changes": [row(sample) for sample in samples if sample.phase == "change"],
        "complete": "start" in first and bool(finishes),
    }
