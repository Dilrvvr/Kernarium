#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Prove the guest's receiver keeps reporting a position the host stopped refreshing.

The launcher gives the guest the Virtio GNSS device with a host that reports one
position when the guest powers its receiver and has nothing new since
(``--location=silent:...``, which only the GNSS test launcher takes; nothing
here reads a real location), as a device
that stands still does. A reader holds ``/dev/gnss0`` open for longer than a
minute, and the runner checks, against the device's README (the hold):

* every epoch of the whole read carries the configured position (GGA quality 1,
  RMC status A, class P), including those long after the host's one report,
  and its GGA, RMC and GST sentences agree on the time;
* the time of the epochs advances with the clock: each is later than the one
  before and within a few seconds of when the reader got it, so a guest that
  reports each time once hears the position every epoch;
* the horizontal accuracy is the one reported until the fix is ten seconds old
  and then grows by 1.5 m for each further second.
"""

from __future__ import annotations
# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import os
import pathlib
import shutil
import sys
import tempfile

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

from guest import Guest, GuestFile  # noqa: E402
from run_guest_gnss_receiver import (  # noqa: E402
    BOOT_SECONDS,
    CLOCK_TOLERANCE_SECONDS,
    COMMAND_SECONDS,
    EPOCH_SENTENCES,
    GUEST_READER,
    READER,
    VCPUS,
    read_log,
    receiver_events,
    wait_for_events,
)
from run_guest_suspend_holds import require_clean  # noqa: E402

LOCATION = "silent:35.6895,139.6917,40,8"
# The position as the stream writes it (ddmm.mmmmmmm, dddmm.mmmmmmm).
POSITION = ["3541.3700000", "N", "13941.5020000", "E"]
ALTITUDE = "40.0"
READ_SECONDS = 75
# One epoch a second; the open's own epoch and the last second may be missing.
MINIMUM_EPOCHS = READ_SECONDS - 5
# The widening is a function of two times of the stream, each truncated to a
# hundredth of a second, and the accuracy is printed to a tenth.
ACCURACY_TOLERANCE = 0.2
FRESH_SECONDS = 10.0
GROWTH_PER_SECOND = 1.5
REPORTED_ACCURACY = 8.0


def run_hold(guest: Guest) -> None:
    guest.check_command(
        f"python3 {READER} {READ_SECONDS} /run/hold.log",
        COMMAND_SECONDS + READ_SECONDS)
    wait_for_events(guest, ["on", "off"], "hold")
    epochs, _, closed = read_log(guest, "/run/hold.log")
    if closed is None or len(epochs) < MINIMUM_EPOCHS:
        raise RuntimeError(f"{len(epochs)} epochs in {READ_SECONDS} s")
    origin = epochs[0].fix_time()
    previous = None
    widest = 0.0
    for epoch in epochs:
        if tuple(epoch.sentences) != EPOCH_SENTENCES:
            raise RuntimeError(f"an epoch holds {tuple(epoch.sentences)}")
        gga, rmc, gsa = (epoch.sentences[name]
                         for name in ("GNGGA", "GNRMC", "GNGSA"))
        gst = epoch.sentences["GNGST"]
        kernarium = epoch.sentences["PKRNF"]
        # Every epoch is the host's position, however long ago it was
        # reported, and its sentences agree on when it is.
        if gga[2:6] != POSITION or rmc[3:7] != POSITION or gga[9] != ALTITUDE:
            raise RuntimeError(
                f"an epoch is not the position the host was configured with: "
                f"{gga} {rmc}")
        if rmc[1] != gga[1] or gst[1] != gga[1]:
            raise RuntimeError(
                f"the sentences of an epoch carry different times: GGA "
                f"{gga[1]}, RMC {rmc[1]}, GST {gst[1]}")
        if gga[6] != "1" or rmc[2] != "A" or rmc[12] != "A" \
                or gsa[2] != "3" or kernarium[1] != "P":
            raise RuntimeError(
                f"an epoch {epoch.fix_time() - origin:.0f} s after the host's "
                f"report is not the precise fix: {gga} {rmc} {kernarium}")
        # The epoch's own time: later than the one before, and now.
        moment = epoch.fix_time()
        if previous is not None and moment <= previous:
            raise RuntimeError(f"the time went from {previous} to {moment}")
        previous = moment
        if abs(moment - epoch.received) > CLOCK_TOLERANCE_SECONDS:
            raise RuntimeError(
                f"an epoch's time is {moment - epoch.received:.1f} s from when "
                "it was read")
        age = moment - origin
        expected = REPORTED_ACCURACY + GROWTH_PER_SECOND * max(
            0.0, age - FRESH_SECONDS)
        accuracy = float(kernarium[2])
        if abs(accuracy - expected) > ACCURACY_TOLERANCE:
            raise RuntimeError(
                f"the accuracy {age:.1f} s after the report is {accuracy}, "
                f"not {expected:.1f}")
        widest = max(widest, accuracy)
    span = epochs[-1].fix_time() - origin
    if span < READ_SECONDS - 6:
        raise RuntimeError(f"the epochs span only {span:.0f} s")
    print(f"hold: {len(epochs)} precise epochs over {span:.0f} s from one host "
          f"report, the time advancing with the clock, the accuracy widening "
          f"from {REPORTED_ACCURACY:g} to {widest:g} m")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--emulator", required=True, type=pathlib.Path)
    parser.add_argument("--rootfs", required=True, type=pathlib.Path)
    arguments = parser.parse_args()

    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-gnss-"))
    os.environ["TMPDIR"] = str(private)
    tempfile.tempdir = str(private)
    try:
        with Guest(
            arguments.emulator.resolve(),
            arguments.rootfs.resolve(),
            "1G",
            "tmpfs",
            (f"ncpus={VCPUS}", f"--location={LOCATION}"),
            overlay_shell=True,
            separate_host_output=True,
            payloads={READER: GuestFile(GUEST_READER.encode(), 0o755)},
        ) as guest:
            guest.boot_to_shell(BOOT_SECONDS)
            request = len(guest.output())
            run_hold(guest)
            require_clean(guest, "gnss", request)
            if receiver_events(guest) != ["on", "off"]:
                raise RuntimeError(
                    f"the host saw {receiver_events(guest)} of the receiver")
            if not guest.shutdown(60):
                raise RuntimeError("the guest did not power off")
            host = guest.host_output()
            if "vhost-user connection failed" in host:
                raise RuntimeError(f"the GNSS device failed:\n{host[-2000:]}")
    finally:
        shutil.rmtree(private, ignore_errors=True)
    print("the guest's receiver kept reporting the host's last position")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
