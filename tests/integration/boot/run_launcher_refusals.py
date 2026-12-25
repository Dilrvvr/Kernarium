#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The macOS launcher refuses a host device option it cannot honour.

Every case ends before the guest boots, so the test needs no rootfs and holds
no guest slot. The launcher must stop with status 1 and one named reason when
a host device option collides with an explicit ``virtio_uml.device=``
argument of the same device, when an option is repeated, empty or
contradicted, and when the in-process service cannot start; it must leave its
scratch initrd behind in none of them. An informational run (``--version`` or
``--help``) parses every host device option and starts and refuses nothing.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import itertools
import os
import pathlib
import subprocess
import sys
import tempfile

TIMEOUT_SECONDS = 30
# Skips the rootfs lookup; no case boots far enough to open it.
NO_ROOTFS = "ubd0=/dev/null"
# The Virtio device identifiers of the explicit transport arguments.
BATTERY, CONSOLE, AUDIO, VIDEO, VIDEO_ENCODER, GPU, VSOCK, GNSS = (
    65535,
    3,
    25,
    31,
    30,
    16,
    19,
    65534,
)
CAMERA = 65533


def explicit(device_id: int) -> str:
    return f"virtio_uml.device=/explicit:{device_id}"


COLLISION = "{} cannot be combined with an explicit {} transport argument"
CONSOLE_COLLISION = COLLISION.format("a host Virtio console or serial socket", "Virtio console")
CONFIGURE = "Unable to configure host devices: "
NO_NETWORK_VALUE = "Unable to prepare the guest initramfs: --no-network takes no value"
HARDWARE_INPUT_DISPLAY = "--hardware-input requires --gpu with a VNC or native display"
# The release a guest boots is stated by the launcher of an Android release
# from that release's own files, never by a caller: this launcher refuses the
# option, so a Linux guest cannot be given an Android release's identity.
AOT_RELEASE = "--aot-release=r1," + "a" * 64 + "," + "b" * 64
AOT_RELEASE_REFUSAL = (
    CONFIGURE + "--aot-release is stated by the launcher of an Android release "
    "from the release it boots; a command line cannot name it"
)

