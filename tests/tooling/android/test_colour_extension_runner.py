#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The colour extension runner's reading of a guest and its judgment of each row.

run_android_colour_extension.py boots the Android release once per
configuration and reads the host's log, the guest's virtio listing and EDID,
SurfaceFlinger's dump and the frames of the launcher's display. The fixtures in
colour_extension/ are synthetic inputs in the shape the runner reads, not
captured output: the EDIDs the host's builder writes for today's display, for a
Display P3 display and for a P3 display with HDR; the launcher's log lines of
the accepted kernel, of the kernel with the extension (without and with the
10-bit scanout formats) and of a suspend and wake; a virtio listing and the part
of SurfaceFlinger's dump that is about colour. Every row passes on the
observations those make and fails, with its own message, on each way the
observation can differ: a feature the accepted kernel should not negotiate, a
description that is not sRGB SDR, a missing or duplicated first description, an
EDID with the wrong blocks, a screen that lists a colour mode this release does
not, a boot that did not settle, a frame that differs from the baseline's, and
a guest illegal instruction in any participating boot's log.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import contextlib
import dataclasses
import importlib.util
import io
import pathlib
import sys
import tempfile
import unittest
from unittest import mock

HERE = pathlib.Path(__file__).resolve().parent
SCRIPT = HERE.parents[1] / "integration/android/run_android_colour_extension.py"
FIXTURES = HERE / "colour_extension"
sys.path.insert(0, str(SCRIPT.parent))
SPEC = importlib.util.spec_from_file_location("run_android_colour_extension", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
# Dataclasses resolve their annotations through sys.modules.
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)

Failure = runner.Failure


def text(name: str) -> str:
    return (FIXTURES / name).read_text()


def edid(name: str) -> bytes:
    return bytes.fromhex("".join(text(name).split()))


SRGB, P3, HDR = edid("edid-srgb.hex"), edid("edid-p3.hex"), edid("edid-p3-hdr.hex")


def edited(data: bytes, old: bytes, new: bytes) -> bytes:
    """The EDID with `old` replaced by `new` (the same length) and each block's checksum made right again."""
    assert len(old) == len(new) and data.count(old) == 1
    changed = bytearray(data.replace(old, new))
    for end in range(127, len(changed), 128):
        changed[end] = 0
        changed[end] = -sum(changed[end - 127 : end + 1]) % 256
    return bytes(changed)


def listing(*bits: int) -> str:
    """A GPU device's feature string with the bits set, as the guest's listing prints it."""
    string = ["0"] * 64
    for bit in bits:
        string[bit] = "1"
    return "".join(string)


GOOD_FRAMES = runner.Frames(("held-a", "held-b"), "screen-frame", 30)
NATIVE_SCREEN = runner.parse_screen(text("surfaceflinger.txt"))


def observation(
    name: str,
    features: str,
    edid_bytes: bytes,
    log: str,
    *,
    screen=None,
    boot_property: str = "",
    frames: runner.Frames = GOOD_FRAMES,
    suspend=None,
    log_after: str | None = None,
):
    return runner.Observation(
        name,
        features,
        edid_bytes,
        log,
        log if log_after is None else log_after,
        boot_property,
        screen,
        dataclasses.replace(frames),
        suspend,
    )


def metadata(eotf: int, colorimetry: int = 0) -> str:
    """The host's description text with metadata (virtio_gpu_device.cpp describeFrame)."""
    return (
        f"colorimetry={colorimetry} eotf={eotf} primaries=(34000,16000)(13250,34500)(7500,3000) "
        "white=(15635,16450) max_luminance=1000 min_luminance=5 max_cll=0 max_fall=0"
    )


def baseline() -> runner.Observation:
    return observation(
        "baseline", listing(23), SRGB, text("launcher-accepted.log"), screen=NATIVE_SCREEN
    )


def accepted() -> runner.Observation:
    return observation(
        "accepted", listing(23), SRGB, text("launcher-accepted.log"), screen=NATIVE_SCREEN
    )


def private() -> runner.Observation:
    return observation(
        "private", listing(22, 23), SRGB, text("launcher-private.log"), screen=NATIVE_SCREEN
    )


def tenbit() -> runner.Observation:
    return observation(
        "tenbit", listing(21, 22, 23), SRGB, text("launcher-tenbit.log"), screen=NATIVE_SCREEN
    )


def p3() -> runner.Observation:
    return observation(
        "p3",
        listing(22, 23),
        P3,
        text("launcher-private.log"),
        screen=NATIVE_SCREEN,
        boot_property="1",
    )


def hdr() -> runner.Observation:
    return observation(
        "hdr",
        listing(22, 23),
        HDR,
        text("launcher-private.log"),
        screen=NATIVE_SCREEN,
        boot_property="1",
        log_after=text("launcher-suspended.log"),
        suspend=runner.SuspendReading(1, 2, 1, 2639, "suspended, synced"),
    )


