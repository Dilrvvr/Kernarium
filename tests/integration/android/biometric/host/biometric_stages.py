# SPDX-License-Identifier: GPL-2.0-or-later
"""The stages of the biometric runner: the proof rows of the first image, each on its own and each with its control.

A stage is a function of the session and of a `Checks` list. It reads what the guest, the probe application and the
responder say, records one check for each thing it judges, and returns. A check is a pass, a failure, or blocked (the
live trial could not be made: no sensor in the SKU, no responder, no baseline, a page that did not render). A stage
passes only when no check failed or blocked and at least one control check passed: a pass without a working control
proves nothing. The runner prints one `STAGE <name> PASS|FAIL|BLOCKED <detail>` line for each and the control it was
paired with.

Interface driving (Settings' enrolment pages, the PIN entries) is by `uiautomator dump` and `input` in English; a page
that cannot be driven is a failure that names the page, never a pass.
"""

from __future__ import annotations

import contextlib
import pathlib
import re
import shlex
import subprocess
import sys
import time
from collections.abc import Callable
from dataclasses import dataclass, field

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import biometric_guest as guests  # noqa: E402
import biometric_parsers as parsers  # noqa: E402
import host_probe  # noqa: E402

PASS, FAIL, BLOCKED = "PASS", "FAIL", "BLOCKED"

SETTINGS = parsers.SETTINGS_PACKAGE
FINGERPRINT_ENROLL = "android.settings.FINGERPRINT_ENROLL"
FINGERPRINT_PAGE = f"{SETTINGS}/{SETTINGS}.Settings$FingerprintSettingsActivity"
#: The pages' buttons the driver may tap, in English. Cancel, Skip and No thanks are never tapped by the driver.
ENROL_NEXT = (
    "I agree",
    "Agree",
    "Next",
    "More",
    "Scroll down",
    "Start",
    "Continue",
    "Get started",
    "Yes, I'm in",
)
#: BiometricService's log line for an error that the sensor gave a prompt: error 2 is UNABLE_TO_PROCESS.
UNABLE_TO_PROCESS_ANSWER = re.compile(
    r"BiometricService: handleOnError\(\) sensorId: \d+, cookie: \d+, error: 2,"
)
#: libbinder's refusal of a call from the system's stability context to a vendor-stability binder.
STABILITY_REFUSAL = re.compile(
    r"Cannot do a user transaction on a vendor stability binder \(kernarium\.fingerprint\.IFingerprintTokens\)"
)
ENROL_DONE = ("Done", "Finish")
ENROL_CANCEL = ("Cancel", "Stop", "Exit", "Stop setup")
#: BiometricManager.canAuthenticate results.
BIOMETRIC_SUCCESS = 0
BIOMETRIC_ERROR_NONE_ENROLLED = 11
BIOMETRIC_ERROR_NO_HARDWARE = 12
#: BiometricPrompt's own errors: no scan can be processed (2), the sensor is locked out (7, 9) or none is enrolled (11).
BIOMETRIC_ERROR_UNABLE_TO_PROCESS = 2
BIOMETRIC_ERROR_LOCKOUT = 7
BIOMETRIC_ERROR_LOCKOUT_PERMANENT = 9
SCAN_SECONDS = 90
DRIVE_SECONDS = 240
CANCEL_SECONDS = 20
#: The one line the note file of the probe's storage holds, from keys-make on.
NOTE_LINE = "andarium-biometric-note-v1"
#: The lines of the platform and the sensor that name the feature; the product's other components carry the product's own
#: names (kernarium_net_setup, kernarium_sms) and are no part of what a sensor can change.
FINGERPRINT_LINES = re.compile(r"fingerprint|biometric", re.I)


# ---- Checks and results.


@dataclass
class Check:
    name: str
    status: str
    detail: str
    control: bool = False


@dataclass
class Checks:
    """What a stage judged, its timings in seconds and the facts it leaves for the result file."""

    items: list[Check] = field(default_factory=list)
    timings: dict[str, float] = field(default_factory=dict)
    facts: dict = field(default_factory=dict)
    need_control: bool = True

    def ok(self, name: str, detail: str = "", control: bool = False) -> None:
        self.items.append(Check(name, PASS, detail, control))

    def fail(self, name: str, detail: str = "", control: bool = False) -> None:
        self.items.append(Check(name, FAIL, detail, control))

    def block(self, name: str, detail: str = "", control: bool = False) -> None:
        self.items.append(Check(name, BLOCKED, detail, control))

    def expect(
        self, name: str, condition: bool, good: str = "", bad: str = "", control: bool = False
    ) -> bool:
        (self.ok if condition else self.fail)(name, good if condition else bad, control)
        return condition

    def timing(self, label: str, seconds: float) -> None:
        self.timings[label] = round(seconds, 3)

    def verdict(self) -> tuple[str, str]:
        failed = [item for item in self.items if item.status == FAIL]
        blocked = [item for item in self.items if item.status == BLOCKED]
        controls = [item for item in self.items if item.control and item.status == PASS]
        if failed:
            return FAIL, "; ".join(f"{item.name}: {item.detail}" for item in failed[:6])
        if blocked:
            return BLOCKED, "; ".join(f"{item.name}: {item.detail}" for item in blocked[:6])
        if self.need_control and not controls:
            return BLOCKED, "no control check ran, so the passes prove nothing"
        shown = "; ".join(
            f"{item.name}" + (f" ({item.detail})" if item.detail else "") for item in self.items[:8]
        )
        more = f"; and {len(self.items) - 8} more" if len(self.items) > 8 else ""
        return PASS, f"{len(self.items)} checks: {shown}{more}"

    def control_text(self) -> str:
        controls = [item for item in self.items if item.control]
        if not controls:
            return "none ran"
        return ", ".join(f"{item.name}={item.status}" for item in controls)


@dataclass(frozen=True)
class Stage:
    name: str
    function: Callable[[guests.Session, Checks], None]
    #: The control the stage is paired with, in words (the control checks it records say how each went).
    control: str


# ---- What several stages need.


def seconds_text(value: float) -> str:
    return f"{value:.1f} s"


def ensure_pin(session: guests.Session) -> bool:
    """The credential is the run's PIN: True when this call set it, False when it already was."""
    guest = session.g
    pin = session.options.pin
    set_now = False
    if not parsers.parse_lock_verify(guest.try_shell(f"locksettings verify --old {pin}")):
        output = guest.try_shell(f"locksettings set-pin {pin}")
        if not parsers.parse_set_pin(output):
            raise parsers.Failure(
                f"the PIN could not be set: {output.strip()[-200:] or 'no output'}"
            )
        set_now = True
    if secure_user_id(guest) == 0:
        # GateKeeper has no secure user id for a credential, and no key that needs the lock screen can then be made (the
        # file it keeps was lost with a guest that was stopped, not shut down): the PIN is set again to make a new one.
        cleared = locksettings(guest, "clear", old=pin)
        output = guest.try_shell(f"locksettings set-pin {pin}")
        if not (parsers.parse_clear_pin(cleared) and parsers.parse_set_pin(output)):
            raise parsers.Failure(
                f"the PIN has no secure user id and could not be set again: {output.strip()[-200:]}"
            )
        set_now = True
    return set_now


def secure_user_id(guest: guests.Guest) -> int | None:
    """GateKeeper's secure user id of user 0 as LockSettings reports it (None when the dump does not show it)."""
    return parsers.parse_secure_user_id(guest.try_shell("dumpsys lock_settings"))


def ensure_unlocked(session: guests.Session) -> None:
    guest = session.g
    state = guest.keyguard()
    if state is not None and state.showing:
        guest.unlock_with_pin(session.options.pin, attempts=3)


def reauthenticate(session: guests.Session) -> None:
    """A fresh PIN unlock, so that a timed PIN-bound key is inside its window, and the probe in front again. The
    responder holds every scan meanwhile (the keyguard asks for one when the screen goes off and a match would
    open it), and its scenario is restored after."""
    guest = session.g
    responder = session.responder
    before = responder.current if responder is not None else None
    if responder is not None:
        responder.scenario(default="hold")
    guest.lock()
    guest.unlock_with_pin(session.options.pin, attempts=3)
    if responder is not None and before is not None:
        responder.scenario(default=before[0], queue=before[1])
    guest.foreground_probe()


def prepare(
    session: guests.Session, *, sensor: bool, connect: bool = True, sku: str | None = None
) -> None:
    """The guest booted with the run's SKU (or `sku`), the PIN set and the screen unlocked, the probe in front; with
    `sensor`, the SKU has a sensor and the responder is connected (a Blocked when not)."""
    options = session.options
    target = sku or options.sku
    if sensor and target not in guests.SENSOR_SKUS:
        raise guests.Blocked(f"the SKU {target} has no sensor (use biometric or haptics_biometric)")
    session.ensure(target, connect=connect and sensor)
    ensure_pin(session)
    ensure_unlocked(session)
    session.g.foreground_probe()


def make_keys(
    guest: guests.Guest, checks: Checks, keys: list[tuple[str, str, str, int]], prefix: str
) -> None:
    for alias, algo, auth, seconds in keys:
        result = guest.make_key(alias, algo, auth, seconds)
        outcome = result.get("outcome")
        checks.expect(
            f"{prefix}{alias}-key",
            outcome in ("created", "exists"),
            f"{outcome}",
            f"the key was not made: {parsers.key_outcome(result)} {result.get('message', '')}",
        )


def key_line(result: dict) -> str:
    """One word for the result, and for a failure what the platform said of its cause."""
    line = parsers.key_outcome(result)
    cause = result.get("causeMessage")
    return f"{line} ({cause})" if cause and result.get("outcome") == "failed" else line


def enumeration(availability: dict) -> bool | None:
    """Whether the platform counts an enrolled fingerprint: BiometricManager first, FingerprintManager next, None when
    neither says."""
    code = availability.get("canStrong")
    if code == BIOMETRIC_SUCCESS:
        return True
    if code == BIOMETRIC_ERROR_NONE_ENROLLED:
        return False
    enrolled = availability.get("hasEnrolledFingerprints")
    return enrolled if isinstance(enrolled, bool) else None


def enrolled(session: guests.Session) -> bool | None:
    return enumeration(session.g.availability())


def drive_settings(
    session: guests.Session,
    until: Callable[[], bool],
    seconds: float,
    label: str,
    words: tuple[str, ...] = ENROL_NEXT,
    items: tuple[str, ...] = (),
) -> None:
    """Taps Settings' buttons (and types the PIN where Settings asks for it) until `until` is true; a Failure that
    names what was tapped and what showed when it is not true in time. When no button of `words` shows, a list entry
    that matches one of the regular expressions `items` is tapped."""
    guest = session.g
    deadline = time.monotonic() + seconds
    typed = 0.0
    tapped: list[str] = []
    packages: list[str] = []
    shown: list[str] = []
    while time.monotonic() < deadline:
        guest.alive()
        if until():
            return
        try:
            nodes = guest.ui()
        except parsers.Failure:
            time.sleep(2)
            continue
        packages = parsers.window_packages(nodes)
        shown = [node.text[:40] for node in nodes if node.text and node.package == SETTINGS][:6]
        if parsers.pin_entry(nodes) is not None:
            if time.monotonic() - typed > 8:
                guest.shell(f"input text {session.options.pin}")
                guest.key("KEYCODE_ENTER")
                typed = time.monotonic()
                tapped.append("(PIN)")
        else:
            buttons = parsers.find_words(nodes, words, SETTINGS)
            if not buttons and items:
                buttons = parsers.find_matching(nodes, items, SETTINGS)
            if buttons:
                x, y = buttons[0].center
                guest.tap(x, y)
                tapped.append(buttons[0].text)
        time.sleep(2)
    raise parsers.Failure(
        f"{label} was not reached in {seconds:.0f} s (tapped {', '.join(tapped[-8:]) or 'nothing'}; "
        f"windows {', '.join(packages) or 'none'}; texts {' | '.join(shown) or 'none'})"
    )


def start_enrolment(session: guests.Session) -> None:
    guest = session.g
    # A Settings task that an earlier run left keeps its old enrolling page and the intent only resumes it.
    guest.try_shell("am force-stop com.android.settings")
    guest.go_home()
    opened = guest.adb_run("shell", f"am start -a {FINGERPRINT_ENROLL}")
    refusal = parsers.start_refusal(opened.stdout)
    if opened.returncode != 0 or refusal:
        raise parsers.Failure(
            f"the enrolment intent was not started: {refusal or opened.returncode}"
        )


def enrol_once(session: guests.Session, checks: Checks) -> None:
    """One full enrolment through Settings against a responder that matches: the ENROL request, its tag, the done page.
    Settings' find-sensor page starts an ENROL of its own and cancels it on the first progress, and the enrolling page
    then starts the one that counts: the first is held until that cancel, so a match cannot commit the only template
    before the real enrolment."""
    responder = session.r
    guest = session.g
    responder.scenario(default="match", queue=["hold"])
    mark = responder.mark()
    start_enrolment(session)
    drive_settings(
        session,
        lambda: bool(responder.events(mark, "answer", result="match", with_tag=True)),
        DRIVE_SECONDS,
        "the enrolment's matching answer",
    )
    if not finish_enrolment(guest):
        checks.facts.setdefault("notes", []).append(
            "the done page was not found: Settings was left by Home"
        )
    guest.go_home()
    guest.foreground_probe()


