#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the x86 corpus producer's repository cases against the real runner.

The producer encodes a repository case's configuration for the unit runner,
and accepts a case only when a native run ends in its declared state. This
runs the encoding through the runner and feeds the native check responses
that agree and disagree with the declaration.
"""

from __future__ import annotations

from dataclasses import replace

__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import pathlib
import struct
import subprocess
import sys
import tempfile

MOV_EAX_42_HLT = bytes.fromhex("b82a000000f4")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"test_x86_repository_cases.py: {message}")


def load_producer(path: pathlib.Path):
    specification = importlib.util.spec_from_file_location("build_unit_corpus", path)
    require(specification is not None and specification.loader is not None, f"cannot load {path}")
    module = importlib.util.module_from_spec(specification)
    # Its dataclasses resolve their annotations through sys.modules.
    sys.modules[specification.name] = module
    specification.loader.exec_module(module)
    return module


def fixture(producer, rax: int):
    return producer.RepositoryCase(
        "cases/fixture.s", MOV_EAX_42_HLT, [], ((0x2000_0000, 0x1000),), (("RAX", (rax,)),)
    )


def run_case(
    runner: pathlib.Path, scratch: pathlib.Path, code: bytes, config: bytes
) -> tuple[int, str]:
    binary = scratch / "case.bin"
    configuration = scratch / "case.config.bin"
    binary.write_bytes(code)
    configuration.write_bytes(config)
    completed = subprocess.run(
        [str(runner), "--repository", str(binary), str(configuration)],
        check=False,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=60,
    )
    return completed.returncode, completed.stdout


def response(
    producer,
    request: bytes,
    name: bytes,
    rip_offset: int,
    rax: int,
    event: int = 0,
    address: int = 0,
) -> bytes:
    state = bytearray(producer.NATIVE_STATE_SIZE)
    struct.pack_into("<IIQ", state, 0, event, rip_offset, rax)
    if event in (producer.CASE_READ_FAULT, producer.CASE_WRITE_FAULT, producer.CASE_EXECUTE_FAULT):
        struct.pack_into("<Q", state, len(state) - 8, address)
    return (
        producer.CASE_RESPONSE_MAGIC
        + struct.pack("<II", producer.CASE_PROTOCOL_VERSION, 1)
        + b"GenuineIntel"
        + struct.pack("<I", 0xC06F2)
        + request[16:48]
        + struct.pack("<I", len(name))
        + name
        + bytes(state)
    )


def check_native_authority(producer, scratch: pathlib.Path) -> None:
    case = fixture(producer, 42)
    request = producer.repository_request([case])
    path = scratch / "response.bin"
    path.write_bytes(response(producer, request, b"cases/fixture.s", 5, 42))
    identity = producer.verify_repository_cases(path, request, [case])
    require(
        identity["vendor"] == "GenuineIntel" and identity["cpuid_signature"] == "0x000c06f2",
        f"native identity was not recorded: {identity}",
    )
    for offset, rax, message in (
        (5, 41, "a declared value native execution did not produce"),
        (0, 42, "a native run that did not stop at HLT"),
    ):
        path.write_bytes(response(producer, request, b"cases/fixture.s", offset, rax))
        try:
            producer.verify_repository_cases(path, request, [case])
        except SystemExit:
            continue
        require(False, f"the producer accepted {message}")
    path.write_bytes(response(producer, request, b"cases/fixture.s", 5, 42)[:-1])
    try:
        producer.verify_repository_cases(path, request, [case])
    except SystemExit:
        return
    require(False, "the producer accepted a truncated response")


def check_read_fault(producer, runner: pathlib.Path, scratch: pathlib.Path) -> None:
    # MOV EAX, 42; MOV EAX, [0x20001000]; HLT. The adjacent page is mapped.
    code = bytes.fromhex("b82a0000008b042500100020f4")
    case = replace(
        fixture(producer, 42),
        code=code,
        read_fault=0x2000_1000,
        registers=(("RAX", (42,)), ("RIP", (0x10005,))),
    )
    status, output = run_case(runner, scratch, code, producer.case_config(case))
    require(
        status == 0 and "read fault with expected state" in output,
        f"the declared read fault failed: {output}",
    )
    status, output = run_case(
        runner, scratch, code, producer.case_config(replace(case, read_fault=0x2000_1001))
    )
    require(
        status == 1 and "wrong access kind or address" in output,
        f"the runner accepted the wrong fault address: {output}",
    )

    request = producer.repository_request([case])
    reply = scratch / "fault-response.bin"
    reply.write_bytes(
        response(
            producer,
            request,
            b"cases/fixture.s",
            5,
            42,
            event=producer.CASE_READ_FAULT,
            address=0x2000_1000,
        )
    )
    producer.verify_repository_cases(reply, request, [case])
    for rip, address in ((5, 0x2000_1001), (6, 0x2000_1000)):
        reply.write_bytes(
            response(
                producer,
                request,
                b"cases/fixture.s",
                rip,
                42,
                event=producer.CASE_READ_FAULT,
                address=address,
            )
        )
        try:
            producer.verify_repository_cases(reply, request, [case])
        except SystemExit:
            continue
        require(False, "the producer accepted an imprecise native fault")

    # Same unmapped address and instruction span, with a store instead of
    # the load. The synthetic reply carries the native access-kind event.
    store = replace(case, code=bytes.fromhex("b82a00000089042500100020f4"))
    write_request = producer.repository_request([store])
    reply.write_bytes(
        response(
            producer,
            write_request,
            b"cases/fixture.s",
            5,
            42,
            event=producer.CASE_WRITE_FAULT,
            address=0x2000_1000,
        )
    )
    try:
        producer.verify_repository_cases(reply, write_request, [store])
    except SystemExit as error:
        require("native write at 0x20001000" in str(error), str(error))
    else:
        require(False, "the producer accepted a native write as a read fault")

    reply.write_bytes(
        response(
            producer,
            request,
            b"cases/fixture.s",
            5,
            42,
            event=producer.CASE_EXECUTE_FAULT,
            address=0x2000_1000,
        )
    )
    try:
        producer.verify_repository_cases(reply, request, [case])
    except SystemExit as error:
        require("native execute at 0x20001000" in str(error), str(error))
    else:
        require(False, "the producer accepted a native execute fault as a read fault")


def check_fixed_mappings_and_affinity(producer, scratch: pathlib.Path) -> None:
    source = scratch / "configuration.s"
    # The endpoints and adjacent addresses pin the runner-owned ranges.
    for first, end in ((0xE0000000, 0xE000A000), (0xE7FFF000, 0xE8001000)):
        for address in (first - 1, first, end - 1, end):
            source.write_text(
                '/* CONFIG\n{"RegData":{"RIP":"0x10000"},"PinCPU":true,'
                f'"ReadFault":"{address:#x}"}}\n*/\n'
            )
            covered = first <= address < end
            try:
                _, _, read_fault, pin_cpu = producer.case_configuration(
                    source, "cases/fixture.s", 6
                )
            except SystemExit as error:
                require(covered and "needs an unmapped user address" in str(error), str(error))
            else:
                require(not covered, f"the producer accepted runner mapping {address:#x}")
                require(read_fault == address and pin_cpu, "configuration flags lost")
    base = fixture(producer, 42)
    for case, flags in (
        (base, 0),
        (replace(base, pin_cpu=True), producer.CASE_PIN_CPU),
        (replace(base, read_fault=0x31000), producer.CASE_TRACE_FAULT),
    ):
        request = producer.repository_request([case])
        require(
            struct.unpack_from("<I", request, 48 + 12)[0] == flags,
            "the request lost its per-case flags",
        )

    source.write_text('/* CONFIG\n{"RegData":{"RIP":"0x10000"},"PinCPU":1}\n*/\n')
    try:
        producer.case_configuration(source, "cases/fixture.s", 6)
    except SystemExit as error:
        require("PinCPU must be boolean" in str(error), str(error))
    else:
        require(False, "the producer accepted a non-boolean PinCPU flag")


def check_aliased_text_end(producer, scratch: pathlib.Path) -> None:
    source = scratch / "aliased-marker.s"
    source.write_text("hlt\numl_corpus_text_end:\ninline_data:\n.short 0x037e\n")
    disassembly = (
        "   10000:       hlt\n0000000000010001 <inline_data>:\n   10001:       jle 0x10006\n"
    )
    instructions = producer.parse_disassembly(disassembly)
    require(
        [instruction.mnemonic for instruction in instructions] == ["hlt", "jle"],
        "the fixture must disassemble inline data as a branch",
    )
    data_symbol = "  2: 0000000000010001  0 NOTYPE LOCAL DEFAULT 1 inline_data\n"
    marker = "  1: 0000000000010001  0 NOTYPE LOCAL DEFAULT 1 uml_corpus_text_end\n"
    code = producer.repository_executable_instructions(source, instructions, marker + data_symbol)
    require(
        [instruction.mnemonic for instruction in code] == ["hlt"],
        "the same-address data label hid the text boundary",
    )
    try:
        producer.repository_executable_instructions(source, instructions, data_symbol)
    except SystemExit as error:
        require("missing uml_corpus_text_end" in str(error), str(error))
    else:
        require(False, "the producer accepted a missing linked text-end marker")


def check_vex_pseudo_prefix(producer) -> None:
    """LLVM prints {vex} before an instruction that also has an EVEX form."""
    mnemonic, form = producer.canonical_form("{vex}\tvpdpbusd\t%ymm2, %ymm1, %ymm4")
    require(
        (mnemonic, form) == ("vpdpbusd", "vpdpbusd:ymm,ymm,ymm"),
        f"the {{vex}} pseudo-prefix became part of a form: {form}",
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", required=True, type=pathlib.Path)
    parser.add_argument("--producer", required=True, type=pathlib.Path)
    arguments = parser.parse_args()
    producer = load_producer(arguments.producer)
    with tempfile.TemporaryDirectory(prefix="x86-repository-") as directory:
        scratch = pathlib.Path(directory)
        status, output = run_case(
            arguments.runner, scratch, MOV_EAX_42_HLT, producer.case_config(fixture(producer, 42))
        )
        require(
            status == 0 and output.startswith("status=passed\t"),
            f"a matching repository case failed: {output}",
        )
        status, output = run_case(
            arguments.runner, scratch, MOV_EAX_42_HLT, producer.case_config(fixture(producer, 43))
        )
        require(
            status == 1 and "RAX expected=0x2b actual=0x2a" in output,
            f"a mismatching repository case was not reported: {output}",
        )
        check_native_authority(producer, scratch)
        check_read_fault(producer, arguments.runner, scratch)
        check_fixed_mappings_and_affinity(producer, scratch)
        check_aliased_text_end(producer, scratch)
    check_vex_pseudo_prefix(producer)
    print(
        "repository cases reach the runner as declared and need a native "
        "run that ends in their declared state"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
