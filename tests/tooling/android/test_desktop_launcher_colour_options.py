#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The desktop product launcher refuses the colour test options, the Android test switch and its property.

--display-colour, --offer-scanout-10bit and --wide-colour-boot-arg belong to the
colour test launchers; an argument no launcher knows would reach the guest's
kernel command line, so the product launcher names each and exits before it
boots. So does a word that names the guest property the Android colour test
launcher makes from its switch (androidboot.kernarium.wide_colour), whatever its
value, quotes or neighbours: the property is that launcher's own. The check is
the built executable's own, with --help so that no guest starts.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import subprocess
import sys
import unittest

EMULATOR = ""


def launcher(*arguments: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [EMULATOR, "--help", *arguments],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=60,
        check=False,
    )


class DesktopLauncherColourOptionTests(unittest.TestCase):
    def test_help_alone_succeeds(self) -> None:
        result = launcher()
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_the_colour_test_options_and_the_wide_colour_switch_are_refused(self) -> None:
        for argument in (
            "--wide-colour-boot-arg",
            "--display-colour=p3",
            "--display-colour=p3-hdr:115:both",
            "--display-colour",
            "--offer-scanout-10bit",
        ):
            with self.subTest(argument):
                result = launcher(argument)
                self.assertNotEqual(result.returncode, 0, f"accepted: {argument!r}")
                self.assertIn("colour test launcher", result.stdout)

    def test_the_android_wide_colour_property_is_refused_in_every_form(self) -> None:
        for argument in (
            "androidboot.kernarium.wide_colour=1",
            "androidboot.kernarium.wide_colour=0",
            "androidboot.kernarium.wide_colour=",
            "androidboot.kernarium.wide_colour",
            '"androidboot.kernarium.wide_colour=1"',
            "quiet androidboot.kernarium.wide_colour=1",
            "quiet androidboot.kernarium.wide_colour",
            "x=y androidboot.kernarium.wide_colour=1 z",
            # Quotes inside the key, and every ASCII white space between words.
            'androidboot."kernarium".wide_colour=1',
            "androidboot.kernarium.'wide_colour'",
            'x=androidboot."kernarium".wide_colour=1',
            *(f"quiet{separator}androidboot.kernarium.wide_colour=1" for separator in "\t\n\r\v\f"),
        ):
            with self.subTest(argument):
                result = launcher(argument)
                self.assertNotEqual(result.returncode, 0, f"accepted: {argument!r}")
                self.assertIn("colour test launcher", result.stdout)

    def test_ordinary_kernel_arguments_are_not_refused(self) -> None:
        for argument in ("quiet", "androidboot.kernarium.high_refresh=1", "wide_colour=1"):
            with self.subTest(argument):
                result = launcher(argument)
                self.assertEqual(result.returncode, 0, result.stdout)


if __name__ == "__main__":
    EMULATOR = sys.argv.pop(1)
    unittest.main()