def finish_enrolment(guest: guests.Guest, seconds: float = 45) -> bool:
    """Taps the done page's button until Settings' window is gone; whether it was."""
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        guest.alive()
        try:
            nodes = guest.ui()
        except parsers.Failure:
            time.sleep(2)
            continue
        if not any(node.package == SETTINGS for node in nodes):
            return True
        buttons = parsers.find_words(nodes, ENROL_DONE, SETTINGS)
        if buttons:
            guest.tap(*buttons[0].center)
        time.sleep(2)
    return False


def ensure_enrolled(session: guests.Session, checks: Checks) -> None:
    state = enrolled(session)
    if state is None:
        raise parsers.Failure("the platform's enumeration of fingerprints is unreadable")
    if not state:
        enrol_once(session, checks)
        if not enrolled(session):
            raise parsers.Failure(
                "the enrolment completed in Settings but the platform enumerates none"
            )


def pin_verify(session: guests.Session) -> bool | None:
    return parsers.parse_lock_verify(
        session.g.try_shell(f"locksettings verify --old {session.options.pin}")
    )


def plain_key_roundtrip(guest: guests.Guest, alias: str) -> dict:
    """A plain AES key sealing and opening the known plaintext: the control of every key claim."""
    guest.make_key(alias, "aes", "none")
    sealed = guest.use_key(alias, "encrypt", store=True)
    if not parsers.key_worked(sealed):
        return sealed
    return guest.use_key(alias, "decrypt")


# ---- boot-time


def stage_boot_time(session: guests.Session, checks: Checks) -> None:
    options = session.options
    # A fresh instance has no credential and so no lock screen to time: the PIN is set on a boot of its own.
    session.boot(options.sku, connect=False, probe=False, name="boot-time-setup")
    ensure_pin(session)
    records = [
        session.boot(
            options.sku, connect=False, keyguard=True, probe=False, name=f"boot-time-{number}"
        )
        for number in range(1, options.boots + 1)
    ]
    values: list[float] = []
    for number, record in enumerate(records, start=1):
        checks.timing(f"boot {number} adb", record.adb_seconds)
        checks.timing(f"boot {number} boot_completed", record.boot_completed_seconds)
        if record.keyguard_seconds is None:
            checks.block(f"boot {number} keyguard", "; ".join(record.notes) or "no reading")
            continue
        checks.timing(f"boot {number} keyguard", record.keyguard_seconds)
        values.append(record.keyguard_seconds)
        checks.expect(
            f"boot {number} cap",
            record.keyguard_seconds <= options.keyguard_cap,
            f"keyguard {seconds_text(record.keyguard_seconds)} of {options.keyguard_cap:.0f} s",
            f"keyguard after {seconds_text(record.keyguard_seconds)}, past the cap of {options.keyguard_cap:.0f} s",
        )
    if values:
        mean = sum(values) / len(values)
        checks.facts["keyguard_seconds"] = {
            "min": round(min(values), 1),
            "mean": round(mean, 1),
            "max": round(max(values), 1),
            "boots": len(values),
        }
        checks.timing("keyguard mean", mean)
        baseline = options.baseline_keyguard_seconds
        if baseline is None:
            checks.block(
                "against-baseline", "no baseline given (--baseline-keyguard-seconds)", control=True
            )
        else:
            limit = baseline + options.keyguard_margin
            checks.expect(
                "against-baseline",
                mean <= limit,
                f"mean {seconds_text(mean)} within baseline {seconds_text(baseline)} + {options.keyguard_margin:.0f} s",
                f"mean {seconds_text(mean)} is past baseline {seconds_text(baseline)} + {options.keyguard_margin:.0f} s",
                control=True,
            )


# ---- pin


def stage_pin(session: guests.Session, checks: Checks) -> None:
    options = session.options
    session.boot(options.sku, connect=False, keyguard=True)
    guest = session.g
    checks.expect(
        "host-absent",
        not session.connected,
        "no responder is connected",
        "a responder is connected",
    )
    set_now = ensure_pin(session)
    checks.ok("pin-set", "set by this run" if set_now else "already the run's PIN")
    checks.expect(
        "pin-verified",
        pin_verify(session) is True,
        "locksettings verifies it",
        "locksettings does not verify the PIN",
    )
    refused = parsers.parse_lock_verify(guest.try_shell("locksettings verify --old 000000"))
    checks.expect(
        "wrong-pin-refused",
        refused is False,
        "a wrong PIN is refused",
        f"a wrong PIN gave {refused}",
        control=True,
    )
    guest.lock()
    state = guest.keyguard()
    checks.expect(
        "keyguard-shows",
        state is not None and state.showing,
        "the keyguard shows after the screen cycle",
        "no keyguard",
    )
    if state is not None and state.secure is not None:
        checks.expect(
            "keyguard-secure", state.secure, "the keyguard is secure", "the keyguard is not secure"
        )
    garbled = False
    try:
        seconds = guest.unlock_with_pin(options.pin)
    except parsers.Failure:
        # A bouncer that is still animating on a busy host drops typed keys, and GateKeeper then refuses what was
        # typed; the typing is repeated, and the first one is not a measurement.
        garbled = True
        seconds = guest.unlock_with_pin(options.pin, attempts=3)
    checks.facts["pin_first_typing_garbled"] = garbled
    if not garbled:
        checks.timing("pin unlock", seconds)
    state = guest.keyguard()
    checks.expect(
        "pin-unlocks",
        state is not None and not state.showing,
        f"the PIN unlocks in {seconds_text(seconds)} (host absent)"
        if not garbled
        else "the PIN unlocks the keyguard (host absent; the first typing was garbled by a busy host and repeated)",
        "the keyguard still shows after the PIN",
        control=True,
    )


# ---- keys-make and keys-check


def original_keys(timed: int) -> list[tuple[str, str, str, int]]:
    return [
        ("orig-plain", "aes", "none", 0),
        ("orig-pin-timed-aes", "aes", "credential", timed),
        ("orig-pin-timed-ec", "ec", "credential", timed),
        ("orig-pin-peruse-aes", "aes", "credential", 0),
    ]


def stage_keys_make(session: guests.Session, checks: Checks) -> None:
    options = session.options
    prepare(session, sensor=False)
    guest = session.g
    make_keys(guest, checks, original_keys(options.timed_seconds), "")
    plain = guest.use_key("orig-plain", "encrypt", store=True)
    checks.expect("orig-plain-sealed", parsers.key_worked(plain), key_line(plain), key_line(plain))
    reauthenticate(session)
    for alias, op in (("orig-pin-timed-aes", "encrypt"), ("orig-pin-timed-ec", "sign")):
        result = guest.use_key(alias, op, store=True)
        checks.expect(
            f"{alias}-{op}",
            parsers.key_worked(result),
            key_line(result),
            f"after the PIN unlock: {key_line(result)}",
        )
    outcome = guest.prompt("orig-pin-peruse-aes", "encrypt", "both", store=True, pin=options.pin)
    assert isinstance(outcome, guests.PromptOutcome)
    crypto = outcome.crypto or {}
    checks.expect(
        "orig-pin-peruse-aes-encrypt",
        outcome.outcome == "succeeded" and parsers.key_worked(crypto),
        f"prompt {outcome.outcome}, {key_line(crypto)}",
        f"prompt {outcome.outcome}, {key_line(crypto) if crypto else 'no crypto result'}, events {outcome.kinds()}",
    )
    guest.write_note(NOTE_LINE)
    note = guest.read_note()
    checks.expect(
        "note-written",
        note == NOTE_LINE,
        "the note file holds its line",
        f"the note file reads {note!r}",
    )
    # The control: a key made now on this build answers the same way (the original keys' own claim is that of an older
    # build, so a failure of the original keys is told from a broken keystore by this).
    control = plain_key_roundtrip(guest, "ctl-plain")
    checks.expect(
        "fresh-key-control",
        parsers.key_worked(control),
        "a fresh plain key seals and opens",
        key_line(control),
        control=True,
    )


def check_originals(session: guests.Session, checks: Checks, label: str) -> None:
    """The note, the PIN and every original key, in the state the guest is in now (`label` names it in each check)."""
    options = session.options
    guest = session.g

    def named(text: str) -> str:
        return f"{label} {text}"

    note = guest.read_note()
    checks.expect(
        named("note"),
        note == NOTE_LINE,
        "the note file holds its line",
        f"the note file reads {note!r}",
    )
    checks.expect(
        named("pin-verified"),
        pin_verify(session) is True,
        "locksettings verifies the original PIN",
        "locksettings does not verify the original PIN",
    )
    listed = guest.list_keys([alias for alias, *_ in original_keys(options.timed_seconds)])
    for alias, _algo, auth, seconds in original_keys(options.timed_seconds):
        item = listed.get(alias, {})
        present = bool(item.get("present"))
        wants_auth = auth != "none"
        checks.expect(
            named(f"{alias}-present"),
            present
            and item.get("authRequired") is wants_auth
            and (seconds == 0 or item.get("validitySeconds") == seconds),
            f"present, auth {item.get('authRequired')}, validity {item.get('validitySeconds')} s",
            f"missing or changed: {item}",
        )
    plain = guest.use_key("orig-plain", "decrypt")
    checks.expect(
        named("orig-plain-answer"),
        parsers.key_worked(plain),
        "the known plaintext",
        key_line(plain),
    )
    reauthenticate(session)
    timed = guest.use_key("orig-pin-timed-aes", "decrypt")
    checks.expect(
        named("orig-pin-timed-aes-answer"),
        parsers.key_worked(timed),
        "the known plaintext after a PIN unlock",
        key_line(timed),
    )
    verified = guest.use_key("orig-pin-timed-ec", "verify")
    checks.expect(
        named("orig-pin-timed-ec-signature"),
        parsers.key_worked(verified),
        "the kept signature verifies",
        key_line(verified),
    )
    fresh = guest.use_key("orig-pin-timed-ec", "sign")
    checks.expect(
        named("orig-pin-timed-ec-sign"),
        parsers.key_worked(fresh),
        "signs after a PIN unlock",
        key_line(fresh),
    )
    outcome = guest.prompt("orig-pin-peruse-aes", "decrypt", "both", pin=options.pin)
    assert isinstance(outcome, guests.PromptOutcome)
    crypto = outcome.crypto or {}
    checks.expect(
        named("orig-pin-peruse-aes-answer"),
        outcome.outcome == "succeeded" and parsers.key_worked(crypto),
        f"the known plaintext through the PIN sheet ({outcome.outcome})",
        f"prompt {outcome.outcome}, {key_line(crypto) if crypto else 'no crypto result'}",
    )
    control = plain_key_roundtrip(guest, "ctl-plain")
    checks.expect(
        named("fresh-key-control"),
        parsers.key_worked(control),
        "a fresh plain key seals and opens",
        key_line(control),
        control=True,
    )


def stage_keys_check(session: guests.Session, checks: Checks) -> None:
    """The original keys and the note in every state of the guest the sensor changes: off (no sensor in the SKU), on with
    the host absent, on with the host attached, after a restart and after an update of the probe application."""
    options = session.options
    states = [("off", "none", False)]
    if options.sku != "none":
        states.append(("on-no-host", options.sku, False))
    if options.sku in guests.SENSOR_SKUS:
        if options.responder:
            states.append(("on-host", options.sku, True))
        else:
            checks.block("on-host", "--no-responder: the host is never attached")
    for label, sku, connect in states:
        prepare(session, sensor=connect, connect=connect, sku=sku)
        if connect:
            # A scan must not answer the PIN sheet of a key that takes the credential.
            session.r.scenario(default="hold")
        check_originals(session, checks, label)
    attached = options.responder and options.sku in guests.SENSOR_SKUS
    session.reboot(connect=attached)
    ensure_unlocked(session)
    session.g.foreground_probe()
    if attached:
        session.r.scenario(default="hold")
    check_originals(session, checks, "restart")
    guest = session.g
    update = guest.adb_run("install", "-r", str(options.probe_apk), timeout=guests.COMMAND_SECONDS)
    checks.expect(
        "app-update",
        update.returncode == 0 and "Success" in update.stdout,
        "the same APK was installed over itself",
        f"the update failed: {update.stdout.strip()[-200:]}",
    )
    guest.foreground_probe()
    check_originals(session, checks, "update")


# ---- enrol


