#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Regenerate the embedded typed-alias SPIR-V using an offline glslc."""

__import__("sys").dont_write_bytecode = True


def main() -> None:
    # Imported here, so that it leaves no bytecode beside the sources.
    from spirv_header import Shader, generate

    generate(
        "generate_typed_alias.py",
        __doc__,
        "typed_alias_spirv.hpp",
        [Shader("typed_alias_compute", "typed_alias.comp")],
    )


if __name__ == "__main__":
    main()
