# SPDX-License-Identifier: GPL-2.0-or-later
"""Read and check a kernel-visible snapshot of an arm64 Linux host.

tools/arm64-tests/linux_cpu_snapshot.cpp prints what the Linux kernel shows
a user program on the host it runs on: /proc/cpuinfo, the auxiliary vector
and its hardware capabilities, the ID registers an EL0 MRS reads, the
floating-point control and status bits that hold a write, the vector length
controls of prctl, the signal frames and ptrace regsets of SVE state. The
snapshot under tests/unit/arm64/native_oracle/kernel-visible is that output
from an arm64 Linux host with SVE2 (a Neoverse V2), identical in two runs.

load() reads one; problems() lists where its parts contradict each other,
which an edit or a capture on a changed kernel would show.
"""

from __future__ import annotations

import json
import pathlib
import re
import sys

sys.dont_write_bytecode = True

SCHEMA = 1
SNAPSHOT = (
    pathlib.Path(__file__).resolve().parents[2] / "tests/unit/arm64/"
    "native_oracle/kernel-visible/neoverse-v2-sve2.json"
)
ID_REGISTERS = {
    "midr": "S3_0_C0_C0_0",
    "pfr0": "S3_0_C0_C4_0",
    "zfr0": "S3_0_C0_C4_4",
    "isar0": "S3_0_C0_C6_0",
}


def load(path: pathlib.Path = SNAPSHOT) -> dict:
    snapshot = json.loads(path.read_text())
    if snapshot.get("schema") != SCHEMA or not snapshot.get("end"):
        raise ValueError(f"{path}: not a complete schema {SCHEMA} snapshot")
    return snapshot


def register(snapshot: dict, name: str) -> int | None:
    for entry in snapshot["system_registers"]["readable"]:
        if entry["name"] == name:
            return None if entry["value"] is None else int(entry["value"], 0)
    return None


def field(value: int, low: int, width: int = 4) -> int:
    return value >> low & (1 << width) - 1