def stage_enrol(session: guests.Session, checks: Checks) -> None:
    prepare(session, sensor=True)
    guest = session.g
    responder = session.r
    before = guest.availability()
    state = enumeration(before)
    if state is None:
        raise parsers.Failure(f"the enumeration is unreadable: {before}")
    if state:
        raise guests.Blocked("a fingerprint is enrolled already: use a fresh instance")
    checks.expect(
        "feature",
        before.get("featureFingerprint") is True,
        "the fingerprint feature is declared",
        f"feature {before.get('featureFingerprint')}",
    )
    checks.expect(
        "none-enrolled-control",
        before.get("canStrong") == BIOMETRIC_ERROR_NONE_ENROLLED,
        "before: hardware present, none enrolled (canAuthenticate 11)",
        f"before the enrolment canAuthenticate is {before.get('canStrong')}",
        control=True,
    )
    # Cancellation: every ENROL is held. Settings' find-sensor page cancels its own (the first) and the enrolling
    # page's (the second) is held until Settings leaves the page.
    responder.scenario(default="hold")
    mark = responder.mark()
    start_enrolment(session)
    drive_settings(
        session,
        lambda: len(responder.events(mark, "request", kind="enrol")) >= 2,
        DRIVE_SECONDS,
        "the enrolling page's host request (the second ENROL)",
    )
    request = responder.events(mark, "request", kind="enrol")[-1]
    way = leave_settings(session, lambda: bool(responder.events(mark, "cancel", n=request["n"])))
    cancel = responder.events(mark, "cancel", n=request["n"])
    checks.expect(
        "cancel-reaches-host",
        bool(cancel),
        f"CANCEL for request {request['n']} after {cancel[0].get('after_ms') if cancel else '?'} ms ({way})",
        f"no CANCEL for request {request['n']} ({way})",
    )
    checks.expect(
        "cancel-no-template",
        not responder.events(mark, "answer", with_tag=True) and enrolled(session) is False,
        "no tag issued, none enrolled",
        "a template exists after the cancellation",
    )
    # Enrolment.
    mark = responder.mark()
    start = time.monotonic()
    enrol_once(session, checks)
    checks.timing("enrolment", time.monotonic() - start)
    answers = responder.events(mark, "answer", result="match", with_tag=True)
    checks.expect(
        "enrol-answered",
        bool(answers),
        f"ENROL matched after {answers[0].get('latency_ms') if answers else '?'} ms with a tag",
        "no matching ENROL answer",
    )
    after = guest.availability()
    checks.expect(
        "enumerated",
        enumeration(after) is True,
        "the platform enumerates one fingerprint",
        f"enumeration {enumeration(after)}",
    )
    checks.expect(
        "hardware-detected",
        after.get("isHardwareDetected") in (True, None)
        and after.get("canStrong") == BIOMETRIC_SUCCESS,
        "hardware detected, canAuthenticate 0",
        f"availability {after}",
    )
    # Reboot and enumerate again.
    mark = responder.mark()
    session.reboot(connect=True)
    guest = session.g
    ensure_unlocked(session)
    guest.foreground_probe()
    again = guest.availability()
    checks.expect(
        "enumerated-after-reboot",
        enumeration(again) is True,
        "still one fingerprint after a cold restart",
        f"enumeration after the reboot {enumeration(again)}",
    )
    checks.expect(
        "no-second-enrol",
        not responder.events(mark, "request", kind="enrol"),
        "no new ENROL request after the reboot",
        "an ENROL request after the reboot",
    )
    checks.facts["enrolled_after_reboot"] = enumeration(again) is True


def leave_settings(session: guests.Session, cancelled: Callable[[], bool]) -> str:
    """Leaves Settings' enrolment page by Back, then by its Cancel buttons, then by force-stop; the way that worked."""
    guest = session.g
    for how in ("back", "buttons", "force-stop"):
        if how == "back":
            guest.key("KEYCODE_BACK")
        elif how == "buttons":
            try:
                buttons = parsers.find_words(guest.ui(), ENROL_CANCEL, SETTINGS)
            except parsers.Failure:
                buttons = []
            if buttons:
                guest.tap(*buttons[0].center)
        else:
            guest.shell(f"am force-stop {SETTINGS}")
        deadline = time.monotonic() + CANCEL_SECONDS
        while time.monotonic() < deadline:
            guest.alive()
            if cancelled():
                return how
            time.sleep(1)
    return "none of back, buttons or force-stop"


# ---- prompt


def bio_keys(timed: int) -> list[tuple[str, str, str, int]]:
    return [
        ("bio-peruse-aes", "aes", "biometric", 0),
        ("bio-peruse-ec", "ec", "biometric", 0),
        ("bio-timed-aes", "aes", "biometric", timed),
        ("bio-timed-aes-2", "aes", "biometric", timed),
    ]


def scan_prompt(
    session: guests.Session, alias: str | None, op: str = "decrypt", **arguments: object
) -> guests.PromptOutcome:
    outcome = session.g.prompt(alias, op, "biometric", **arguments)
    assert isinstance(outcome, guests.PromptOutcome)
    return outcome


def stage_prompt(session: guests.Session, checks: Checks) -> None:
    options = session.options
    prepare(session, sensor=True)
    guest = session.g
    responder = session.r
    ensure_enrolled(session, checks)
    make_keys(guest, checks, bio_keys(options.timed_seconds), "")
    responder.scenario(default="match")
    # PIN alone refuses scan-only keys, before any scan of this boot has granted anything.
    reauthenticate(session)
    time.sleep(1)
    for alias in ("bio-timed-aes", "bio-peruse-aes"):
        result = guest.use_key(alias, "encrypt")
        checks.expect(
            f"pin-alone-refused-{alias}",
            parsers.key_refused(result),
            f"refused ({key_line(result)})",
            f"not refused for want of a scan: {key_line(result)}",
        )
    # Per-use AES with the known plaintext, through the callback and the CryptoObject.
    mark = responder.mark()
    sealed = scan_prompt(session, "bio-peruse-aes", "encrypt", store=True)
    checks.expect(
        "per-use-encrypt",
        sealed.outcome == "succeeded" and parsers.key_worked(sealed.crypto or {}),
        f"callback succeeded with a CryptoObject, then {key_line(sealed.crypto or {})}",
        f"prompt {sealed.outcome}, {key_line(sealed.crypto) if sealed.crypto else 'no crypto result'}, events {sealed.kinds()}",
    )
    checks.expect(
        "callback-crypto-object",
        bool((sealed.first("onAuthenticationSucceeded") or {}).get("cryptoObject")),
        "the result carries the CryptoObject",
        "no CryptoObject in the result",
    )
    opened = scan_prompt(session, "bio-peruse-aes", "decrypt")
    checks.expect(
        "per-use-decrypt",
        opened.outcome == "succeeded" and parsers.key_worked(opened.crypto or {}),
        "the known plaintext comes back",
        f"prompt {opened.outcome}, {key_line(opened.crypto) if opened.crypto else 'no crypto result'}",
    )
    answers = responder.events(mark, "answer", result="match")
    checks.expect(
        "host-saw-auth",
        len(answers) >= 2 and all(a.get("tag_ok") for a in answers),
        f"{len(answers)} AUTH answers, every tag the phone's own",
        f"AUTH answers {len(answers)}, tag flags {[a.get('tag_ok') for a in answers]}",
    )
    # Delayed, verified EC signature.
    delay = 3000
    signed = scan_prompt(session, "bio-peruse-ec", "sign", store=True, delay_ms=delay)
    crypto = signed.crypto or {}
    gap = None
    if (
        signed.time_of("onAuthenticationSucceeded") is not None
        and signed.time_of("cryptoResult") is not None
    ):
        gap = signed.time_of("cryptoResult") - signed.time_of("onAuthenticationSucceeded")
    checks.expect(
        "delayed-signature",
        signed.outcome == "succeeded"
        and parsers.key_worked(crypto)
        and gap is not None
        and gap >= delay - 500,
        f"signed {gap} ms after the scan and the signature verifies",
        f"prompt {signed.outcome}, {key_line(crypto) if crypto else 'no crypto result'}, gap {gap} ms",
    )
    # Timed keys: one scan opens both; the grant expires.
    timed = scan_prompt(
        session, None, "encrypt", nocrypto=True, after=["bio-timed-aes", "bio-timed-aes-2"]
    )
    checks.expect(
        "timed-second-key",
        timed.outcome == "succeeded"
        and len(timed.after) == 2
        and all(parsers.key_worked(item) for item in timed.after),
        "one scan opens the timed key and a second timed key",
        f"prompt {timed.outcome}, keys {[key_line(item) for item in timed.after]}",
    )
    time.sleep(options.timed_seconds + 5)
    expired = guest.use_key("bio-timed-aes", "encrypt")
    checks.expect(
        "expired-use-refused",
        parsers.key_refused(expired),
        f"refused after {options.timed_seconds} s ({key_line(expired)})",
        f"the expired grant still works or failed otherwise: {key_line(expired)}",
    )
    fresh = scan_prompt(session, None, "encrypt", nocrypto=True, after=["bio-timed-aes"])
    checks.expect(
        "fresh-after-refusal",
        fresh.outcome == "succeeded" and all(parsers.key_worked(item) for item in fresh.after),
        "a new scan opens the key again",
        f"prompt {fresh.outcome}, keys {[key_line(item) for item in fresh.after]}",
        control=True,
    )
    # Two operations: one approved, the other rejected. The sensor asks again at once after a miss, so the queue
    # gives the one answer each wants and everything after it is held.
    responder.scenario(default="hold", queue=["match", "miss"])
    first = scan_prompt(session, "bio-peruse-aes", "encrypt")
    command_id = guest.prompt("bio-peruse-aes", "encrypt", "biometric", wait=False)
    assert isinstance(command_id, str)
    guest.wait_for(
        command_id,
        "the rejected scan",
        SCAN_SECONDS,
        lambda events: any(e.get("k") == "onAuthenticationFailed" for e in events),
    )
    guest.broadcast("cancelprompt")
    second = guests.PromptOutcome(
        guest.wait_for(
            command_id,
            "the cancelled prompt",
            CANCEL_SECONDS,
            lambda events: guests.PromptOutcome(events).outcome != "open",
        )
    )
    checks.expect(
        "one-approved",
        first.outcome == "succeeded" and parsers.key_worked(first.crypto or {}),
        "the first operation was approved",
        f"first prompt {first.outcome}",
    )
    checks.expect(
        "other-rejected",
        second.failed_scans >= 1 and second.crypto is None and second.outcome != "succeeded",
        f"the second scan was rejected ({second.failed_scans}), no key output",
        f"second prompt {second.outcome}, crypto {second.crypto}",
    )
    # The keyguard opens by scan; a miss leaves it (the control). One miss, then the retry is held: a miss at every
    # retry would reach the lock-out within milliseconds.
    mark = responder.mark()
    responder.scenario(default="hold", queue=["miss"])
    guest.lock()
    time.sleep(8)
    state = guest.keyguard()
    checks.expect(
        "miss-keeps-keyguard",
        state is not None
        and state.showing
        and bool(responder.events(mark, "answer", result="miss")),
        "a missed scan leaves the keyguard up",
        f"keyguard {state}, answers {responder.events(mark, 'answer')}",
        control=True,
    )
    guest.unlock_with_pin(options.pin, attempts=3)
    # The keyguard asks the host for a scan as the screen goes off: a match opens it at once (a scan that is held
    # keeps it up, as above).
    responder.scenario(default="match")
    guest.go_home()
    mark = responder.mark()
    guest.key("KEYCODE_POWER")
    time.sleep(2)
    try:
        seconds = guest.wait_keyguard(False, 40)
        checks.timing("keyguard by scan", seconds)
        checks.expect(
            "keyguard-by-scan",
            bool(responder.events(mark, "answer", result="match")),
            f"the scan opens the keyguard after {seconds_text(seconds)}",
            "the keyguard opened with no matching answer",
        )
    except parsers.Failure as failure:
        checks.fail("keyguard-by-scan", f"{failure}; answers {responder.events(mark, 'answer')}")
        guest.unlock_with_pin(options.pin, attempts=3)
    guest.wake()
    guest.foreground_probe()


# ---- hold and linkcut


def stage_hold(session: guests.Session, checks: Checks) -> None:
    options = session.options
    prepare(session, sensor=True)
    guest = session.g
    responder = session.r
    ensure_enrolled(session, checks)
    make_keys(
        guest,
        checks,
        [
            ("bio-peruse-aes", "aes", "biometric", 0),
            ("hold-plain", "aes", "none", 0),
            ("hold-pin-timed", "aes", "credential", 600),
        ],
        "",
    )
    reauthenticate(session)
    responder.scenario(default="hold")
    mark = responder.mark()
    command_id = guest.prompt("bio-peruse-aes", "encrypt", "biometric", wait=False)
    assert isinstance(command_id, str)
    deadline = time.monotonic() + SCAN_SECONDS
    while responder.status().get("held") is None:
        guest.alive()
        if time.monotonic() > deadline:
            raise parsers.Failure("the sensor sent no AUTH request for the held scan")
        time.sleep(0.5)
    started = time.monotonic()
    held = responder.status()["held"]
    checks.ok("request-held", f"AUTH request {held} is held by the host")
    middle = started + options.hold_seconds / 3
    time.sleep(max(0.0, middle - time.monotonic()))
    plain = guest.use_key("hold-plain", "encrypt")
    timed = guest.use_key("hold-pin-timed", "encrypt")
    checks.expect(
        "keys-during-hold",
        parsers.key_worked(plain) and parsers.key_worked(timed),
        "a plain key and a PIN-bound timed key work during the hold",
        f"plain {key_line(plain)}, timed {key_line(timed)}",
    )
    checks.expect(
        "hold-still-open",
        responder.status().get("held") == held,
        "the request was still held after those uses",
        "the held request ended during the independent checks",
    )
    time.sleep(max(0.0, started + options.hold_seconds - time.monotonic()))
    checks.facts["held_to_the_end"] = responder.status().get("held") == held
    checks.timing("hold", time.monotonic() - started)
    checks.expect(
        "held-to-the-end",
        bool(checks.facts["held_to_the_end"]),
        f"nothing ended the held request in {seconds_text(options.hold_seconds)}",
        "the held request ended by itself before the end of the hold",
    )
    # The PIN is checked last: a verified credential resets the lock-out counters, and the framework's reset
    # interrupts a pending scan (stock behaviour), so the host sees the CANCEL and the prompt ends.
    verified_at = time.monotonic()
    verify = pin_verify(session)
    checks.expect(
        "pin-verified-during-hold",
        verify is True,
        f"locksettings verifies the PIN in {seconds_text(time.monotonic() - verified_at)} with the scan held",
        f"PIN verify during the hold gave {verify}",
        control=True,
    )
    deadline = time.monotonic() + CANCEL_SECONDS
    while (
        guests.PromptOutcome(guest.events(command_id)).outcome == "open"
        and time.monotonic() < deadline
    ):
        guest.alive()
        time.sleep(1)
    early = guests.PromptOutcome(guest.events(command_id)).outcome != "open"
    if not early:
        guest.broadcast("cancelprompt")
    outcome = guests.PromptOutcome(
        guest.wait_for(
            command_id,
            "the held prompt ending",
            CANCEL_SECONDS,
            lambda events: guests.PromptOutcome(events).outcome != "open",
        )
    )
    cancels = responder.events(mark, "cancel", n=held)
    how = (
        "ended by the framework's lock-out reset after the PIN"
        if early
        else "cancelled by the runner after the PIN"
    )
    checks.expect(
        "cancellation",
        outcome.outcome != "open" and (bool(cancels) or early),
        f"recorded separately: {how}; CANCEL for request {held} {'after ' + str(cancels[0].get('after_ms')) + ' ms' if cancels else 'not seen'}; prompt error {outcome.error_code}",
        f"cancellation: {how}; CANCEL seen {bool(cancels)}; prompt {outcome.outcome} error {outcome.error_code}",
    )
    checks.expect(
        "pin-after-hold",
        pin_verify(session) is True,
        "the PIN still verifies",
        "PIN verify failed after the hold",
    )
    responder.scenario(default="match")
    again = scan_prompt(session, "bio-peruse-aes", "encrypt")
    checks.expect(
        "scan-after-hold",
        again.outcome == "succeeded" and parsers.key_worked(again.crypto or {}),
        "a new scan works after the hold",
        f"prompt {again.outcome}",
    )


