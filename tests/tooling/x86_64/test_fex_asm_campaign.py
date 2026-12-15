#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the FEX campaign tool over the real gadget runner on a tiny corpus.

The campaign reads the runner's result line, so this runs the runner the
campaign documents, on generated FEX-format inputs, and requires every
terminal state to reach the report as the runner stated it. It also holds
the campaign to its policy: tests upstream's Known_Failures_host names, and
tests the project's record of contradicted expectations names, run and keep
their results but leave the policy's pass rate, and a record row that names
no test fails the campaign.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import hashlib
import importlib.util
import json
import pathlib
import struct
import subprocess
import sys
import tempfile

# FEX's configuration record: four u64 and three u32 header fields (the
# execution mode is the second u32), then offset/count pairs for memory
# regions, registers, memory data and the environment.
CONFIG_HEADER_SIZE = 76
CONFIG_MODE = 36
CONFIG_REGISTERS = 52
CONFIG_ENVIRONMENT = 68
LONG_MODE = 1
# Register keys are one bit each: bit 0 is RIP, bits 1-16 the GPRs from RAX.
RAX_KEY = 1 << 1

MOV_EAX_42_HLT = bytes.fromhex("b82a000000f4")
UD2 = bytes.fromhex("0f0b")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"test_fex_asm_campaign.py: {message}")


def config_expecting_rax(value: int, environment: tuple[tuple[bytes, bytes], ...] = ()) -> bytes:
    record = bytearray(CONFIG_HEADER_SIZE)
    struct.pack_into("<I", record, CONFIG_MODE, LONG_MODE)
    struct.pack_into("<II", record, CONFIG_REGISTERS, len(record), 1)
    record += struct.pack("<IQQ", 1, RAX_KEY, value)
    struct.pack_into("<II", record, CONFIG_ENVIRONMENT, len(record), len(environment))
    for key, setting in environment:
        record += key + b"\0" + setting + b"\0"
    return bytes(record)


def write_corpus(
    root: pathlib.Path,
    cases: dict[str, tuple[bytes, bytes]],
    known_failures: frozenset[str],
) -> None:
    tests = []
    for name, (binary, config) in cases.items():
        binary_path = root / "tests" / f"{name}.asm.bin"
        config_path = root / "tests" / f"{name}.asm.config.bin"
        binary_path.parent.mkdir(parents=True, exist_ok=True)
        binary_path.write_bytes(binary)
        config_path.write_bytes(config)
        tests.append(
            {
                "test": f"Test_{name}.asm",
                "source": f"{name}.asm",
                "binary": str(binary_path.relative_to(root)),
                "binary_sha256": hashlib.sha256(binary).hexdigest(),
                "config": str(config_path.relative_to(root)),
                "config_sha256": hashlib.sha256(config).hexdigest(),
                "disabled_upstream": False,
                "known_failure_host": name in known_failures,
                "host_features": [],
            }
        )
    metadata = {
        "schema": 1,
        "mode": "x86-64",
        "source": "fixture",
        "version": "fixture",
        "commit": "fixture",
        "test_count": len(tests),
        "tests": tests,
    }
    (root / "corpus.json").write_text(json.dumps(metadata))


def load_campaign(path: pathlib.Path):
    specification = importlib.util.spec_from_file_location("run_asm_corpus", path)
    require(specification is not None and specification.loader is not None, f"cannot load {path}")
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)
    return module


def check_parser(campaign) -> None:
    line = (
        "status=passed\t{test}retired=2\taddress=0x10005\t"
        "opcode=f4\tdetail=reached HLT with expected state\n"
    )
    parsed = campaign.parse_runner_output(line.format(test=""), "/a.bin")
    require(parsed["status"] == "passed", "a line without a test field failed")
    parsed = campaign.parse_runner_output(line.format(test="test=/a.bin\t"), "/a.bin")
    require(parsed["status"] == "passed", f"the runner's test field was rejected: {parsed}")
    parsed = campaign.parse_runner_output(line.format(test="test=/b.bin\t"), "/a.bin")
    require(parsed["status"] == "runner_error", "a result naming another test was accepted")
    parsed = campaign.parse_runner_output(line.format(test="extra=1\t"), "/a.bin")
    require(parsed["status"] == "runner_error", "a result with an unknown field was accepted")