# (arguments, the stderr line the launcher must print)
REFUSALS: list[tuple[list[str], str]] = [
    (["--battery", explicit(BATTERY)], COLLISION.format("--battery", "Virtio battery")),
    (["--gnss", explicit(GNSS)], COLLISION.format("--gnss", "Virtio GNSS")),
    (
        ["--location=fixed:35.0,139.0", explicit(GNSS)],
        COLLISION.format("--location", "Virtio GNSS"),
    ),
    (["--location="], CONFIGURE + "invalid --location '': expected fixed:, approximate: or route:"),
    # `silent:` is the test launcher's alone (uml-darwin-gnss-test).
    (
        ["--location=silent:35.0,139.0"],
        CONFIGURE + "invalid --location 'silent:35.0,139.0': expected fixed:, "
        "approximate: or route:",
    ),
    (
        ["--location=fixed:91,0"],
        CONFIGURE + "invalid --location 'fixed:91,0': expected fixed:LAT,LON[,ALT[,ACC]]",
    ),
    (
        ["--location=approximate:1,2,3"],
        CONFIGURE + "invalid --location 'approximate:1,2,3': expected approximate:LAT,LON",
    ),
    (
        ["--location=route:{tmp}/nonexistent/route.csv"],
        CONFIGURE + "invalid --location 'route:{tmp}/nonexistent/route.csv': "
        "cannot read the route file",
    ),
    # The scripted input is the test launchers' alone (uml-darwin-input-test).
    (
        ["--input-script=/nonexistent/input.script"],
        CONFIGURE + "--input-script belongs to the test launchers; this launcher "
        "has no scripted input",
    ),
    # An empty Metal shader cache of its own is the test launchers' alone.
    (
        ["--cold-metal-cache"],
        CONFIGURE + "--cold-metal-cache belongs to the test launchers; this launcher "
        "keeps the Metal shader cache it has",
    ),
    (["--video", explicit(VIDEO)], COLLISION.format("--video", "Virtio video")),
    (
        ["--video-encoder", explicit(VIDEO_ENCODER)],
        COLLISION.format("--video-encoder", "Virtio video encoder"),
    ),
    (["--camera=synthetic", explicit(CAMERA)], COLLISION.format("--camera", "Virtio camera")),
    (
        ["--camera=blocked", "--camera-profile=laptop", explicit(CAMERA)],
        COLLISION.format("--camera", "Virtio camera"),
    ),
    (["--camera=webcam"], CONFIGURE + "--camera must be none, synthetic, blocked or host"),
    (
        ["--camera-profile=phone"],
        CONFIGURE + "--camera-profile requires --camera=synthetic or --camera=blocked",
    ),
    (
        ["--camera=host", "--camera-profile=phone"],
        CONFIGURE + "--camera-profile requires --camera=synthetic or --camera=blocked",
    ),
    (
        ["--camera=synthetic", "--camera-profile=watch"],
        CONFIGURE + "--camera-profile must be phone, tablet, laptop or phone-turned-front",
    ),
    (["--camera-layout=auto"], CONFIGURE + "--camera-layout requires --camera"),
    (["--camera=synthetic", "--camera-layout=front"], CONFIGURE + "--camera-layout must be auto"),
    (["--camera-tier=large"], CONFIGURE + "--camera-tier requires --camera"),
    (
        ["--camera=synthetic", "--camera-tier=huge"],
        CONFIGURE + "--camera-tier must be small or large",
    ),
    (
        ["--camera-calibration-dir={tmp}/cal"],
        CONFIGURE + "--camera-calibration-dir requires --camera",
    ),
    (
        ["--camera=synthetic", "--camera-calibration-dir="],
        CONFIGURE + "--camera-calibration-dir requires a path",
    ),
    (["--audio", explicit(AUDIO)], COLLISION.format("--audio", "Virtio Sound")),
    (["--gpu", explicit(GPU)], COLLISION.format("--gpu", "Virtio-GPU")),
    (
        ["--vsock-forward=0-5555", explicit(VSOCK)],
        COLLISION.format("--vsock-forward", "Virtio vsock"),
    ),
    (
        ["--vsock-forward="],
        CONFIGURE + "invalid vsock forward '': expected [127.0.0.1:]HOSTPORT-GUESTPORT",
    ),
    (
        ["--vsock-forward=0.0.0.0:0-5555"],
        CONFIGURE + "invalid vsock forward '0.0.0.0:0-5555': only a loopback address is accepted",
    ),
    (
        ["--vsock-forward=198.51.100.7:0-5555"],
        CONFIGURE + "invalid vsock forward '198.51.100.7:0-5555': only a "
        "loopback address is accepted",
    ),
    (
        ["--vsock-forward=0-0"],
        CONFIGURE + "invalid vsock forward '0-0': the guest port must be a positive port number",
    ),
    (
        ["--vsock-forward=99999-5555"],
        CONFIGURE + "invalid vsock forward '99999-5555': the host port must be 0 to 65535",
    ),
    (["--virtio-console-socket={tmp}/console.sock", explicit(CONSOLE)], CONSOLE_COLLISION),
    (["--virtio-serial-socket={tmp}/serial.sock", explicit(CONSOLE)], CONSOLE_COLLISION),
    (
        ["--virtio-console-socket=/a", "--virtio-console-socket=/b"],
        CONFIGURE + "--virtio-console-socket may be specified only once",
    ),
    (["--virtio-console-socket="], CONFIGURE + "--virtio-console-socket requires a path"),
    (
        ["--virtio-serial-socket=/a", "--virtio-serial-socket=/b"],
        CONFIGURE + "--virtio-serial-socket may be specified only once",
    ),
    (["--virtio-serial-socket="], CONFIGURE + "--virtio-serial-socket requires a path"),
    (
        ["--virtio-console-socket=/a", "--virtio-serial-socket=/b"],
        CONFIGURE + "--virtio-console-socket and --virtio-serial-socket are mutually exclusive",
    ),
    (["--gpu-display=bogus"], CONFIGURE + "--gpu-display must be native, offscreen or vnc"),
    (["--audio-output=bogus"], CONFIGURE + "--audio-output must be host or null"),
    (["--audio-output="], CONFIGURE + "--audio-output must be host or null"),
    (["--audio-output=null", explicit(AUDIO)], COLLISION.format("--audio", "Virtio Sound")),
    (["--audio-input=bogus"], CONFIGURE + "--audio-input must be silent or host"),
    (["--audio-input="], CONFIGURE + "--audio-input must be silent or host"),
    (["--audio-input=silent", explicit(AUDIO)], COLLISION.format("--audio", "Virtio Sound")),
    (["--gpu-vnc-bind="], CONFIGURE + "invalid host option: --gpu-vnc-bind="),
    (["--gpu-vnc-password="], CONFIGURE + "VNC password must contain between 1 and 8 bytes"),
    (
        ["--gpu-vnc-password=123456789"],
        CONFIGURE + "VNC password must contain between 1 and 8 bytes",
    ),
    (["--gpu-vnc-port=x"], CONFIGURE + "invalid host option: --gpu-vnc-port=x"),
    (["--gpu-width=0"], CONFIGURE + "invalid host option: --gpu-width=0"),
    (["--gpu-auto-resize=maybe"], CONFIGURE + "--gpu-auto-resize must be on or off"),
    (
        ["--net-forward="],
        CONFIGURE + "--net-forward requires [PROTO:][HOSTADDR:]HOSTPORT-[GUESTADDR:]GUESTPORT",
    ),
    (
        ["--gpu-display=native", "--gpu-vnc-port=1"],
        CONFIGURE + "--gpu-vnc-* options require --gpu-display=vnc",
    ),
    (
        ["--gpu-display=offscreen", "--gpu-vnc-port=1"],
        CONFIGURE + "--gpu-vnc-* options require --gpu-display=vnc",
    ),
    (
        ["--gpu-offscreen-size=800x600"],
        CONFIGURE + "--gpu-offscreen-* options require --gpu-display=offscreen",
    ),
    (
        ["--gpu-display=vnc", "--gpu-offscreen-mirror=on"],
        CONFIGURE + "--gpu-offscreen-* options require --gpu-display=offscreen",
    ),
    (
        ["--gpu-display=offscreen", "--gpu-offscreen-size=800"],
        CONFIGURE + "invalid host option: --gpu-offscreen-size=800",
    ),
    (
        ["--gpu-display=offscreen", "--gpu-offscreen-size=800x0"],
        CONFIGURE + "invalid host option: --gpu-offscreen-size=800x0",
    ),
    (
        ["--gpu-display=offscreen", "--gpu-offscreen-size=ax600"],
        CONFIGURE + "invalid host option: --gpu-offscreen-size=ax600",
    ),
    (
        ["--gpu-display=offscreen", "--gpu-offscreen-mirror=800"],
        CONFIGURE + "invalid host option: --gpu-offscreen-mirror=800",
    ),
    (
        ["--gpu-display=offscreen", "--gpu-offscreen-mirror=800@0"],
        CONFIGURE + "invalid host option: --gpu-offscreen-mirror=800@0",
    ),
    (
        ["--gpu-display=offscreen", "--gpu-auto-resize=on"],
        CONFIGURE + "--gpu-auto-resize requires --gpu-display=native",
    ),
    (["--gpu-auto-resize=on"], CONFIGURE + "--gpu-auto-resize requires --gpu-display=native"),
    (
        ["--gpu-dpi=96", "--gpu-width=5000"],
        CONFIGURE + "--gpu-dpi requires display dimensions no larger than 4095",
    ),
    (["--hardware-input"], CONFIGURE + HARDWARE_INPUT_DISPLAY),
    (["--hardware-input", "--gpu-display=offscreen"], CONFIGURE + HARDWARE_INPUT_DISPLAY),
    (
        ["--no-network", "--net-forward=tcp:127.0.0.1:55555-80"],
        "--net-forward requires the user network",
    ),
    (
        ["--net-forward=tcp:127.0.0.1:55555-80", "--no-network"],
        "--net-forward requires the user network",
    ),
    (["--no-network", "--net-mac=02:00:00:00:00:01"], "--net-mac requires the user network"),
    (["--net-mac=02:00:00:00:00:01", "--no-network"], "--net-mac requires the user network"),
    (["--version", "--no-network=1"], NO_NETWORK_VALUE),
    (["--help", "--no-network=true"], NO_NETWORK_VALUE),
    (["--version", "--no-network="], NO_NETWORK_VALUE),
    (["--guest-init=/nonexistent-directory/init", "--no-network=1"], NO_NETWORK_VALUE),
    ([AOT_RELEASE], AOT_RELEASE_REFUSAL),
    (["--aot=on", AOT_RELEASE], AOT_RELEASE_REFUSAL),
    (["--aot-release="], AOT_RELEASE_REFUSAL),
]