class ReadingTest(unittest.TestCase):
    def test_the_feature_bits_of_the_gpu_device(self) -> None:
        self.assertEqual(runner.parse_features(text("virtio.txt"))[21:24], "011")
        self.assertEqual(
            runner.parse_features(f"/sys/bus/virtio/devices/virtio0 0x0010 {listing(23)}\n")[23],
            "1",
        )

    def test_a_listing_without_a_gpu_device_is_a_failure(self) -> None:
        for listing_text in (
            "",
            "/sys/bus/virtio/devices/virtio1\n",
            f"/sys/bus/virtio/devices/virtio1 0x0003 {listing(23)}\n",
            "/sys/bus/virtio/devices/virtio0 0x0010 not-bits\n",
        ):
            with self.subTest(listing_text), self.assertRaises(Failure):
                runner.parse_features(listing_text)

    def test_the_kernels_feature_words_and_probe_line(self) -> None:
        log = text("launcher-private.log")
        features = runner.parse_kernel_features(log)
        self.assertIs(features["color"], True)
        self.assertIs(features["scanout_10bit"], False)
        self.assertIs(features["memory_report"], True)
        self.assertEqual(private().probe, "not offered")
        self.assertEqual(tenbit().probe, "offered")
        self.assertTrue(runner.parse_kernel_features(tenbit().log)["scanout_10bit"])
        self.assertNotIn("color", runner.parse_kernel_features(text("launcher-accepted.log")))
        self.assertIsNone(accepted().probe)

    def test_the_hosts_descriptions(self) -> None:
        found = runner.parse_descriptions(text("launcher-private.log"))
        self.assertEqual(
            [(d.flush, d.sdr, d.cause) for d in found],
            [(1, True, "command, the first since reset")],
        )
        self.assertEqual(runner.parse_descriptions(text("launcher-accepted.log")), [])
        suspended = runner.parse_descriptions(text("launcher-suspended.log"))
        self.assertEqual([d.flush for d in suspended], [1, 2639])
        self.assertEqual(runner.count_first(text("launcher-suspended.log")), (2, 2639))
        self.assertEqual(runner.count_first(text("launcher-accepted.log")), (0, 0))

    def test_a_description_that_is_not_srgb_sdr_is_seen(self) -> None:
        wide = (
            "Virtio-GPU: scanout 0 frame description from flush 7 (command): colorimetry=9 metadata=none\n"
            f"Virtio-GPU: scanout 0 frame description from flush 8 (command): {metadata(2)}\n"
            f"Virtio-GPU: scanout 0 frame description from flush 9 (command): {metadata(0, colorimetry=9)}\n"
        )
        self.assertEqual([d.sdr for d in runner.parse_descriptions(wide)], [False, False, False])

    def test_metadata_of_traditional_gamma_sdr_is_sdr(self) -> None:
        # virtio_gpu_uml.h: eotf 0 with metadata, and no metadata, both describe an SDR frame.
        found = runner.parse_descriptions(
            f"Virtio-GPU: scanout 0 frame description from flush 8 (command): {metadata(0)}\n"
        )
        self.assertEqual([(d.eotf, d.sdr) for d in found], [(0, True)])

    def test_a_description_with_neither_metadata_nor_an_eotf_is_a_failure(self) -> None:
        with self.assertRaises(Failure):
            runner.parse_descriptions(
                "Virtio-GPU: scanout 0 frame description from flush 8 (command): colorimetry=0\n"
            )

    def test_a_description_of_another_scanout_or_without_colorimetry_is_a_failure(self) -> None:
        for line in (
            "Virtio-GPU: scanout 1 frame description from flush 1 (command): colorimetry=0 metadata=none\n",
            "Virtio-GPU: scanout 0 frame description from flush 1 (command): metadata=none\n",
        ):
            with self.subTest(line), self.assertRaises(Failure):
                runner.parse_descriptions(line)

    def test_the_edids(self) -> None:
        srgb = runner.decode_edid(SRGB)
        self.assertEqual(
            (srgb.problems, srgb.colorimetry, srgb.hdr, srgb.srgb_flag), ([], None, None, True)
        )
        self.assertEqual(srgb.chromaticity, runner.SRGB_CHROMATICITY)
        wide = runner.decode_edid(P3)
        self.assertEqual(
            (wide.problems, wide.colorimetry, wide.hdr, wide.srgb_flag),
            ([], runner.P3_COLORIMETRY, None, False),
        )
        self.assertEqual(wide.chromaticity, runner.P3_CHROMATICITY)
        high = runner.decode_edid(HDR)
        self.assertEqual((high.problems, high.colorimetry), ([], runner.HDR_COLORIMETRY))
        self.assertEqual(high.hdr, (runner.HDR_EOTFS_BOTH, 1, runner.HDR_CODE, runner.HDR_CODE, 64))
        self.assertEqual((len(SRGB), len(P3), len(HDR)), (128, 256, 256))

    def test_an_edid_that_is_wrong_is_described(self) -> None:
        def corrupt(data: bytes, index: int) -> bytes:
            changed = bytearray(data)
            changed[index] ^= 0x10
            return bytes(changed)

        cases = {
            "empty": (b"", "not whole blocks"),
            "partial": (HDR[:200], "not whole blocks"),
            "header": (corrupt(SRGB, 0), "no header"),
            "base checksum": (corrupt(SRGB, 0x40), "block 0 has a bad checksum"),
            "extension checksum": (corrupt(HDR, 0x80 + 0x20), "block 1 has a bad checksum"),
            "extension count": (HDR[:128], "base block says 1 extension(s), the EDID has 0"),
            "not CTA": (
                HDR[:128] + bytes([0x70, 3]) + HDR[130:255] + bytes([0]),
                "not a CTA-861 extension",
            ),
        }
        for name, (data, expected) in cases.items():
            with self.subTest(name):
                problems = runner.decode_edid(data).problems
                self.assertTrue(any(expected in problem for problem in problems), problems)

    def test_a_malformed_extension_is_described_and_never_read_past_its_bounds(self) -> None:
        cases = {
            "end past the block": (
                edited(P3, P3[0x80:0x83], bytes([0x02, 0x03, 200])),
                "past the block's checksum",
            ),
            "data block past the end": (
                edited(P3, bytes.fromhex("e30500"), bytes.fromhex("e70500")),
                "runs past the end of the collection",
            ),
        }
        for name, (data, expected) in cases.items():
            with self.subTest(name):
                problems = runner.decode_edid(data).problems
                self.assertTrue(any(expected in problem for problem in problems), problems)
        # A data block that ends exactly at the collection's end is read in full.
        self.assertEqual(runner.decode_edid(P3).colorimetry, runner.P3_COLORIMETRY)

    def test_what_surfaceflinger_says_of_colour(self) -> None:
        self.assertEqual(
            (NATIVE_SCREEN.modes, NATIVE_SCREEN.wide_colour, NATIVE_SCREEN.hdr_output_types),
            (["NATIVE"], False, {"SDR"}),
        )
        self.assertEqual(
            sorted(NATIVE_SCREEN.hdr_support), ["dv", "hdr10", "hdr10plus", "hlg", "wideColorGamut"]
        )
        self.assertFalse(any(NATIVE_SCREEN.hdr_support.values()))
        wide = runner.parse_screen(
            text("surfaceflinger.txt")
            .replace(
                "    ColorMode::NATIVE (0)\n",
                "    ColorMode::NATIVE (0)\n    ColorMode::DISPLAY_P3 (9)\n",
            )
            .replace("wide color: 0", "wide color: 1")
            .replace("hlg=false", "hlg=true")
        )
        self.assertEqual(
            (wide.modes, wide.wide_colour, wide.hdr_support["hlg"]),
            (["NATIVE", "DISPLAY_P3"], True, True),
        )

    def test_a_dump_without_the_colour_lines_is_a_failure(self) -> None:
        dump = text("surfaceflinger.txt")
        support = "wideColorGamut=false hdr10plus=false hdr10=false hlg=false dv=false metadata=0"
        for name, broken in {
            "modes": dump.replace("color modes:", "colour modes:"),
            "wide": dump.replace("Device supports wide color", "Device wide color"),
            "hwc": dump.replace("HWC Support:", "HWC:"),
            "empty": "",
            # A changed dump must not read as "no HDR".
            "support without fields": dump.replace(support, "format changed"),
            "support missing a field": dump.replace(" hlg=false", ""),
            "no output type": dump.replace("hdrOutputType=SDR", "hdrType=SDR"),
        }.items():
            with self.subTest(name), self.assertRaises(Failure):
                runner.parse_screen(broken)


