#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Pin the order in which the macOS launcher ends a run.

Launch::finish() in darwin/app/macos/main.cpp is the end of every run that
leaves through main(), and the process then leaves through _Exit(), which runs
no destructor. The order of its steps is what keeps the host's GPU and video
work from outliving the process: the services end their streams first, the
video encoder's capability discovery is settled before the GPU service stops
(its hardware sessions are the encoder's, not the GPU's), the GPU service
stops (and so drains the Venus queues, the renderer and the presentation)
before it is destroyed, and the scratch directory goes last. The run's end
reaches finish() once, on the normal path and on an exception that leaves the
launch (EndOnUnwind). The function is read from the source and its steps are
checked in order; no emulator starts.
"""

from __future__ import annotations

import pathlib
import re
import sys
import unittest

sys.dont_write_bytecode = True

SOURCE = pathlib.Path(__file__).resolve().parents[3] / "darwin/app/macos/main.cpp"


def function_body(text: str, signature: str) -> str:
    """The text between the braces of the function that starts at `signature`."""
    start = text.index(signature)
    open_brace = text.index("{", start)
    depth = 0
    for index in range(open_brace, len(text)):
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[open_brace + 1 : index]
    raise AssertionError(f"{signature} has no end")


def without_comments(body: str) -> str:
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", "", body)


class LauncherEndOrder(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.text = SOURCE.read_text()
        cls.finish = without_comments(function_body(cls.text, "void finish() noexcept"))

    def position(self, step: str) -> int:
        self.assertEqual(self.finish.count(step), 1, f"finish() has exactly one {step}")
        return self.finish.index(step)

    def test_steps_run_in_the_order_that_drains_the_host(self) -> None:
        steps = [
            "std::exchange(finished_, true)",
            "AutoreleaseScope pool",
            "services_.stop_for_exit(",
            "settle_encoder_discovery(",
            "gpu_service_->stop()",
            "gpu_service_.reset()",
            "remove_all(configuration_.run_scratch",
        ]
        positions = [self.position(step) for step in steps]
        self.assertEqual(positions, sorted(positions), f"finish() runs {steps} in this order")

    def test_the_scanout_lookup_is_dropped_before_the_service_is_destroyed(self) -> None:
        stop = self.position("gpu_service_->stop()")
        lookup = self.position("set_scanout_mode({})")
        destroy = self.position("gpu_service_.reset()")
        self.assertLess(stop, lookup)
        self.assertLess(lookup, destroy)

    def test_the_end_is_reached_once_on_the_normal_path_and_on_an_exception(self) -> None:
        main = self.text[self.text.index("Launch launch{configuration") :]
        main = without_comments(main)
        self.assertIn("EndOnUnwind end_on_unwind{launch}", main, "an exception ends the launch")
        guard = main.index("EndOnUnwind end_on_unwind{launch}")
        create = main.index("launch.create()")
        run = main.index("launch.run()")
        finish = main.index("launch.finish()")
        leave = main.index("std::_Exit(result)")
        self.assertLess(guard, create, "the guard is made before the launch can throw")
        self.assertLess(run, finish)
        self.assertLess(finish, leave, "the launch ends before the process leaves")


if __name__ == "__main__":
    unittest.main()
