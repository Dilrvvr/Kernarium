#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Re-derive the A64 instruction corpus's FP-environment cases.

tools/arm64-tests/fp-environment-corpus.py authors the arm64-fp-environment
records and has the host decide their outcomes. This test re-derives
everything but the outcomes from the current script, so a pack can only hold
the records of the request the script writes now:

- provenance.json names the script's request;
- the records are the script's groups, in the 4 KiB profile, without harness
  options, and each case is the script's case in order: its name, its
  five-word program, native requirement and initial state;
- every case completes at its SVC after five instructions, and the status
  its own MRS read of FPSR (x28) is the FPSR the case ends with;
- the cases of the users group show the environment: some set the saturation
  flag, some raise another cumulative flag, and none of the free group
  changes FPSR; and
- a word of the free group, run again under FPCR.AH, NEP and FIZ on a
  FEAT_AFP host, ends in the state it ends in without them.

build-unit-corpus.py --check already refuses a pack whose recorded script
hash is stale.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import importlib.util
import json
import pathlib
import sys

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
GENERATOR = REPOSITORY / "tools" / "arm64-tests" / "fp-environment-corpus.py"

QC = 1 << 27
CUMULATIVE = 0x9F
# The free group's FPCR, and the same with the FEAT_AFP controls set.
FREE_CONTROLS = ", FPCR RZ FZ DN, "
AFP_CONTROLS = ", FPCR RZ FZ DN AH NEP FIZ, "


def load_generator():
    spec = importlib.util.spec_from_file_location("fp_environment_corpus", GENERATOR)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def check_outcome(env, name: str, case: dict) -> int:
    """Checks a case's outcome form; returns the FPSR it ends with."""
    expected = case["expected"]
    code = env.corpus.CODE_BASE
    if case["event"] != "system-call" or case["retired"] != 5 or "syndrome" in case:
        raise SystemExit(f"{name}: does not complete at its SVC")
    if int(expected["pc"], 16) != code + 4 * 5:
        raise SystemExit(f"{name}: the PC is not after the SVC")
    fpsr = int(expected.get("fpsr", "0"), 16)
    if int(expected["x28"], 16) != fpsr:
        raise SystemExit(f"{name}: the status its MRS read is not the FPSR the case ends with")
    return fpsr


def check(env, lines: list[str], meta: dict) -> str:
    request = env.request_bytes()
    if (
        meta.get("request_sha256") != hashlib.sha256(request).hexdigest()
        or meta.get("script") != env.SITE
    ):
        raise SystemExit("the pack's FP-environment records answer another request")
    items = list(env.drafts())
    if "afp" in meta:
        if meta["afp"].get("request_sha256") != hashlib.sha256(env.afp_request_bytes()).hexdigest():
            raise SystemExit("the pack's FEAT_AFP FP-environment records answer another request")
        items += env.afp_host_drafts()
    by_group: dict[str, list] = {}
    for draft in items:
        by_group.setdefault(draft.group, []).append(draft)
    records = [json.loads(line) for line in lines]
    chosen = [record for record in records if record.get("producer") == env.PRODUCER]
    names = [f"{env.PRODUCER}/{group}" for group in env.GROUPS if group in by_group]
    if [record["record"] for record in chosen] != names:
        raise SystemExit("the FP-environment records are not the script's groups")
    total = 0
    saturated = raised = paired = 0
    free_expected: dict[str, dict] = {}
    for record in chosen:
        group = record["record"].split("/", 1)[1]
        if (record["site"], record["profiles"], record["options"]) != (
            env.SITE,
            ["4k"],
            [],
        ) or "svl" in record:
            raise SystemExit(f"{record['record']}: not the script's record")
        expected = by_group[group]
        if len(record["cases"]) != len(expected):
            raise SystemExit(
                f"{record['record']}: {len(record['cases'])} "
                f"cases, the script writes {len(expected)}"
            )
        for draft, case in zip(expected, record["cases"]):
            program = record["programs"][case["program"]]
            words = tuple(int(word, 16) for _offset, word in program["words"])
            if words != draft.words() or program["entry"]:
                raise SystemExit(f"{draft.name}: not the script's program")
            skeleton = env.case_skeleton(draft, case["program"])
            if {key: case.get(key) for key in skeleton} != skeleton:
                raise SystemExit(f"{draft.name}: not the script's case")
            fpsr = check_outcome(env, draft.name, case)
            if group == "free" and fpsr:
                raise SystemExit(f"{draft.name}: a word of the free group changed FPSR")
            if group == "users":
                saturated += bool(fpsr & QC)
                raised += bool(fpsr & CUMULATIVE)
            elif group == "free":
                free_expected[draft.name] = case["expected"]
            elif AFP_CONTROLS in draft.name:
                twin = draft.name.replace(AFP_CONTROLS, FREE_CONTROLS)
                if twin in free_expected:
                    if free_expected[twin] != case["expected"]:
                        raise SystemExit(
                            f"{draft.name}: FPCR.AH, NEP or FIZ changes a word of the free group"
                        )
                    paired += 1
            total += 1
    if not saturated or not raised:
        raise SystemExit(
            "the users group never sets FPSR.QC or a "
            "cumulative flag, so it does not show the "
            "environment"
        )
    if ("afp" in meta) != bool(paired):
        raise SystemExit("the FEAT_AFP free-group cases are not paired with the free group's")
    return (
        f"FP-environment records: {total} cases in {len(chosen)} "
        f"records re-derived from {env.SITE}; {saturated} set FPSR.QC, "
        f"{raised} raise a cumulative flag and {paired} free-group words "
        "agree under FPCR.AH, NEP and FIZ"
    )


def main() -> int:
    env = load_generator()
    builder = env.corpus
    pack = pathlib.Path(sys.argv[1])
    corpus, tokens = builder.decode_pack(pack.read_bytes())
    lines = [line for line in builder.dump_corpus(corpus, tokens) if '"cases"' in line]
    meta = corpus.meta.get("fp_environment")
    if meta is None:
        raise SystemExit("the pack holds no FP-environment records")
    print(check(env, lines, meta))
    return 0


if __name__ == "__main__":
    sys.exit(main())