class FramesTest(unittest.TestCase):
    def samples(self, start: float, *runs: tuple[str, int, bool]) -> list[tuple[float, str, bool]]:
        """Samples every 0.4 s from `start`: each run is (digest, count, black)."""
        found = []
        when = start
        for digest, count, black in runs:
            for _ in range(count):
                found.append((when, digest, black))
                when += 0.4
        return found

    def test_the_held_frames_are_the_frames_unchanged_for_a_second_in_order(self) -> None:
        samples = self.samples(
            0.0,
            ("black", 5, True),
            ("flash", 2, False),
            ("a", 8, False),
            ("flash", 1, False),
            ("b", 20, False),
            ("blip", 1, False),
            ("c", 14, False),
        )
        self.assertEqual(runner.held_frames(samples, 1000.0), ("a", "b", "c"))

    def test_the_held_frames_end_where_the_boot_did(self) -> None:
        samples = self.samples(0.0, ("a", 8, False), ("b", 20, False), ("c", 14, False))
        end = 8 * 0.4 + 20 * 0.4 + 2.5 * 0.4  # Three samples of c, 0.8 s: not yet held.
        self.assertEqual(runner.held_frames(samples, end), ("a", "b"))
        self.assertEqual(runner.held_frames(samples, end + 0.4 * 1.5), ("a", "b", "c"))

    def test_a_slow_sampler_holds_a_frame_with_two_samples_a_second_apart(self) -> None:
        samples = [
            (0.0, "a", False),
            (1.2, "a", False),
            (2.4, "b", False),
            (3.6, "b", False),
            (4.8, "c", False),
            (5.2, "c", False),
        ]
        self.assertEqual(runner.held_frames(samples, 1000.0), ("a", "b"))

    def test_one_held_frame_interrupted_by_a_blip_is_listed_once_and_black_ends_a_run(self) -> None:
        samples = self.samples(
            0.0,
            ("a", 6, False),
            ("blip", 1, False),
            ("a", 6, False),
            ("black", 1, True),
            ("a", 3, False),
            ("black", 3, True),
            ("b", 3, False),
            ("black", 1, True),
            ("b", 3, False),
        )
        self.assertEqual(runner.held_frames(samples, 1000.0), ("a",))
        self.assertEqual(runner.held_frames([], 1000.0), ())
        self.assertEqual(runner.held_frames(self.samples(0.0, ("black", 9, True)), 1000.0), ())

    def test_the_held_frames_and_the_screen_come_from_their_windows(self) -> None:
        done = 100.0
        samples = self.samples(done - 20, ("a", 20, False), ("b", 5, False))
        samples += self.samples(
            done - 1.5, ("fade", 3, False)
        )  # Within the margin before the boot was read.
        samples += [(done + 5, "too-soon", False)] * 50
        samples += self.samples(done + 12, ("rest", 20, False)) + [(done + 20, "black", True)] * 40
        samples += [(done + 45, "late", False)] * 60
        frames = runner.frames_from(samples, done)
        self.assertEqual(
            (frames.held, frames.screen, frames.screen_count, frames.sampled, frames.window),
            (("a", "b"), "rest", 20, 25, 20),
        )
        self.assertEqual(frames.top, (("rest", 20),))

    def test_no_frame_in_a_window_is_none(self) -> None:
        frames = runner.frames_from([(1.0, "x", True)], 100.0)
        self.assertEqual(
            (frames.held, frames.screen, frames.screen_count, frames.sampled, frames.window),
            ((), None, 0, 0, 0),
        )

    def test_the_screen_window_is_half_open(self) -> None:
        done = 50.0
        end = done + runner.SETTLE_SECONDS + runner.WINDOW_SECONDS
        samples = [
            (done, "before", False),
            (done + runner.SETTLE_SECONDS, "start", False),
            (end, "past", False),
        ]
        self.assertEqual(runner.frames_from(samples, done).screen, "start")


