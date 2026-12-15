#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Regenerate the embedded statistics-varyings SPIR-V using an offline glslc."""

__import__("sys").dont_write_bytecode = True

from spirv_header import Shader, generate


def main() -> None:
    generate(
        "generate_statistics_varyings.py",
        __doc__,
        "statistics_varyings_spirv.hpp",
        [
            Shader("statistics_varyings_vert_spirv", "statistics_varyings.vert"),
            Shader("statistics_varyings_plain_frag_spirv", "statistics_varyings.frag"),
            Shader(
                "statistics_varyings_viewport_frag_spirv",
                "statistics_varyings.frag",
                ["-DVIEWPORT=1"],
            ),
        ],
    )


if __name__ == "__main__":
    main()
