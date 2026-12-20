#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The composer colour policy runner's reading of a guest and its rows.

run_android_colour_policy.py reads the scene tool's line, SurfaceFlinger's
output layers, the composer's decision lines, the host's description lines and
the scanout of the scenes' red patch. The inputs here are synthetic, in the
shape each producer writes: the scene tool's line follows the format string of
kernarium_colour_layers.cpp, the composer's lines follow the policy's log calls,
and the dumpsys and launcher lines follow what guests printed. Every row is
checked on an observation that passes and on each way one can be wrong.
"""

from __future__ import annotations

import contextlib
import dataclasses
import importlib.util
import io
import os
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
SCRIPT = HERE.parents[1] / "integration/android/run_android_colour_policy.py"
TOOL_SOURCE = REPOSITORY / "android/lineage-24/overlay/tools/kernarium_colour_layers.cpp"
COMPOSER_PATCH = (
    REPOSITORY
    / "android/lineage-24/patches/projects/p0017/series"
    / "drm_hwcomposer-show-each-frame-s-colour-truthfully-on-a-Darwin-host.patch"
)
sys.path.insert(0, str(SCRIPT.parent))
SPEC = importlib.util.spec_from_file_location("run_android_colour_policy", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
# Dataclasses resolve their annotations through sys.modules.
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)
extension = runner.extension

SRGB = 0x08810000
P3 = 0x088A0000
PQ = 0x09C60000
HLG = 0x0A060000
SCRGB = 0x18810000
UNKNOWN = 0
# The launcher's log as init's actions print in it, with and without the wide-colour trigger.
INERT_LOG = "[    0.516220][    T1] init: processing action (early-init) from (/init.rc:15)\n"
WIDE_LOG = INERT_LOG + (
    "[    0.901369][    T1] init: processing action (ro.boot.kernarium.wide_colour=1 && early-init) "
    "from (/vendor/etc/init/init.kernarium.rc:35)\n"
)
RED = (255, 0, 0)
# The patch's codes in a layer of Display P3, as the app draws and the composer encodes them. The VNC
# display converts a Display P3 frame to sRGB, so the scanout shows RED under that description, and these
# codes there mean a frame that was not converted.
RED_P3 = (234, 51, 35)
SPACES = {
    "srgb": [(SRGB, RED)],
    "unknown": [(UNKNOWN, RED)],
    "display-p3": [(P3, RED_P3)],
    "bt2020-pq": [(PQ, RED)],
    "bt2020-hlg": [(HLG, RED)],
    "extended-srgb": [(SCRGB, RED)],
    "dimmed": [(SRGB, RED)],
    "stack-display-p3": [(SRGB, RED), (P3, RED_P3)],
    "stack-bt2020-pq": [(SRGB, RED), (PQ, RED)],
}


def tool_line(scene: str, brightness: str = "default") -> str:
    layers = "".join(
        f" layer=kernarium-colour-{scene}-{index}:0x{space:08x}:{384},{640 - index * 320}:{r},{g},{b}"
        for index, (space, (r, g, b)) in enumerate(SPACES[scene])
    )
    return f"scene={scene} size=768x1280 brightness={brightness}{layers} shown\n"


def description(colorimetry: int = 0, eotf: int | None = None, cause: str = "commit"):
    text = f"colorimetry={colorimetry} " + ("metadata=none" if eotf is None else f"eotf={eotf}")
    return extension.Description(1, cause, text, colorimetry, eotf)


def wrote(colorspace: str, eotf: int = 0) -> str:
    return f"colour: display 0: connector Colorspace {colorspace}, HDR metadata EOTF {eotf}"


def make_scene(
    label: str,
    composition: str | list[str] = "CLIENT",
    mode: str = "NATIVE",
    pixels: list[tuple[int, int, int]] | None = None,
    said=None,
    decisions: list[str] | None = None,
) -> runner.Scene:
    name = label.removeprefix(runner.NIGHT)
    shown = runner.parse_tool_line(tool_line(name, "0.500" if name == "dimmed" else "default"))
    count = len(shown.layers)
    types = composition if isinstance(composition, list) else [composition] * count
    frames = [
        runner.Frame(10.0 + index, 10.5 + index, pixels or [RED] * count) for index in range(3)
    ]
    return runner.Scene(
        label,
        shown,
        dict(enumerate(types)),
        mode,
        frames,
        said if said is not None else description(),
        decisions or [],
        label.startswith(runner.NIGHT),
    )


def make_boot(name: str, scenes: list, **changes) -> runner.Boot:
    boot = runner.Boot(name)
    boot.wide, boot.composer_started = "true", True
    boot.screen = extension.Screen(
        ["NATIVE", "SRGB"], True, {"hdr10": False, "hlg": False}, {"SDR"}
    )
    boot.frames = extension.Frames(("a", "b"), "c", 9, 9, 9, (("c", 9),))
    boot.colour_lines = [
        "colour: display 0: parsed modes NATIVE, listed modes NATIVE,SRGB, HDR types -, "
        "10-bit client target no"
    ]
    boot.log = WIDE_LOG
    boot.scenes = scenes
    boot.timeline = [(0.0, description())]
    return dataclasses.replace(boot, **changes)


def inert_scenes() -> list:
    scenes = []
    for label in runner.SCENES_B:
        composition: str | list[str] = "DEVICE" if label in ("srgb", "unknown") else "CLIENT"
        scenes.append(make_scene(label, composition))
    return scenes


def inert_boot(**changes) -> runner.Boot:
    boot = make_boot("inert", inert_scenes(), wide="", colour_lines=[], log=INERT_LOG)
    return dataclasses.replace(boot, **changes)


def srgb_boot(**changes) -> runner.Boot:
    scenes = []
    for label in runner.SCENES_B:
        composition: str | list[str] = "DEVICE" if label in ("srgb", "unknown") else "CLIENT"
        scenes.append(make_scene(label, composition))
    return make_boot("srgb", scenes, **changes)


def changed(boot, label: str, **changes):
    """The boot with the first scene of that label changed."""
    scenes = list(boot.scenes)
    index = next(i for i, scene in enumerate(scenes) if scene.label == label)
    scenes[index] = dataclasses.replace(scenes[index], **changes)
    return dataclasses.replace(boot, scenes=scenes)


def p3_boot() -> runner.Boot:
    wide = description(11)
    scenes = [
        make_scene("srgb", "DEVICE"),
        make_scene("display-p3", "DEVICE", "DISPLAY_P3", [RED], wide),
        make_scene("srgb", "DEVICE"),
        make_scene("stack-display-p3", "CLIENT", "DISPLAY_P3", [RED, RED], wide),
        make_scene("srgb", "DEVICE"),
    ]
    boot = make_boot("p3", scenes)
    boot.screen = extension.Screen(
        ["NATIVE", "SRGB", "DISPLAY_P3"], True, {"hdr10": False, "hlg": False}, {"SDR"}
    )
    for index in (1, 3):
        boot.scenes[index].decisions = [wrote("DCI-P3_RGB_D65")]
    boot.boot_descriptions = [description()]
    # The wide frames of scenes 1 and 3 are described before them, the others are sRGB again after.
    boot.timeline = [(0.0, description())]
    for index, scene in enumerate(boot.scenes):
        scene.frames = [
            runner.Frame(100.0 * index + 2 + i, 100.0 * index + 2.5 + i, scene.frames[0].pixels)
            for i in range(3)
        ]
        boot.timeline.append((100.0 * index, scene.description))
    return boot


def hdr_boot(name: str) -> runner.Boot:
    types = runner.HDR_SCREENS[name]
    pq = description(9, 2)
    hlg = description(9, 3)
    scenes = []
    for label in runner.SCENES_D:
        said = {"bt2020-pq": pq, "bt2020-hlg": hlg}.get(label, description())
        # A screen without a transfer shows its content converted to the other one.
        own = {"bt2020-pq": 2, "bt2020-hlg": 3}.get(label)
        if own and {2: runner.HDR_TYPE_HDR10, 3: runner.HDR_TYPE_HLG}[own] not in types:
            own = 5 - own
        decisions = [wrote("BT2020_RGB", own)] if own else []
        scenes.append(make_scene(label, "CLIENT", "BT2100_PQ", None, said, decisions))
    boot = make_boot(name, scenes)
    boot.hdr_types = set(types)
    boot.screen = extension.Screen(
        ["NATIVE", "SRGB"],
        True,
        {"hdr10": runner.HDR_TYPE_HDR10 in types, "hlg": runner.HDR_TYPE_HLG in types},
        {"SDR", "SYSTEM"},
    )
    return boot


class ParsingTests(unittest.TestCase):
    def test_the_tool_line_carries_the_scene(self) -> None:
        shown = runner.parse_tool_line("noise\n" + tool_line("stack-display-p3"))
        self.assertEqual(shown.scene, "stack-display-p3")
        self.assertEqual(shown.size, (768, 1280))
        self.assertEqual([layer.dataspace for layer in shown.layers], [SRGB, P3])
        self.assertEqual(shown.layers[1].code, RED_P3)
        self.assertEqual(shown.layers[1].point, (384, 320))
        with self.assertRaises(extension.Failure):
            runner.parse_tool_line("cannot create layer 0")
        with self.assertRaises(extension.Failure):
            runner.parse_tool_line(tool_line("srgb").replace("255,0,0", "255,0"))

    def test_the_tool_has_the_scenes_and_the_format_the_runner_reads(self) -> None:
        source = TOOL_SOURCE.read_text()
        names = set(re.findall(r'^            \{"([\w-]+)",', source, re.MULTILINE))
        wanted = {
            label.removeprefix(runner.NIGHT)
            for label in runner.SCENES_B + runner.SCENES_C + runner.SCENES_D
        }
        self.assertEqual(names, set(SPACES))
        self.assertLessEqual(wanted, names)
        self.assertLessEqual(set(runner.REASONS), names)
        self.assertIn('" layer=%s:0x%08x:%d,%d:%u,%u,%u"', source)
        self.assertIn('"scene=%s size=%dx%d brightness=%s%s shown\\n"', source)

    def test_the_composer_has_the_line_of_a_connector_write(self) -> None:
        patch = COMPOSER_PATCH.read_text()
        self.assertIn('"colour: display %d: connector Colorspace %s, HDR metadata EOTF %d"', patch)
        for name in ("Default", "DCI-P3_RGB_D65", "BT2020_RGB"):
            self.assertIn(f'"{name}"', patch)
        line = wrote("BT2020_RGB", 3)
        self.assertEqual(runner.CONNECTOR_LINE.match(line).group(2, 3), ("BT2020_RGB", "3"))

    def test_surfaceflingers_output_layers_give_each_layers_composition(self) -> None:
        dump = (
            "Composition list (top to bottom)\n"
            "  - Output Layer 0xb4(kernarium-colour-stack-display-p3-1#90)\n"
            "      dataspace=Display-P3\n"
            "      hwc: layer=0x08a composition=CLIENT (1) \n"
            "  - Output Layer 0xb5(kernarium-colour-stack-display-p3-0#89)\n"
            "      hwc: layer=0x089 composition=DEVICE (2) \n"
        )
        names = ["kernarium-colour-stack-display-p3-0", "kernarium-colour-stack-display-p3-1"]
        self.assertEqual(runner.parse_composition(dump, names), {0: "DEVICE", 1: "CLIENT"})
        with self.assertRaises(extension.Failure):
            runner.parse_composition(dump, ["kernarium-colour-srgb-0"])

    def test_the_current_mode_and_the_hdr_types(self) -> None:
        dump = "    ColorMode::NATIVE (0)\n    Current color mode: ColorMode::DISPLAY_P3 (9)\n"
        self.assertEqual(runner.parse_current_mode(dump), "DISPLAY_P3")
        with self.assertRaises(extension.Failure):
            runner.parse_current_mode("nothing")
        dump = "supportedHdrTypes=[], group=1\n mMode supportedHdrTypes=[2, 3]"
        self.assertEqual(runner.parse_hdr_types(dump), {2, 3})
        with self.assertRaises(extension.Failure):
            runner.parse_hdr_types("no listing")

    def test_the_composers_lines(self) -> None:
        logcat = (
            "--------- beginning of main\n"
            "12-13 1 1 I drmhwc  : colour: display 0: parsed modes NATIVE, listed modes "
            "NATIVE,SRGB, HDR types -, 10-bit client target no\n"
            "12-13 1 1 I drmhwc  : colour: mode DISPLAY_P3\n"
            "12-13 1 1 I drmhwc  : colour: layer z=0 dataspace 0x088a0000 brightness 1.000: "
            "client, standard\n"
            "12-13 1 1 I drmhwc  : Added display\n"
        )
        lines = runner.parse_colour_lines(logcat)
        self.assertEqual(len(lines), 3)
        self.assertTrue(runner.CREATION_LINE.match(lines[0]))
        self.assertEqual(runner.MODE_LINE.match(lines[1]).group(1), "DISPLAY_P3")
        self.assertEqual(runner.LAYER_LINE.match(lines[2]).group(4), "client, standard")

    def test_the_creation_line_states_the_hdr_types_and_the_10_bit_client_target(self) -> None:
        line = (
            "colour: display 0: parsed modes NATIVE,BT2100_PQ, listed modes NATIVE,BT2100_PQ,"
            "BT2100_HLG, HDR types PQ,HLG, 10-bit client target yes"
        )
        match = runner.CREATION_LINE.match(line)
        self.assertIsNotNone(match)
        self.assertEqual(match.group(4), "PQ,HLG")
        self.assertEqual(match.group(5), "yes")
        # A composer that does not state the 10-bit client target is not the one this runner reads.
        self.assertIsNone(
            runner.CREATION_LINE.match(
                "colour: display 0: parsed modes NATIVE, listed modes NATIVE,SRGB, HDR types -"
            )
        )

    def test_the_followed_log(self) -> None:
        boot = runner.Boot("srgb")
        runner.read_composer_log(
            boot,
            "--------- beginning of main\n"
            "I/drmhwc  (  438): hwc3-drm starting up\n"
            "I/drmhwc  (  438): colour: display 0: parsed modes NATIVE, listed modes NATIVE,SRGB, "
            "HDR types -, 10-bit client target no\n",
        )
        self.assertTrue(boot.composer_started)
        self.assertTrue(runner.CREATION_LINE.match(boot.colour_lines[0]))
        runner.read_composer_log(boot, "I/drmhwc  (  438): colour: mode SRGB\n")
        self.assertFalse(boot.composer_started)

    def test_night_light_in_the_colour_services_dump(self) -> None:
        dump = "Night display:\n    Activated: true\n    Color temp: 2850\n"
        self.assertTrue(runner.NIGHT_ACTIVE.search(dump))
        self.assertFalse(runner.NIGHT_ACTIVE.search(dump.replace("true", "false")))
        other = "Night display:\n    Activated: false\nGlobal saturation:\n    Activated: true\n"
        self.assertFalse(runner.NIGHT_ACTIVE.search(other))

    def test_a_pixel_is_read_from_bgrx(self) -> None:
        frame = bytes(range(16))
        self.assertEqual(runner.colour_of_pixel(frame, 2, (1, 1)), (14, 13, 12))


class PatchTests(unittest.TestCase):
    def boot_with(self, pixels, timeline):
        boot = make_boot("srgb", [make_scene("srgb", "DEVICE", pixels=pixels)])
        boot.timeline = timeline
        return boot

    def test_the_patch_is_srgb_red_over_vnc_under_either_description(self) -> None:
        # The display converts a Display P3 frame to sRGB: sRGB red under both descriptions.
        for value in (0, 11):
            boot = self.boot_with([RED], [(0.0, description(value))])
            self.assertEqual(runner.sentinel_problems(boot, boot.scenes[0], 0), [])
        # The composer's own codes of a Display P3 frame are what a display that did not convert shows.
        boot = self.boot_with([RED_P3], [(0.0, description(11))])
        self.assertIn("3 of 3 frames", runner.sentinel_problems(boot, boot.scenes[0], 0)[0])
        self.assertIn(
            "(234, 51, 35) under colorimetry [11]",
            runner.sentinel_problems(boot, boot.scenes[0], 0)[0],
        )
        boot = self.boot_with([(253, 2, 2)], [])
        self.assertEqual(runner.sentinel_problems(boot, boot.scenes[0], 0), [])
        for off in ((252, 0, 0), (255, 3, 0)):
            boot = self.boot_with([off], [])
            self.assertTrue(runner.sentinel_problems(boot, boot.scenes[0], 0))

    def test_a_change_makes_a_frame_ambiguous_and_bt2020_is_not_compared(self) -> None:
        # The change is read during the first frame's lead: that frame was shown under either description
        # and does not count as one under a single description.
        boot = self.boot_with([RED], [(0.0, description(0)), (9.5, description(11))])
        self.assertEqual(runner.compare_patch(boot, boot.scenes[0], 0), ([], 2, 1))
        boot = self.boot_with([RED_P3], [(0.0, description(0)), (9.5, description(11))])
        self.assertIn("3 of 3 frames", runner.sentinel_problems(boot, boot.scenes[0], 0)[0])
        boot = self.boot_with([RED], [(0.0, description(0)), (10.2, description(11))])
        boot.scenes[0].frames += [runner.Frame(13, 13.5, [RED])]
        self.assertEqual(runner.compare_patch(boot, boot.scenes[0], 0), ([], 2, 2))
        self.assertEqual(runner.sentinel_problems(boot, boot.scenes[0], 0), [])

    def test_frames_under_two_descriptions_or_none_compared_show_nothing(self) -> None:
        boot = self.boot_with([RED], [(0.0, description(0)), (10.0, description(11))])
        boot.scenes[0].frames = [runner.Frame(10.6, 10.8, [RED])] * 3
        self.assertIn(
            "0 frame(s) matched under one description, not 2 or more (3 under two, 0 not compared)",
            runner.sentinel_problems(boot, boot.scenes[0], 0)[0],
        )
        boot = self.boot_with([(1, 2, 3)], [(0.0, description(9, 2))])
        self.assertIn("3 not compared", runner.sentinel_problems(boot, boot.scenes[0], 0)[0])

    def test_too_few_frames_fail(self) -> None:
        boot = self.boot_with([RED], [])
        boot.scenes[0].frames = boot.scenes[0].frames[:1]
        self.assertIn("1 frame(s)", runner.sentinel_problems(boot, boot.scenes[0], 0)[0])


class RowATests(unittest.TestCase):
    def test_an_inert_image_passes(self) -> None:
        self.assertEqual(runner.row_a(inert_boot(name="baseline"), inert_boot()), [])

    def test_each_way_it_is_not_inert(self) -> None:
        baseline = inert_boot(name="baseline", scenes=[])
        for inert in (
            inert_boot(log=WIDE_LOG),
            inert_boot(log=""),
            inert_boot(composer_started=False),
            inert_boot(wide="true"),
            inert_boot(colour_lines=["colour: mode NATIVE"]),
            inert_boot(frames=extension.Frames(("a", "b"), "d", 9, 9, 9, (("d", 9),))),
            inert_boot(frames=extension.Frames(("x",), "c", 9, 9, 9, (("c", 9),))),
            inert_boot(scenes=inert_scenes()[:-1]),
            inert_boot(wide="1"),
            inert_boot(wide="false"),
        ):
            with self.subTest(inert=inert):
                self.assertTrue(runner.row_a(baseline, inert))

    def test_a_screen_that_is_not_still_is_no_evidence_in_either_boot(self) -> None:
        for frames in (
            extension.Frames(("a", "b"), "c", 1, 9, 9, (("c", 1),)),
            extension.Frames(("a", "changed", "b"), "c", 1, 10, 2, (("c", 1), ("other", 1))),
            extension.Frames(("a", "b"), "c", 9, 16, 16, (("c", 9), ("d", 7))),
            extension.Frames((), "c", 9, 9, 9, (("c", 9),)),
        ):
            for name in ("baseline", "inert"):
                with self.subTest(frames=frames, boot=name):
                    boots = {
                        "baseline": inert_boot(name="baseline", scenes=[]),
                        "inert": inert_boot(),
                    }
                    boots[name] = dataclasses.replace(boots[name], frames=frames)
                    self.assertTrue(runner.row_a(boots["baseline"], boots["inert"]))

    def test_one_boot_may_have_held_more_of_the_animation(self) -> None:
        longer = extension.Frames(("a", "x", "b"), "c", 9, 9, 9, (("c", 9),))
        baseline = inert_boot(name="baseline", scenes=[], frames=longer)
        self.assertEqual(runner.row_a(baseline, inert_boot()), [])


class RowBTests(unittest.TestCase):
    def problems(self, boot) -> list[str]:
        return runner.row_b(inert_boot(), boot)

    def test_the_policy_on_an_srgb_screen_passes(self) -> None:
        self.assertEqual(self.problems(srgb_boot()), [])

    def test_the_inert_boot_is_inert_here_too(self) -> None:
        for changes in (
            {"wide": "true"},
            {"log": WIDE_LOG},
            {"composer_started": False},
            {"colour_lines": ["colour: mode NATIVE"]},
        ):
            with self.subTest(changes=changes):
                self.assertIn("inert:", "".join(runner.row_b(inert_boot(**changes), srgb_boot())))

    def test_surfaceflinger_must_report_wide_colour(self) -> None:
        boot = srgb_boot()
        boot.screen.wide_colour = False
        self.assertIn("does not report wide colour", "".join(self.problems(boot)))

    def test_the_connector_is_not_written_with_every_frame(self) -> None:
        for label in ("srgb", runner.NIGHT + "srgb"):
            with self.subTest(scene=label):
                boot = changed(srgb_boot(), label, decisions=[wrote("Default")] * 2)
                self.assertEqual(self.problems(boot), [])
                boot = changed(srgb_boot(), label, decisions=[wrote("Default")] * 3)
                self.assertIn("wrote the connector's colour 3 times", "".join(self.problems(boot)))

    def test_the_lists(self) -> None:
        boot = srgb_boot()
        boot.screen.modes.append("DISPLAY_P3")
        self.assertTrue(self.problems(boot))
        self.assertTrue(self.problems(srgb_boot(hdr_types={2})))
        boot = srgb_boot()
        boot.screen.hdr_output_types.add("SYSTEM")
        self.assertTrue(self.problems(boot))

    def test_the_switches(self) -> None:
        self.assertTrue(self.problems(srgb_boot(log=INERT_LOG)))
        self.assertTrue(self.problems(srgb_boot(wide="")))
        self.assertTrue(self.problems(srgb_boot(colour_lines=[])))

    def test_each_composition(self) -> None:
        for label, types in (
            ("srgb", "CLIENT"),
            ("unknown", "CLIENT"),
            ("display-p3", "DEVICE"),
            ("bt2020-pq", "DEVICE"),
            ("bt2020-hlg", "DEVICE"),
            ("extended-srgb", "DEVICE"),
            ("dimmed", "DEVICE"),
        ):
            with self.subTest(scene=label):
                boot = changed(srgb_boot(), label, composition={0: types})
                self.assertIn(
                    "not " + ("DEVICE" if types == "CLIENT" else "CLIENT"),
                    "".join(self.problems(boot)),
                )
        boot = changed(srgb_boot(), "stack-display-p3", composition={0: "CLIENT", 1: "DEVICE"})
        self.assertTrue(self.problems(boot))

    def test_night_light_composes_as_the_baseline(self) -> None:
        night = runner.NIGHT + "srgb"
        boot = changed(srgb_boot(), night, composition={0: "DEVICE"})
        self.assertIn("baseline", "".join(self.problems(boot)))
        self.assertIn("client target", "".join(self.problems(boot)))
        self.assertIn(
            "did not engage",
            "".join(self.problems(changed(srgb_boot(), night, night_light=False))),
        )
        inert = changed(inert_boot(), night, night_light=False)
        self.assertIn("did not engage", "".join(runner.row_b(inert, srgb_boot())))

    def test_the_brightness_and_the_patch(self) -> None:
        boot = srgb_boot()
        shown = runner.parse_tool_line(tool_line("dimmed", "refused:-1"))
        self.assertIn("refused", "".join(self.problems(changed(boot, "dimmed", shown=shown))))
        frames = [runner.Frame(10, 11, [RED_P3])] * 3
        boot = changed(srgb_boot(), "display-p3", frames=frames)
        self.assertIn("mismatch", "".join(self.problems(boot)))
        frames = [runner.Frame(10, 11, [RED, RED_P3])] * 3
        boot = changed(srgb_boot(), "stack-display-p3", frames=frames)
        self.assertIn("layer 1", "".join(self.problems(boot)))

    def test_the_decision_reason(self) -> None:
        line = "colour: layer z=0 dataspace 0x088a0000 brightness 1.000: "
        boot = changed(srgb_boot(), "display-p3", decisions=[line + "client, standard"])
        self.assertEqual(self.problems(boot), [])
        for wrong in ("plane", "client, brightness"):
            boot = changed(srgb_boot(), "display-p3", decisions=[line + wrong])
            self.assertIn("decided", "".join(self.problems(boot)))

    def test_the_host_descriptions(self) -> None:
        log = WIDE_LOG + (
            "Virtio-GPU: scanout 0 frame description from flush 1 (the first since reset): "
            "colorimetry=0 metadata=none\n"
        )
        self.assertEqual(self.problems(srgb_boot(log=log)), [])
        wide = (
            log
            + "Virtio-GPU: scanout 0 frame description from flush 9 (commit): colorimetry=11 metadata=none\n"
        )
        self.assertIn("not sRGB SDR", "".join(self.problems(srgb_boot(log=wide))))
        thinned = log + (
            "Virtio-GPU: scanout 0 frame description from flush 9 (commit, change 64): "
            "colorimetry=0 metadata=none\n"
        )
        self.assertIn("thinned", "".join(self.problems(srgb_boot(log=thinned))))

    def test_as_many_descriptions_as_the_host_logs_each(self) -> None:
        # The host says nothing of the changes it drops after these until the 64th.
        line = "Virtio-GPU: scanout 0 frame description from flush 9 (commit): colorimetry=0 metadata=none\n"
        self.assertEqual(self.problems(srgb_boot(log=WIDE_LOG + line * 31)), [])
        self.assertIn(
            "before it drops some", "".join(self.problems(srgb_boot(log=WIDE_LOG + line * 32)))
        )


class RowCTests(unittest.TestCase):
    def test_a_p3_screen_passes(self) -> None:
        self.assertEqual(runner.row_c(p3_boot()), [])

    def test_each_way_it_is_wrong(self) -> None:
        def mutate(change):
            boot = p3_boot()
            change(boot)
            return runner.row_c(boot)

        def set_scene(index, **values):
            return lambda boot: boot.scenes.__setitem__(
                index, dataclasses.replace(boot.scenes[index], **values)
            )

        self.assertTrue(mutate(lambda boot: boot.screen.modes.remove("DISPLAY_P3")))
        self.assertTrue(mutate(lambda boot: boot.screen.modes.append("DCI_P3")))
        self.assertTrue(mutate(set_scene(1, mode="NATIVE")))
        self.assertTrue(mutate(set_scene(1, composition={0: "CLIENT"})))
        self.assertTrue(mutate(set_scene(1, description=description())))
        self.assertTrue(mutate(set_scene(2, mode="DISPLAY_P3")))
        self.assertTrue(mutate(set_scene(4, description=description(11))))
        self.assertTrue(mutate(set_scene(1, frames=[runner.Frame(102, 103, [RED_P3])] * 3)))
        self.assertTrue(mutate(lambda boot: boot.boot_descriptions.append(description(11))))
        self.assertTrue(mutate(set_scene(2, description=None)))
        self.assertTrue(mutate(set_scene(1, decisions=[])))
        self.assertTrue(mutate(set_scene(3, decisions=[wrote("BT2020_RGB")])))
        self.assertTrue(mutate(set_scene(2, decisions=[wrote("Default")] * 3)))

    def test_a_p3_screen_shows_nothing_but_srgb_and_p3_sdr(self) -> None:
        for said in (
            "colorimetry=9 eotf=2",
            "colorimetry=9 metadata=none",
            "colorimetry=11 eotf=2",
        ):
            boot = p3_boot()
            boot.log += f"Virtio-GPU: scanout 0 frame description from flush 7 (command): {said}\n"
            with self.subTest(said=said):
                self.assertIn("does not show", "".join(runner.row_c(boot)))
        boot = p3_boot()
        boot.log += "Virtio-GPU: scanout 0 frame description from flush 7 (command): colorimetry=11 eotf=0\n"
        self.assertEqual(runner.row_c(boot), [])


class RowDTests(unittest.TestCase):
    def boots(self) -> list:
        return [hdr_boot(name) for name in runner.HDR_SCREENS]

    def test_hdr_screens_pass(self) -> None:
        self.assertEqual(runner.row_d(self.boots()), [])

    def test_each_way_it_is_wrong(self) -> None:
        def problems(name, change):
            boot = hdr_boot(name)
            change(boot)
            return runner.row_d([boot])

        def set_scene(index, **values):
            return lambda boot: boot.scenes.__setitem__(
                index, dataclasses.replace(boot.scenes[index], **values)
            )

        # The scenes are srgb, bt2020-pq, srgb, bt2020-hlg, srgb.
        self.assertTrue(problems("pq", set_scene(1, description=description(9))))
        self.assertTrue(problems("hlg", set_scene(3, description=description(9, 2))))
        self.assertTrue(problems("pq", set_scene(2, description=description(9, 2))))
        self.assertTrue(problems("both", set_scene(4, description=description(9, 3))))
        self.assertTrue(problems("pq", lambda boot: boot.hdr_types.add(3)))
        self.assertTrue(
            problems("hlg", lambda boot: boot.screen.hdr_output_types.discard("SYSTEM"))
        )
        self.assertTrue(
            problems("both", lambda boot: boot.screen.hdr_support.__setitem__("hlg", False))
        )
        # What a screen does not list is not asked of it.
        self.assertEqual(problems("pq", set_scene(3, description=description(9, 2))), [])
        # The colorimetry is asked for as well as the transfer.
        self.assertTrue(problems("pq", set_scene(1, description=description(0, 2))))
        self.assertTrue(problems("hlg", set_scene(3, description=description(11, 3))))
        self.assertTrue(problems("pq", set_scene(1, decisions=[])))
        self.assertTrue(problems("pq", set_scene(1, decisions=[wrote("BT2020_RGB", 3)])))
        self.assertTrue(problems("hlg", set_scene(3, decisions=[wrote("Default", 3)])))
        self.assertTrue(problems("both", set_scene(2, decisions=[wrote("Default")] * 3)))

    def test_the_srgb_scene_settles_to_srgb_pixels(self) -> None:
        # A frame of the sRGB scene still shown under an HDR description is not sRGB red.
        for index in (0, 2, 4):
            boot = hdr_boot("both")
            late = runner.Frame(14, 14.5, [(180, 0, 0)])
            boot.scenes[index].frames = [late, *boot.scenes[index].frames]
            with self.subTest(scene=index):
                self.assertIn("1 of 4 frames are not sRGB red", "".join(runner.row_d([boot])))
        boot = hdr_boot("both")
        boot.scenes[2].frames = boot.scenes[2].frames[:1]
        self.assertIn("1 frame(s) sampled", "".join(runner.row_d([boot])))


class EvaluationTests(unittest.TestCase):
    def test_a_guest_illegal_instruction_fails_the_row(self) -> None:
        boots = {name: hdr_boot(name) for name in runner.HDR_SCREENS}
        self.assertEqual(runner.evaluate("D", boots), [])
        boots["hlg"].log = "traps: illegal instruction ip:0\n"
        self.assertIn("illegal instruction", runner.evaluate("D", boots)[0])

    def test_each_row_is_judged(self) -> None:
        def boots(row):
            return {
                "A": {"baseline": inert_boot(name="baseline", scenes=[]), "inert": inert_boot()},
                "B": {"inert": inert_boot(), "srgb": srgb_boot()},
                "C": {"p3": p3_boot()},
                "D": {name: hdr_boot(name) for name in ("pq", "hlg", "both")},
            }[row]

        for row in ("A", "B", "C", "D"):
            self.assertEqual(runner.evaluate(row, boots(row)), [], row)
            for name in boots(row):
                broken = boots(row)
                broken[name].scenes = broken[name].scenes[:-1]
                broken[name].frames = extension.Frames()
                with self.subTest(row=row, boot=name):
                    self.assertTrue(runner.evaluate(row, broken))

    def test_the_rows_their_scenes_and_their_screens(self) -> None:
        self.assertEqual(
            runner.ROWS,
            {
                "A": ("baseline", "inert"),
                "B": ("inert", "srgb"),
                "C": ("p3",),
                "D": ("pq", "hlg", "both"),
            },
        )
        self.assertEqual(
            runner.SCENES_C, ("srgb", "display-p3", "srgb", "stack-display-p3", "srgb")
        )
        self.assertEqual(runner.SCENES_D, ("srgb", "bt2020-pq", "srgb", "bt2020-hlg", "srgb"))
        self.assertEqual(runner.HDR_SCREENS, {"pq": {2}, "hlg": {3}, "both": {2, 3}})
        wide = "--wide-colour-boot-arg"
        self.assertEqual(
            {name: config[2] for name, config in runner.CONFIGURATIONS.items()},
            {
                "baseline": (),
                "inert": (),
                "srgb": (wide,),
                "p3": ("--display-colour=p3", wide),
                "pq": ("--display-colour=p3-hdr:115:pq", wide),
                "hlg": ("--display-colour=p3-hdr:115:hlg", wide),
                "both": ("--display-colour=p3-hdr:115:both", wide),
            },
        )

    def test_the_rows_boot_what_they_compare(self) -> None:
        self.assertEqual(set(runner.ROWS), {"A", "B", "C", "D"})
        for row, names in runner.ROWS.items():
            for name in names:
                with self.subTest(row=row, boot=name):
                    self.assertIn(name, runner.CONFIGURATIONS)
        arguments = {name: config[2] for name, config in runner.CONFIGURATIONS.items()}
        self.assertEqual(arguments["baseline"], ())
        self.assertEqual(arguments["inert"], ())
        for name in ("srgb", "p3", "pq", "hlg", "both"):
            self.assertIn("--wide-colour-boot-arg", arguments[name])


class PortTests(unittest.TestCase):
    def test_a_guest_slot_gives_both_ports(self) -> None:
        variable = runner.slot_ports.SLOT_PORT_VARIABLE
        with mock.patch.dict(os.environ, {variable: "21300"}):
            options = runner.build_parser().parse_args([])
            self.assertEqual((options.adb_port, options.vnc_port), (21300, 21301))
        with mock.patch.dict(os.environ):
            os.environ.pop(variable, None)
            options = runner.build_parser().parse_args([])
            self.assertEqual((options.adb_port, options.vnc_port), (5595, 5999))


class SamplerTests(unittest.TestCase):
    def test_a_grab_belongs_to_the_scene_it_began_under(self) -> None:
        import run_android_wide_render_targets as wide

        entered, finish = threading.Event(), threading.Event()

        def grab(*_arguments):
            entered.set()
            self.assertTrue(finish.wait(10))
            return 1, 1, bytes((0, 0, 255, 0))

        # Both scenes have their patch at the same point.
        shown = runner.parse_tool_line(tool_line("srgb"))
        shown.size, shown.layers[0].point = (1, 1), (0, 0)
        with (
            tempfile.TemporaryDirectory() as directory,
            mock.patch.object(wide, "grab_screen", grab),
            mock.patch.object(runner, "SCENE_SETTLE_SECONDS", 0),
        ):
            log = Path(directory) / "log"
            log.touch()
            sampler = runner.SceneSampler(1, log, runner.Boot("p3"))
            sampler.watch(shown)
            sampler.start()
            try:
                self.assertTrue(entered.wait(10))
                sampler.release()
                second = time.monotonic()
                sampler.watch(shown)
                finish.set()
                deadline = time.monotonic() + 10
                while not sampler.frames and time.monotonic() < deadline:
                    time.sleep(0.01)
            finally:
                finish.set()
                sampler.stop()
            frames = sampler.release()
        self.assertTrue(frames)
        self.assertEqual([frame for frame in frames if frame.start < second], [])


class ReadLineTests(unittest.TestCase):
    def child(self, program: str) -> subprocess.Popen:
        process = subprocess.Popen(
            [sys.executable, "-c", "import os, time\n" + program], stdout=subprocess.PIPE, text=True
        )
        self.addCleanup(process.wait, 10)
        self.addCleanup(process.stdout.close)
        self.addCleanup(process.kill)
        return process

    def test_a_line_that_comes_in_pieces(self) -> None:
        process = self.child("os.write(1, b'sce'); time.sleep(0.1); os.write(1, b'ne\\nmore')")
        self.assertEqual(runner.read_line(process, 30), "scene\n")

    def test_a_partial_line_does_not_outlast_the_deadline(self) -> None:
        process = self.child("os.write(1, b'partial'); time.sleep(8)")
        start = time.monotonic()
        self.assertEqual(runner.read_line(process, 0.5), "")
        self.assertLess(time.monotonic() - start, 6)


# A stand-in for adb. It records each call, and fails the one the control directory names.
FAKE_ADB = """#!/bin/sh
control='@CONTROL@'
printf '%s\\n' "$*" >> "$control/calls"
if [ -f "$control/fail" ]; then
    read -r status pattern < "$control/fail"
    case "$*" in *"$pattern"*) echo "made to fail" >&2; exit "$status" ;; esac
