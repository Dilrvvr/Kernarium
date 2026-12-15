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

import pathlib
import re
import shlex
import sys
import time
from collections.abc import Callable
from dataclasses import dataclass, field

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import biometric_guest as guests  # noqa: E402
import biometric_parsers as parsers  # noqa: E402

PASS, FAIL, BLOCKED = "PASS", "FAIL", "BLOCKED"

SETTINGS = parsers.SETTINGS_PACKAGE
FINGERPRINT_ENROLL = "android.settings.FINGERPRINT_ENROLL"
FINGERPRINT_PAGE = f"{SETTINGS}/{SETTINGS}.Settings$FingerprintSettingsActivity"
#: The pages' buttons the driver may tap, in English. Cancel, Skip and No thanks are never tapped by the driver.
ENROL_NEXT = ("I agree", "Agree", "Next", "More", "Start", "Continue", "Get started", "Yes, I'm in")
ENROL_DONE = ("Done", "Finish")
ENROL_CANCEL = ("Cancel", "Stop", "Exit", "Stop setup")
#: BiometricManager.canAuthenticate results.
BIOMETRIC_SUCCESS = 0
BIOMETRIC_ERROR_NONE_ENROLLED = 11
BIOMETRIC_ERROR_NO_HARDWARE = 12
SCAN_SECONDS = 90
DRIVE_SECONDS = 240
CANCEL_SECONDS = 20
FINGERPRINT_LINES = re.compile(r"fingerprint|biometric|andarium|kernarium", re.I)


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
    if parsers.parse_lock_verify(guest.try_shell(f"locksettings verify --old {pin}")):
        return False
    output = guest.try_shell(f"locksettings set-pin {pin}")
    if not parsers.parse_set_pin(output):
        raise parsers.Failure(f"the PIN could not be set: {output.strip()[-200:] or 'no output'}")
    return True


def ensure_unlocked(session: guests.Session) -> None:
    guest = session.g
    state = guest.keyguard()
    if state is not None and state.showing:
        guest.unlock_with_pin(session.options.pin)


def reauthenticate(session: guests.Session) -> None:
    """A fresh PIN unlock, so that a timed PIN-bound key is inside its window, and the probe in front again."""
    guest = session.g
    guest.lock()
    guest.unlock_with_pin(session.options.pin)
    guest.foreground_probe()


def prepare(session: guests.Session, *, sensor: bool, connect: bool = True) -> None:
    """The guest booted with the run's SKU, the PIN set and the screen unlocked, the probe in front; with `sensor`, the
    SKU has a sensor and the responder is connected (a Blocked when not)."""
    options = session.options
    if sensor and options.sku not in guests.SENSOR_SKUS:
        raise guests.Blocked(
            f"the SKU {options.sku} has no sensor (use biometric or haptics_biometric)"
        )
    session.ensure(options.sku, connect=connect and sensor)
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
    return parsers.key_outcome(result)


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
) -> None:
    """Taps Settings' buttons (and types the PIN where Settings asks for it) until `until` is true; a Failure that
    names what was tapped and what showed when it is not true in time."""
    guest = session.g
    deadline = time.monotonic() + seconds
    typed = 0.0
    tapped: list[str] = []
    packages: list[str] = []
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
        if parsers.pin_entry(nodes) is not None:
            if time.monotonic() - typed > 8:
                guest.shell(f"input text {session.options.pin}")
                guest.key("KEYCODE_ENTER")
                typed = time.monotonic()
                tapped.append("(PIN)")
        else:
            buttons = parsers.find_words(nodes, words, SETTINGS)
            if buttons:
                x, y = buttons[0].center
                guest.tap(x, y)
                tapped.append(buttons[0].text)
        time.sleep(2)
    raise parsers.Failure(
        f"{label} was not reached in {seconds:.0f} s (tapped {', '.join(tapped[-8:]) or 'nothing'}; "
        f"windows {', '.join(packages) or 'none'})"
    )