class VisibleFrameTest(unittest.TestCase):
    def test_the_x_byte_of_a_pixel_is_not_a_colour(self) -> None:
        one = bytes([1, 2, 3, 0, 4, 5, 6, 0])
        other = bytes([1, 2, 3, 255, 4, 5, 6, 7])
        self.assertEqual(runner.visible_frame(one), runner.visible_frame(other))
        self.assertFalse(runner.visible_frame(one)[1])
        self.assertNotEqual(
            runner.visible_frame(one)[0], runner.visible_frame(bytes([1, 2, 3, 0, 4, 5, 7, 0]))[0]
        )

    def test_a_frame_with_only_x_bytes_is_black(self) -> None:
        self.assertTrue(runner.visible_frame(bytes([0, 0, 0, 255] * 4))[1])
        self.assertTrue(runner.visible_frame(b"")[1])
        # Blue, green and red each count: one lit channel anywhere is not black.
        for lit in range(3):
            frame = bytearray(16)
            frame[8 + lit] = 1
            self.assertFalse(runner.visible_frame(bytes(frame))[1])


class RowTest(unittest.TestCase):
    def assertFails(self, problems: list[str], expected: str) -> None:
        self.assertTrue(any(expected in problem for problem in problems), problems)

    def test_every_row_passes_on_the_synthetic_fixtures(self) -> None:
        self.assertEqual(runner.row_k1(baseline(), accepted()), [])
        self.assertEqual(runner.row_k2(accepted(), private()), [])
        self.assertEqual(runner.row_k3(private(), tenbit()), [])
        self.assertEqual(runner.row_k4(private(), p3()), [])
        self.assertEqual(runner.row_k5(private(), hdr()), [])
        self.assertEqual(runner.row_k7(hdr()), [])

    def test_the_rows_are_evaluated_from_their_boots(self) -> None:
        boots = {
            "baseline": baseline(),
            "accepted": accepted(),
            "private": private(),
            "tenbit": tenbit(),
            "p3": p3(),
            "hdr": hdr(),
        }
        for row in runner.ROWS:
            with self.subTest(row):
                self.assertEqual(runner.evaluate(row, boots), [])
        boots["hdr"].suspend = None
        boots["hdr"].suspend_problem = "no socket"
        self.assertFails(runner.evaluate("K7", boots), "no socket")

    def test_a_guest_illegal_instruction_in_any_participating_boot_fails_the_row(self) -> None:
        # Every boot of a row, the reference as well as the one under test, and the log at the end (after the K7
        # wake) as well as at the boot reading, whichever rows were selected.
        for row, names in runner.ROWS.items():
            for name in names:
                for field in ("log", "log_after"):
                    for line in (
                        "Linux: SIGILL in task 1234\n",
                        "traps: init illegal instruction ip:0x1\n",
                    ):
                        with self.subTest(row=row, boot=name, field=field, line=line):
                            boots = {
                                "baseline": baseline(),
                                "accepted": accepted(),
                                "private": private(),
                                "tenbit": tenbit(),
                                "p3": p3(),
                                "hdr": hdr(),
                            }
                            setattr(boots[name], field, getattr(boots[name], field) + line)
                            self.assertFails(
                                runner.evaluate(row, boots),
                                f"{name}: the log shows a guest illegal instruction",
                            )

    def test_a_boot_that_did_not_settle_fails(self) -> None:
        for frames, expected in (
            (
                runner.Frames((), "s", 30, 40),
                "held 0 frame(s) before the boot completed (40 samples)",
            ),
            (runner.Frames(("a", "b"), None, 0), "no stable screen frame"),
            (runner.Frames(("a", "b"), "s", 2), "no stable screen frame"),
            # The screen was in motion: no frame is at rest.
            (
                runner.Frames(("a", "b"), "s", 14, 40, 30, (("s", 14), ("t", 8))),
                "no resting screen frame (the most common had 14 samples, the next 8)",
            ),
        ):
            with self.subTest(frames):
                bad = private()
                bad.frames = frames
                self.assertFails(runner.row_k2(accepted(), bad), expected)

    def test_both_boots_of_a_comparison_must_rest(self) -> None:
        # A reference whose two most common frames have 30 and 29 samples was in motion, so a candidate whose most
        # common frame is the same one agrees with nothing: the reference is held to the criterion as the candidate is.
        moving = runner.Frames(
            ("held-a", "held-b"),
            "screen-frame",
            30,
            100,
            60,
            (("screen-frame", 30), ("other-frame", 29)),
        )
        for row, names in runner.ROWS.items():
            if len(names) < 2:
                continue  # K7 compares nothing: its one boot's screen is not read against another's.
            for name in names:
                with self.subTest(row=row, boot=name):
                    boots = {
                        "baseline": baseline(),
                        "accepted": accepted(),
                        "private": private(),
                        "tenbit": tenbit(),
                        "p3": p3(),
                        "hdr": hdr(),
                    }
                    self.assertEqual(runner.evaluate(row, boots), [])
                    boots[name].frames = dataclasses.replace(moving)
                    self.assertFails(
                        runner.evaluate(row, boots),
                        f"{name}: no resting screen frame (the most common had 30 samples, the next 29)",
                    )

    def test_k1_fails_where_the_accepted_kernel_differs(self) -> None:
        cases = {
            "negotiated colour": (
                lambda o: setattr(o, "features", listing(22, 23)),
                "negotiated a colour feature",
            ),
            "negotiated 10-bit": (
                lambda o: setattr(o, "features", listing(21, 23)),
                "negotiated a colour feature",
            ),
            "description": (
                lambda o: setattr(o, "log", text("launcher-private.log")),
                "host logged a description",
            ),
            "wide edid": (lambda o: setattr(o, "edid", P3), "EDID is 256 bytes"),
            "other frames": (
                lambda o: setattr(
                    o, "frames", runner.Frames(("other-a", "other-b"), "screen-frame", 30)
                ),
                "boot animation's held frames",
            ),
        }
        for name, (change, expected) in cases.items():
            with self.subTest(name):
                bad = accepted()
                change(bad)
                self.assertFails(runner.row_k1(baseline(), bad), expected)

    def test_a_boot_that_completed_earlier_or_later_in_the_animation_agrees(self) -> None:
        for held in (
            ("held-a", "held-b", "held-c"),
            ("held-a", "held-b"),
            ("held-a",),
            ("held-b",),
            ("held-a", "held-c", "held-b"),
        ):
            for first, second in ((baseline(), accepted()), (accepted(), private())):
                with self.subTest(held):
                    first.frames = runner.Frames(("held-a", "held-b"), "screen-frame", 30)
                    second.frames = runner.Frames(held, "screen-frame", 30)
                    self.assertEqual(runner.same_frames(first, second), [])
                    self.assertEqual(runner.same_frames(second, first), [])

    def test_boots_that_hold_other_frames_or_in_another_order_do_not_agree(self) -> None:
        agree = runner.same_animation
        self.assertTrue(agree(("a", "b", "c"), ("b", "c")))
        self.assertTrue(agree(("a", "b"), ("a", "b", "c")))
        self.assertTrue(agree(("a", "b", "a", "c"), ("b", "a", "c")))
        self.assertTrue(agree(("a",), ("a",)))
        self.assertTrue(agree(("b",), ("a", "b")))
        # Two boots that held as many frames held the same ones, and the boot that held fewer held some of the
        # other's: one frame in common is not enough.
        self.assertFalse(agree(("a", "b"), ("x", "b")))
        self.assertFalse(agree(("x", "a"), ("y", "a")))
        self.assertFalse(agree(("a", "b"), ("b", "c")))
        self.assertFalse(agree(("a", "b", "c"), ("x", "b")))
        self.assertFalse(agree(("a", "b"), ("x", "y")))
        self.assertFalse(agree((), ("a",)))
        self.assertFalse(agree((), ()))
        self.assertFalse(agree(("a", "b", "c"), ("a", "c", "b")))
        self.assertFalse(agree(("a", "b"), ("b", "a")))
        every = accepted()
        every.frames = runner.Frames(("other-a", "other-b"), "screen-frame", 30)
        self.assertTrue(runner.same_frames(baseline(), every))
        one_shared = accepted()
        one_shared.frames = runner.Frames(("other-a", "held-b"), "screen-frame", 30)
        self.assertTrue(runner.same_frames(baseline(), one_shared))
        reordered = accepted()
        reordered.frames = runner.Frames(("held-b", "held-a"), "screen-frame", 30)
        self.assertTrue(runner.same_frames(baseline(), reordered))

    def test_k1_fails_where_the_baseline_and_the_accepted_kernel_differ(self) -> None:
        other = accepted()
        other.features = listing(5, 23)
        self.assertFails(runner.row_k1(baseline(), other), "feature bits differ")
        other = accepted()
        other.edid = edited(SRGB, SRGB[0x10:0x12], bytes([SRGB[0x10] ^ 1, SRGB[0x11]]))
        self.assertFails(runner.row_k1(baseline(), other), "EDID differs")
        other = accepted()
        other.frames = runner.Frames(("held-a", "held-b"), "other", 30)
        self.assertFails(runner.row_k1(baseline(), other), "screen of baseline")

    def test_k2_fails_where_the_extension_is_wrong(self) -> None:
        cases = {
            "not negotiated": (
                lambda o: setattr(o, "features", listing(23)),
                "colour feature (bit 22) was not negotiated",
            ),
            "10-bit on": (
                lambda o: setattr(o, "features", listing(21, 22, 23)),
                "10-bit feature (bit 21) is on",
            ),
            "report lost": (lambda o: setattr(o, "features", listing(22)), "memory report feature"),
            "no feature words": (
                lambda o: setattr(o, "log", text("launcher-accepted.log")),
                "feature line says",
            ),
            "probe": (lambda o: setattr(o, "log", text("launcher-tenbit.log")), "probe line says"),
            "no description": (
                lambda o: setattr(
                    o,
                    "log",
                    text("launcher-private.log").replace(
                        "Virtio-GPU: scanout 0 frame description", "Virtio-GPU: unrelated"
                    ),
                ),
                "logged no description",
            ),
            "wide edid": (lambda o: setattr(o, "edid", P3), "EDID is 256 bytes"),
        }
        for name, (change, expected) in cases.items():
            with self.subTest(name):
                bad = private()
                change(bad)
                self.assertFails(runner.row_k2(accepted(), bad), expected)

    def test_a_description_that_is_not_srgb_sdr_fails(self) -> None:
        bad = private()
        bad.log += (
            "Virtio-GPU: scanout 0 frame description from flush 9 (command): colorimetry=9 "
            "metadata=none\n"
        )
        self.assertFails(runner.row_k2(accepted(), bad), "not sRGB SDR")
        bad = private()
        bad.log += (
            f"Virtio-GPU: scanout 0 frame description from flush 9 (command): {metadata(2)}\n"
        )
        self.assertFails(runner.row_k2(accepted(), bad), "not sRGB SDR")
        # Metadata of traditional gamma SDR (EOTF 0) is an SDR description.
        good = private()
        good.log += (
            f"Virtio-GPU: scanout 0 frame description from flush 9 (command): {metadata(0)}\n"
        )
        self.assertEqual(runner.row_k2(accepted(), good), [])

    def test_a_description_that_is_not_the_first_one_is_one_of_many_and_one_first_is_required(
        self,
    ) -> None:
        more = private()
        more.log += "Virtio-GPU: scanout 0 frame description from flush 9 (command): colorimetry=0 metadata=none\n"
        self.assertEqual(runner.row_k2(accepted(), more), [])
        twice = private()
        twice.log += text("launcher-private.log").splitlines()[0] + "\n"
        self.assertFails(runner.row_k2(accepted(), twice), "2 first descriptions")
        none = private()
        none.log = none.log.replace("the first since reset", "again")
        self.assertFails(runner.row_k2(accepted(), none), "0 first descriptions")

    def test_k3_needs_the_10_bit_formats_and_the_product_edid_and_frames(self) -> None:
        for name, (change, expected) in {
            "off": (
                lambda o: setattr(o, "features", listing(22, 23)),
                "10-bit feature (bit 21) is off",
            ),
            "probe": (lambda o: setattr(o, "log", text("launcher-private.log")), "probe line says"),
            "edid": (lambda o: setattr(o, "edid", P3), "EDID is 256 bytes"),
            "frames": (
                lambda o: setattr(o, "frames", runner.Frames(("held-a", "held-b"), "other", 30)),
                "screen of private",
            ),
        }.items():
            with self.subTest(name):
                bad = tenbit()
                change(bad)
                self.assertFails(runner.row_k3(private(), bad), expected)

    def test_k4_needs_the_p3_edid_and_this_releases_screen(self) -> None:
        cases = {
            "srgb edid": (lambda o: setattr(o, "edid", SRGB), "not a base block and one extension"),
            "hdr edid": (lambda o: setattr(o, "edid", HDR), "HDR block"),
            "colorimetry": (
                lambda o: setattr(
                    o, "edid", edited(P3, bytes.fromhex("e30500"), bytes.fromhex("e30501"))
                ),
                "colorimetry block",
            ),
            "boot argument": (
                lambda o: setattr(o, "boot_property", ""),
                "boot argument did not reach",
            ),
            "wide colour": (
                lambda o: setattr(
                    o,
                    "screen",
                    dataclasses.replace(
                        NATIVE_SCREEN, modes=["NATIVE", "DISPLAY_P3"], wide_colour=True
                    ),
                ),
                "lists NATIVE only",
            ),
            "hdr type": (
                lambda o: setattr(
                    o,
                    "screen",
                    dataclasses.replace(
                        NATIVE_SCREEN, hdr_support={**NATIVE_SCREEN.hdr_support, "hlg": True}
                    ),
                ),
                "HDR type",
            ),
            "no screen": (lambda o: setattr(o, "screen", None), "no SurfaceFlinger reading"),
            "frames": (
                lambda o: setattr(
                    o, "frames", runner.Frames(("other-a", "other-b"), "screen-frame", 30)
                ),
                "boot animation's held frames",
            ),
        }
        for name, (change, expected) in cases.items():
            with self.subTest(name):
                bad = p3()
                change(bad)
                self.assertFails(runner.row_k4(private(), bad), expected)

    def test_k4_with_the_srgb_chromaticity_fails(self) -> None:
        bad = p3()
        bad.edid = edited(P3, runner.P3_CHROMATICITY, runner.SRGB_CHROMATICITY)
        self.assertFails(runner.row_k4(private(), bad), "chromaticity")

    def test_k5_needs_the_hdr_blocks(self) -> None:
        cases = {
            "p3 only": (lambda o: setattr(o, "edid", P3), "HDR block is None"),
            "srgb": (lambda o: setattr(o, "edid", SRGB), "not a base block and one extension"),
            "pq only": (
                lambda o: setattr(
                    o, "edid", edited(HDR, bytes.fromhex("e6060d01"), bytes.fromhex("e6060501"))
                ),
                "HDR block",
            ),
            "colorimetry": (
                lambda o: setattr(
                    o, "edid", edited(HDR, bytes.fromhex("e305c0c0"), bytes.fromhex("e30500c0"))
                ),
                "colorimetry block",
            ),
            "hlg not sdr": (
                lambda o: setattr(
                    o,
                    "log",
                    o.log + "Virtio-GPU: scanout 0 frame description from flush 5 "
                    "(command): colorimetry=9 metadata=none\n",
                ),
                "not sRGB SDR",
            ),
        }
        for name, (change, expected) in cases.items():
            with self.subTest(name):
                bad = hdr()
                change(bad)
                self.assertFails(runner.row_k5(private(), bad), expected)

    def test_k7_reads_the_suspend_and_the_wake(self) -> None:
        cases = {
            "not run": (None, "the suspend was not completed"),
            "refused": (runner.SuspendReading(1, 2, 1, 9, "Suspend failed"), "answered"),
            "no new first": (
                runner.SuspendReading(1, 1, 1, 9, "suspended, synced"),
                "0 first description(s)",
            ),
            "two new": (
                runner.SuspendReading(1, 3, 1, 9, "suspended, synced"),
                "2 first description(s)",
            ),
            "same flush": (
                runner.SuspendReading(1, 2, 9, 9, "suspended, synced"),
                "flush 9, not after flush 9",
            ),
        }
        for name, (reading, expected) in cases.items():
            with self.subTest(name):
                bad = hdr()
                bad.suspend = reading
                self.assertFails(runner.row_k7(bad), expected)
        bad = hdr()
        bad.suspend = None
        bad.suspend_problem = "no answer after the wake"
        self.assertFails(runner.row_k7(bad), "no answer after the wake")

    def test_k7_fails_when_a_description_after_the_wake_is_not_srgb_sdr(self) -> None:
        bad = hdr()
        bad.log_after += (
            "Virtio-GPU: scanout 0 frame description from flush 2700 (command): colorimetry=9 "
            "metadata=none\n"
        )
        self.assertFails(runner.row_k7(bad), "after the wake is not sRGB SDR")

    def test_k7_accepts_sdr_metadata_after_the_wake(self) -> None:
        good = hdr()
        good.log_after += (
            f"Virtio-GPU: scanout 0 frame description from flush 2700 (command): {metadata(0)}\n"
        )
        self.assertEqual(runner.row_k7(good), [])

    def test_a_description_after_the_boot_reading_is_not_in_the_boot_log(self) -> None:
        # K5 reads the log of the boot, so the description after a wake (log_after) does not count there.
        self.assertEqual(len(hdr().descriptions), 1)
        self.assertEqual(len(runner.parse_descriptions(hdr().log_after)), 2)

    def test_the_summary_names_what_it_read(self) -> None:
        summary = runner.summary(hdr())
        for expected in (
            "hdr: features 21/22/23 = 0/1/1",
            "EDID 256 bytes",
            "colorimetry (192, 192)",
            "1 host description(s)",
            "suspend:",
            "SurfaceFlinger: modes ['NATIVE']",
        ):
            self.assertIn(expected, summary)