fi
waited() {
    count=0
    while [ ! -f "$control/$1" ] && [ "$count" -lt 1500 ]; do sleep 0.01; count=$((count + 1)); done
}
case "$*" in
*"get-state") echo device ;;
*"logcat -v brief"*)
    echo 'I/drmhwc  (  1): hwc3-drm starting up'
    if [ -f "$control/follower-exits" ]; then : > "$control/follower-gone"; exit 4; fi
    exec sleep 30 ;;
*"getprop sys.boot_completed")
    waited ready
    if [ -f "$control/launcher-dies" ]; then : > "$control/die"; waited dead; sleep 0.3; fi
    echo 1
    if [ -f "$control/boot-query-fails" ]; then exit 7; fi ;;
*"getprop ro.serialno") cat "$control/serial" ;;
*"getprop ro.surface_flinger"*) echo ;;
*"dumpsys SurfaceFlinger")
    echo 'Composition list'
    echo '  - Output Layer 0x1(kernarium-colour-srgb-0#1)'
    echo '      hwc: layer=0x1 composition=CLIENT (1)'
    echo '    Current color mode: ColorMode::SRGB (7)' ;;
*"dumpsys display")
    if [ -f "$control/follower-exits" ]; then waited follower-gone; sleep 0.3; fi
    echo 'supportedHdrTypes=[]' ;;