def start_enrolment(session: guests.Session) -> None:
    guest = session.g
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
    seconds = guest.unlock_with_pin(options.pin)
    checks.timing("pin unlock", seconds)
    state = guest.keyguard()
    checks.expect(
        "pin-unlocks",
        state is not None and not state.showing,
        f"the PIN unlocks in {seconds_text(seconds)} (host absent)",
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


def stage_keys_check(session: guests.Session, checks: Checks) -> None:
    options = session.options
    prepare(session, sensor=False)
    guest = session.g
    aliases = [alias for alias, *_ in original_keys(options.timed_seconds)]
    listed = guest.list_keys(aliases)
    for alias, _algo, auth, seconds in original_keys(options.timed_seconds):
        item = listed.get(alias, {})
        present = bool(item.get("present"))
        wants_auth = auth != "none"
        checks.expect(
            f"{alias}-present",
            present
            and item.get("authRequired") is wants_auth
            and (seconds == 0 or item.get("validitySeconds") == seconds),
            f"present, auth {item.get('authRequired')}, validity {item.get('validitySeconds')} s",
            f"missing or changed: {item}",
        )
    plain = guest.use_key("orig-plain", "decrypt")
    checks.expect(
        "orig-plain-answer", parsers.key_worked(plain), "the known plaintext", key_line(plain)
    )
    reauthenticate(session)
    timed = guest.use_key("orig-pin-timed-aes", "decrypt")
    checks.expect(
        "orig-pin-timed-aes-answer",
        parsers.key_worked(timed),
        "the known plaintext after a PIN unlock",
        key_line(timed),
    )
    verified = guest.use_key("orig-pin-timed-ec", "verify")
    checks.expect(
        "orig-pin-timed-ec-signature",
        parsers.key_worked(verified),
        "the kept signature verifies",
        key_line(verified),
    )
    fresh = guest.use_key("orig-pin-timed-ec", "sign")
    checks.expect(
        "orig-pin-timed-ec-sign",
        parsers.key_worked(fresh),
        "signs after a PIN unlock",
        key_line(fresh),
    )
    outcome = guest.prompt("orig-pin-peruse-aes", "decrypt", "both", pin=options.pin)
    assert isinstance(outcome, guests.PromptOutcome)
    crypto = outcome.crypto or {}
    checks.expect(
        "orig-pin-peruse-aes-answer",
        outcome.outcome == "succeeded" and parsers.key_worked(crypto),
        f"the known plaintext through the PIN sheet ({outcome.outcome})",
        f"prompt {outcome.outcome}, {key_line(crypto) if crypto else 'no crypto result'}",
    )
    control = plain_key_roundtrip(guest, "ctl-plain")
    checks.expect(
        "fresh-key-control",
        parsers.key_worked(control),
        "a fresh plain key seals and opens",
        key_line(control),
        control=True,
    )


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
    guest.unlock_with_pin(options.pin)
    responder.scenario(default="match")
    guest.sleep_locked()
    mark = responder.mark()
    guest.wake()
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
        guest.unlock_with_pin(options.pin)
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
    verify = pin_verify(session)
    checks.expect(
        "pin-verified-during-hold",
        verify is True,
        f"locksettings verifies the PIN {seconds_text(time.monotonic() - started)} into the hold",
        f"PIN verify during the hold gave {verify}",
        control=True,
    )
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
        "ended by itself before the end of the hold"
        if early
        else "cancelled by the runner at the end of the hold"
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
    quick = guest.prompt("bio-peruse-aes", "encrypt", "biometric", seconds=60)
    assert isinstance(quick, guests.PromptOutcome)
    checks.expect(
        "next-request-fails-fast",
        quick.outcome in ("error", "not-started"),
        f"a request with no link ends in error {quick.error_code}",
        f"a request with no link gave {quick.outcome}",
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
    # The shell may find both (shell.te), but only KeyMint's process admits its calls (shell.te: binder_call to
    # hal_keymint), where the service answers EX_SECURITY; the policy refuses its calls to the sensor at the binder. An
    # application finds neither (a protected service type, and no find rule for the vendor type).
    caller_reading("sensor", shell["sensor"], app["sensor"], checks, parsers.REFUSED_AT_BINDER)
    caller_reading("tokens", shell["tokens"], app["tokens"], checks, parsers.DENIED_BY_SERVICE)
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
        "log": sorted(
            {
                parsers.normalize_log_line(line)
                for line in parsers.log_lines_matching(guest.logcat(), FINGERPRINT_LINES)
            }
        ),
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
        before = set(baseline.get("processes", []))
        extra = sorted(set(names) - before)
        checks.expect(
            "baseline-processes",
            not extra,
            "the same processes as the baseline",
            f"processes the baseline lacks: {extra[:8]}",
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
            "the security page mentions fingerprint only on a sensor SKU",
            control=True,
        )
    elif present is True and absent_page is True:
        checks.fail("settings-entry", "the security page mentions fingerprint with no sensor")
    else:
        checks.block(
            "settings-entry", f"the page check cannot tell (off: {absent_page}, on: {present})"
        )


def fingerprint_in_settings(guest: guests.Guest) -> bool | None:
    """Whether Settings' security page mentions fingerprints (None when the page did not render)."""
    guest.go_home()
    opened = guest.adb_run("shell", "am start -a android.settings.SECURITY_SETTINGS")
    if parsers.start_refusal(opened.stdout):
        return None
    time.sleep(6)
    try:
        nodes = guest.ui()
    except parsers.Failure:
        return None
    guest.go_home()
    if not any(node.package == SETTINGS for node in nodes):
        return None
    return parsers.mentions(nodes, "fingerprint", SETTINGS)


# ---- sigill


SAMPLE_SIGILL = (
    "F DEBUG   : Fatal signal 4 (SIGILL), code 1 (ILL_ILLOPC), fault addr 0x0 in tid 1 (sample)"
)


def stage_sigill(session: guests.Session, checks: Checks) -> None:
    checks.expect(
        "scanner-control",
        bool(parsers.sigill_lines(SAMPLE_SIGILL)),
        "the scanner finds a SIGILL tombstone line",
        "the scanner misses a SIGILL tombstone line",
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
            f"{session.log_scans} reads of the kernel and process logs, none with an illegal instruction",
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
    Stage("sigill", stage_sigill, "a sample SIGILL tombstone line the scanner must find"),
)
STAGE_NAMES = tuple(stage.name for stage in STAGES)