def sve_record_size(vl: int, registers: bool) -> int:
    """The size of the kernel's sve_context record: its 16-byte header and,
    with registers, Z, P and FFR, rounded up to 16."""
    if not registers:
        return 16
    body = 32 * vl + 16 * (vl // 8) + vl // 8
    return 16 + (body + 15) // 16 * 16


PR_SVE_VL_INHERIT = 1 << 17
PR_SVE_SET_VL_ONEXEC = 1 << 18


def inheritance_problems(snapshot: dict, vl: int) -> list[str]:
    """What fork and exec do with the vector length controls, and which
    PR_SVE_SET_VL arguments Linux 6.12 refuses (an unknown flag bit or a
    length that is not a multiple of 16; it ignores the arguments after the
    first)."""
    found = []
    for entry in snapshot["vector_length_inheritance"]:
        name = entry["scenario"]
        seen = entry["observed"]
        get = int(seen["get"], 0)
        forked = int(seen["in_a_forked_child"], 0)
        executed = int(seen["after_exec"], 0)
        if forked != get:
            found.append(f"{name}: a forked child sees a different vector length control")
        if get & 0xFFFF != vl or executed & 0xFFFF != vl:
            found.append(f"{name}: the length is not the host's")
        if get & PR_SVE_SET_VL_ONEXEC or executed & PR_SVE_SET_VL_ONEXEC:
            found.append(f"{name}: the next-exec flag is read back")
        if get & PR_SVE_VL_INHERIT and not executed & PR_SVE_VL_INHERIT:
            found.append(f"{name}: the inherit flag does not survive an exec")
        for step in seen["steps"]:
            argument = int(step["argument"], 0) if isinstance(step["argument"], str) else 16
            known = PR_SVE_VL_INHERIT | PR_SVE_SET_VL_ONEXEC | 0xFFFF
            valid = argument & ~known == 0 and (argument & 0xFFFF) % 16 == 0
            if (step["result"] >= 0) != valid or (step["result"] < 0 and step["errno"] != 22):
                found.append(
                    f"{name}: PR_SVE_SET_VL {argument:#x} is not refused exactly when invalid"
                )
    return found


def signal_return_problems(snapshot: dict) -> list[str]:
    """What a return from a signal does with the frame the kernel built."""
    found = []
    block = snapshot["signal_return"]
    before, edit = block["before"], block["edit"]
    cases = block["cases"]
    if cases[0]["after"] != before:
        found.append("a signal handler that changes the registers leaves them changed")
    sve = cases[1]["after"]
    if any(sve[name] != edit[name] for name in ("p0", "p15", "ffr")):
        found.append("a predicate or FFR edited in the signal frame is not restored")
    if any(sve[name] != before[name] for name in ("z0", "z31")):
        found.append("a Z register edit in the SVE record beats the FPSIMD record")
    if cases[2]["after"]["z5"] != edit["z5"] or cases[3]["after"]["z5"] != edit["z5"]:
        found.append("the FPSIMD record does not decide the low 128 bits of a Z register")
    control = cases[4]["after"]
    if control["fpcr"] != "0x03400000" or control["fpsr"] != "0x0800001f":
        found.append("FPCR and FPSR edited in the signal frame are not restored")
    cut = cases[5]["after"]
    if any(cut[name] != "0000" for name in ("p0", "p5", "p15", "ffr")):
        found.append("a frame without SVE registers leaves the predicates set")
    for case in cases[6:10]:
        if case["result"] != "signal 11":
            found.append(f"{case['case']}: the program is not stopped")
    # Linux 6.12 ignores a reserved flag bit of the SVE record; that is
    # this kernel's behaviour, not an architectural rule.
    if cases[10]["result"] != "exit 0":
        found.append("a reserved SVE record flag stops the program (Linux 6.12 accepts it)")
    return found


def refusal_problems(snapshot: dict, vl: int) -> list[str]:
    """What the kernel refuses of NT_ARM_SVE requests, as the kernel that
    took the snapshot did (Linux 6.12 here: the ptrace regset code takes a
    buffer of whole 16-byte units, and sve_set takes the registers the bytes
    reach). Another kernel version may differ; nothing here is architectural."""
    found = []
    refusals = snapshot["ptrace_refusals"]
    for entry in refusals["get"]:
        name = entry["request"]
        if entry["result"] == 0 and entry["header"] is not None:
            if entry["header"]["vl"] != vl:
                found.append(f"{name}: the vector length is not the host's")
        if entry["result"] < 0 and entry["errno"] not in (3, 22):
            found.append(f"{name}: an unexpected error")
    for entry in refusals["get"]:
        match = re.fullmatch(r"buffer of (\d+) bytes", entry["request"])
        if match and (entry["result"] == 0) != (int(match.group(1)) % 16 == 0):
            found.append(f"{entry['request']}: a size is not taken exactly when a multiple of 16")
    for entry in refusals["set"]:
        name = entry["write"]
        if entry["result"] < 0 and entry["errno"] not in (14, 22):
            found.append(f"{name}: an unexpected error")
        if entry["result"] < 0 and entry["header_after"] != refusals["set"][3]["header_after"]:
            found.append(f"{name}: a refused write changed the register set")
        if not entry["child_resumed"]:
            found.append(f"{name}: the child did not continue")
    writes = {e["write"]: e for e in refusals["set"]}
    fpsimd = writes["the header alone, in FPSIMD format"]
    if not (
        fpsimd["z_unchanged"] and fpsimd["p_all_zero"] and fpsimd["header_after"]["flags"] == "0x0"
    ):
        found.append("a write in FPSIMD format does not clear the predicates")
    for length in (0, 1, 15, 17, 65535):
        if writes[f"vector length {length}"]["result"] >= 0:
            found.append(f"vector length {length} is written")
    # A write of no bytes is refused; the kernel needs the header.
    if writes["no bytes"]["result"] >= 0:
        found.append("a write of no bytes is taken")
    # An SVE-format write of a multiple of 16 bytes sets the registers its
    # bytes reach: Z registers from byte 16, predicates from byte 528 (two
    # bytes each) and FFR from byte 560.
    for name, length in (
        ("SVE format, 32 bytes: the header and Z0", 32),
        ("SVE format, 528 bytes: the header and every Z", 528),
        ("SVE format, 544 bytes: through P7", 544),
        ("SVE format, 560 bytes: through P15", 560),
        ("SVE format, 576 bytes: through FFR", 576),
        ("SVE format, 608 bytes: past the record", 608),
        ("SVE format, 592 bytes filled", 592),
    ):
        entry = writes[name]
        zregs = min(32, (length - 16) // 16)
        pregs = min(16, max(0, (length - 528) // 2))
        ffr = "a5a5" if length >= 576 else "0000"
        if entry["result"] != 0 or (entry["z_filled"], entry["p_filled"], entry["ffr"]) != (
            zregs,
            pregs,
            ffr,
        ):
            found.append(f"{name}: the write does not set the registers its bytes reach")
    for name, length in (
        ("FPSIMD format, 32 bytes: the header and V0", 32),
        ("FPSIMD format, 528 bytes filled", 528),
    ):
        entry = writes[name]
        if (
            entry["result"] != 0
            or entry["z_filled"] != min(32, (length - 16) // 16)
            or not entry["p_all_zero"]
        ):
            found.append(f"{name}: the write does not set the registers its bytes reach")
    for length in (32, 8192):
        entry = writes[f"vector length {length}"]
        if entry["result"] != 0 or entry["header_after"]["vl"] != vl:
            found.append(f"vector length {length} is not clamped to the host's")
    return found


def problems(snapshot: dict) -> list[str]:
    found: list[str] = []
    auxv = snapshot["auxv"]
    cpuinfo = snapshot["cpuinfo"]
    names = auxv["AT_HWCAP_names"]
    if cpuinfo["features"].split() != names:
        found.append("/proc/cpuinfo Features differ from the AT_HWCAP names")
    if auxv["AT_HWCAP_bits_without_a_name"] != {
        "AT_HWCAP": "0x" + "0" * 16,
        "AT_HWCAP2": "0x" + "0" * 16,
    }:
        found.append("the host sets a hardware capability bit without a name")
    hwcap = int(auxv["AT_HWCAP"], 0) | int(auxv["AT_HWCAP2"], 0) << 64
    if bin(hwcap).count("1") != len(names):
        found.append("the capability bits and their names differ in number")

    midr = register(snapshot, ID_REGISTERS["midr"])
    sysfs = int(snapshot["sysfs"]["midr_el1"], 0)
    composed = (
        int(cpuinfo["cpu_implementer"], 0) << 24
        | int(cpuinfo["cpu_variant"], 0) << 20
        | 0xF << 16
        | int(cpuinfo["cpu_part"], 0) << 4
        | int(cpuinfo["cpu_revision"])
    )
    if not midr == sysfs == composed:
        found.append("MIDR_EL1 differs between MRS, sysfs and /proc/cpuinfo")

    pfr0 = register(snapshot, ID_REGISTERS["pfr0"])
    zfr0 = register(snapshot, ID_REGISTERS["zfr0"])
    sve = "sve" in names
    if sve != (field(pfr0, 32) == 1):
        found.append("the SVE capability and ID_AA64PFR0_EL1.SVE differ")
    if sve:
        expected = {
            "sve2": field(zfr0, 0) >= 1,
            "sveaes": field(zfr0, 4) >= 1,
            "svepmull": field(zfr0, 4) >= 2,
            "svebitperm": field(zfr0, 16) >= 1,
            "svesha3": field(zfr0, 32) >= 1,
            "svesm4": field(zfr0, 40) >= 1,
            "svei8mm": field(zfr0, 44) >= 1,
            "svebf16": field(zfr0, 20) >= 1,
        }
        for name, present in expected.items():
            if present != (name in names):
                found.append(f"{name} and ID_AA64ZFR0_EL1 differ")
    isar0 = register(snapshot, ID_REGISTERS["isar0"])
    for name, low in (
        ("aes", 4),
        ("sha1", 8),
        ("sha2", 12),
        ("crc32", 16),
        ("atomics", 20),
        ("asimdrdm", 28),
        ("sha3", 32),
        ("sha512", 12),
        ("sm3", 36),
        ("sm4", 40),
        ("asimddp", 44),
        ("asimdfhm", 48),
    ):
        if name == "sha512":
            present = field(isar0, 12) >= 2
        else:
            present = field(isar0, low) >= 1
        if present != (name in names):
            found.append(f"{name} and ID_AA64ISAR0_EL1 differ")

    prctl = snapshot["prctl"]
    vl = prctl["PR_SVE_GET_VL"] & 0xFFFF
    for entry in prctl["PR_SVE_SET_VL"]:
        request = entry["request"]
        valid = request % 16 == 0 and 16 <= request <= 8192
        if (entry["result"] >= 0) != valid or (entry["result"] < 0 and entry["errno"] != 22):
            found.append(
                f"PR_SVE_SET_VL {request} is not accepted exactly when the length is valid"
            )
        elif entry["result"] >= 0 and entry["result"] & 0xFFFF != vl:
            found.append(f"PR_SVE_SET_VL {request} gives a length other than the host's")
    for frame in snapshot["signal_frames"]:
        for record in frame["records"]:
            if record["magic"] == "0x53564501":
                registers = "registers=present" in record["detail"]
                if record["size"] != sve_record_size(vl, registers):
                    found.append("an SVE signal record has the wrong size")
    live = snapshot["ptrace"]["NT_ARM_SVE_live"]
    header = live["header"]
    if header["vl"] != vl or header["max_vl"] != vl:
        found.append("the NT_ARM_SVE vector length differs from prctl's")
    if not re.search(r"z_match=1 p_match=1 ffr_match=1", live["layout"]):
        found.append("NT_ARM_SVE does not return the registers it was given")
    written = snapshot["ptrace"]["NT_ARM_SVE_write"]
    if not all(written["child_saw_the_written_state"].values()):
        found.append("NT_ARM_SVE_SETREGSET state did not reach the program")
    found += inheritance_problems(snapshot, vl)
    found += signal_return_problems(snapshot)
    found += refusal_problems(snapshot, vl)
    control = snapshot["fp_control"]
    if control["fpcr_after_write_all_ones"] != control["fpcr_bits_that_hold_alone"]:
        found.append("the FPCR bits that hold differ")
    return found
