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

import dataclasses
import importlib.util
import re
import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
SCRIPT = HERE.parents[1] / "integration/android/run_android_colour_policy.py"
TOOL_SOURCE = REPOSITORY / "android/lineage-24/overlay/tools/kernarium_colour_layers.cpp"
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
        "colour: display 0: parsed modes NATIVE, listed modes NATIVE,SRGB, HDR types -"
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
        make_scene("display-p3", "DEVICE", "DISPLAY_P3", [RED_P3], wide),
        make_scene("srgb", "DEVICE"),
        make_scene("stack-display-p3", "CLIENT", "DISPLAY_P3", [RED_P3, RED_P3], wide),
        make_scene("srgb", "DEVICE"),
    ]
    boot = make_boot("p3", scenes)
    boot.screen = extension.Screen(
        ["NATIVE", "SRGB", "DCI_P3", "DISPLAY_P3"], True, {"hdr10": False, "hlg": False}, {"SDR"}
    )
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
        scenes.append(make_scene(label, "CLIENT", "BT2100_PQ", None, said))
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
        self.assertIn('"%s shown\\n"', source)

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
            "NATIVE,SRGB, HDR types -\n"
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

    def test_the_followed_log(self) -> None:
        boot = runner.Boot("srgb")
        runner.read_composer_log(
            boot,
            "--------- beginning of main\n"
            "I/drmhwc  (  438): hwc3-drm starting up\n"
            "I/drmhwc  (  438): colour: display 0: parsed modes NATIVE, listed modes NATIVE,SRGB, "
            "HDR types -\n",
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

    def test_the_patch_follows_the_description_in_force(self) -> None:
        boot = self.boot_with([RED_P3], [(0.0, description(11))])
        self.assertEqual(runner.sentinel_problems(boot, boot.scenes[0], 0), [])
        boot = self.boot_with([RED], [(0.0, description(11))])
        self.assertIn("3 of 3 frames", runner.sentinel_problems(boot, boot.scenes[0], 0)[0])
        boot = self.boot_with([(253, 2, 2)], [])
        self.assertEqual(runner.sentinel_problems(boot, boot.scenes[0], 0), [])
        for off in ((252, 0, 0), (255, 3, 0)):
            boot = self.boot_with([off], [])
            self.assertTrue(runner.sentinel_problems(boot, boot.scenes[0], 0))

    def test_a_change_allows_both_encodings_and_bt2020_is_not_compared(self) -> None:
        # The change is read during the first frame's lead: either encoding will do for that frame only.
        boot = self.boot_with([RED], [(0.0, description(0)), (9.5, description(11))])
        self.assertIn("2 of 3 frames", runner.sentinel_problems(boot, boot.scenes[0], 0)[0])
        boot = self.boot_with([RED_P3], [(0.0, description(0)), (10.2, description(11))])
        self.assertEqual(runner.sentinel_problems(boot, boot.scenes[0], 0), [])
        boot = self.boot_with([(1, 2, 3)], [(0.0, description(9, 2))])
        self.assertEqual(runner.sentinel_problems(boot, boot.scenes[0], 0), [])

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
        ):
            with self.subTest(inert=inert):
                self.assertTrue(runner.row_a(baseline, inert))


class RowBTests(unittest.TestCase):
    def problems(self, boot) -> list[str]:
        return runner.row_b(inert_boot(), boot)

    def test_the_policy_on_an_srgb_screen_passes(self) -> None:
        self.assertEqual(self.problems(srgb_boot()), [])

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

        self.assertTrue(mutate(lambda boot: boot.screen.modes.remove("DCI_P3")))
        self.assertTrue(mutate(set_scene(1, mode="NATIVE")))
        self.assertTrue(mutate(set_scene(1, composition={0: "CLIENT"})))
        self.assertTrue(mutate(set_scene(1, description=description())))
        self.assertTrue(mutate(set_scene(2, mode="DISPLAY_P3")))
        self.assertTrue(mutate(set_scene(4, description=description(11))))
        self.assertTrue(mutate(set_scene(1, frames=[runner.Frame(102, 103, [RED])] * 3)))
        self.assertTrue(mutate(lambda boot: boot.boot_descriptions.append(description(11))))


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


class EvaluationTests(unittest.TestCase):
    def test_a_guest_illegal_instruction_fails_the_row(self) -> None:
        boots = {name: hdr_boot(name) for name in runner.HDR_SCREENS}
        self.assertEqual(runner.evaluate("D", boots), [])
        boots["hlg"].log = "traps: illegal instruction ip:0\n"
        self.assertIn("illegal instruction", runner.evaluate("D", boots)[0])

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


if __name__ == "__main__":
    unittest.main()