def stage_linkcut(session: guests.Session, checks: Checks) -> None:
    options = session.options
    prepare(session, sensor=True)
    guest = session.g
    responder = session.r
    ensure_enrolled(session, checks)
    make_keys(
        guest,
        checks,
        [("bio-peruse-aes", "aes", "biometric", 0), ("hold-plain", "aes", "none", 0)],
        "",
    )
    responder.scenario(default="hold")
    mark = responder.mark()
    command_id = guest.prompt("bio-peruse-aes", "encrypt", "biometric", wait=False)
    assert isinstance(command_id, str)
    deadline = time.monotonic() + SCAN_SECONDS
    while responder.status().get("held") is None:
        guest.alive()
        if time.monotonic() > deadline:
            raise parsers.Failure("the sensor sent no AUTH request to cut")
        time.sleep(0.5)
    cut = time.monotonic()
    responder.drop()
    ended = responder.events(mark, "closed")
    deadline = time.monotonic() + 15
    while not ended and time.monotonic() < deadline:
        time.sleep(0.5)
        ended = responder.events(mark, "closed")
    checks.expect(
        "link-cut",
        bool(ended),
        f"the link closed ({ended[0].get('reason') if ended else '?'})",
        "the responder's link did not close",
    )
    # Nothing hangs: the prompt ends by itself or, when it does not, by a cancel that is answered at once.
    terminal = guests.PromptOutcome(guest.events(command_id))
    waited = time.monotonic()
    while terminal.outcome == "open" and time.monotonic() - waited < options.link_seconds:
        guest.alive()
        time.sleep(1)
        terminal = guests.PromptOutcome(guest.events(command_id))
    ended_by = "by itself"
    if terminal.outcome == "open":
        guest.broadcast("cancelprompt")
        terminal = guests.PromptOutcome(
            guest.wait_for(
                command_id,
                "the cut prompt ending after a cancel",
                CANCEL_SECONDS,
                lambda events: guests.PromptOutcome(events).outcome != "open",
            )
        )
        ended_by = "only after a cancel"
    checks.timing("prompt end after the cut", time.monotonic() - cut)
    checks.expect(
        "nothing-hangs",
        terminal.outcome != "open",
        f"the prompt ended {ended_by} with error {terminal.error_code} {seconds_text(time.monotonic() - cut)} after the cut",
        "the prompt never ended",
    )
    checks.expect(
        "no-key-output",
        terminal.crypto is None,
        "no key output came of the cut request",
        "a key output came of the cut request",
    )
    checks.expect(
        "pin-works",
        pin_verify(session) is True,
        "the PIN verifies with the link cut",
        "PIN verify failed with the link cut",
        control=True,
    )
    plain = guest.use_key("hold-plain", "encrypt")
    checks.expect(
        "plain-key-works",
        parsers.key_worked(plain),
        "a plain key works with the link cut",
        key_line(plain),
    )
    guest.lock()
    seconds = guest.unlock_with_pin(options.pin)
    checks.timing("pin unlock, link cut", seconds)
    checks.ok("pin-unlocks", f"the PIN unlocks the keyguard in {seconds_text(seconds)}")
    guest.foreground_probe()
    # The sensor answers a request it cannot send at once, with UNABLE_TO_PROCESS, which the platform's sheet shows
    # and then waits on (the app cancels after a few seconds): the framework's own log carries the answer.
    errors_before = len(parsers.log_lines_matching(guest.logcat(), UNABLE_TO_PROCESS_ANSWER))
    started = time.monotonic()
    quick = guest.prompt("bio-peruse-aes", "encrypt", "biometric", cancel_ms=10000, seconds=60)
    assert isinstance(quick, guests.PromptOutcome)
    answered = len(parsers.log_lines_matching(guest.logcat(), UNABLE_TO_PROCESS_ANSWER))
    checks.expect(
        "next-request-fails-fast",
        answered > errors_before and quick.outcome != "succeeded" and quick.crypto is None,
        f"a request with no link is answered UNABLE_TO_PROCESS (the prompt ended {seconds_text(time.monotonic() - started)} after its start: {quick.outcome})",
        f"a request with no link: {answered - errors_before} such answers, prompt {quick.outcome}, crypto {quick.crypto}",
    )
    if options.no_retry_boot:
        checks.block("retry", "--no-retry-boot: the retry after a fresh boot was not made")
        return
    session.reboot(connect=True)
    guest = session.g
    ensure_unlocked(session)
    guest.foreground_probe()
    session.r.scenario(default="match")
    again = scan_prompt(session, "bio-peruse-aes", "encrypt")
    checks.expect(
        "retry-works",
        again.outcome == "succeeded" and parsers.key_worked(again.crypto or {}),
        "after a fresh boot with the responder attached a scan works",
        f"retry prompt {again.outcome}",
        control=True,
    )


# ---- faceid


def wait_for_held(session: guests.Session, host: host_probe.ProbeHandle, what: str) -> int:
    """The number of the request the person leaves alone, once the sensor has asked."""
    deadline = time.monotonic() + SCAN_SECONDS
    while host.status().get("held") is None:
        session.g.alive()
        if time.monotonic() > deadline:
            raise parsers.Failure(f"the sensor sent no AUTH request for {what}")
        time.sleep(0.5)
    return int(host.status()["held"])


def finish_open_prompt(guest: guests.Guest, command_id: str) -> guests.PromptOutcome:
    """Cancels a prompt that is still open and returns how it ended."""
    if guests.PromptOutcome(guest.events(command_id)).outcome == "open":
        guest.broadcast("cancelprompt")
    return guests.PromptOutcome(
        guest.wait_for(
            command_id,
            "the prompt ending",
            CANCEL_SECONDS,
            lambda events: guests.PromptOutcome(events).outcome != "open",
        )
    )


def refused_scan(
    session: guests.Session, host: host_probe.ProbeHandle, checks: Checks, name: str, why: str
) -> list[dict]:
    """One scan the host must not match: the prompt gives no key output, and the host's answers hold no match."""
    mark = host.mark()
    outcome = scan_prompt(session, "bio-peruse-aes", "encrypt", cancel_ms=8000, seconds=60)
    answers = host.events(mark, "answer")
    checks.expect(
        f"{name}-no-key",
        outcome.outcome != "succeeded" and outcome.crypto is None,
        f"no key output ({why})",
        f"{why}: prompt {outcome.outcome}, crypto {outcome.crypto}",
    )
    checks.expect(
        f"{name}-no-match",
        bool(answers) and all(answer.get("result") != "match" for answer in answers),
        f"the host answered {[answer.get('result') for answer in answers]} ({why})",
        f"{why}: the host answered {[answer.get('result') for answer in answers]}",
    )
    return answers


def stage_staletap(session: guests.Session, checks: Checks) -> None:
    """A tap or a close made for a request that Android has withdrawn answers and closes nothing, even when the next
    request has arrived: the person's act is for the control they saw. Run with --host-probe."""
    if not getattr(session.options, "host_probe", None):
        raise guests.Blocked("this stage plays the application's host code: run with --host-probe")
    prepare(session, sensor=True)
    host = session.r
    assert isinstance(host, host_probe.ProbeHandle)
    guest = session.g
    ensure_enrolled(session, checks)
    make_keys(guest, checks, [("bio-peruse-aes", "aes", "biometric", 0)], "")
    reauthenticate(session)

    host.scenario(default="hold")
    first_id = guest.prompt("bio-peruse-aes", "encrypt", "biometric", wait=False)
    assert isinstance(first_id, str)
    first = wait_for_held(session, host, "the scan whose tap comes late")
    armed = host.arm_stale()
    checks.expect(
        "control-shown",
        bool(armed.get("control")),
        f"the control for request {first} showed when the tap was made ready",
        "no control showed for the request the tap was made for",
    )
    # Android withdraws the request and asks again at once: the app cancels its prompt and starts the next.
    mark = host.mark()
    guest.broadcast("cancelprompt")
    second_id = guest.prompt("bio-peruse-aes", "encrypt", "biometric", wait=False)
    assert isinstance(second_id, str)
    deadline = time.monotonic() + SCAN_SECONDS
    while True:
        status = host.status()
        if status["last_request"] > first and status["held"] == status["last_request"]:
            break
        guest.alive()
        if time.monotonic() > deadline:
            raise parsers.Failure(
                "the sensor sent no second AUTH request after the first was withdrawn"
            )
        time.sleep(0.5)
    second = int(status["held"])
    checks.ok("next-request", f"request {first} was withdrawn and request {second} is held")
    taps = host.stale_taps(20)
    checks.expect(
        "late-tap-refused",
        taps.get("withdrawn") == taps.get("count") and taps.get("asked") == 0,
        f"{taps.get('withdrawn')} of {taps.get('count')} taps for request {first} began nothing and iOS was asked {taps.get('asked')} times",
        f"taps for request {first}: {taps}",
    )
    # The close of the withdrawn request's control is as late: it is the person's act on that control.
    closed = host.stale_close()
    checks.expect(
        "late-close-refused",
        bool(closed.get("control")),
        f"a close made for request {first} left the control of request {second} up",
        f"a close made for request {first}: {closed}",
    )
    answers = host.events(mark, "answer", n=second)
    still = guests.PromptOutcome(guest.events(second_id)).outcome == "open"
    checks.expect(
        "next-request-unanswered",
        not answers and still and host.status().get("held") == second,
        f"request {second} was left alone by those taps",
        f"request {second}: answers {answers}, prompt open {still}",
    )
    # A tap for the control that shows now is the only one that answers.
    host.act()
    done = guests.PromptOutcome(
        guest.wait_for(
            second_id,
            "the second scan",
            SCAN_SECONDS,
            lambda events: guests.PromptOutcome(events).outcome != "open",
        )
    )
    checks.expect(
        "own-tap-answers",
        done.outcome == "succeeded"
        and bool(host.events(mark, "answer", n=second, result="match", tag_ok=True)),
        f"the tap for request {second} matched it",
        f"prompt {done.outcome}, answers {host.events(mark, 'answer', n=second)}",
        control=True,
    )


