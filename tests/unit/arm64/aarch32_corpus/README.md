# AArch32 instruction corpus

`a32_instruction_corpus.pack` is the build-generated, self-contained input of
the `arm64-aarch32-corpus` CTest for the Armv8-A AArch32 EL0 profile
([`../../../../docs/a32-instruction-coverage.md`](../../../../docs/a32-instruction-coverage.md)).
CMake's `uml_arm64_aarch32_corpus` target generates the pack from `source/` and
verifies `provenance.json`
([source contract](../../../../tools/instruction-corpus/README.md)). The pack
is never committed.

Engine lanes run each case on a virtual CPU whose 64-bit register slots hold
dirty upper halves (as after 64-bit code): a fault address wider than 32 bits,
or a register slot left with its upper half set, fails the case.

## A case

A program of A32 words or Thumb halfwords runs in the memory map of
[`a32_oracle.cpp`](../../../../tools/arm64-tests/a32_oracle.cpp), starting from
a state recipe in `source/states.jsonl` and recording the final register/memory
delta or fault. [`tools/instruction-corpus/aarch32.py`](../../../../tools/instruction-corpus/aarch32.py)
owns the JSONL case schema (`CASE_KEYS`) and binary pack layout.

## Oracles and suites

Each `source/<suite>-<oracle>.jsonl` holds one suite observed by one oracle:

- `qemu`: `qemu-arm -cpu max` on the build host, run twice and required to agree.
- `profile`: profile-defined event, no oracle run.
- `pi4` / `pi5`: native execution on Raspberry Pi 4 (Cortex-A72) or 5 (Cortex-A76),
  run twice.

The planner modules `tools/arm64-tests/a32_corpus_*.py` define the suites.
`unaligned`, `positions-unaligned`, `fpscr-reserved`, `conditional`,
`measured` and `executes` are hardware-only (`pi4` records); the producer
refuses to record them under `qemu`.

Store-exclusive cases may suffer spurious reservation loss on host exclusives,
so engine lanes retry only an exact reservation-loss difference (or whole extra
iterations of an `exclusive-retry` loop), up to 16 attempts.

Oracle contracts:

- Only signal number, fault address, final registers and changed memory are
  golden (`si_code` differs between qemu and Linux).
- Misaligned multi-word accesses (`LDM`, `STM`, `LDRD`, `STRD`, `PUSH`, `POP`)
  fault with `SIGBUS` at their first address (no alignment fixup).
- `FPSCR` exception trap enables read as zero and ignore writes; `FZ16` holds
  where `FEAT_FP16` is present.
- `CNTFRQ` and `CNTVCT` depend on the host and are excluded from the corpus.

## Hardware cross-check

`a32-corpus.py compare` cross-checks `qemu` records against hardware
observations, allowing only features absent from the hardware (`--absent`) and
differences recorded in [`known-differences.tsv`](known-differences.tsv)
(where the corpus keeps `qemu-arm`'s profile answer).

## Regeneration

```sh
python3 tools/arm64-tests/a32-corpus.py observe --archive ISA_AArch32_xml_A_profile-2026-06.tar.gz \
  --suite alu --host HOST --runner 'qemu-arm -cpu max'
python3 tools/arm64-tests/a32-corpus.py finish
```

Omit `--runner` to observe natively on an AArch32-capable aarch64 Linux host.
`a32-corpus.py check --archive ...` (the opt-in `arm64-a32-corpus-plan-freshness`
test) verifies every source table matches the planner's order; commit the source
tables and metadata (`provenance.json`, `manifest.tsv`, `coverage.tsv`,
`excluded.tsv`), never the pack. `a32-corpus.py` documents all subcommands.
