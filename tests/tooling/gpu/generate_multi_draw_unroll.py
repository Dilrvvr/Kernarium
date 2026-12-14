#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Regenerate the embedded multi-draw unroll SPIR-V using an offline glslc."""

__import__("sys").dont_write_bytecode = True


def main() -> None:
    # Imported here, so that it leaves no bytecode beside the sources.
    from spirv_header import Shader, generate

    generate(
        "generate_multi_draw_unroll.py",
        __doc__,
        "multi_draw_unroll_spirv.hpp",
        [Shader("multi_draw_unroll_vertex", "multi_draw_unroll.vert")],
    )


if __name__ == "__main__":
    main()