def stage_faceid(session: guests.Session, checks: Checks) -> None:
    """The application's own host code against the real sensor: what a person's tap and iOS's yes do, and every way a
    scan must not be matched. Run with --host-probe; the last steps retire the pairing, so they end the run's use of the
    enrolment."""
    if not getattr(session.options, "host_probe", None):
        raise guests.Blocked("this stage plays the application's host code: run with --host-probe")
    prepare(session, sensor=True)
    host = session.r
    assert isinstance(host, host_probe.ProbeHandle)
    guest = session.g
    ensure_enrolled(session, checks)
    make_keys(guest, checks, [("bio-peruse-aes", "aes", "biometric", 0)], "")
    reauthenticate(session)

    # A person's tap and iOS's yes: the sensor's scan is matched, and only because the tag it holds is the
    # application's own.
    host.scenario(default="match")
    mark = host.mark()
    done = scan_prompt(session, "bio-peruse-aes", "encrypt")
    checks.expect(
        "tap-and-yes",
        done.outcome == "succeeded" and parsers.key_worked(done.crypto or {}),
        "a scan the person taps and iOS accepts opens the app's key",
        f"prompt {done.outcome}, {key_line(done.crypto) if done.crypto else 'no crypto result'}",
    )
    verified = host.events(mark, "answer", result="match", tag_ok=True)
    checks.expect(
        "own-tag",
        bool(verified) and bool(host.events(mark, "control", shown=True, kind="auth")),
        f"the control showed and {len(verified)} AUTH answers followed a tag that is the application's own",
        f"answers {host.events(mark, 'answer')}",
    )

    # Nobody taps: a request is shown and nothing is answered; the app's cancel ends it and reaches the host.
    host.scenario(default="hold")
    mark = host.mark()
    command_id = guest.prompt("bio-peruse-aes", "encrypt", "biometric", wait=False)
    assert isinstance(command_id, str)
    held = wait_for_held(session, host, "the scan nobody taps")
    time.sleep(4)
    checks.expect(
        "no-tap-no-scan",
        not host.events(mark, "answer") and host.status().get("held") == held,
        f"request {held} stayed unanswered while the control waited for a person",
        f"the host answered {host.events(mark, 'answer')}",
    )
    ended = finish_open_prompt(guest, command_id)
    checks.expect(
        "left-to-the-sensor",
        ended.crypto is None and bool(host.events(mark, "cancel", n=held)),
        f"the app's cancel withdrew request {held} and nothing matched",
        f"prompt {ended.outcome}, cancels {host.events(mark, 'cancel')}",
    )

    # A miss, then the sensor asks again at once and the next tap is a match.
    host.scenario(default="hold", queue=["miss", "match"])
    mark = host.mark()
    retried = scan_prompt(session, "bio-peruse-aes", "encrypt")
    results = [answer.get("result") for answer in host.events(mark, "answer")]
    checks.expect(
        "miss-then-match",
        retried.outcome == "succeeded"
        and retried.failed_scans >= 1
        and results[:2] == ["miss", "match"],
        f"the first scan was rejected and the next opened the key (answers {results})",
        f"prompt {retried.outcome}, rejected {retried.failed_scans}, answers {results}",
    )

    # The person closes the control: the sensor hears a cancel, nothing opens.
    host.scenario(default="hold", queue=["cancel"])
    mark = host.mark()
    closed = scan_prompt(session, "bio-peruse-aes", "encrypt", cancel_ms=8000, seconds=60)
    results = [answer.get("result") for answer in host.events(mark, "answer")]
    checks.expect(
        "person-cancel",
        closed.outcome != "succeeded" and closed.crypto is None and results[:1] == ["cancel"],
        f"the person's close was answered cancel and no key opened (prompt {closed.outcome})",
        f"prompt {closed.outcome}, crypto {closed.crypto}, answers {results}",
    )

    # The application is not in front when the request comes: it is answered unavailable at once.
    host.scenario(default="hold", queue=["unavailable"])
    refused_scan(session, host, checks, "not-in-front", "the application was not in front")

    # Changed faces make the old tag worthless; the person is told, and the same faces again work again.
    host.scenario(default="match")
    host.domain_change()
    mark = host.mark()
    refused_scan(session, host, checks, "changed-faces", "the device's faces are not the setup's")
    checks.expect(
        "faces-changed-said",
        bool(host.events(mark, "faces-changed")),
        "the application raised faces changed",
        "the application did not raise faces changed",
    )
    host.domain_restore()
    again = scan_prompt(session, "bio-peruse-aes", "encrypt")
    checks.expect(
        "faces-restored",
        again.outcome == "succeeded" and parsers.key_worked(again.crypto or {}),
        "with the setup's faces again the same tag works",
        f"prompt {again.outcome}",
        control=True,
    )

    # Another virtual machine (a copy, a backup restored, an import) must not answer with this one's tag. The sensor
    # takes one connection per boot, so each machine is the application's for a restart of Android.
    def restarted() -> None:
        session.reboot(connect=True)
        ensure_unlocked(session)
        session.g.foreground_probe()
        host.scenario(default="match")

    host.machine("another-machine")
    restarted()
    refused_scan(session, host, checks, "another-machine", "the tag is another machine's")
    host.machine("copied-machine", own=True)
    restarted()
    refused_scan(
        session,
        host,
        checks,
        "another-machine-set-up",
        "the tag is another machine's, which has a generation of its own",
    )

    # The machine is its own again, and a restart of Android: the machine connects again and the same tag still opens
    # the key.
    host.machine("probe-machine")
    restarted()
    mark = host.mark()
    rebooted = scan_prompt(session, "bio-peruse-aes", "encrypt")
    checks.expect(
        "after-reboot",
        rebooted.outcome == "succeeded"
        and bool(host.events(mark, "answer", result="match", tag_ok=True)),
        "with the machine's own pairing after a restart the link is made again and the same tag works",
        f"prompt {rebooted.outcome}, answers {host.events(mark, 'answer')}",
    )

    # Erase or delete: the generation is retired and the tag the guest still holds is worth nothing.
    host.retire()
    refused_scan(session, host, checks, "retired", "the machine's generation is retired")
    # Erased and set up again, with the data the guest holds from before: the new generation is not the tag's.
    host.regenerate()
    refused_scan(
        session,
        host,
        checks,
        "regenerated",
        "the machine's generation is not the one the tag was made with",
    )


# ---- refusals


def caller_reading(
    name: str, shell: dict, app: dict, checks: Checks, shell_words: tuple[str, ...]
) -> None:
    """The four readings of one service: the shell's lookup, the shell's dispatch (`shell_words` are the words the
    policy gives it), the application's lookup (blocked by policy or not) and, if the application found it, its
    dispatch."""
    shell_reading = parsers.service_words(shell)
    checks.expect(
        f"{name}-shell-lookup",
        shell_reading["lookup"] == parsers.LOOKUP_FOUND,
        "the shell finds it",
        f"the shell's lookup is {shell_reading['lookup']}",
    )
    if shell_reading["lookup"] == parsers.LOOKUP_FOUND:
        calls = shell_reading["calls"]
        bad = {method: word for method, word in calls.items() if word not in shell_words}
        checks.expect(
            f"{name}-shell-dispatch",
            not bad,
            f"{', '.join(calls)} refused as the policy gives ({' or '.join(shell_words)})",
            f"not refused as the policy gives ({' or '.join(shell_words)}): {bad}",
        )
    verdict = parsers.lookup_blocked(app, shell)
    if verdict == "unreachable":
        checks.block(
            f"{name}-app-lookup",
            "the application's lookup call is not reachable on this image: that says nothing of the policy",
        )
    else:
        checks.expect(
            f"{name}-app-lookup",
            verdict == "blocked",
            "blocked by policy (the shell finds it, the application gets nothing)",
            f"application lookup is {verdict}",
        )
    if app.get("lookup") == parsers.LOOKUP_FOUND:
        checks.expect(
            f"{name}-app-dispatch",
            parsers.calls_all_in(app, parsers.REFUSED_AT_BINDER + parsers.DENIED_BY_SERVICE),
            "dispatch refused",
            f"application dispatch {app.get('calls')}",
        )


def stage_refusals(session: guests.Session, checks: Checks) -> None:
    prepare(session, sensor=True)
    guest = session.g
    responder = session.r
    ensure_enrolled(session, checks)
    guest.go_home()
    shell = guest.shell_callers(session.options.probe_apk)
    guest.foreground_probe()
    app = guest.app_callers()
    checks.facts["callers"] = {"shell": shell, "app": app}
    checks.expect(
        "callers-differ",
        shell.get("uid") != app.get("uid") and shell.get("uid") == 2000,
        f"shell uid {shell.get('uid')}, application uid {app.get('uid')}",
        f"uids shell {shell.get('uid')} app {app.get('uid')}",
    )
    # The shell may find both (shell.te); the policy refuses its calls to the sensor at the binder. The tokens
    # service has vendor stability, so libbinder refuses any call from the shell's or an application's (system)
    # context before it leaves the process: that refusal says nothing of the service's own caller check, which
    # only the sensor's (vendor) calls reach, and is told from a failed argument by its line in the log. An
    # application finds neither (a protected service type, and no find rule for the vendor type).
    stability = bool(parsers.log_lines_matching(guest.logcat(), STABILITY_REFUSAL))
    caller_reading("sensor", shell["sensor"], app["sensor"], checks, parsers.REFUSED_AT_BINDER)
    caller_reading(
        "tokens",
        shell["tokens"],
        app["tokens"],
        checks,
        parsers.DENIED_BY_SERVICE + (parsers.REFUSED_BY_STABILITY if stability else ()),
    )
    denials = parsers.selinux_denials(
        guest.logcat(),
        (
            "hal_fingerprint_service",
            "hal_fingerprint_default",
            "kernarium_fingerprint_tokens_service",
        ),
    )
    checks.facts["avc_denials"] = denials[:10]
    # The control: the authorized caller (system) reaches both services: enrolment was verified and a scan issued.
    make_keys(guest, checks, [("bio-peruse-aes", "aes", "biometric", 0)], "")
    responder.scenario(default="match")
    used = scan_prompt(session, "bio-peruse-aes", "encrypt")
    checks.expect(
        "authorized-calls",
        used.outcome == "succeeded" and parsers.key_worked(used.crypto or {}),
        "system's own calls work: a scan was verified and its token issued",
        f"the authorized path failed: prompt {used.outcome}",
        control=True,
    )


# ---- off


def stage_off(session: guests.Session, checks: Checks) -> None:
    options = session.options
    session.boot("none", connect=False, name="off")
    guest = session.g
    sku = parsers.parse_props(guest.try_shell("getprop")).get("ro.boot.product.hardware.sku", "")
    checks.expect(
        "sku-none",
        sku in ("", "none"),
        f"ro.boot.product.hardware.sku is {sku!r}",
        f"the SKU is {sku!r}",
        control=True,
    )
    names = guest.processes()
    state = guest.try_shell(f"getprop init.svc.{parsers.SENSOR_INIT_SERVICE}").strip()
    checks.expect(
        "no-process",
        not parsers.has_process(names, "fingerprint-service.andarium") and state != "running",
        f"no sensor process, init service {state or 'undefined'}",
        f"sensor process present or running ({state})",
    )
    listing = guest.try_shell("service list", timeout=60)
    for name in (parsers.SENSOR_SERVICE, parsers.TOKENS_SERVICE):
        checks.expect(
            f"not-registered {name.split('/')[0].split('.')[-1]}",
            not parsers.service_listed(listing, name),
            "not in service list",
            "registered",
        )
    callers = guest.shell_callers(options.probe_apk)
    for key, service in (("sensor", parsers.SENSOR_SERVICE), ("tokens", parsers.TOKENS_SERVICE)):
        checks.expect(
            f"shell-lookup-{key}",
            callers[key]["lookup"] == parsers.LOOKUP_NULL,
            f"the shell finds no {service}",
            f"the shell's lookup is {callers[key]['lookup']}",
        )
    availability = guest.availability()
    checks.expect(
        "no-feature",
        availability.get("featureFingerprint") is False,
        "no fingerprint feature",
        f"feature {availability.get('featureFingerprint')}",
    )
    checks.expect(
        "no-hardware",
        availability.get("canStrong") == BIOMETRIC_ERROR_NO_HARDWARE,
        "canAuthenticate reports no hardware (12)",
        f"canAuthenticate {availability.get('canStrong')}",
    )
    detected = availability.get("isHardwareDetected")
    checks.expect(
        "hardware-not-detected",
        detected in (False, None),
        f"isHardwareDetected {detected}",
        "the manager detects hardware",
    )
    # No port: nothing listens on 706, seen as a forward that closes at once.
    if not options.responder:
        checks.block("no-port", "the run has no responder to try the port with (--no-responder)")
    else:
        responder = session.start_responder()
        attempts = []
        for _ in range(3):
            attempts.append(responder.attempt(guest.forward_port))
            time.sleep(1.5)
        refused = all(
            item.get("ended") == "closed-before-hello" and not item.get("ready")
            for item in attempts
        )
        checks.expect(
            "no-port",
            refused,
            "3 connects to the forward were closed with no HELLO",
            f"attempts {attempts}",
        )
    # The settings entry is absent and the direct launch refused.
    guest.go_home()
    opened = guest.adb_run("shell", f"am start -n {shlex.quote(FINGERPRINT_PAGE)}")
    refusal = parsers.start_refusal(opened.stdout)
    checks.expect(
        "direct-launch-refused",
        opened.returncode != 0 or bool(refusal),
        f"the direct launch of the fingerprint page is refused ({(refusal or '')[:80]})",
        f"the fingerprint page started: {opened.stdout.strip()[-120:]}",
    )
    guest.shell(f"am force-stop {SETTINGS}")
    absent_page = fingerprint_in_settings(guest)
    checks.facts["settings_mentions_fingerprint_off"] = absent_page
    snapshot = {
        "processes": sorted(names),
        "log": sorted(parsers.baseline_log_lines(guest.logcat(), FINGERPRINT_LINES)),
    }
    checks.facts["snapshot"] = snapshot
    sensor_lines = parsers.log_lines_matching(guest.logcat(), parsers.SENSOR_LOG)
    checks.expect(
        "no-sensor-log",
        not sensor_lines,
        "no log line of the sensor or the private interface",
        f"{len(sensor_lines)} sensor log lines, first {sensor_lines[:1]}",
    )
    baseline = options.baseline
    if baseline is None:
        checks.block("baseline-processes", "no baseline result given (--baseline-json)")
        checks.block("baseline-log", "no baseline result given (--baseline-json)")
    else:
        before = parsers.native_programs(set(baseline.get("processes", [])))
        extra = sorted(parsers.native_programs(set(names)) - before)
        checks.expect(
            "baseline-processes",
            not extra,
            "the same native programs as the baseline",
            f"native programs the baseline lacks: {extra[:8]}",
        )
        new = parsers.new_log_lines(set(baseline.get("log", [])), guest.logcat(), FINGERPRINT_LINES)
        checks.expect(
            "baseline-log",
            not new,
            "no fingerprint or biometric line the baseline lacks",
            f"{len(new)} new lines, first {new[:2]}",
        )
    # The control: the same checks the other way on a boot with a sensor.
    control_sku = options.control_sku
    if control_sku == "none":
        checks.block(
            "control-boot",
            "--control-sku none: no boot with a sensor to compare with",
            control=True,
        )
        return
    session.boot(control_sku, connect=False, name="off-control")
    guest = session.g
    checks.expect(
        "control-process",
        parsers.has_process(guest.processes(), "fingerprint-service.andarium"),
        f"on {control_sku} the sensor process runs",
        f"on {control_sku} no sensor process",
        control=True,
    )
    deadline = time.monotonic() + 60
    registered = False
    while time.monotonic() < deadline and not registered:
        registered = parsers.service_listed(
            guest.try_shell("service list", timeout=60), parsers.SENSOR_SERVICE
        )
        if not registered:
            time.sleep(2)
    checks.expect(
        "control-registered",
        registered,
        "on a sensor SKU the HAL is registered",
        "no HAL registered within 60 s of boot completed",
        control=True,
    )
    on = guest.availability()
    checks.expect(
        "control-hardware",
        on.get("featureFingerprint") is True
        and on.get("canStrong") in (BIOMETRIC_SUCCESS, BIOMETRIC_ERROR_NONE_ENROLLED),
        "on a sensor SKU the platform sees the sensor",
        f"availability {on}",
        control=True,
    )
    present = fingerprint_in_settings(guest)
    if present is True and absent_page is False:
        checks.ok(
            "settings-entry",
            "the device unlock page lists fingerprint only on a sensor SKU",
            control=True,
        )
    elif present is True and absent_page is True:
        checks.fail("settings-entry", "the device unlock page lists fingerprint with no sensor")
    else:
        checks.block(
            "settings-entry", f"the page check cannot tell (off: {absent_page}, on: {present})"
        )