def run_campaign(
    campaign: pathlib.Path,
    runner: pathlib.Path,
    root: pathlib.Path,
    report_path: pathlib.Path,
    record: pathlib.Path,
    *extra: str,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [
            sys.executable,
            "-B",
            str(campaign),
            str(runner),
            str(root),
            str(report_path),
            "--jobs",
            "2",
            "--timeout",
            "30",
            "--contradicted",
            str(record),
            *extra,
        ],
        check=False,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=120,
    )


RECORD_HEADER = "mode\ttest\texpectation\tevidence\n"


def check_contract_classifications(arguments, scratch: pathlib.Path) -> None:
    root = scratch / "contracts"
    policy = scratch / "empty.tsv"
    report = scratch / "contracts.json"
    policy.write_text(RECORD_HEADER)
    write_corpus(
        root,
        {
            "fip": (
                UD2,
                config_expecting_rax(
                    0,
                    (
                        (b"FEX_JITFEATURES", b"enablex87fip"),
                        (b"FEX_X87REDUCEDPRECISION", b"1"),
                    ),
                ),
            ),
            "serialize": (bytes.fromhex("0f01e8"), config_expecting_rax(0)),
            "avx_ne_convert": (bytes.fromhex("c4e27a72c1"), config_expecting_rax(0)),
            "unclassified": (UD2, config_expecting_rax(0)),
        },
        frozenset(),
    )
    metadata_path = root / "corpus.json"
    metadata = json.loads(metadata_path.read_text())
    metadata["tests"][1]["host_features"] = ["SERIALIZE"]
    metadata["tests"][2]["host_features"] = ["AVX_NE_CONVERT"]
    metadata_path.write_text(json.dumps(metadata))
    completed = run_campaign(arguments.campaign, arguments.runner, root, report, policy)
    require(completed.returncode == 1, "classifications changed campaign success")
    result = json.loads(report.read_text())
    expected = [
        {"kind": "requested configuration not supported", "reason": "FEX_JITFEATURES=enablex87fip"},
        {"kind": "feature-model mismatch", "reason": "SERIALIZE"},
        {"kind": "feature-model mismatch", "reason": "AVX_NE_CONVERT"},
        None,
    ]
    require(
        [row.get("classification") for row in result["results"]] == expected,
        f"wrong contract classifications: {result['results']}",
    )
    require(
        all(row["status"] == "illegal_instruction" for row in result["results"])
        and result["status_counts"] == {"illegal_instruction": 4}
        and result["policy"]["status_counts"] == result["status_counts"]
        and not result["policy"]["set_aside"],
        "classification changed an execution result or the pass-rate policy",
    )
    require(
        result["classification_counts"]
        == {
            "feature-model mismatch": 2,
            "requested configuration not supported": 1,
        },
        "the classification summary lost a row",
    )
    print(
        "FEX campaign classified unsupported requests and features without changing raw or policy counts"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", required=True, type=pathlib.Path)
    parser.add_argument("--campaign", required=True, type=pathlib.Path)
    arguments = parser.parse_args()

    cases = {
        "pass": (MOV_EAX_42_HLT, config_expecting_rax(42)),
        "mismatch": (MOV_EAX_42_HLT, config_expecting_rax(43)),
        "illegal": (UD2, config_expecting_rax(0)),
        # FEX's expected registers are native full-precision results, so the
        # campaign drops the reduced-precision x87 request the runner refuses.
        "reduced": (
            MOV_EAX_42_HLT,
            config_expecting_rax(
                42,
                ((b"FEX_X87REDUCEDPRECISION", b"1"), (b"OTHER", b"kept")),
            ),
        ),
        # Upstream's Known_Failures_host and the project's record set these
        # aside under the policy; one fails and one matches FEX.
        "known": (MOV_EAX_42_HLT, config_expecting_rax(43)),
        "contradicted": (MOV_EAX_42_HLT, config_expecting_rax(42)),
    }
    expected = {
        "Test_pass.asm": ("passed", "reached HLT with expected state"),
        "Test_mismatch.asm": ("result_mismatch", "RAX expected=0x2b actual=0x2a"),
        "Test_illegal.asm": ("illegal_instruction", "decoder rejected opcode"),
        "Test_reduced.asm": ("passed", "reached HLT with expected state"),
        "Test_known.asm": ("result_mismatch", "RAX expected=0x2b actual=0x2a"),
        "Test_contradicted.asm": ("passed", "reached HLT with expected state"),
    }
    with tempfile.TemporaryDirectory(prefix="fex-campaign-") as scratch:
        root = pathlib.Path(scratch) / "corpus"
        report_path = pathlib.Path(scratch) / "report.json"
        record = pathlib.Path(scratch) / "contradicted.tsv"
        record.write_text(
            "# fixture\n"
            + RECORD_HEADER
            + "x86-64\tTest_contradicted.asm\tFEX expects 42\tthe fixture\n"
            + "i386\tTest_32Bit_elsewhere.asm\tanother mode\tthe fixture\n"
        )
        write_corpus(root, cases, frozenset({"known"}))
        completed = run_campaign(arguments.campaign, arguments.runner, root, report_path, record)
        require(
            completed.returncode == 1,
            f"campaign exited {completed.returncode}: {completed.stdout}{completed.stderr}",
        )
        report = json.loads(report_path.read_text())

        # Under the policy only set-aside tests fail, so the campaign passes.
        filtered_path = pathlib.Path(scratch) / "filtered.json"
        filtered = run_campaign(
            arguments.campaign,
            arguments.runner,
            root,
            filtered_path,
            record,
            "--filter",
            r"^Test_(pass|known|contradicted)\.asm$",
        )
        require(
            filtered.returncode == 0,
            f"policy-only failures failed the campaign: {filtered.stdout}{filtered.stderr}",
        )
        filtered_report = json.loads(filtered_path.read_text())

        stale = pathlib.Path(scratch) / "stale.tsv"
        stale.write_text(RECORD_HEADER + "x86-64\tTest_missing.asm\tgone\tthe fixture\n")
        rejected = run_campaign(
            arguments.campaign, arguments.runner, root, pathlib.Path(scratch) / "stale.json", stale
        )
        require(
            rejected.returncode != 0 and "names no x86-64 test" in rejected.stderr,
            f"a record row naming no test was accepted: {rejected.stderr}",
        )
        check_contract_classifications(arguments, pathlib.Path(scratch))
    require(
        report["applicable_count"] == 6 and report["passed_count"] == 3,
        f"campaign counted {report['passed_count']} of {report['applicable_count']}",
    )
    policy = report["policy"]
    require(
        policy["applicable_count"] == 4 and policy["passed_count"] == 2,
        f"the policy counted {policy['passed_count']} of {policy['applicable_count']}",
    )
    set_aside = {entry["test"]: entry["status"] for entry in policy["set_aside"]}
    require(
        set_aside == {"Test_known.asm": "result_mismatch", "Test_contradicted.asm": "passed"},
        f"the policy set aside {set_aside}",
    )
    require(
        policy["passing_set_aside_count"] == 1,
        "the policy did not count the set-aside test matching FEX",
    )
    filtered_policy = filtered_report["policy"]
    require(
        filtered_report["passed_count"] == 2
        and filtered_report["applicable_count"] == 3
        and filtered_policy["passed_count"] == 1
        and filtered_policy["applicable_count"] == 1,
        f"the filtered campaign counted {filtered_report['passed_count']}"
        f"/{filtered_report['applicable_count']} raw and "
        f"{filtered_policy['passed_count']}/"
        f"{filtered_policy['applicable_count']} under the policy",
    )
    require(
        report["x87_reduced_precision_dropped_count"] == 1,
        "campaign did not count the dropped reduced-precision request",
    )
    results = {result["test"]: result for result in report["results"]}
    for test, (status, detail) in expected.items():
        result = results[test]
        require(
            (result["status"], result["detail"]) == (status, detail),
            f"{test}: {result['status']} ({result['detail']}), expected {status} ({detail})",
        )
    check_parser(load_campaign(arguments.campaign))
    print(
        "FEX campaign reported the runner's pass, mismatch, illegal and "
        "full-precision results, raw and under the policy"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