*"dumpsys color_display") printf 'Night display:\\n    Activated: true\\n' ;;
*"logcat -d"*) echo 'I drmhwc  : colour: mode SRGB' ;;
*"kernarium_colour_layers srgb")
    cat "$control/scene"; read -r _
    if [ -f "$control/tool-fails" ]; then exit 1; fi ;;
esac
exit 0
"""

# A stand-in for the launcher: it makes the instance's identity and logs what a guest's boot would.
FAKE_LAUNCHER = """
import json, pathlib, signal, sys, time

control = pathlib.Path(r"@CONTROL@")
instance = pathlib.Path(sys.argv[sys.argv.index("--instance") + 1])
if (control / "slow-launcher").exists():
    time.sleep(0.25)
instance.mkdir(parents=True)
(instance / "identity.json").write_text(json.dumps({"schema": 1, "serialno": "stand-in-0"}))


def stop(*_):
    (control / "stopped").touch()
    sys.exit(0 if (control / "exit-zero").exists() else 143)


signal.signal(signal.SIGTERM, stop)
print("[    0.5][    T1] init: processing action (early-init) from (/init.rc:15)")
print("Virtio-GPU: scanout 0 frame description from flush 1 (command, the first since reset): "
      "colorimetry=0 metadata=none", flush=True)