#: The security page's row that opens the page with the screen lock and the fingerprint entry: the entry is on that
#: page, one tap from the security page, and not on the security page itself.
DEVICE_UNLOCK = (r"device unlock",)


def fingerprint_in_settings(guest: guests.Guest) -> bool | None:
    """Whether Settings lists fingerprints on its device unlock page, which the security page opens (None when a page
    did not render)."""
    guest.go_home()
    opened = guest.adb_run("shell", "am start -a android.settings.SECURITY_SETTINGS")
    if parsers.start_refusal(opened.stdout):
        return None
    time.sleep(6)
    try:
        row = next(
            (
                node
                for node in parsers.find_matching(guest.ui(), DEVICE_UNLOCK, SETTINGS)
                if node.resource_id.endswith("/title")
            ),
            None,
        )
        if row is None:
            guest.go_home()
            return None
        guest.tap(*row.center)
        time.sleep(4)
        nodes = guest.ui()
    except parsers.Failure:
        return None
    guest.go_home()
    heading = parsers.find_matching(nodes, DEVICE_UNLOCK, SETTINGS)
    if not any(node.resource_id.endswith("/collapsing_toolbar") for node in heading):
        return None
    return parsers.mentions(nodes, "fingerprint", SETTINGS)


# ---- What the credential, lock-out and user stages share.

#: The fingerprint list's own buttons and entries in Settings (English).
DELETE_WORDS = ("Delete", "Remove")
FINGERPRINT_ITEMS = (r"delete finger(print)? \d+",)
FINGERPRINT_SETTINGS = "android.settings.FINGERPRINT_SETTINGS"
#: Settings' page with the work profile's "Use one lock" switch, and the lock kinds it then offers besides "PIN".
MORE_SECURITY_SETTINGS = "com.android.settings.MORE_SECURITY_PRIVACY_SETTINGS"
ONE_LOCK = ("Use one lock",)
LOCK_KINDS = ("Pattern", "Password")
#: The seconds a user's stale templates have to be gone after the boot, and the penalty of a timed lock-out (the sensor
#: re-arms it from each boot, so a scan made within this time of a boot has the lock-out to meet when the PIN did not end
#: it).
STALE_SECONDS = 180
LOCKOUT_PENALTY_SECONDS = 300
LOCKOUT_MARGIN_SECONDS = 270


def other_pin(pin: str) -> str:
    """A PIN of the same length that differs from `pin` in every digit."""
    return "".join(str((int(digit) + 5) % 10) for digit in pin)


@contextlib.contextmanager
def pin_is(session: guests.Session, pin: str):
    """Settings and the PIN sheet type `pin` inside the block: the PIN a stage changed the credential to."""
    saved, session.options.pin = session.options.pin, pin
    try:
        yield
    finally:
        session.options.pin = saved


def locksettings(
    guest: guests.Guest, verb: str, *, user: int = 0, old: str | None = None, new: str | None = None
) -> str:
    """`locksettings` for one user (its own default is the foreground user, which a stage that switches users must not
    rely on)."""
    words = ["locksettings", verb, "--user", str(user)]
    if old is not None:
        words += ["--old", old]
    if new is not None:
        words.append(new)
    return guest.try_shell(" ".join(words))


def restore_pin(guest: guests.Guest, pin: str, others: list[str]) -> bool:
    """The credential of user 0 is `pin` again, whatever a stage left it as (a change, a clear, nothing): the PIN already
    is, or it is changed from one of `others`, or it is set where none is. At most one wrong PIN is tried for each."""
    if parsers.parse_lock_verify(locksettings(guest, "verify", old=pin)):
        return True
    for old in others:
        if parsers.parse_set_pin(locksettings(guest, "set-pin", old=old, new=pin)):
            return True
    return parsers.parse_set_pin(locksettings(guest, "set-pin", new=pin))


def unlock(session: guests.Session, pin: str | None) -> float:
    """The keyguard opened with `pin`, or dismissed when the user has no credential; the seconds it took (0 when it was
    not showing)."""
    guest = session.g
    state = guest.keyguard()
    if state is None or not state.showing:
        return 0.0
    if pin is not None:
        return guest.unlock_with_pin(pin, attempts=3)
    started = time.monotonic()
    guest.key("KEYCODE_WAKEUP")
    guest.shell("wm dismiss-keyguard")
    guest.wait_keyguard(False, 30)
    return time.monotonic() - started


def driven(checks: Checks, name: str, action: Callable[[], None]) -> bool:
    """Runs a step the guest may not let the runner drive; a Failure of it is a blocked check that names the step (an
    illegal instruction is not that). Whether the step was done."""
    try:
        action()
    except guests.SigillFound:
        raise
    except parsers.Failure as failure:
        checks.block(name, f"could not be driven: {failure}")
        return False
    return True


def wait_until(guest: guests.Guest, condition: Callable[[], bool], seconds: float) -> float | None:
    """The seconds until `condition` was true, or None when it was not within `seconds`."""
    started = time.monotonic()
    while True:
        guest.alive()
        if condition():
            return time.monotonic() - started
        if time.monotonic() - started > seconds:
            return None
        time.sleep(4)


def scan_ended(
    session: guests.Session,
    alias: str | None,
    op: str = "encrypt",
    limit: float = 45,
    **arguments: object,
) -> tuple[guests.PromptOutcome, str]:
    """A scan prompt that is not meant to succeed, so it may not end by itself: its outcome, and whether it ended `by
    itself` or `after a cancel` once `limit` seconds had gone."""
    guest = session.g
    command_id = guest.prompt(alias, op, "biometric", wait=False, **arguments)
    assert isinstance(command_id, str)
    deadline = time.monotonic() + limit
    while time.monotonic() < deadline:
        guest.alive()
        outcome = guests.PromptOutcome(guest.events(command_id))
        if outcome.outcome != "open":
            return outcome, "by itself"
        time.sleep(1)
    guest.broadcast("cancelprompt")
    ended = guest.wait_for(
        command_id,
        "the cancelled prompt",
        CANCEL_SECONDS,
        lambda events: guests.PromptOutcome(events).outcome != "open",
    )
    return guests.PromptOutcome(ended), "after a cancel"


def succeeded(outcome: guests.PromptOutcome) -> bool:
    """A prompt that ended with its scan accepted and its key answering."""
    return outcome.outcome == "succeeded" and parsers.key_worked(outcome.crypto or {})


def prompt_line(outcome: guests.PromptOutcome) -> str:
    return f"prompt {outcome.outcome}, error {outcome.error_code}, {key_line(outcome.crypto or {})}"


# ---- pin-change


def change_credential(
    guest: guests.Guest, name: str, run_pin: str, other: str
) -> tuple[str | None, str]:
    """The round's change of the credential of user 0: the PIN it has after (None when cleared) and, when a command
    did not do what it should, what it said. Changing the PIN with the old one keeps GateKeeper's secure user id
    (LockSettingsService keeps the synthetic password); clearing drops it and setting a PIN again makes a new one."""
    if name == "change":
        said = locksettings(guest, "set-pin", old=run_pin, new=other)
        return other, "" if parsers.parse_set_pin(said) else said
    if name in ("reset", "clear"):
        said = locksettings(guest, "clear", old=run_pin)
        if not parsers.parse_clear_pin(said):
            return run_pin, said
        if name == "clear":
            return None, ""
        said = locksettings(guest, "set-pin", new=other)
        return other, "" if parsers.parse_set_pin(said) else said
    return run_pin, ""


def credential_round(session: guests.Session, checks: Checks, name: str, run_pin: str) -> None:
    """One change of the credential made while the guest has no sensor, then a boot with the sensor.

    `control` changes nothing, `change` changes the PIN with the old one (the secure user id stays), `reset` clears the
    PIN and sets another (a new secure user id) and `clear` clears it. The template of `control` and `change` is of the
    credential still, and a scan opens the key made before; that of `reset` and `clear` is of a credential that is gone:
    it is removed, no scan ever succeeds with it, and under `reset` a new enrolment works again."""
    options = session.options
    other = other_pin(run_pin)
    bio = f"cc-{name}-bio"
    stale = name in ("reset", "clear")
    pair = name == "control"
    prepare(session, sensor=True)
    guest, responder = session.g, session.r
    ensure_enrolled(session, checks)
    make_keys(guest, checks, [(bio, "aes", "biometric", 0)], f"{name} ")
    responder.scenario(default="match")
    sealed = scan_prompt(session, bio, "encrypt", store=True)
    if not checks.expect(
        f"{name} scan-before",
        succeeded(sealed),
        "a scan opens the scan-only key before the restart",
        prompt_line(sealed),
    ):
        return
    session.boot("none", connect=False, name=f"credential-{name}-off")
    guest = session.g
    unlock(session, run_pin)
    guest.foreground_probe()
    off = guest.availability()
    checks.expect(
        f"{name} off-has-no-sensor",
        off.get("featureFingerprint") is False
        and off.get("canStrong") == BIOMETRIC_ERROR_NO_HARDWARE,
        "the guest has no sensor while the credential changes",
        f"availability {off}",
    )
    if name == "control":
        shown = fingerprint_in_settings(guest)
        if shown is None:
            checks.block("control settings-off", "Settings' device unlock page did not render")
        else:
            checks.expect(
                "control settings-off",
                shown is False,
                "Settings shows no fingerprint while off",
                "Settings shows a fingerprint entry while off",
            )
    current: str | None = run_pin
    try:
        current, said = change_credential(guest, name, run_pin, other)
        if said:
            checks.block(f"{name} credential-change", f"locksettings said: {said.strip()[-160:]}")
            return
        # The boot's own set-up unlocks with the credential the guest has now.
        with pin_is(session, current or run_pin):
            session.boot(options.sku, connect=True, name=f"credential-{name}-on")
        guest, responder = session.g, session.r
        # The boot's set-up has opened the keyguard; the screen goes off and on with scans held, and the PIN opens it
        # (a guest without a credential has no lock screen to cycle).
        responder.scenario(default="hold")
        if current is not None:
            guest.lock()
        seconds = unlock(session, current)
        responder.scenario(default="match")
        checks.timing(f"{name} pin unlock", seconds)
        state = guest.keyguard()
        checks.expect(
            f"{name} pin-opens",
            state is not None and not state.showing,
            f"the {'new ' if current != run_pin else ''}PIN opens the keyguard in {seconds_text(seconds)}"
            if current is not None
            else "the guest has no credential and no lock screen",
            "the keyguard still shows after the PIN"
            if current is not None
            else "the guest has no credential and still shows a lock screen",
        )
        guest.foreground_probe()
        if current not in (None, run_pin):
            refused = parsers.parse_lock_verify(locksettings(guest, "verify", old=run_pin))
            checks.expect(
                f"{name} old-pin-refused",
                refused is False,
                "the old PIN is refused",
                f"the old PIN gave {refused}",
            )
        mark = responder.mark()
        if stale:
            stale_round(session, checks, name, current, bio, mark)
        else:
            opened = scan_prompt(session, bio, "decrypt")
            checks.expect(
                f"{name} scan-after",
                succeeded(opened),
                "the scan opens the scan-only key made before the restart",
                prompt_line(opened),
                control=pair,
            )
            counts = guest.fingerprint_counts()
            checks.expect(
                f"{name} template-kept",
                counts.get(0) == 1,
                "the user keeps its template",
                f"templates per user {counts}",
                control=pair,
            )
            removals = parsers.stale_removals(guest.logcat())
            checks.expect(
                f"{name} nothing-removed",
                not removals,
                "the framework removed no template",
                f"stale removals (count, user) {removals}",
                control=pair,
            )
        plain = guest.use_key("cc-plain", "decrypt")
        checks.expect(
            f"{name} plain-key-answers",
            parsers.key_worked(plain),
            "the key that needs no authentication still answers",
            key_line(plain),
        )
    finally:
        with contextlib.suppress(parsers.Failure, OSError, subprocess.SubprocessError):
            if not restore_pin(session.g, run_pin, [other]):
                checks.fail(f"{name} restore-pin", "the run's PIN could not be set again")