class ConfigurationTest(unittest.TestCase):
    def test_every_row_names_known_boots_and_the_emulators_they_need(self) -> None:
        for row, boots in runner.ROWS.items():
            for name in boots:
                self.assertIn(name, runner.CONFIGURATIONS, row)
        self.assertEqual(
            runner.needed_emulators(["K1"]), {"baseline_emulator", "accepted_emulator"}
        )
        self.assertEqual(runner.needed_emulators(["K2"]), {"accepted_emulator", "private_emulator"})
        self.assertEqual(
            runner.needed_emulators(["K3", "K4", "K5", "K7"]), {"private_emulator", "test_emulator"}
        )
        self.assertEqual(runner.needed_emulators([]), set())

    def test_the_test_launcher_boots_use_its_options(self) -> None:
        self.assertEqual(runner.CONFIGURATIONS["tenbit"][1], ("--offer-scanout-10bit",))
        self.assertEqual(
            runner.CONFIGURATIONS["p3"][1], ("--display-colour=p3", "--wide-colour-boot-arg")
        )
        self.assertEqual(
            runner.CONFIGURATIONS["hdr"][1],
            (f"--display-colour=p3-hdr:{runner.HDR_CODE}:both", "--wide-colour-boot-arg"),
        )
        for name in ("baseline", "accepted", "private"):
            self.assertEqual(runner.CONFIGURATIONS[name][1], ())

    def run_main(self, *arguments: str) -> tuple[int, str]:
        error = io.StringIO()
        with (
            mock.patch.object(sys, "argv", ["run_android_colour_extension.py", *arguments]),
            contextlib.redirect_stderr(error),
            self.assertRaises(SystemExit) as exit_info,
        ):
            runner.main()
        return exit_info.exception.code, error.getvalue().rpartition("error:")[2]

    def test_an_unknown_row_and_a_missing_emulator_are_refused(self) -> None:
        code, message = self.run_main("--rows", "K9")
        self.assertEqual(code, 2)
        self.assertIn("unknown rows ['K9']", message)
        code, message = self.run_main("--rows", "K1", "--baseline-emulator", "/x")
        self.assertEqual(code, 2)
        self.assertIn("--accepted-emulator", message)
        self.assertNotIn("--baseline-emulator", message)
        code, message = self.run_main("--rows", "K7")
        self.assertIn("--test-emulator", message)

    def test_the_default_ports_follow_the_guest_slot(self) -> None:
        options = runner.build_parser().parse_args([])
        self.assertEqual(options.rows, ",".join(runner.ROWS))
        self.assertEqual(options.cpus, 4)
        self.assertNotEqual(options.adb_port, options.vnc_port)


