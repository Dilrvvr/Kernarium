#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Regenerate the embedded ray query SPIR-V using an offline glslc."""

__import__("sys").dont_write_bytecode = True


# SPIR-V opcodes the rewrite below reads or writes.
OP_ENTRY_POINT = 15
OP_TYPE_RAY_QUERY = 4472
OP_TYPE_POINTER = 32
OP_VARIABLE = 59
OP_ACCESS_CHAIN = 65
OP_FUNCTION = 54
OP_FUNCTION_PARAMETER = 55
OP_FUNCTION_CALL = 57
OP_COPY_MEMORY = 63
STORAGE_PRIVATE = 6


def copy_queries_at_calls(words: list[int]) -> None:
    """Passes every ray query a call takes as a copy of the variable it names.

    GLSL passes a query by reference and cannot assign one, but SPIR-V that
    other front ends write copies it into a variable of its own first, which
    is how a function comes to take a query by value. This rewrites each
    OpFunctionCall that takes a pointer to a query so it takes a new private
    variable instead, and copies the argument into that variable with an
    OpCopyMemory just before the call. Run on a shader compiled without
    optimization, which keeps its calls.
    """
    header, body = words[:5], words[5:]
    instructions: list[list[int]] = []
    at = 0
    while at < len(body):
        count = body[at] >> 16
        instructions.append(body[at : at + count])
        at += count

    query_types = {i[1] for i in instructions if i[0] & 0xFFFF == OP_TYPE_RAY_QUERY}
    pointers = {
        i[1]
        for i in instructions
        if i[0] & 0xFFFF == OP_TYPE_POINTER and i[2] == STORAGE_PRIVATE and i[3] in query_types
    }
    assert len(pointers) == 1, "one pointer type to a ray query"
    pointer = next(iter(pointers))
    # Everything of that pointer type: the variables, the elements of an array
    # of them, and the parameters that receive them.
    pointing = set()
    for i in instructions:
        opcode = i[0] & 0xFFFF
        if opcode in (OP_VARIABLE, OP_ACCESS_CHAIN, OP_FUNCTION_PARAMETER) and i[1] == pointer:
            pointing.add(i[2])

    bound = header[3]
    created: list[int] = []
    rewritten: list[list[int]] = []
    for i in instructions:
        if i[0] & 0xFFFF == OP_FUNCTION_CALL:
            call = list(i)
            for index in range(4, len(call)):
                if call[index] in pointing:
                    made = bound
                    bound += 1
                    created.append(made)
                    rewritten.append([(3 << 16) | OP_COPY_MEMORY, made, call[index]])
                    call[index] = made
            i = call
        rewritten.append(i)
    assert created, "a call that takes a ray query"

    # The new variables sit with the other globals, and an entry point that
    # lists the globals it uses lists them too.
    first_function = next(n for n, i in enumerate(rewritten) if i[0] & 0xFFFF == OP_FUNCTION)
    variables = [[(4 << 16) | OP_VARIABLE, pointer, made, STORAGE_PRIVATE] for made in created]
    rewritten[first_function:first_function] = variables
    for n, i in enumerate(rewritten):
        if i[0] & 0xFFFF == OP_ENTRY_POINT:
            entry = i + created
            entry[0] = (len(entry) << 16) | OP_ENTRY_POINT
            rewritten[n] = entry
    header[3] = bound
    words[:] = header + [word for i in rewritten for word in i]


def main() -> None:
    # Imported here, so that it leaves no bytecode beside the sources.
    from spirv_header import Shader, generate

    generate(
        "generate_ray_query.py",
        __doc__,
        "ray_query_spirv.hpp",
        # Ray queries need the Vulkan 1.2 environment (SPV_KHR_ray_query).
        [
            Shader("ray_query_compute", "ray_query.comp", target_env="vulkan1.2"),
            # Unoptimized, so its calls stay, and then each call is given a copy.
            Shader(
                "ray_query_copies_compute",
                "ray_query_copies.comp",
                flags=("-O0",),
                target_env="vulkan1.2",
                rewrite=copy_queries_at_calls,
            ),
            Shader("ray_query_many_compute", "ray_query_many.comp", target_env="vulkan1.2"),
            Shader("ray_query_stage_vertex", "ray_query_stage.vert", target_env="vulkan1.2"),
            Shader("ray_query_stage_fragment", "ray_query_stage.frag", target_env="vulkan1.2"),
        ],
        namespace="ray_query",
    )


if __name__ == "__main__":
    main()