def stale_round(
    session: guests.Session, checks: Checks, name: str, current: str | None, bio: str, mark: int
) -> None:
    """The boot with the sensor after the credential of the template is gone: the template is removed, whatever the
    responder answers, and a scan never succeeds."""
    guest, responder = session.g, session.r
    first, how = scan_ended(session, None, nocrypto=True)
    checks.expect(
        f"{name} no-success-with-stale-template",
        first.outcome != "succeeded",
        f"the first scan ended {how}: {first.outcome}, error {first.error_code}",
        f"a scan was accepted for a template of another credential: {prompt_line(first)}",
    )
    seconds = wait_until(guest, lambda: guest.fingerprint_counts().get(0) == 0, STALE_SECONDS)
    checks.expect(
        f"{name} stale-removed",
        seconds is not None,
        f"the user's templates were gone {seconds_text(seconds or 0)} after the first scan",
        f"the user still has templates {STALE_SECONDS} s on: {guest.fingerprint_counts()}",
    )
    logcat = guest.logcat()
    removals = [item for item in parsers.stale_removals(logcat) if item[1] == 0]
    checks.expect(
        f"{name} removal-logged",
        bool(removals),
        f"the framework logged its removal (count, user): {removals}",
        "the framework's log has no removal of stale templates of user 0",
    )
    after, how = scan_ended(session, None, nocrypto=True)
    checks.expect(
        f"{name} never-succeeds",
        after.outcome == "error"
        and after.error_code in (BIOMETRIC_ERROR_UNABLE_TO_PROCESS, BIOMETRIC_ERROR_NONE_ENROLLED),
        f"a scan ends {how} with error {after.error_code}",
        f"a scan after the removal gave {prompt_line(after)} ({how})",
    )
    old = guest.use_key(bio, "encrypt")
    checks.ok(f"{name} old-scan-key", f"the scan-only key made before answers {key_line(old)}")
    checks.facts.setdefault("credential", {})[name] = {
        "old_scan_key": key_line(old),
        "auth_requests": len(responder.events(mark, "request", kind="auth")),
        "log": parsers.log_lines_matching(logcat, parsers.CREDENTIAL_CHECK_LINES)[:8],
    }
    if name != "reset" or current is None:
        return
    with pin_is(session, current):
        enrolled_again = driven(checks, "reset re-enrol", lambda: enrol_once(session, checks))
    if not enrolled_again:
        return
    responder.scenario(default="match")
    bio2 = f"{bio}2"
    make_keys(guest, checks, [(bio2, "aes", "biometric", 0)], f"{name} ")
    fresh = scan_prompt(session, bio2, "encrypt")
    checks.expect(
        f"{name} scan-after-reenrol",
        succeeded(fresh),
        "after the enrolment under the new PIN a scan opens a key made under it",
        prompt_line(fresh),
        control=True,
    )
    old_scan, how = scan_ended(session, bio, "decrypt")
    checks.expect(
        f"{name} old-key-not-opened",
        old_scan.outcome != "succeeded",
        f"the key of the old credential is not opened by a scan ({how}: {old_scan.outcome})",
        f"a scan opened the key made under the old credential: {prompt_line(old_scan)}",
    )


def stage_pin_change(session: guests.Session, checks: Checks) -> None:
    run_pin = session.options.pin
    prepare(session, sensor=True)
    guest = session.g
    ensure_enrolled(session, checks)
    make_keys(guest, checks, [("cc-plain", "aes", "none", 0)], "")
    sealed = guest.use_key("cc-plain", "encrypt", store=True)
    checks.expect("cc-plain-sealed", parsers.key_worked(sealed), key_line(sealed), key_line(sealed))
    for name in ("control", "change", "reset", "clear"):
        credential_round(session, checks, name, run_pin)


# ---- offline-removal


def delete_fingerprint(session: guests.Session) -> None:
    """Removes the user's fingerprint in Settings with the PIN: Settings' own page, the PIN, the entry, its Delete."""
    guest = session.g
    guest.go_home()
    opened = guest.adb_run("shell", f"am start -a {FINGERPRINT_SETTINGS}")
    refusal = parsers.start_refusal(opened.stdout)
    if opened.returncode != 0 or refusal:
        raise parsers.Failure(
            f"the fingerprint settings were not started: {refusal or opened.returncode}"
        )
    drive_settings(
        session,
        lambda: guest.fingerprint_counts().get(0) == 0,
        DRIVE_SECONDS,
        "the removal of the fingerprint",
        words=DELETE_WORDS,
        items=FINGERPRINT_ITEMS,
    )
    guest.go_home()
    guest.foreground_probe()


def provoke_lockout(session: guests.Session, checks: Checks, label: str) -> None:
    """Misses until the sensor locks out (the fifth ends it), then a scan against a host that would match: the sensor
    must refuse it without asking the host."""
    responder = session.r
    responder.scenario(default="miss")
    mark = responder.mark()
    first, how = scan_ended(session, None, limit=60, nocrypto=True)
    misses = len(responder.events(mark, "answer", result="miss"))
    checks.expect(
        f"{label} misses",
        1 <= misses <= 5,
        f"{misses} misses, then the prompt ended {how}: {first.outcome}, error {first.error_code}",
        f"{misses} misses answered (the sensor ends the run of misses with the fifth)",
    )
    responder.scenario(default="match")
    mark = responder.mark()
    refused, how = scan_ended(session, None, limit=45, nocrypto=True)
    requests = responder.events(mark, "request", kind="auth")
    checks.expect(
        f"{label} lockout-refuses",
        refused.outcome != "succeeded" and how == "by itself" and not requests,
        f"a scan is refused at once (error {refused.error_code}) and the host is not asked",
        f"a scan after the misses ended {how}: {refused.outcome}, error {refused.error_code}, "
        f"{len(requests)} requests to the host",
        control=True,
    )


def stage_offline_removal(session: guests.Session, checks: Checks) -> None:
    options = session.options
    prepare(session, sensor=True)
    responder = session.r
    ensure_enrolled(session, checks)
    provoke_lockout(session, checks, "first")
    # Restart with the host away: the PIN opens the keyguard without waiting for the sensor, and the user takes its
    # fingerprint out in Settings with the PIN, with nothing to ask.
    session.boot(options.sku, connect=False, name="offline-removal-away")
    guest = session.g
    checks.expect(
        "host-away", not session.connected, "no responder is connected", "a responder is connected"
    )
    seconds = unlock(session, options.pin)
    checks.timing("pin unlock, host away", seconds)
    state = guest.keyguard()
    checks.expect(
        "pin-opens-host-away",
        state is not None and not state.showing,
        f"the PIN opens the keyguard in {seconds_text(seconds)} with the host away",
        "the keyguard still shows after the PIN",
    )
    guest.foreground_probe()
    before = guest.fingerprint_counts().get(0)
    if checks.expect(
        "enrolled-before-removal",
        before == 1,
        "the user has its template after the restart",
        f"the user has {before} templates",
    ) and driven(checks, "removal-in-settings", lambda: delete_fingerprint(session)):
        counts = guest.fingerprint_counts()
        checks.expect(
            "removed-without-host",
            counts.get(0) == 0 and not session.connected,
            "Settings removed the fingerprint with the PIN and no host",
            f"templates per user {counts}, host connected {session.connected}",
        )
        checks.expect(
            "enumeration-after-removal",
            enrolled(session) is False,
            "the platform enumerates none",
            "the platform still enumerates a fingerprint",
        )
    # The host attaches again; a new template is locked out, the guest restarts with the host away and the PIN is
    # entered there: the lock-out is over for the next scan, which the host answers at once.
    session.connect_responder()
    if not driven(checks, "re-enrol", lambda: enrol_once(session, checks)):
        return
    make_keys(guest, checks, [("or-bio", "aes", "biometric", 0)], "")
    responder.scenario(default="match")
    sealed = scan_prompt(session, "or-bio", "encrypt", store=True)
    checks.expect(
        "scan-after-reenrol",
        succeeded(sealed),
        "a scan opens the scan-only key after the new enrolment",
        prompt_line(sealed),
        control=True,
    )
    provoke_lockout(session, checks, "second")
    session.boot(options.sku, connect=False, name="offline-removal-away-2")
    guest = session.g
    unlock(session, options.pin)
    guest.foreground_probe()
    session.connect_responder()
    responder.scenario(default="match")
    mark = responder.mark()
    admitted = scan_prompt(session, "or-bio", "decrypt")
    requests = responder.events(mark, "request", kind="auth")
    since_boot = time.monotonic() - (guest.booted_at or time.monotonic())
    checks.timing("scan after the PIN of a restart", since_boot)
    if since_boot > LOCKOUT_MARGIN_SECONDS:
        checks.block(
            "pin-ends-lockout",
            f"the scan came {since_boot:.0f} s after boot completed, near the {LOCKOUT_PENALTY_SECONDS} s penalty "
            "that a restart re-arms: the lock-out may have ended by itself",
        )
    else:
        checks.expect(
            "pin-ends-lockout",
            succeeded(admitted) and bool(requests),
            f"the PIN entered with the host away ended the lock-out: the scan came {seconds_text(since_boot)} "
            f"after boot completed, inside the {LOCKOUT_PENALTY_SECONDS} s penalty, and the host was asked",
            f"after the PIN a scan gave {prompt_line(admitted)}, {len(requests)} requests to the host, "
            f"{seconds_text(since_boot)} after boot completed",
        )


# ---- users


def switch_user(session: guests.Session, user: int, pin: str | None) -> None:
    """Makes `user` the foreground user and opens its keyguard."""
    guest = session.g
    guest.try_shell(f"am switch-user -w {user}", timeout=180)
    deadline = time.monotonic() + 60
    while guest.current_user() != user:
        guest.alive()
        if time.monotonic() > deadline:
            raise parsers.Failure(f"user {user} did not become the foreground user in 60 s")
        time.sleep(2)
    time.sleep(guests.PIN_SETTLE_SECONDS)
    unlock(session, pin)


def add_user(guest: guests.Guest, created: list[int], flags: str, name: str) -> int:
    """Creates a user (or, with `--profileOf 0 --managed`, a work profile), starts it and gives it the probe."""
    text = guest.try_shell(f"pm create-user {flags} {name}".replace("  ", " "), timeout=180)
    user = parsers.parse_created_user(text)
    if user is None:
        raise parsers.Failure(f"pm create-user made no user: {text.strip()[-160:]}")
    created.append(user)
    guest.try_shell(f"am start-user -w {user}", timeout=180)
    installed = guest.try_shell(f"pm install-existing --user {user} {guests.PROBE_PACKAGE}")
    if "installed for user" not in installed:
        raise parsers.Failure(
            f"the probe was not installed for user {user}: {installed.strip()[-160:]}"
        )
    return user


def second_user(session: guests.Session, checks: Checks, created: list[int]) -> None:
    """A second user enrols a fingerprint of its own. The owner's scan, whose token Keystore holds, opens none of the
    second user's keys; the second user's own scan opens them; the owner's key still opens afterwards."""
    options = session.options
    guest, responder = session.g, session.r
    user = add_user(guest, created, "", "usertwo")
    pin = other_pin(options.pin)
    said = locksettings(guest, "set-pin", user=user, new=pin)
    if not parsers.parse_set_pin(said):
        raise parsers.Failure(f"locksettings gave user {user} no PIN: {said.strip()[-160:]}")
    counts = guest.fingerprint_counts()
    checks.expect(
        "second-user-template-count",
        counts.get(user) == 0 and counts.get(0) == 1,
        f"user {user} has no template and user 0 keeps its own",
        f"templates per user {counts}",
    )
    switch_user(session, user, pin)
    try:
        with guest.as_user(user):
            guest.foreground_probe()
            seen = guest.availability()
            if seen.get("user") != user:
                raise parsers.Failure(f"the probe answered as user {seen.get('user')}, not {user}")
            checks.expect(
                "second-user-sees-none",
                enumeration(seen) is False
                and seen.get("canStrong") == BIOMETRIC_ERROR_NONE_ENROLLED,
                "the second user has no fingerprint enrolled (canAuthenticate 11)",
                f"the second user's availability: {seen}",
            )
            # Keystore makes no key that needs a fingerprint before one is enrolled: the second user enrols its own.
            with pin_is(session, pin):
                enrol_once(session, checks)
            counts = guest.fingerprint_counts()
            checks.expect(
                "second-user-own-template",
                counts.get(user) == 1 and counts.get(0) == 1,
                f"user {user} enrolled a template of its own and user 0 keeps its own",
                f"templates per user {counts}",
            )
            make_keys(
                guest,
                checks,
                [
                    ("us-second-timed", "aes", "biometric", 600),
                    ("us-second-bio", "aes", "biometric", 0),
                ],
                "second user ",
            )
            before = guest.use_key("us-second-timed", "encrypt")
            checks.expect(
                "second-user-key-needs-a-scan",
                parsers.key_refused(before),
                "the second user's timed key is refused before any scan",
                f"the second user's key gave {key_line(before)}",
                control=True,
            )
    finally:
        switch_user(session, 0, options.pin)
    guest.foreground_probe()
    # The owner's scan and its token (valid for 10 minutes) come first; the second user's turn follows.
    responder.scenario(default="match")
    scanned = scan_prompt(session, "us-owner-bio", "decrypt")
    checks.expect(
        "owner-scan-before-switch",
        succeeded(scanned),
        "the owner's scan opens the owner's key just before the second user's turn",
        prompt_line(scanned),
        control=True,
    )
    # The second user's keyguard asks the host for a scan of its own when that user comes to the front, and a match
    # would be that user's own scan (it opens its timed key, as it should): the host holds every scan until the
    # owner's scan has been tried against the second user's key.
    responder.scenario(default="hold")
    switch_user(session, user, pin)
    try:
        with guest.as_user(user):
            guest.foreground_probe()
            mark = responder.mark()
            used = guest.use_key("us-second-timed", "encrypt")
            checks.expect(
                "owner-scan-opens-nothing-of-the-second-user",
                parsers.key_refused(used) and not responder.events(mark, "request", kind="auth"),
                "the owner's scan of a moment ago does not open the second user's timed key "
                "and the host is not asked",
                f"the second user's key gave {key_line(used)}",
            )
            responder.scenario(default="match")
            own = scan_prompt(session, "us-second-bio", "encrypt")
            checks.expect(
                "second-user-own-scan-opens",
                succeeded(own),
                "the second user's own scan opens its per-use key",
                prompt_line(own),
                control=True,
            )
            after = guest.use_key("us-second-timed", "encrypt")
            checks.expect(
                "second-user-timed-key-after-own-scan",
                parsers.key_worked(after),
                "and then its timed key",
                f"the second user's timed key gave {key_line(after)}",
                control=True,
            )
    finally:
        switch_user(session, 0, options.pin)
    guest.foreground_probe()
    again = scan_prompt(session, "us-owner-bio", "decrypt")
    checks.expect(
        "owner-key-opens-after",
        succeeded(again),
        "the owner's scan still opens the owner's key",
        prompt_line(again),
        control=True,
    )