# (arguments, the start of the stderr line): the service cannot bind its
# socket below a directory that does not exist.
START_FAILURES: list[tuple[list[str], str]] = [
    (
        ["--virtio-console-socket=/nonexistent-directory/console.sock"],
        "Unable to start in-process Virtio console: ",
    ),
    (
        ["--virtio-serial-socket=/nonexistent-directory/serial.sock"],
        "Unable to start in-process Virtio serial: ",
    ),
]


# Informational runs (--version) that every host device option may join: the
# launcher parses them all and starts nothing.
ACCEPTED: list[list[str]] = [
    ["--no-network"],
    ["--no-network", "--no-network"],
    ["--no-network", "quiet"],
    ["quiet", "--no-network"],
    [
        "--gpu-display=vnc",
        "--gpu-vnc-bind=127.0.0.1",
        "--gpu-vnc-password=secret",
        "--gpu-vnc-port=0",
        "--gpu-width=800",
        "--gpu-height=600",
        "--gpu-dpi=96",
        "--net-forward=tcp:127.0.0.1:55555-80",
        "--virtio-console-socket={tmp}/console.sock",
    ],
    ["--gpu-display=native", "--gpu-auto-resize=off", "--virtio-serial-socket={tmp}/serial.sock"],
    [
        "--gpu-display=offscreen",
        "--gpu-offscreen-size=2266x1374",
        "--gpu-offscreen-mirror=800@15",
        "--gpu-width=2266",
        "--gpu-height=1374",
    ],
    ["--gpu-display=offscreen", "--gpu-offscreen-mirror=on"],
    ["--gpu-display=offscreen", "--gpu-offscreen-mirror=off"],
    [
        "--gpu",
        "--battery",
        "--audio",
        "--video",
        "--video-encoder",
        explicit(BATTERY),
        explicit(GPU),
    ],
    ["--camera=synthetic", "--camera-profile=tablet", "--camera-calibration-dir={tmp}/calibration"],
    ["--camera=synthetic", "--camera-tier=large"],
    ["--camera=blocked", "--camera-profile=laptop"],
    ["--camera=blocked"],
    ["--camera=host"],
    ["--camera=none"],
    ["--audio-output=null"],
    ["--audio", "--audio-output=host"],
    ["--audio-input=silent"],
    ["--vsock-forward=127.0.0.1:0-5555", "--vsock-forward=6000-7"],
    ["--gnss"],
    ["--location=fixed:35.6895,139.6917,40,8", "--vsock-forward=0-5555"],
    ["--location=approximate:48.85,2.35"],
    ["--hardware-input", "--gpu"],
    ["--hardware-input", "--gpu-display=vnc", "--gpu-vnc-port=0"],
    ["--hardware-input", "--gpu-display=native"],
]


