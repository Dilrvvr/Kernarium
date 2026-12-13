#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the image's Vulkan surface-format check in an Android guest.

The check is `kernarium_vk_surface_formats`
(android/lineage-24/overlay/tools/kernarium_vk_surface_formats.cpp), run as the
shell user over adb. Android's Vulkan loader builds the list of a window
surface's formats itself and asks the driver about some of them through entry
points that a Vulkan 1.0 instance does not have; a loader that calls one ends
the application. Each of the tool's cases lists the formats in a process of its
own, with a 1.0 or a 1.1 instance and the extensions applications enable, and
creates a swapchain of every pair listed. The loader also gives out functions of
its own for the queries Vulkan 1.1 took from
VK_KHR_get_physical_device_properties2; the tool calls every one it is given.

The runner reads the tool's lines as run_android_rgb888_buffers.py does,
requires every check of the tool, and boots its guest the same way.
"""

from __future__ import annotations

import argparse
import pathlib
import sys

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import run_android_guest_proc as guest_proc  # noqa: E402
import run_android_rgb888_buffers as tool_lines  # noqa: E402
from run_android_guest_proc import Failure  # noqa: E402

# Outside a guest slot: a forward of its own, beside the other runners' (test_slot_port_defaults.py).
DEFAULT_ADB_PORT = 5594
TOOL = "kernarium_vk_surface_formats"
# The tool's cases, in the order it prints them; then what it checks of them together.
CASES = (
    "api10",
    "api10-no-app-info",
    "api10-properties2",
    "api10-formats2",
    "api10-colorspace",
    "api10-surfaceless",
    "api10-queries",
    "api11",
)
GLOBAL_CHECKS = ("buffer-offered", "same-formats")


def required_checks() -> list[str]:
    return list(CASES + GLOBAL_CHECKS)


def check(device: guest_proc.Device) -> None:
    print(f"guest: {device.shell('getprop ro.build.fingerprint')}")
    report = tool_lines.run_tool(device, TOOL)
    print("-- report --\n" + tool_lines.summary(report, required_checks()))
    problems = tool_lines.evaluate(report, required_checks())
    if problems:
        raise Failure("; ".join(problems))


def build_parser() -> argparse.ArgumentParser:
    return tool_lines.build_parser(DEFAULT_ADB_PORT, __doc__.splitlines()[0])


def main() -> int:
    return tool_lines.main(check, build_parser, "android-vk-surface-formats-")


if __name__ == "__main__":
    raise SystemExit(main())