def tap_when_shown(
    session: guests.Session, words: tuple[str, ...], label: str, seconds: float = 120
) -> None:
    """Taps the node of Settings whose whole text is one of `words`, once it shows."""
    guest = session.g
    deadline = time.monotonic() + seconds
    shown: list[str] = []
    while time.monotonic() < deadline:
        guest.alive()
        try:
            nodes = guest.ui()
        except parsers.Failure:
            time.sleep(2)
            continue
        found = parsers.find_words(nodes, words, SETTINGS)
        if found:
            guest.tap(*found[0].center)
            return
        shown = [node.text[:40] for node in nodes if node.text and node.package == SETTINGS][:6]
        time.sleep(2)
    raise parsers.Failure(
        f"{label} did not show in {seconds:.0f} s (texts {' | '.join(shown) or 'none'})"
    )


def give_profile_own_lock(session: guests.Session, profile: int, pin: str) -> None:
    """Gives the work profile the lock `pin` of its own, which locksettings refuses while its lock is its parent's:
    turns "Use one lock" off in Settings, which asks for the parent's PIN, then chooses a PIN for the profile and
    types it twice. It ends when locksettings verifies `pin` for the profile."""
    guest = session.g
    # A Settings task that an earlier run left keeps its old page and the intent only resumes it.
    guest.try_shell("am force-stop com.android.settings")
    guest.go_home()
    opened = guest.adb_run("shell", f"am start -a {MORE_SECURITY_SETTINGS}")
    refusal = parsers.start_refusal(opened.stdout)
    if opened.returncode != 0 or refusal:
        raise parsers.Failure(
            f"the security settings were not started: {refusal or opened.returncode}"
        )
    tap_when_shown(session, ONE_LOCK, "the one-lock switch")

    def kinds_shown() -> bool:
        with contextlib.suppress(parsers.Failure):
            nodes = guest.ui()
            return bool(
                parsers.find_words(nodes, ("PIN",), SETTINGS)
                and parsers.find_words(nodes, LOCK_KINDS, SETTINGS)
            )
        return False

    def verified() -> bool:
        said = locksettings(guest, "verify", user=profile, old=pin)
        return parsers.parse_lock_verify(said) is True

    drive_settings(session, kinds_shown, DRIVE_SECONDS, "the work profile's lock kinds", words=())
    with pin_is(session, pin):
        drive_settings(
            session,
            verified,
            DRIVE_SECONDS,
            "the work profile's own PIN",
            words=("PIN", "Next", "Confirm", "Done", "OK"),
        )
    guest.go_home()


def work_profile(session: guests.Session, checks: Checks, created: list[int]) -> None:
    """A work profile under the parent's lock reads the parent's enrolment. Given a lock of its own it reads none, and
    the parent's scan opens nothing of it."""
    guest, responder = session.g, session.r
    profile = add_user(guest, created, "--profileOf 0 --managed", "workprofile")
    unified = parsers.unified_challenge(locksettings(guest, "verify", user=profile))
    checks.facts["work_profile_unified_lock"] = unified
    if not unified:
        checks.block(
            "work-profile-lock",
            "the work profile has no lock tied to its parent's (locksettings does not call it unified)",
        )
        return
    counts = guest.fingerprint_counts()
    checks.expect(
        "profile-template-count",
        counts.get(profile) == 0 and counts.get(0) == 1,
        f"the profile {profile} has no template of its own and user 0 keeps its own",
        f"templates per user {counts}",
    )
    with guest.as_user(profile):
        guest.foreground_probe()
        seen = guest.availability()
        if seen.get("user") != profile:
            raise parsers.Failure(f"the probe answered as user {seen.get('user')}, not {profile}")
        checks.facts["work_profile_availability"] = seen
        code = seen.get("canStrong")
        checks.expect(
            "profile-availability",
            code in (BIOMETRIC_SUCCESS, BIOMETRIC_ERROR_NONE_ENROLLED),
            f"with the unified lock the framework answers canAuthenticate {code} for the profile",
            f"the profile's availability: {seen}",
        )
        if code == BIOMETRIC_SUCCESS:
            make_keys(guest, checks, [("us-profile-bio", "aes", "biometric", 0)], "profile ")
            responder.scenario(default="match")
            used = scan_prompt(session, "us-profile-bio", "encrypt", store=True)
            checks.expect(
                "profile-key-opens-with-parents-scan",
                succeeded(used),
                "the parent's scan opens the profile's scan-bound key",
                prompt_line(used),
            )
        else:
            # Enrolment is per user: the profile has none of its own and Keystore makes it no key that needs one.
            responder.scenario(default="match")
            mark = responder.mark()
            outcome, how = scan_ended(session, None, nocrypto=True)
            checks.expect(
                "profile-prompt-refused-at-once",
                outcome.outcome != "succeeded"
                and not responder.events(mark, "request", kind="auth"),
                f"a prompt of the profile ends {how} ({outcome.outcome}, error {outcome.error_code}) "
                "and the host is not asked",
                f"the profile's prompt gave {prompt_line(outcome)}",
            )
    pin = other_pin(session.options.pin)
    if not driven(
        checks, "profile-separate-lock", lambda: give_profile_own_lock(session, profile, pin)
    ):
        return
    checks.expect(
        "profile-separate-lock",
        not parsers.unified_challenge(locksettings(guest, "verify", user=profile)),
        "the work profile has a lock of its own, set in Settings",
        "locksettings still calls the profile's lock unified",
    )
    seen = driven_availability(guest, profile)
    checks.expect(
        "profile-own-enrolment",
        seen.get("canStrong") == BIOMETRIC_ERROR_NONE_ENROLLED,
        "with a lock of its own the profile has no fingerprint enrolled",
        f"the profile's availability: {seen}",
    )
    with guest.as_user(profile):
        # With no fingerprint of its own Keystore may make the profile no scan-bound key; what the parent's scan
        # must not open is the key if there is one, and else the profile's prompt.
        made = guest.make_key("us-profile-bio-2", "aes", "biometric", 0)
        alias = "us-profile-bio-2" if made.get("outcome") in ("created", "exists") else None
        checks.facts["work_profile_key_with_own_lock"] = parsers.key_outcome(made)
        mark = responder.mark()
        outcome, how = scan_ended(session, alias, "encrypt", nocrypto=alias is None)
        checks.expect(
            "profile-own-key-not-opened",
            outcome.outcome != "succeeded" and not responder.events(mark, "request", kind="auth"),
            f"the parent's scan does not open the profile's key ({how}: {outcome.outcome})",
            f"the profile's prompt gave {prompt_line(outcome)}",
        )


def driven_availability(guest: guests.Guest, user: int) -> dict:
    with guest.as_user(user):
        guest.foreground_probe()
        return guest.availability()


def remove_users(session: guests.Session, created: list[int]) -> None:
    """Back to user 0 and every user this stage made removed (a failure here is left to the stages that follow)."""
    with contextlib.suppress(parsers.Failure, OSError, subprocess.SubprocessError):
        guest = session.g
        if guest.current_user() != 0:
            switch_user(session, 0, session.options.pin)
        for user in reversed(created):
            guest.try_shell(f"pm remove-user -w {user}", timeout=180)
        guest.foreground_probe()


def stage_users(session: guests.Session, checks: Checks) -> None:
    prepare(session, sensor=True)
    guest, responder = session.g, session.r
    ensure_enrolled(session, checks)
    make_keys(guest, checks, [("us-owner-bio", "aes", "biometric", 0)], "owner ")
    responder.scenario(default="match")
    sealed = scan_prompt(session, "us-owner-bio", "encrypt", store=True)
    checks.expect(
        "owner-scan-before",
        succeeded(sealed),
        "the owner's scan opens the owner's key before another user exists",
        prompt_line(sealed),
        control=True,
    )
    created: list[int] = []
    try:
        driven(checks, "second-user", lambda: second_user(session, checks, created))
        driven(checks, "work-profile", lambda: work_profile(session, checks, created))
    finally:
        remove_users(session, created)


# ---- sigill


SAMPLE_SIGILL = (
    "F DEBUG   : Fatal signal 4 (SIGILL), code 1 (ILL_ILLOPC), fault addr 0x0 in tid 1 (sample)"
)
#: A launcher's log as the kernel reader sees it: the kernel's banner and a planted kernel line between host lines.
SAMPLE_LAUNCHER_LOG = (
    "Android: made the installation's identity\n"
    "[    0.000000][    T0] Linux version 6.18 (sample)\n"
    "Darwin host alarm: taken on a host thread which owns no virtual CPU\n"
    "[   42.123456][  T512] sample[512]: unhandled exception: Illegal instruction at 0x1\n"
)


def stage_sigill(session: guests.Session, checks: Checks) -> None:
    checks.expect(
        "scanner-control",
        bool(parsers.sigill_lines(SAMPLE_SIGILL)),
        "the scanner finds a SIGILL tombstone line",
        "the scanner misses a SIGILL tombstone line",
        control=True,
    )
    console = parsers.kernel_console(SAMPLE_LAUNCHER_LOG)
    checks.expect(
        "kernel-scanner-control",
        console is not None
        and "Darwin host alarm" not in console
        and len(parsers.sigill_lines(console)) == 1,
        "the kernel reader finds a SIGILL line planted among a launcher's own lines",
        "the kernel reader misses a planted SIGILL line or reads a host line as the kernel's",
        control=True,
    )
    if session.guest is not None:
        found = session.collect_logs("sigill")
        if found:
            raise guests.SigillFound(found[0])
    if session.log_scans == 0:
        checks.block("guest-logs", "no guest log was read in this run")
    elif session.log_notes:
        checks.block("guest-logs", "; ".join(session.log_notes[:4]))
    else:
        checks.ok(
            "guest-logs",
            f"{session.log_scans} reads of the process log and the kernel's console lines, none with an illegal instruction",
        )
    hits = session.scan_launcher_logs()
    if hits:
        raise guests.SigillFound(hits[0])
    if session.launcher_logs:
        checks.ok(
            "host-log",
            f"{len(session.launcher_logs)} launcher logs, none with an illegal instruction",
        )
    else:
        checks.block("host-log", "no launcher log in this run")


STAGES = (
    Stage(
        "boot-time",
        stage_boot_time,
        "the baseline's keyguard time of the same release (--baseline-keyguard-seconds)",
    ),
    Stage("pin", stage_pin, "a wrong PIN refused, then the right one unlocks, host absent"),
    Stage("keys-make", stage_keys_make, "a fresh plain key sealing and opening on the same build"),
    Stage(
        "keys-check", stage_keys_check, "a fresh plain key sealing and opening on the same build"
    ),
    Stage("enrol", stage_enrol, "the state before the enrolment (hardware, none enrolled)"),
    Stage(
        "prompt",
        stage_prompt,
        "a missed scan leaves the keyguard up; a fresh scan after each refusal succeeds",
    ),
    Stage(
        "hold",
        stage_hold,
        "the PIN verify and key use made independently of the host during the hold",
    ),
    Stage(
        "linkcut",
        stage_linkcut,
        "PIN verify with the link cut; a scan after a fresh boot with the responder attached",
    ),
    Stage("refusals", stage_refusals, "the authorized calls: a verified scan and its issued token"),
    Stage(
        "off", stage_off, "the same checks the other way on a boot with a sensor (--control-sku)"
    ),
    Stage(
        "pin-change",
        stage_pin_change,
        "an unchanged PIN across the same off and on boots keeps the template, the scan-only key and the scan",
    ),
    Stage(
        "offline-removal",
        stage_offline_removal,
        "a lock-out refuses a scan without asking the host; after the PIN the same scan is admitted",
    ),
    Stage(
        "users",
        stage_users,
        "the owner's scan opens the owner's scan-only key before another user exists",
    ),
    Stage(
        "staletap",
        stage_staletap,
        "a tap for a request that was withdrawn answers nothing, with the next request already shown",
    ),
    Stage(
        "faceid",
        stage_faceid,
        "a scan with the setup's faces again, after a changed face and another machine's tag were refused",
    ),
    Stage("sigill", stage_sigill, "a sample SIGILL tombstone line the scanner must find"),
)
STAGE_NAMES = tuple(stage.name for stage in STAGES)