# Only now does the stand-in adb say the guest has booted.
(control / "ready").touch()
deadline = time.monotonic() + 40
while time.monotonic() < deadline:
    if (control / "die").exists():
        (control / "dead").touch()
        sys.exit(17)
    time.sleep(0.01)
sys.exit(18)
"""


class StillSampler:
    """The boot's frame sampler without a display."""

    def __init__(self, _port: int) -> None:
        self.samples: list = []
        self.alive = False

    def start(self) -> None:
        self.alive = True

    def stop(self) -> None:
        self.alive = False

    def is_alive(self) -> bool:
        return self.alive


class BlindSceneSampler(runner.SceneSampler):
    """The scene sampler without a display: it follows the log and grabs nothing."""

    def run(self) -> None:
        self.stopping.wait(40)


class CollectionTests(unittest.TestCase):
    """A boot read through a stand-in launcher and adb."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.control = Path(directory.name)
        (self.control / "serial").write_text("stand-in-0\n")
        (self.control / "scene").write_text(tool_line("srgb"))
        self.adb = self.control / "adb"
        self.adb.write_text(FAKE_ADB.replace("@CONTROL@", str(self.control)))
        self.adb.chmod(0o700)
        launcher = self.control / "launcher.py"
        launcher.write_text(FAKE_LAUNCHER.replace("@CONTROL@", str(self.control)))
        self.private: list[Path] = []
        make_directory = tempfile.mkdtemp

        def private_directory(*arguments, **keywords):
            self.private.append(Path(make_directory(*arguments, **keywords)))
            return str(self.private[-1])

        quick = SimpleNamespace(
            monotonic=time.monotonic, sleep=lambda seconds: time.sleep(min(seconds, 0.02))
        )
        frames = extension.Frames(("a",), "c", 9, 9, 9, (("c", 9),))
        screen = extension.Screen(["NATIVE"], False, {"hdr10": False, "hlg": False}, {"SDR"})
        for patched in (
            mock.patch.object(runner.guest_proc, "LAUNCHER", launcher),
            mock.patch.object(runner, "time", quick),
            mock.patch.object(runner.extension, "Sampler", StillSampler),
            mock.patch.object(runner.extension, "frames_from", return_value=frames),
            mock.patch.object(runner.extension, "parse_screen", return_value=screen),
            mock.patch.object(runner, "SceneSampler", BlindSceneSampler),
            mock.patch.object(runner.tempfile, "mkdtemp", private_directory),
            mock.patch.dict(
                runner.CONFIGURATIONS,
                {"inert": ("emulator", "release", (), ("srgb", runner.NIGHT + "srgb"))},
            ),
        ):
            patched.start()
            self.addCleanup(patched.stop)

    def observe(self, *arguments: str) -> runner.Boot:
        (self.control / "ready").unlink(missing_ok=True)
        options = runner.build_parser().parse_args(
            ["--emulator", "none", "--release", "none", *arguments]
        )
        scratch = Path(tempfile.mkdtemp(dir=self.control))
        with contextlib.redirect_stderr(io.StringIO()):
            return runner.observe("inert", options, str(self.adb), scratch)

    def calls(self) -> str:
        return (self.control / "calls").read_text()

    def assert_torn_down(self) -> None:
        self.assertTrue((self.control / "stopped").exists(), "the launcher was not stopped")
        self.assertEqual(
            [path for path in self.private if path.name.startswith("uml-clp-") and path.exists()],
            [],
        )

    def test_a_boot_is_read(self) -> None:
        boot = self.observe()
        self.assert_torn_down()
        self.assertTrue(boot.composer_started)
        self.assertEqual(boot.hdr_types, set())
        self.assertEqual([scene.label for scene in boot.scenes], ["srgb", "night:srgb"])
        for scene in boot.scenes:
            self.assertEqual(scene.description.text, "colorimetry=0 metadata=none")
            self.assertEqual(scene.composition, {0: "CLIENT"})
            self.assertEqual(scene.decisions, ["colour: mode SRGB"])
        self.assertTrue(boot.scenes[1].night_light)
        self.assertIn("settings put secure night_display_activated 0", self.calls())
        self.assertIn(runner.INIT_ACTIONS, boot.log)

    def test_every_adb_command_must_succeed(self) -> None:
        for command in (
            "getprop ro.serialno",
            "getprop ro.surface_flinger",
            "dumpsys SurfaceFlinger",
            "dumpsys display",
            "svc power stayon",
            "input keyevent",
            "logcat -c",
            "dumpsys color_display",
            "logcat -d",
            "user_setup_complete",
            "night_display_activated 1",
            "night_display_activated 0",
        ):
            with self.subTest(command=command):
                (self.control / "fail").write_text(f"7 {command}\n")
                (self.control / "stopped").unlink(missing_ok=True)
                with self.assertRaisesRegex(runner.Failure, "exited 7"):
                    self.observe()
                self.assert_torn_down()

    def test_the_boot_query_must_succeed(self) -> None:
        # It prints what a booted guest prints.
        (self.control / "boot-query-fails").touch()
        with self.assertRaisesRegex(runner.Failure, "not booted within 1 s"):
            self.observe("--boot-timeout", "1")
        self.assert_nothing_changed()
        self.assert_torn_down()

    def test_the_disconnect_at_cleanup_is_not_checked(self) -> None:
        (self.control / "fail").write_text("7 disconnect\n")
        self.assertEqual(len(self.observe().scenes), 2)
        self.assertIn("disconnect", self.calls().splitlines()[-1])
        self.assert_torn_down()

    def test_a_launcher_that_is_slow_to_make_its_instance(self) -> None:
        (self.control / "slow-launcher").touch()
        self.assertEqual(len(self.observe().scenes), 2)

    def assert_nothing_changed(self) -> None:
        for change in ("settings ", "svc ", "input ", "logcat -c", "kernarium_colour_layers"):
            self.assertNotIn(change, self.calls())

    def test_another_guest_on_the_port_is_not_changed(self) -> None:
        (self.control / "serial").write_text("stand-in-1\n")
        with self.assertRaisesRegex(runner.Failure, "not the one this boot started"):
            self.observe()
        self.assert_nothing_changed()
        self.assert_torn_down()

    def test_a_launcher_that_exits_during_the_boot_fails_before_any_change(self) -> None:
        (self.control / "launcher-dies").touch()
        with self.assertRaisesRegex(runner.Failure, r"launcher exited \(17\)"):
            self.observe()
        self.assert_nothing_changed()

    def test_a_scene_tool_that_fails_after_its_line(self) -> None:
        (self.control / "tool-fails").touch()
        with self.assertRaisesRegex(runner.Failure, "the tool exited 1"):
            self.observe()
        self.assert_torn_down()

    def test_a_launcher_that_was_gone_before_it_was_stopped(self) -> None:
        # Whatever it exited with: a stop of its own would have exited the same.
        for status in (0, 128 + signal.SIGTERM):
            process = subprocess.Popen([sys.executable, "-c", f"raise SystemExit({status})"])
            process.wait(10)
            with self.subTest(status=status):
                self.assertIn("before it was stopped", "".join(runner.stop_guest(process)))

    def test_a_launcher_that_ends_otherwise_than_stopped(self) -> None:
        (self.control / "exit-zero").touch()
        with self.assertRaisesRegex(runner.Failure, "exited 0 when it was stopped"):
            self.observe()

    def test_the_log_follower_must_run_until_it_is_stopped(self) -> None:
        (self.control / "follower-exits").touch()
        with self.assertRaisesRegex(runner.Failure, r"log follower exited \(4\)"):
            self.observe()
        self.assert_nothing_changed()
        self.assert_torn_down()

    def signalled_teardown(self, patched) -> None:
        previous = signal.signal(signal.SIGTERM, runner.guest_proc.terminate_on_signal)
        others = {name: signal.getsignal(name) for name in runner.guest_proc.TERMINATION_SIGNALS}
        others[signal.SIGTERM] = previous
        try:
            with patched, self.assertRaises(SystemExit) as raised:
                self.observe()
            self.assertEqual(raised.exception.code, 128 + signal.SIGTERM)
            self.assert_torn_down()
        finally:
            for name, handler in others.items():
                signal.signal(name, handler)

    def test_a_signal_while_the_launcher_is_stopped(self) -> None:
        stop = runner.guest_proc.stop_launcher

        def interrupted(guest):
            signal.raise_signal(signal.SIGTERM)
            stop(guest)

        self.signalled_teardown(mock.patch.object(runner.guest_proc, "stop_launcher", interrupted))

    def test_a_signal_while_a_sampler_is_joined(self) -> None:
        stop = BlindSceneSampler.stop
        stopped_first: list[bool] = []

        def interrupted(sampler):
            stopped_first.append((self.control / "stopped").exists())
            signal.raise_signal(signal.SIGTERM)
            stop(sampler)

        self.signalled_teardown(mock.patch.object(BlindSceneSampler, "stop", interrupted))
        self.assertEqual(
            stopped_first, [True], "the launcher is stopped before a sampler is joined"
        )

    def test_a_teardown_step_that_fails_leaves_none_undone(self) -> None:
        stop = BlindSceneSampler.stop

        def failing(sampler):
            stop(sampler)
            raise RuntimeError("the sampler did not stop")

        with (
            mock.patch.object(BlindSceneSampler, "stop", failing),
            self.assertRaisesRegex(runner.Failure, "the sampler did not stop"),
        ):
            self.observe()
        self.assert_torn_down()
        self.assertIn("disconnect", self.calls().splitlines()[-1])


if __name__ == "__main__":
    unittest.main()
