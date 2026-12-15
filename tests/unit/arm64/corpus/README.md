# A64 instruction unit corpus

`a64_instruction_corpus.pack` is the build-generated, self-contained input of
the `arm64-instruction-corpus` CTest (4 KiB guest page profile only).
[`../instruction_corpus_runner.cpp`](../instruction_corpus_runner.cpp) runs
every case through the gadget engine and, where host features match or the case
is an invalid encoding, through the JIT. Cases requiring `FEAT_LSE2`, `FEAT_AFP`,
or `FEAT_RPRES` run only where supported.

The pack is never committed: `uml_arm64_instruction_corpus` generates it from
`source/` and verifies its accepted hash
([source contract](../../../../tools/instruction-corpus/README.md)). Expected
results come only from architecture derivation or native hardware observation,
never from an engine.

```sh
ctest --test-dir .build/presets/macos-unit -R '^arm64-instruction-corpus$' \
  --output-on-failure
```

Start `uml_arm64_instruction_corpus_tests` without arguments for its filter and
lane options (including `--engine jit-v2` in diagnostics builds).
[`docs/testing.md`](../../../../docs/testing.md#cpu-instruction-tests) lists
the CTests gating the special records.

`arm64-opcode-outcome-equivalence` steps witnesses from every allocation
and decode partition through the JIT and gadget engines, with both TBI
settings and every native SME mode. An undecoded word must leave an illegal
exit with unchanged state and zero retirement.

## A case

Each case runs a guest program at `0x4f000000` with initial architectural state
and data regions, checking terminal event, retired count, fault details,
architectural state, changed data bytes, and an unmodified code page. Initial
vectors are deferred on entry (matching runtime context switches). Cases whose
architecture permits several outcomes use a named validator relation in
`instruction_corpus_runner.cpp` (`relation_for`).

Store-exclusive cases may fail spuriously on host exclusives; the runner retries
only an exact reservation-loss difference for the proven 4-word
`LDXR/LDXP; STXR/STXP; CLREX; SVC` shape (up to 16 attempts;
`arm64_exclusive_retry.hpp` owns the rule). Every other program runs once.
The runner steps a reservation slot past nearby synthetic monitor versions
at lane entry to keep pack expectations independent of host page placement.

[`build-unit-corpus.py`](../../../../tools/arm64-tests/build-unit-corpus.py)
(`encode_pack`, `STATE_FIELDS`, `OPTION_NAMES`, `EVENTS`) and
`instruction_corpus_runner.cpp` own the binary pack format (`UMLA64C\0` v2) and
the reserved/retired slots (16 KiB profile bit 0, retired option bits, retired
field IDs). Records with non-zero `svl` carry SME state and run only where the
virtual CPU implements `FEAT_SME` at that streaming vector length.

## Regeneration and new cases

The base producer exporter (`tools/arm64-tests/export-unit-corpus.py`) and
interpreter lane live only in the `producer_commit` named in `provenance.json`
(ordinary build materialization does not need it). To add a producer case,
export from that commit with `forced-cases.tsv`, dump with
`build-unit-corpus.py --export-16k ... --export-4k ... --text corpus.jsonl`,
then apply the maintained post-processing scripts under `tools/arm64-tests/`.
Each later step reads the previous step's dump, replaces its own records, and
appends them, so the steps run in this order, followed by one `--repack` and
`--check`:

1. `lse2-alignment-corpus.py`
2. `absent-feature-corpus.py`
3. `pauth-disabled-corpus.py`
4. `sme-native-corpus.py`
5. `floating-trap-native-corpus.py`
6. `sm0-vl-corpus.py`
7. `tbi-memory-corpus.py`
8. `bc-cond-corpus.py`
9. `retire-16k-corpus.py` (skip when repacking an already-retired dump)
10. `lowered-words-corpus.py`
11. `fp-environment-corpus.py`
12. `invalid-encoding-corpus.py` (always last)

The other record scripts (`indirect-polymorphic-corpus.py`,
`control-target-corpus.py`, `ordered-inline-corpus.py`,
`exclusive-mismatch-corpus.py`, `exclusive-lifetime-corpus.py`) run on a dump
of the accepted pack.

Each script's docstring owns its usage, authored records, and provenance keys.
The hardware-observed steps (`sme-native-corpus.py`,
`floating-trap-native-corpus.py`, `fp-environment-corpus.py`) support
`--carry PACK` when requests are unchanged; otherwise regenerate twice from
clean directories on the required hardware and require identical responses.

`build-unit-corpus.py --check` verifies metadata, canonical encoding, inventory
coverage, and [`../a64_instruction_evidence_bindings.tsv`](../a64_instruction_evidence_bindings.tsv).
Promote an accepted pack with `tools/instruction-corpus/source.py --kind arm64
--import-pack ...` and commit the source tables, metadata, and `forced-cases.tsv`
together.

## Streaming integer destinations

The native v2 CTest covers the streaming data rows with a frame-backed
integer destination. The native corpus producer derives these cases from
the SME encoding table and exercises empty and full predicates. Its
`arm64-sme-native/gpr-rmw` record also checks destructive count sizes and
length adds that use the same register as source and destination.

## Absent-feature cases

The virtual CPU omits `FEAT_MTE`, `FEAT_GCS`, `FEAT_CPA`,
`FEAT_SVE`, and the other extensions listed in
[`absent-feature-corpus.py`](../../../../tools/arm64-tests/absent-feature-corpus.py):
non-hint encodings are UNDEFINED, hint-space encodings are NOPs, and `FPCR.EBF`
is RES0. `FEAT_SME`, `FEAT_AFP`, and `FEAT_RPRES` are two-sided (implemented
where the host/virtual CPU provides them; `without_sme` and `without_afp`
records pin the absent side on every host). Outside streaming mode, every SVE
encoding is UNDEFINED except the project-defined 128-bit `SM = 0` vector-length
family (`sm0-vl-corpus.py`, `darwin/cpu/arm64/detail/sm0_vector_length.hpp`).

No case pins `FPCR.AH` tininess for `FADD`, `FMUL`, `FDIV`, `FSQRT`, `FMADD`, or
vector `FMLA`: on a `FEAT_AFP` host both engines run them natively under the
guest `FPCR`, so a native oracle run on such a host covers them.

## Pointer authentication

Both engines implement FEAT_PAuth with all four address keys disabled.
`pauth-disabled-corpus.py` checks the plain operations, PAC stripping and
PACGA with fixed generic keys. ERETAA and ERETAB remain privileged.

## BC.cond cases

Both engines execute BC.cond as B.cond on every host. The
[`bc-cond-corpus.py`](../../../../tools/arm64-tests/bc-cond-corpus.py)
generator derives the `arm64-bc-cond` record from the architecture's
condition and flag semantics. The absent-feature rewriter drops the
producer's native FEAT_HBC cases. `arm64-instruction-corpus-bc-cond`
verifies the replacement record.

## Invalid-encoding bits

A case's invalid-encoding bit is set when no virtual-CPU configuration decodes
the word as an instruction (unallocated, reserved or CONSTRAINED UNPREDICTABLE
operand, permanently undefined, or permanently absent feature). A clear bit on
an illegal-instruction case means a valid encoding that traps for its exception
level, mode, state, or an optional feature (`FEAT_SME`, `FEAT_AFP`) absent from
this configuration. [`invalid-encoding-corpus.py`](../../../../tools/arm64-tests/invalid-encoding-corpus.py)
and [`invalid_encoding.py`](../../../../tools/arm64-tests/invalid_encoding.py)
own the bit; `arm64-instruction-corpus-invalid-encoding` (and its opt-in `-llvm`
sibling) gate it.