# What a test launcher says of the empty cache it took, and the function it
# takes it with, which no product launcher may hold.
COLD_CACHE_LINE = "Cold Metal shader cache: "
COLD_CACHE_SYMBOL = b"MTLSetShaderCachePath"


class CaseFailure(RuntimeError):
    pass


def run(
    emulator: pathlib.Path, scratch: pathlib.Path, arguments: list[str]
) -> subprocess.CompletedProcess[str]:
    """One launch, in a $TMPDIR of its own, which it must leave empty."""
    environment = dict(os.environ, TMPDIR=str(scratch))
    result = subprocess.run(
        [str(emulator), NO_ROOTFS, *arguments],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        env=environment,
        timeout=TIMEOUT_SECONDS,
    )
    leftovers = sorted(path.name for path in scratch.iterdir())
    if leftovers:
        raise CaseFailure(f"{arguments}: the launcher left {leftovers} behind")
    return result


def check(emulator: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory(prefix="uml-refusals-") as root:
        scratch = pathlib.Path(root) / "tmp"
        scratch.mkdir()
        for arguments, message in REFUSALS:
            arguments = [argument.format(tmp=root) for argument in arguments]
            result = run(emulator, scratch, arguments)
            message = message.format(tmp=root)
            lines = result.stderr.splitlines()
            if result.returncode != 1 or message not in lines:
                raise CaseFailure(
                    f"{arguments}: status {result.returncode}, expected 1 "
                    f"with {message!r}; stderr:\n{result.stderr}"
                )
        print(f"ok: {len(REFUSALS)} refusals name their reason and exit 1")
        for arguments, start in START_FAILURES:
            result = run(emulator, scratch, arguments)
            if result.returncode != 1 or not any(
                line.startswith(start) for line in result.stderr.splitlines()
            ):
                raise CaseFailure(
                    f"{arguments}: status {result.returncode}, expected 1 "
                    f"with {start!r}; stderr:\n{result.stderr}"
                )
        print("ok: a service that cannot start names its device and exits 1")
        for flag, arguments in itertools.product(("--version", "--help"), ACCEPTED):
            arguments = [argument.format(tmp=root) for argument in arguments]
            result = run(emulator, scratch, [flag, *arguments])
            if result.returncode != 0 or "cannot be combined" in result.stderr:
                raise CaseFailure(
                    f"{[flag, *arguments]}: an informational run failed "
                    f"(status {result.returncode}):\n{result.stderr}"
                )
        print("ok: an informational run parses every host option, starts and refuses no device")
        if "--no-network" not in run(emulator, scratch, ["--help"]).stderr:
            raise CaseFailure("--help omits --no-network")
        print("ok: --help lists --no-network")
        if COLD_CACHE_SYMBOL in emulator.read_bytes():
            raise CaseFailure("the product launcher holds the cold Metal shader cache")
        print("ok: the product launcher does not hold the cold Metal shader cache")


def check_cold_metal_cache(emulator: pathlib.Path, scratch: pathlib.Path) -> None:
    """The test launcher takes an empty Metal shader cache for each launch and
    removes it as the launch ends; here one that stops before any guest boots."""
    if COLD_CACHE_SYMBOL not in emulator.read_bytes():
        raise CaseFailure("the test launcher does not hold the cold Metal shader cache")
    arguments = [
        "--cold-metal-cache",
        "--virtio-console-socket=/nonexistent-directory/console.sock",
    ]
    taken = []
    for _ in range(2):
        result = run(emulator, scratch, arguments)
        named = [
            line.removeprefix(COLD_CACHE_LINE)
            for line in result.stderr.splitlines()
            if line.startswith(COLD_CACHE_LINE)
        ]
        if result.returncode != 1 or len(named) != 1 or pathlib.Path(named[0]).exists():
            raise CaseFailure(
                f"{arguments}: status {result.returncode}, expected 1 with one empty cache "
                f"taken and removed; stderr:\n{result.stderr}"
            )
        taken.append(named[0])
    if taken[0] == taken[1]:
        raise CaseFailure(f"two launches took one cache: {taken[0]}")
    result = run(emulator, scratch, ["--version", "--cold-metal-cache"])
    if result.returncode != 0 or COLD_CACHE_LINE in result.stderr:
        raise CaseFailure(f"an informational run took a cache:\n{result.stderr}")
    print("ok: the test launcher takes an empty Metal shader cache and removes it")


def check_gnss_test_launcher(emulator: pathlib.Path) -> None:
    """The test launcher alone takes the ``silent:`` form of ``--location``."""
    with tempfile.TemporaryDirectory(prefix="uml-refusals-") as root:
        scratch = pathlib.Path(root) / "tmp"
        scratch.mkdir()
        result = run(emulator, scratch, ["--version", "--location=silent:35.6895,139.6917,40,8"])
        if result.returncode != 0:
            raise CaseFailure(
                f"the test launcher refused silent: (status {result.returncode}):\n{result.stderr}"
            )
        message = (
            CONFIGURE + "invalid --location 'silent:91,0': expected silent:LAT,LON[,ALT[,ACC]]"
        )
        result = run(emulator, scratch, ["--location=silent:91,0"])
        if result.returncode != 1 or message not in result.stderr.splitlines():
            raise CaseFailure(
                f"status {result.returncode}, expected 1 with {message!r}; stderr:\n{result.stderr}"
            )
        print("ok: the test launcher takes silent: and names a bad one")
        check_cold_metal_cache(emulator, scratch)


# What only the test source (gnss/test_source.cpp) writes or says: its record
# lines and the form it names. A launcher that holds either links the source.
TEST_SOURCE_MARKERS = (
    b"GNSS test source: query ",
    b"expected interrupted:LAT,LON,ALT,SPEED,COURSE[,GROUP]",
)
INTERRUPTED = "interrupted:35.6895,139.6917,40,2,90,4"


def check_android_gnss_launchers(test_launcher: pathlib.Path, product: pathlib.Path) -> None:
    """Only the Android GNSS test launcher takes ``interrupted:``, and the
    product launcher neither takes it nor holds the source that does."""
    with tempfile.TemporaryDirectory(prefix="uml-refusals-") as root:
        scratch = pathlib.Path(root) / "tmp"
        scratch.mkdir()
        result = run(test_launcher, scratch, ["--version", f"--location={INTERRUPTED}"])
        if result.returncode != 0:
            raise CaseFailure(
                f"the test launcher refused interrupted: (status "
                f"{result.returncode}):\n{result.stderr}"
            )
        message = (
            CONFIGURE + "invalid --location 'interrupted:91,0,1,2,3': "
            "expected interrupted:LAT,LON,ALT,SPEED,COURSE[,GROUP]"
        )
        result = run(test_launcher, scratch, ["--version", "--location=interrupted:91,0,1,2,3"])
        if result.returncode != 1 or message not in result.stderr.splitlines():
            raise CaseFailure(
                f"status {result.returncode}, expected 1 with {message!r}; stderr:\n{result.stderr}"
            )
        print("ok: the Android test launcher takes interrupted: and names a bad one")

        refusal = (
            CONFIGURE + f"invalid --location '{INTERRUPTED}': expected "
            "fixed:, approximate: or route:"
        )
        result = run(product, scratch, ["--version", f"--location={INTERRUPTED}"])
        if result.returncode != 1 or refusal not in result.stderr.splitlines():
            raise CaseFailure(
                f"the product launcher: status {result.returncode}, expected 1 "
                f"with {refusal!r}; stderr:\n{result.stderr}"
            )
        print("ok: the product Android launcher refuses interrupted:")

        # The refusal could be a flag; the code is what must be absent.
        held = {
            path.name: [marker for marker in TEST_SOURCE_MARKERS if marker in path.read_bytes()]
            for path in (product, test_launcher)
        }
        if held[product.name]:
            raise CaseFailure(f"the product launcher holds the test source: {held[product.name]}")
        if set(held[test_launcher.name]) != set(TEST_SOURCE_MARKERS):
            raise CaseFailure(
                f"the test launcher does not hold the test source "
                f"({held[test_launcher.name]}): the check cannot tell"
            )
        print("ok: the test source is in the test launcher and not in the product's")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--emulator", type=pathlib.Path, required=True)
    parser.add_argument(
        "--gnss-test-launcher",
        action="store_true",
        help="check the test launcher's silent: form instead of the refusals",
    )
    parser.add_argument(
        "--android-gnss-launchers",
        type=pathlib.Path,
        metavar="PRODUCT",
        help="check that --emulator, the Android GNSS test launcher, alone takes "
        "interrupted: and holds its source, against the product launcher PRODUCT",
    )
    arguments = parser.parse_args()
    try:
        if arguments.gnss_test_launcher:
            check_gnss_test_launcher(arguments.emulator.resolve())
            return 0
        if arguments.android_gnss_launchers:
            check_android_gnss_launchers(
                arguments.emulator.resolve(), arguments.android_gnss_launchers.resolve()
            )
            return 0
        check(arguments.emulator.resolve())
    except (CaseFailure, subprocess.TimeoutExpired) as error:
        print(f"launcher refusal check failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
