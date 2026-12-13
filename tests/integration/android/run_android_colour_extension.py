#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify the Virtio-GPU colour extension of the Android product in an Android guest.

The extension is the private contract in kernel/common/gpu/README.md: with
VIRTIO_GPU_F_UML_COLOR the guest kernel tells the host the colour of every
frame it commits (the connector's Colorspace and HDR_OUTPUT_METADATA), and the
host may offer an EDID with wide-colour or HDR blocks. Every product boot sends
the sRGB SDR description and sees today's EDID, so the guest's picture does not
change. Each row boots the Android release on a fresh data disk, once per
configuration, and reads what the guest and the host's log show:

- K1  the accepted kernel on this host: it does not negotiate the colour
      feature, the host sees no description, and the EDID, the last frame of
      the boot animation and the screen after boot equal those of the host
      before the extension (--baseline-emulator);
- K2  the kernel with the extension on this host's product launcher: both
      properties are attached (the kernel's own probe line), the feature is
      negotiated and the 10-bit feature is not, every description the host
      logs is sRGB SDR, and the EDID and the frames equal K1's;
- K3  the same with a test launcher that offers the 10-bit scanout formats:
      the kernel offers them and the boot and the frames equal K2's;
- K4  a test launcher whose display states Display P3: the guest's EDID has
      the P3 chromaticities and colorimetry block and no HDR block;
- K5  a test launcher whose display states HDR (PQ and HLG, a test-only
      pairing): the guest's EDID has the HDR blocks;
- K7  the guest's suspend and wake on that launcher: the host keeps the
      description it held (sRGB SDR here) and the kernel's next commit
      describes the frame again.

The Android image of this release does not read the wide-colour boot argument
(androidboot.kernarium.wide_colour), so its SurfaceFlinger lists the NATIVE
colour mode and no HDR type whatever the EDID says, and its composer commits
no Colorspace or metadata. K4 and K5 therefore require exactly that, which is
what shows the stage changes nothing users see; the composer's raw mode list
and the description it commits per frame need an image that reads the
argument and are not observed here. The 10-bit plane formats are not listed by
any interface the shell user can read: the kernel's probe line and the
feature bit stand for them. A device reset has no trigger the shell user can
pull, and the host unit tests (gpu-scanout-description) own it.

Frames are compared as the digest of the visible channels (blue, green and red;
the X byte of the launcher's BGRX VNC display is not a colour) of the whole
frame. What the rows claim is what is compared, no more: the boot animation's
held frames and the one frame the screen rests on afterwards. Frames in motion
are not compared. The boot animation pauses on a few frames: the held frames of
a boot are the non-black frames the sampler saw unchanged for at least a second
until two seconds before sys.boot_completed was read, in order. How far the
animation has run when the boot completes differs from boot to boot, so the
boot that held fewer frames must have held a subsequence of the other's: every
frame it held is one the other held, in the same order, and boots that held the
same number of frames held the same frames. The screen after boot is the most
common frame of a thirty-second window that starts ten seconds after
sys.boot_completed (the setup wizard of a fresh data disk, whose logo animation
rests on one frame). It must be at least twice as common as any other frame of
the window (the logo's frames in motion differ from sample to sample) and the
same in every boot. A boot with no held frame, or whose frames differ
from the reference's, fails and is run again alone.

Every participating boot's whole launcher log, including the one after the K7
wake, is checked for a guest illegal instruction whichever rows are selected.

tests/tooling/android/test_colour_extension_runner.py reads synthetic inputs
in the shape of the guest's output and checks every decision made here. Every
wait has a deadline and the launcher is stopped through its own process on any
exit.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import collections
import dataclasses
import glob
import hashlib
import os
import pathlib
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import run_android_guest_proc as guest_proc  # noqa: E402
from run_android_guest_proc import Failure  # noqa: E402

sys.path.insert(0, str(guest_proc.REPOSITORY / "tests" / "integration" / "support"))
import slot_ports  # noqa: E402

# Outside a guest slot: ports of their own, beside the other runners' (test_slot_port_defaults.py).
DEFAULT_ADB_PORT = 5596
DEFAULT_VNC_PORT = 5997
VNC_OFFSET = 1

# The device ids and feature bits of the extension (kernel/common/gpu/virtio_gpu_uml.h).
GPU_DEVICE_ID = "0x0010"
FEATURE_SCANOUT_10BIT = 21
FEATURE_COLOUR = 22
FEATURE_MEMORY_REPORT = 23
EDID_BLOCK = 128
DPI = "320"

# The host's line for a description (darwin/device/gpu/virtio_gpu_device.cpp) and the guest kernel's two lines.
DESCRIPTION_LINE = re.compile(
    r"^Virtio-GPU: scanout (\d+) frame description from flush (\d+) \(([^)]*)\): (.*)$",
    re.MULTILINE,
)
FEATURES_LINE = re.compile(r"\[drm\] features: (.*)$", re.MULTILINE)
PROBE_LINE = re.compile(
    r"\[drm\] \[CONNECTOR:\d+:[^\]]+\] Colorspace and HDR_OUTPUT_METADATA attached, "
    r"10-bit scanout formats (offered|not offered)$",
    re.MULTILINE,
)
SIGILL = re.compile(r"\bSIGILL\b|\billegal instruction\b", re.IGNORECASE)
FIRST_DESCRIPTION = "the first since reset"

# The frame sampler and the windows the two frames are read from.
SETTLE_SECONDS = 10
WINDOW_SECONDS = 30
STABLE_SAMPLES = 3
HELD_SECONDS = 1.0
MIN_HELD_FRAMES = 1
# The animation's fade to the setup wizard starts about two and a half seconds after boot_completed is read, with
# frames that depend on the timing: the held frames end before it.
HELD_MARGIN_SECONDS = 2
TOP_FRAMES = 6
# The resting frame is this many times as common as the next: the logo's frames in motion differ from sample to sample.
REST_FACTOR = 2
GRAB_SECONDS = 20
# A guest that answers "Suspend failed: -16" has a wake source of its own due: the suspend is asked again.
SUSPEND_BUSY = "Suspend failed: -16"
SUSPEND_RETRY_SECONDS = 0.5
SUSPEND_SECONDS = 60

# The test launcher's options for each configuration (darwin/device/gpu/colour_test_options.hpp), and what the
# guest's EDID must then say: the colorimetry block's two flag bytes and the HDR block's fields.
P3_COLORIMETRY = (0x00, 0x80)
HDR_COLORIMETRY = (0xC0, 0xC0)
HDR_CODE = 115
HDR_EOTFS_BOTH = 0x0D
SRGB_CHROMATICITY = bytes.fromhex("ee91a3544c99260f5054")
P3_CHROMATICITY = bytes.fromhex("0f91ae5243b0260f5054")
CHROMATICITY_OFFSET = 0x19
FEATURES_OFFSET = 0x18
SRGB_FEATURE_BIT = 0x04
# The colour fields of SurfaceFlinger's "HWC Support:" line the rows judge.
HWC_SUPPORT_FIELDS = ("wideColorGamut", "hdr10plus", "hdr10", "hlg", "dv")

CONFIGURATIONS = {
    # name: (emulator option, launcher arguments)
    "baseline": ("baseline_emulator", ()),
    "accepted": ("accepted_emulator", ()),
    "private": ("private_emulator", ()),
    "tenbit": ("test_emulator", ("--offer-scanout-10bit",)),
    "p3": ("test_emulator", ("--display-colour=p3", "--wide-colour-boot-arg")),
    "hdr": (
        "test_emulator",
        (f"--display-colour=p3-hdr:{HDR_CODE}:both", "--wide-colour-boot-arg"),
    ),
}
ROWS = {
    "K1": ("baseline", "accepted"),
    "K2": ("accepted", "private"),
    "K3": ("private", "tenbit"),
    "K4": ("private", "p3"),
    "K5": ("private", "hdr"),
    "K7": ("hdr",),
}


# ---- What a boot shows.


@dataclasses.dataclass
class Description:
    flush: int
    cause: str
    text: str
    colorimetry: int
    eotf: int | None  # None: the description carries no metadata

    @property
    def sdr(self) -> bool:
        """An sRGB SDR frame: colorimetry 0 and either no metadata or metadata of traditional gamma SDR (EOTF 0)."""
        return self.colorimetry == 0 and self.eotf in (None, 0)


@dataclasses.dataclass
class Edid:
    data: bytes
    problems: list[str]
    colorimetry: tuple[int, int] | None
    hdr: tuple[int, int, int, int, int] | None  # eotfs, types, max, average, min
    chromaticity: bytes
    srgb_flag: bool


@dataclasses.dataclass
class Screen:
    modes: list[str]
    wide_colour: bool | None
    hdr_support: dict[str, bool]
    hdr_output_types: set[str]


@dataclasses.dataclass
class Frames:
    held: tuple[str, ...] = ()  # The boot animation's held frames, in order.
    screen: str | None = None
    screen_count: int = 0
    sampled: int = 0  # Samples the held frames were read from.
    window: int = 0  # Non-black samples of the window the screen frame was read from.
    top: tuple[tuple[str, int], ...] = ()  # The window's most common frames and their counts.


@dataclasses.dataclass
class Observation:
    name: str
    features: str = ""
    edid: bytes = b""
    log: str = ""  # The launcher's log when the boot was read, before any suspend.
    log_after: str = ""  # And at the end.
    boot_property: str = ""
    screen: Screen | None = None
    frames: Frames = dataclasses.field(default_factory=Frames)
    suspend: "SuspendReading | None" = None
    suspend_problem: str = ""

    @property
    def descriptions(self) -> list[Description]:
        return parse_descriptions(self.log)

    @property
    def kernel_features(self) -> dict[str, bool]:
        return parse_kernel_features(self.log)

    @property
    def probe(self) -> str | None:
        found = PROBE_LINE.findall(self.log)
        return found[-1] if found else None

    def feature(self, bit: int) -> bool:
        return len(self.features) > bit and self.features[bit] == "1"


@dataclasses.dataclass
class SuspendReading:
    before: int  # descriptions "the first since reset" seen before the suspend
    after: int
    last_flush_before: int
    last_flush_after: int
    answer: str


def parse_descriptions(log: str) -> list[Description]:
    found = []
    for scanout, flush, cause, text in DESCRIPTION_LINE.findall(log):
        colourimetry = re.search(r"colorimetry=(\d+)", text)
        if scanout != "0" or not colourimetry:
            raise Failure(f"a description line that is none of the host's: {text!r}")
        # virtio_gpu_device.cpp describeFrame: "metadata=none", or "eotf=<number> primaries=...".
        eotf = re.search(r"\beotf=(\d+)", text)
        if "metadata=none" not in text and not eotf:
            raise Failure(f"a description line that is none of the host's: {text!r}")
        found.append(
            Description(
                int(flush),
                cause,
                text,
                int(colourimetry.group(1)),
                int(eotf.group(1)) if eotf else None,
            )
        )
    return found


def parse_kernel_features(log: str) -> dict[str, bool]:
    """The guest kernel's `[drm] features:` words, each `+name` true and `-name` false."""
    features: dict[str, bool] = {}
    for line in FEATURES_LINE.findall(log):
        for word in line.split():
            if word[0] in "+-":
                features[word[1:]] = word[0] == "+"
    return features


def parse_features(text: str) -> str:
    """The binary string of the GPU device's feature bits (bit n at index n) from the guest's virtio listing."""
    for line in text.splitlines():
        words = line.split()
        if len(words) == 3 and words[1] == GPU_DEVICE_ID and set(words[2]) <= {"0", "1"}:
            return words[2]
    raise Failure(f"no GPU device in the guest's virtio listing: {text!r}")


def decode_edid(data: bytes) -> Edid:
    """The blocks, the checks and the colour fields of an EDID read from the guest."""
    problems: list[str] = []
    colorimetry: tuple[int, int] | None = None
    hdr: tuple[int, int, int, int, int] | None = None
    if len(data) % EDID_BLOCK or not data:
        problems.append(f"the EDID is {len(data)} bytes, not whole blocks")
    if data[:8] != bytes.fromhex("00ffffffffffff00"):
        problems.append("the EDID has no header")
    blocks = [
        data[start : start + EDID_BLOCK]
        for start in range(0, len(data) - len(data) % EDID_BLOCK, EDID_BLOCK)
    ]
    for number, block in enumerate(blocks):
        if sum(block) % 256:
            problems.append(f"block {number} has a bad checksum")
    if len(data) >= EDID_BLOCK and data[126] != len(blocks) - 1:
        problems.append(
            f"the base block says {data[126]} extension(s), the EDID has {len(blocks) - 1}"
        )
    for number, block in enumerate(blocks[1:], 1):
        if block[0] != 0x02 or block[1] < 3:
            problems.append(f"block {number} is not a CTA-861 extension")
            continue
        end = block[2]
        if end > EDID_BLOCK - 1:
            problems.append(
                f"block {number}'s data collection ends at {end}, past the block's checksum"
            )
            continue
        offset = 4
        while offset < end:
            header = block[offset]
            kind, length = header >> 5, header & 0x1F
            if offset + 1 + length > end:
                problems.append(
                    f"block {number}'s data block at {offset} runs past the end of the collection ({end})"
                )
                break
            payload = block[offset + 1 : offset + 1 + length]
            if kind == 7 and length >= 1:
                if payload[0] == 0x05 and length == 3:
                    colorimetry = (payload[1], payload[2])
                elif payload[0] == 0x06 and length == 6:
                    hdr = (payload[1], payload[2], payload[3], payload[4], payload[5])
            offset += 1 + length
    base = data[:EDID_BLOCK]
    return Edid(
        data,
        problems,
        colorimetry,
        hdr,
        base[CHROMATICITY_OFFSET : CHROMATICITY_OFFSET + 10] if len(base) == EDID_BLOCK else b"",
        bool(len(base) == EDID_BLOCK and base[FEATURES_OFFSET] & SRGB_FEATURE_BIT),
    )


def parse_screen(dump: str) -> Screen:
    """What SurfaceFlinger says of the display's colour: its modes, wide-colour support and HDR types."""
    modes: list[str] = []
    listing = re.search(r"color modes:\n((?:    ColorMode::\S+ \(\d+\)\n)+)", dump)
    if listing:
        modes = re.findall(r"ColorMode::(\S+) \(", listing.group(1))
    wide = re.search(r"Device supports wide color: (\d)", dump)
    support = re.search(r"HWC Support: (.*)$", dump, re.MULTILINE)
    flags = {}
    if support:
        for name, value in re.findall(r"(\w+)=(true|false)", support.group(1)):
            flags[name] = value == "true"
    if not modes or wide is None or not support:
        raise Failure(
            "SurfaceFlinger's dump has no colour modes, wide-colour line or HWC support line"
        )
    # A changed dump must not read as "no HDR": every support field the rows judge and an output type are required.
    absent = [name for name in HWC_SUPPORT_FIELDS if name not in flags]
    output_types = set(re.findall(r"hdrOutputType=(\w+)", dump))
    if absent or not output_types:
        raise Failure(
            f"SurfaceFlinger's dump has no HWC support field(s) {absent}"
            if absent
            else "SurfaceFlinger's dump has no hdrOutputType"
        )
    return Screen(modes, wide.group(1) == "1", flags, output_types)


def visible_frame(frame: bytes) -> tuple[str, bool]:
    """The digest of a BGRX frame's visible channels (not its X bytes) and whether those channels are all zero."""
    channels = [frame[offset::4] for offset in range(3)]
    digest = hashlib.sha256()
    for channel in channels:
        digest.update(channel)
    return digest.hexdigest()[:16], not any(any(channel) for channel in channels)


def window_counts(
    samples: list[tuple[float, str, bool]], start: float, end: float
) -> collections.Counter:
    """How often each non-black frame digest was sampled between `start` and `end`."""
    return collections.Counter(
        digest for when, digest, black in samples if start <= when < end and not black
    )


def held_frames(samples: list[tuple[float, str, bool]], end: float) -> tuple[str, ...]:
    """The frames sampled before `end` that stayed unchanged for HELD_SECONDS, in order, each listed once in a row."""
    held: list[str] = []
    digest: str | None = None
    first = last = 0.0
    count = 0

    def close() -> None:
        if (
            digest is not None
            and count >= 2
            and last - first >= HELD_SECONDS
            and (not held or held[-1] != digest)
        ):
            held.append(digest)

    for when, sample, black in samples:
        if when >= end:
            break
        if black:
            close()
            digest, count = None, 0
        elif sample == digest:
            last = when
            count += 1
        else:
            close()
            digest, first, last, count = sample, when, when, 1
    close()
    return tuple(held)


def frames_from(samples: list[tuple[float, str, bool]], boot_done: float) -> Frames:
    counts = window_counts(
        samples, boot_done + SETTLE_SECONDS, boot_done + SETTLE_SECONDS + WINDOW_SECONDS
    )
    top = tuple(counts.most_common(TOP_FRAMES))
    end = boot_done - HELD_MARGIN_SECONDS
    return Frames(
        held_frames(samples, end),
        top[0][0] if top else None,
        top[0][1] if top else 0,
        sum(1 for when, _, black in samples if when < end and not black),
        sum(counts.values()),
        top,
    )


# ---- The rows: each reads observations and returns what is wrong.


def guest_faults(observation: Observation) -> list[str]:
    """A guest illegal instruction anywhere in a boot's whole launcher log (the repository treats it as a
    correctness blocker): the log at the boot reading and at the end, after any suspend and wake."""
    if SIGILL.search(observation.log) or SIGILL.search(observation.log_after):
        return [f"{observation.name}: the log shows a guest illegal instruction"]
    return []


def stability_problems(name: str, frames: Frames) -> list[str]:
    """What is wrong with one boot's frames as evidence: nothing held before the boot completed, or no screen
    that was still after it."""
    problems: list[str] = []
    if len(frames.held) < MIN_HELD_FRAMES:
        problems.append(
            f"{name}: the boot animation held {len(frames.held)} frame(s) before the boot "
            f"completed ({frames.sampled} samples), not {MIN_HELD_FRAMES} or more"
        )
    if frames.screen is None or frames.screen_count < STABLE_SAMPLES:
        problems.append(
            f"{name}: no stable screen frame (the most common had {frames.screen_count} of "
            f"{frames.window} samples)"
        )
    elif len(frames.top) > 1 and frames.screen_count < REST_FACTOR * frames.top[1][1]:
        problems.append(
            f"{name}: no resting screen frame (the most common had {frames.screen_count} samples, the "
            f"next {frames.top[1][1]})"
        )
    return problems


def common_problems(observation: Observation) -> list[str]:
    """What is wrong with one boot's frames and EDID. A row that compares two boots asks it of both: a reference
    whose screen was in motion agrees with a candidate whose most common frame happens to be the same."""
    name = observation.name
    problems = stability_problems(name, observation.frames)
    edid = decode_edid(observation.edid)
    problems += [f"{name} EDID: {problem}" for problem in edid.problems]
    return problems


def srgb_descriptions(observation: Observation) -> list[str]:
    """What is wrong with the descriptions the host logged: each must be sRGB SDR, and there must be one."""
    descriptions = observation.descriptions
    if not descriptions:
        return [
            f"{observation.name}: the host logged no description although the kernel negotiated the extension"
        ]
    problems = [
        f"{observation.name}: the host logged a description that is not sRGB SDR: {description.text}"
        for description in descriptions
        if not description.sdr
    ]
    first = [
        description for description in descriptions if description.cause.endswith(FIRST_DESCRIPTION)
    ]
    if len(first) != 1:
        problems.append(
            f"{observation.name}: the host logged {len(first)} first descriptions, not one"
        )
    return problems


def same_animation(left: tuple[str, ...], right: tuple[str, ...]) -> bool:
    """Whether two boots' held frames are the same animation. How far the animation has run when a boot completes
    differs, so the boot that held fewer frames (either, when they held as many) must have held a subsequence of
    the other's: each frame it held is one the other held, in the same order. A frame only one boot held, with as
    many frames held by both, is a frame that differs."""
    small, large = (left, right) if len(left) <= len(right) else (right, left)
    remaining = iter(large)
    return bool(small) and all(digest in remaining for digest in small)


def same_frames(left: Observation, right: Observation) -> list[str]:
    problems = []
    if not same_animation(left.frames.held, right.frames.held):
        problems.append(
            f"the boot animation's held frames of {left.name} {list(left.frames.held)} are not those of "
            f"{right.name} {list(right.frames.held)}"
        )
    if left.frames.screen != right.frames.screen:
        problems.append(
            f"the screen of {left.name} ({left.frames.screen}) is not {right.name}'s "
            f"({right.frames.screen})"
        )
    return problems


def srgb_edid(observation: Observation) -> list[str]:
    edid = decode_edid(observation.edid)
    problems = []
    if len(observation.edid) != EDID_BLOCK:
        problems.append(
            f"{observation.name}: the EDID is {len(observation.edid)} bytes, today's is {EDID_BLOCK}"
        )
    if edid.colorimetry or edid.hdr:
        problems.append(f"{observation.name}: the EDID has a colour block")
    if edid.chromaticity != SRGB_CHROMATICITY or not edid.srgb_flag:
        problems.append(f"{observation.name}: the EDID's chromaticity is not sRGB's")
    return problems


def row_k1(baseline: Observation, accepted: Observation) -> list[str]:
    problems = common_problems(baseline) + common_problems(accepted)
    for observation in (baseline, accepted):
        if observation.feature(FEATURE_COLOUR) or observation.feature(FEATURE_SCANOUT_10BIT):
            problems.append(f"{observation.name}: the accepted kernel negotiated a colour feature")
        if observation.descriptions:
            problems.append(f"{observation.name}: the host logged a description")
        if observation.probe is not None or observation.kernel_features.get("color"):
            problems.append(f"{observation.name}: the accepted kernel names the colour extension")
        problems += srgb_edid(observation)
    if baseline.features != accepted.features:
        problems.append(
            "the feature bits differ between the host before the extension and this one"
        )
    if baseline.edid != accepted.edid:
        problems.append("the EDID differs between the host before the extension and this one")
    return problems + same_frames(baseline, accepted)


def kernel_with_extension(observation: Observation, ten_bit: bool) -> list[str]:
    problems = []
    if not observation.feature(FEATURE_COLOUR):
        problems.append(
            f"{observation.name}: the colour feature (bit {FEATURE_COLOUR}) was not negotiated"
        )
    if observation.feature(FEATURE_SCANOUT_10BIT) != ten_bit:
        problems.append(
            f"{observation.name}: the 10-bit feature (bit {FEATURE_SCANOUT_10BIT}) is "
            f"{'off' if ten_bit else 'on'}"
        )
    if not observation.feature(FEATURE_MEMORY_REPORT):
        problems.append(
            f"{observation.name}: the memory report feature (bit {FEATURE_MEMORY_REPORT}) was lost"
        )
    features = observation.kernel_features
    if features.get("color") is not True or features.get("scanout_10bit") is not ten_bit:
        problems.append(f"{observation.name}: the kernel's feature line says {features}")
    expected = "offered" if ten_bit else "not offered"
    if observation.probe != expected:
        problems.append(
            f"{observation.name}: the kernel's probe line says the 10-bit formats are {observation.probe!r}, "
            f"not {expected!r}"
        )
    return problems


def row_k2(accepted: Observation, private: Observation) -> list[str]:
    problems = (
        common_problems(accepted)
        + common_problems(private)
        + kernel_with_extension(private, False)
        + srgb_descriptions(private)
    )
    problems += srgb_edid(private)
    if private.edid != accepted.edid:
        problems.append("the EDID differs from the accepted kernel's")
    return problems + same_frames(accepted, private)


def row_k3(private: Observation, tenbit: Observation) -> list[str]:
    problems = (
        common_problems(private)
        + common_problems(tenbit)
        + kernel_with_extension(tenbit, True)
        + srgb_descriptions(tenbit)
    )
    problems += srgb_edid(tenbit)
    if tenbit.edid != private.edid:
        problems.append("the EDID differs from the product launcher's")
    return problems + same_frames(private, tenbit)


def sdr_screen(observation: Observation) -> list[str]:
    """This release's SurfaceFlinger: NATIVE only, no wide colour, no HDR type, whatever the EDID."""
    screen = observation.screen
    if screen is None:
        return [f"{observation.name}: no SurfaceFlinger reading"]
    problems = []
    if screen.modes != ["NATIVE"] or screen.wide_colour:
        problems.append(
            f"{observation.name}: SurfaceFlinger lists {screen.modes} (wide colour {screen.wide_colour}); "
            "this release lists NATIVE only"
        )
    if any(screen.hdr_support.values()) or screen.hdr_output_types - {"SDR"}:
        problems.append(
            f"{observation.name}: SurfaceFlinger reports an HDR type: {screen.hdr_support}, "
            f"{screen.hdr_output_types}"
        )
    if observation.boot_property != "1":
        problems.append(
            f"{observation.name}: the wide-colour boot argument did not reach the guest "
            f"(ro.boot.kernarium.wide_colour is {observation.boot_property!r})"
        )
    return problems


def row_k4(private: Observation, p3: Observation) -> list[str]:
    problems = (
        common_problems(private)
        + common_problems(p3)
        + kernel_with_extension(p3, False)
        + srgb_descriptions(p3)
        + sdr_screen(p3)
    )
    edid = decode_edid(p3.edid)
    if len(p3.edid) != 2 * EDID_BLOCK:
        problems.append(f"p3: the EDID is {len(p3.edid)} bytes, not a base block and one extension")
    if edid.chromaticity != P3_CHROMATICITY or edid.srgb_flag:
        problems.append(
            f"p3: the EDID's chromaticity is {edid.chromaticity.hex()}, not Display P3's with the sRGB flag off"
        )
    if edid.colorimetry != P3_COLORIMETRY:
        problems.append(f"p3: the colorimetry block is {edid.colorimetry}, not {P3_COLORIMETRY}")
    if edid.hdr is not None:
        problems.append(f"p3: the EDID has an HDR block {edid.hdr}")
    return problems + same_frames(private, p3)


def row_k5(private: Observation, hdr: Observation) -> list[str]:
    problems = (
        common_problems(private)
        + common_problems(hdr)
        + kernel_with_extension(hdr, False)
        + srgb_descriptions(hdr)
        + sdr_screen(hdr)
    )
    edid = decode_edid(hdr.edid)
    if len(hdr.edid) != 2 * EDID_BLOCK:
        problems.append(
            f"hdr: the EDID is {len(hdr.edid)} bytes, not a base block and one extension"
        )
    if edid.chromaticity != P3_CHROMATICITY or edid.srgb_flag:
        problems.append(
            f"hdr: the EDID's chromaticity is {edid.chromaticity.hex()}, not Display P3's with the sRGB flag off"
        )
    if edid.colorimetry != HDR_COLORIMETRY:
        problems.append(f"hdr: the colorimetry block is {edid.colorimetry}, not {HDR_COLORIMETRY}")
    if edid.hdr != (HDR_EOTFS_BOTH, 1, HDR_CODE, HDR_CODE, 64):
        problems.append(f"hdr: the HDR block is {edid.hdr}, not PQ and HLG with code {HDR_CODE}")
    return problems + same_frames(private, hdr)


def row_k7(hdr: Observation) -> list[str]:
    reading = hdr.suspend
    if reading is None:
        return [f"hdr: the suspend was not completed: {hdr.suspend_problem or 'not run'}"]
    problems = []
    if "suspended" not in reading.answer:
        problems.append(f"the host's suspend answered {reading.answer!r}")
    # The host kept the description it held and cleared "described since reset" on the wake; the kernel's notifier
    # cleared its own record of what it sent, so the next commit described the frame again.
    if reading.after != reading.before + 1:
        problems.append(
            f"the host logged {reading.after - reading.before} first description(s) after the wake, "
            "not one"
        )
    if reading.last_flush_after <= reading.last_flush_before:
        problems.append(
            f"the description after the wake applies from flush {reading.last_flush_after}, "
            f"not after flush {reading.last_flush_before}"
        )
    problems += [
        f"hdr: a description after the wake is not sRGB SDR: {description.text}"
        for description in parse_descriptions(hdr.log_after)
        if not description.sdr
    ]
    return problems


# ---- Booting and reading a guest.


def adb_binary(adb: str, serial: str, command: str, seconds: int = 60) -> bytes:
    result = subprocess.run(
        [adb, "-s", serial, "exec-out", command],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=seconds,
        check=False,
    )
    if result.returncode != 0:
        raise Failure(
            f"adb exec-out {command!r} exited {result.returncode}: {result.stderr.decode(errors='replace')}"
        )
    return result.stdout


class Sampler(threading.Thread):
    """Reads whole frames of the launcher's VNC display as fast as it serves them."""

    def __init__(self, port: int) -> None:
        super().__init__(daemon=True)
        self.port = port
        self.samples: list[tuple[float, str, bool]] = []
        self.stopping = threading.Event()

    def run(self) -> None:
        import run_android_wide_render_targets as wide  # The one reader of the launcher's VNC display.

        while not self.stopping.is_set():
            try:
                _, _, frame = wide.grab_screen(self.port, GRAB_SECONDS)
            except (OSError, RuntimeError):
                self.stopping.wait(0.5)
                continue
            digest, black = visible_frame(frame)
            self.samples.append((time.monotonic(), digest, black))
            self.stopping.wait(0.2)

    def stop(self) -> None:
        self.stopping.set()
        self.join(timeout=GRAB_SECONDS + 10)


class Console:
    """The guest's management console: one datagram request, one reply (the host's own suspend and wake)."""

    MAGIC, VERSION, DATA = 0xCAFEBABE, 2, 512

    def __init__(self, scratch: pathlib.Path) -> None:
        self.scratch = scratch

    def socket_path(self) -> pathlib.Path:
        found = sorted(glob.glob(str(self.scratch / "uml-kern*" / "mconsole")))
        if len(found) != 1:
            raise Failure(f"the guest's management console is {found!r}, not one socket")
        return pathlib.Path(found[0])

    def exchange(self, command: str, seconds: float = 30) -> tuple[int, str]:
        """One request on a fresh socket: the reply's error flag and text."""
        reply = self.scratch / "mc-reply"
        endpoint = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        try:
            reply.unlink(missing_ok=True)
            endpoint.bind(str(reply))
            data = command.encode()
            endpoint.sendto(
                struct.pack("<III", self.MAGIC, self.VERSION, len(data))
                + data.ljust(self.DATA, b"\0"),
                str(self.socket_path()),
            )
            endpoint.settimeout(seconds)
            try:
                answer = endpoint.recv(12 + self.DATA)
            except socket.timeout:
                raise Failure(f"mconsole {command}: no reply in {seconds:.0f} s") from None
            error, _, length = struct.unpack_from("<III", answer)
            return error, answer[12 : 12 + length].decode(errors="replace").rstrip("\0")
        finally:
            endpoint.close()
            reply.unlink(missing_ok=True)

    def request(self, command: str, seconds: float = 30) -> str:
        error, text = self.exchange(command, seconds)
        if error:
            raise Failure(f"mconsole {command} failed: {text!r}")
        return text

    def suspend(self) -> str:
        """The host's suspend as the product sends it (darwin/device/mconsole/guest_console.cpp): a guest that
        answers busy, because a wake source of its own ended the attempt, is asked again."""
        deadline = time.monotonic() + SUSPEND_SECONDS
        asks = 0
        while True:
            asks += 1
            error, text = self.exchange("suspend", max(1.0, deadline - time.monotonic()))
            if not error:
                return text
            if (
                not text.startswith(SUSPEND_BUSY)
                or time.monotonic() + SUSPEND_RETRY_SECONDS >= deadline
            ):
                raise Failure(f"mconsole suspend failed after {asks} ask(s): {text!r}")
            time.sleep(SUSPEND_RETRY_SECONDS)


def count_first(log: str) -> tuple[int, int]:
    firsts = [d for d in parse_descriptions(log) if d.cause.endswith(FIRST_DESCRIPTION)]
    return len(firsts), (firsts[-1].flush if firsts else 0)


def wait_for(description: str, seconds: float, check) -> None:
    deadline = time.monotonic() + seconds
    message: str | None = "not checked"
    while time.monotonic() < deadline:
        message = check()
        if message is None:
            return
        time.sleep(1)
    raise Failure(f"{description}: {message}")


def suspend_and_wake(
    device: guest_proc.Device, console: Console, log_path: pathlib.Path
) -> SuspendReading:
    before, last_before = count_first(log_path.read_text(errors="replace"))
    answer = console.suspend()
    time.sleep(4)
    console.request("wake", 30)
    wait_for(
        "the guest answers after the wake",
        120,
        lambda: (
            None
            if device.connect() and device.shell("getprop sys.boot_completed") == "1"
            else "no answer"
        ),
    )
    # The logo of the setup wizard keeps committing frames; the first commit after the wake describes again.
    wait_for(
        "the host logs the next description",
        120,
        lambda: (
            None if count_first(log_path.read_text(errors="replace"))[0] > before else "none yet"
        ),
    )
    after, last_after = count_first(log_path.read_text(errors="replace"))
    return SuspendReading(before, after, last_before, last_after, answer)


def observe(name: str, options: argparse.Namespace, adb: str, scratch: pathlib.Path) -> Observation:
    emulator_option, arguments = CONFIGURATIONS[name]
    emulator = getattr(options, emulator_option)
    directory = scratch / name
    directory.mkdir()
    # Short, so the management console's socket path stays within sun_path.
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-clx-"))
    log_path = directory / "launcher.log"
    serial = f"127.0.0.1:{options.adb_port}"
    launch = [
        sys.executable,
        str(guest_proc.LAUNCHER),
        "--instance",
        str(directory / "instance"),
        "--adb",
        adb,
        "--adb-port",
        str(options.adb_port),
        "--display",
        "vnc",
        "--vnc-port",
        str(options.vnc_port),
        "--cpus",
        str(options.cpus),
        "--dpi",
        DPI,
        "--boot-timeout",
        str(options.boot_timeout),
        "--audio-output",
        "null",
        "--emulator",
        str(emulator),
    ]
    if options.release:
        launch += ["--release", str(options.release)]
    launch += [f"--launcher-argument={argument}" for argument in arguments]
    sampler = Sampler(options.vnc_port)
    guest: subprocess.Popen | None = None
    result = Observation(name)
    try:
        with open(log_path, "wb") as log:
            guest = subprocess.Popen(
                launch,
                stdin=subprocess.DEVNULL,
                stdout=log,
                stderr=subprocess.STDOUT,
                env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1", "TMPDIR": str(private)},
            )
        sampler.start()
        device = guest_proc.Device(adb, serial)
        guest_proc.wait_booted(device, options.boot_timeout, guest)
        boot_done = time.monotonic()
        result.features = parse_features(
            device.shell(
                "for d in /sys/bus/virtio/devices/virtio*; do echo $d $(cat $d/device 2>/dev/null) "
                "$(cat $d/features 2>/dev/null); done"
            )
        )
        result.edid = adb_binary(adb, serial, "cat /sys/class/drm/card0-Virtual-1/edid")
        result.boot_property = device.shell("getprop ro.boot.kernarium.wide_colour")
        time.sleep(SETTLE_SECONDS + WINDOW_SECONDS + 2)
        result.frames = frames_from(sampler.samples, boot_done)
        result.screen = parse_screen(
            device.run("-s", serial, "shell", "dumpsys SurfaceFlinger", timeout=120).stdout
        )
        result.log = log_path.read_text(errors="replace")
        if name == "hdr" and "K7" in options.rows:
            try:
                result.suspend = suspend_and_wake(device, Console(private), log_path)
            except Failure as problem:
                result.suspend_problem = str(problem)
    finally:
        sampler.stop()
        if guest is not None:
            guest_proc.stop_launcher(guest)
            subprocess.run(
                [adb, "disconnect", serial],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=30,
                check=False,
            )
        shutil.rmtree(private, ignore_errors=True)
    result.log_after = log_path.read_text(errors="replace")
    if options.evidence:
        shutil.copyfile(log_path, options.evidence / f"{name}.log")
    return result


def summary(observation: Observation) -> str:
    descriptions = observation.descriptions
    edid = decode_edid(observation.edid) if observation.edid else None
    lines = [
        f"{observation.name}: features 21/22/23 = {int(observation.feature(21))}/{int(observation.feature(22))}/"
        f"{int(observation.feature(23))}; kernel {observation.kernel_features}; probe {observation.probe!r}",
        f"  EDID {len(observation.edid)} bytes sha256 {hashlib.sha256(observation.edid).hexdigest()[:16]}"
        + (f", colorimetry {edid.colorimetry}, HDR {edid.hdr}" if edid else ""),
        f"  {len(descriptions)} host description(s): "
        + "; ".join(f"flush {d.flush} {d.text}" for d in descriptions[:3])
        + (" ..." if len(descriptions) > 3 else ""),
        f"  frames: boot animation held {list(observation.frames.held)} of {observation.frames.sampled} samples, "
        f"screen {observation.frames.screen} x{observation.frames.screen_count} of {observation.frames.window}; "
        f"window top {list(observation.frames.top)}",
    ]
    if observation.screen:
        lines.append(
            f"  SurfaceFlinger: modes {observation.screen.modes}, wide colour {observation.screen.wide_colour}, "
            f"hdr {observation.screen.hdr_support}, output types {sorted(observation.screen.hdr_output_types)}"
        )
    if observation.suspend:
        lines.append(f"  suspend: {observation.suspend}")
    return "\n".join(lines)


def evaluate(row: str, observations: dict[str, Observation]) -> list[str]:
    pair = [observations[name] for name in ROWS[row]]
    faults = [problem for observation in pair for problem in guest_faults(observation)]
    return faults + {
        "K1": row_k1,
        "K2": row_k2,
        "K3": row_k3,
        "K4": row_k4,
        "K5": row_k5,
        "K7": row_k7,
    }[row](*pair)


def needed_emulators(rows: list[str]) -> set[str]:
    return {CONFIGURATIONS[name][0] for row in rows for name in ROWS[row]}


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--release", type=pathlib.Path, help="release directory (default: the accepted release)"
    )
    parser.add_argument("--adb", default="adb")
    parser.add_argument(
        "--baseline-emulator",
        type=pathlib.Path,
        help="the Android macOS executable of the host before the extension (K1)",
    )
    parser.add_argument(
        "--accepted-emulator",
        type=pathlib.Path,
        help="this host's Android macOS executable with the accepted kernel (K1, K2)",
    )
    parser.add_argument(
        "--private-emulator",
        type=pathlib.Path,
        help="this host's Android macOS executable with the kernel that has the extension",
    )
    parser.add_argument(
        "--test-emulator",
        type=pathlib.Path,
        help="the colour test launcher with the kernel that has the extension (K3 to K7)",
    )
    parser.add_argument(
        "--rows", default=",".join(ROWS), help="rows to run, comma separated (default: all)"
    )
    parser.add_argument(
        "--evidence", type=pathlib.Path, help="a directory for each boot's launcher log"
    )
    parser.add_argument(
        "--adb-port",
        type=int,
        default=slot_ports.slot_port(slot_ports.ADB_OFFSET, DEFAULT_ADB_PORT),
        help="loopback port the launcher forwards adbd to (default: the guest slot's first port)",
    )
    parser.add_argument(
        "--vnc-port",
        type=int,
        default=slot_ports.slot_port(VNC_OFFSET, DEFAULT_VNC_PORT),
        help="loopback port of the launcher's VNC display (default: the guest slot's second port)",
    )
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--boot-timeout", type=int, default=900)
    return parser


def main() -> int:
    parser = build_parser()
    options = parser.parse_args()
    options.rows = [row.strip() for row in options.rows.split(",") if row.strip()]
    unknown = [row for row in options.rows if row not in ROWS]
    if unknown:
        parser.error(f"unknown rows {unknown}; the rows are {list(ROWS)}")
    missing = [
        name for name in sorted(needed_emulators(options.rows)) if getattr(options, name) is None
    ]
    if missing:
        parser.error(
            "these rows need " + ", ".join("--" + name.replace("_", "-") for name in missing)
        )
    if options.evidence:
        options.evidence.mkdir(parents=True, exist_ok=True)
    adb = shutil.which(options.adb) or options.adb
    for name in guest_proc.TERMINATION_SIGNALS:
        signal.signal(name, guest_proc.terminate_on_signal)
    boots = [name for name in CONFIGURATIONS if any(name in ROWS[row] for row in options.rows)]
    observations: dict[str, Observation] = {}
    with tempfile.TemporaryDirectory(prefix="android-colour-extension-") as scratch_name:
        try:
            for name in boots:
                print(f"== boot {name}")
                observations[name] = observe(name, options, adb, pathlib.Path(scratch_name))
                print(summary(observations[name]), flush=True)
        except (Failure, subprocess.TimeoutExpired, OSError) as problem:
            print(f"FAIL: {problem!r}", file=sys.stderr)
            return 1
    verdicts: dict[str, list[str]] = {}
    for row in options.rows:
        verdicts[row] = evaluate(row, observations)
        print(
            f"{'PASS' if not verdicts[row] else 'FAIL'} {row}"
            + "".join(f"\n  {problem}" for problem in verdicts[row])
        )
    failed = [row for row, problems in verdicts.items() if problems]
    print(f"{len(options.rows) - len(failed)} of {len(options.rows)} rows passed")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
