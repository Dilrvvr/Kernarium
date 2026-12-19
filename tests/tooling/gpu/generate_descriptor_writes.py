#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Regenerate the embedded descriptor-writes SPIR-V using an offline glslc."""

__import__("sys").dont_write_bytecode = True


def main() -> None:
    # Imported here, so that it leaves no bytecode beside the sources.
    from spirv_header import Shader, generate

    generate(
        "generate_descriptor_writes.py",
        __doc__,
        "descriptor_writes_spirv.hpp",
        [Shader("descriptor_writes_compute", "descriptor_writes.comp")],
    )


if __name__ == "__main__":
    main()
