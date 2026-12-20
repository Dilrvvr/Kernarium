# x86-64 instruction unit corpus

`x86_64_v3.pack` is the build-generated, self-contained input for
`x86-64-instruction-corpus` (from pinned K x86-64 semantics tests, handwritten
FEX assembly programs, and `cases/`). `uml_x86_64_instruction_corpus` generates
it from `source/` with Python's standard library only and verifies its accepted
hash; the pack is never committed. The
[source contract](../../../../tools/instruction-corpus/README.md) owns the
table format.

The same pack runs through the x86-64 JIT on macOS
(`x86-64-jit-instruction-corpus`, `x86-64-jit-code-buffer-growth`,
`x86-64-jit-emitted-registers`) against `../jit_corpus_exclusions.tsv`, and
through the tiered engine (`x86-64-tier-switch-corpus`) against
`../tier_switch_exclusions.tsv`.

## Profile and exactness

- The profile is portable x86-64-v3 userspace plus AES, VAES, PCLMUL, XSAVE,
  FSGSBASE, ADX and AVX-VNNI. `excluded.tsv` records every omitted, rejected,
  invalid, or duplicate producer input; an included illegal instruction is
  always a test failure.
- The VAES, VPCLMULQDQ and RDTSCP cases exercise those instructions with
  their CPUID bits clear in the default guest model.
- `manifest.tsv`, `coverage.tsv`, `provenance.json`, and upstream licence
  notices stay beside `source/`.
- FEX and native-Intel records are bit-exact. K-only NaN payload/sign choices
  are compared by IEEE NaN class only for classified floating-point programs
  where Intel permits several quiet NaNs; disputed K `RCP`/`RSQRT` quotients
  are replaced with native values (`build-unit-corpus.py` owns the lists).
- x87 is emulated only at full 80-bit precision; the producer drops FEX's
  `FEX_X87REDUCEDPRECISION` request and the runner rejects any case carrying it.

## Repository cases

x86 instruction correctness cases that neither upstream covers belong in
`cases/`, not in new focused tests (keep focused tests only when needing an
engine hook unavailable to a guest program). Each case is a GNU-syntax `.s`
file linked at `0x10000`, containing a final `HLT`, with one
`/* CONFIG ... */` block holding FEX `MemoryRegions` and `RegData`. A case
that should stop earlier on an unmapped read declares the first inaccessible
byte with `ReadFault` and the faulting `RIP` in `RegData`. The oracle checks
the hardware access kind, address and saved registers. Both engines also
check that the reported access is a read. For a case that compares
per-CPU values, `"PinCPU": true` binds its native oracle child to one CPU
in the allowed affinity mask. Put trailing inline data after
`uml_corpus_text_end:` so it remains in the binary without claiming
instruction coverage. Cases start from zeroed registers
with IF set, rely only on their code and declared regions, and may make only
`time(NULL)` (`RAX=201`, `RDI=0`; leave `RAX` undeclared).

A repository case is accepted only when a native Intel run matches its declared
values. Run one case with
`uml_x86_64_fex_asm_runner --repository BINARY CONFIG`.

## Cases that need a signal handler

A case that needs what Linux reports for a fault, such as a page fault's
address and error code, cannot end at `HLT`. The
[x86-64 exception probe](../../../integration/x86_64/run_guest_x86_64_exceptions.py)
runs those as guest programs with their own handler. A locked read-modify-write
whose operand runs off its page reports a write at the first page it cannot
write: the next page's first byte when the first page is writable, the
operand's own first byte when it is not, whether the page is absent or
read-only; the `x86-64-retirement` rows hold each engine to the same report.

## Regeneration

Prepare the pinned `x86-conformance` inputs on a case-sensitive root
(`dependencies/prepare.sh --product x86-conformance --root "$ROOT"`), build the
FEX x86-64 corpus with `tools/fex-tests/build-asm-corpus.py`, emit requests
with `tools/x86-tests/build-unit-corpus.py --native-request ...
--repository-request ...`, and run
[`native-k-trace.cpp`](../../../../tools/x86-tests/native-k-trace.cpp) on an
Intel Linux host (a new or edited repository case needs only a fresh repository
response). Complete the pack with:

```sh
python3 -B tools/x86-tests/build-unit-corpus.py \
  --k-source "$ROOT/x86-k-semantics" \
  --fex-corpus .build/fex-tests/corpus-x86-64 \
  --native-response .build/x86-tests/native-k-response.bin \
  --repository-response .build/x86-tests/repository-response.bin
```

Add `--check` for a byte-for-byte freshness check. Promote accepted output with
`tools/instruction-corpus/source.py --kind x86 --import-pack ...`, committing
the source tables and metadata rather than the pack.