class ConsoleTest(unittest.TestCase):
    def test_the_socket_is_the_one_the_guest_made(self) -> None:
        with tempfile.TemporaryDirectory() as scratch_name:
            scratch = pathlib.Path(scratch_name)
            console = runner.Console(scratch)
            with self.assertRaises(Failure):
                console.socket_path()
            (scratch / "uml-kern123").mkdir()
            (scratch / "uml-kern123" / "mconsole").touch()
            self.assertEqual(console.socket_path(), scratch / "uml-kern123" / "mconsole")
            (scratch / "uml-kern456").mkdir()
            (scratch / "uml-kern456" / "mconsole").touch()
            with self.assertRaises(Failure):
                console.socket_path()

    def test_a_busy_guest_is_asked_again_and_other_errors_are_failures(self) -> None:
        console = runner.Console(pathlib.Path("."))
        answers = [
            (1, runner.SUSPEND_BUSY + " (busy)"),
            (1, runner.SUSPEND_BUSY),
            (0, "suspended, synced"),
        ]
        with (
            mock.patch.object(console, "exchange", side_effect=answers) as exchange,
            mock.patch.object(runner.time, "sleep"),
        ):
            self.assertEqual(console.suspend(), "suspended, synced")
        self.assertEqual(exchange.call_count, 3)
        with (
            mock.patch.object(console, "exchange", return_value=(1, "Suspend failed: -22")),
            self.assertRaises(Failure) as failure,
        ):
            console.suspend()
        self.assertIn("after 1 ask(s)", str(failure.exception))

    def test_a_guest_that_stays_busy_fails_at_the_deadline(self) -> None:
        console = runner.Console(pathlib.Path("."))
        clock = iter(range(0, 1000, 20))
        with (
            mock.patch.object(console, "exchange", return_value=(1, runner.SUSPEND_BUSY)),
            mock.patch.object(runner.time, "sleep"),
            mock.patch.object(runner.time, "monotonic", side_effect=lambda: next(clock)),
            self.assertRaises(Failure) as failure,
        ):
            console.suspend()
        self.assertIn("mconsole suspend failed after", str(failure.exception))

    def test_a_request_error_is_a_failure(self) -> None:
        console = runner.Console(pathlib.Path("."))
        with (
            mock.patch.object(console, "exchange", return_value=(1, "no")),
            self.assertRaises(Failure),
        ):
            console.request("wake")
        with mock.patch.object(console, "exchange", return_value=(0, "ok")):
            self.assertEqual(console.request("wake"), "ok")


class WaitTest(unittest.TestCase):
    def test_wait_for_returns_when_the_check_passes_and_fails_at_the_deadline(self) -> None:
        results = iter(["not yet", "not yet", None])
        with mock.patch.object(runner.time, "sleep"):
            runner.wait_for("x", 10, lambda: next(results))
        clock = iter(range(0, 100, 4))
        with (
            mock.patch.object(runner.time, "sleep"),
            mock.patch.object(runner.time, "monotonic", side_effect=lambda: next(clock)),
            self.assertRaises(Failure) as failure,
        ):
            runner.wait_for("the thing", 10, lambda: "still no")
        self.assertIn("the thing: still no", str(failure.exception))


if __name__ == "__main__":
    unittest.main()
