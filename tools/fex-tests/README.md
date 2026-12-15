# FEX instruction conformance corpus

The x86 gadget conformance campaign consumes the handwritten x86-64 and i386
assembly tests from the pinned `x86-conformance` dependency, for which FEX is
a test input only. The macOS dependency prefix builds FEXCore from the same
row for the x86-64 JIT; see
[`dependencies/README.md`](../../dependencies/README.md).

Prepare the exact upstream source on a case-sensitive file system (the pinned K
semantics source tracks files whose names differ only by case, and
`prepare.sh` refuses a case-insensitive root):

```sh
dependencies/prepare.sh --product x86-conformance \
  --root "$CASE_SENSITIVE_DEPENDENCY_ROOT"
```

Then materialize a corpus and run it through the test-only gadgets adapter
(`tools/fex-tests/build-nasm.sh` builds the pinned NASM producer when none is
available, and `UML_FEX_NASM` names it off `PATH`):

```sh
python3 tools/fex-tests/build-asm-corpus.py \
  "$CASE_SENSITIVE_DEPENDENCY_ROOT/fex" OUTPUT_DIRECTORY --mode x86-64   # or i386
cmake --build BUILD_DIRECTORY --target uml_x86_64_fex_asm_runner
python3 tools/fex-tests/run-asm-corpus.py \
  BUILD_DIRECTORY/bin/uml_x86_64_fex_asm_runner OUTPUT_DIRECTORY REPORT.json
```

The output is disposable build data; `export-asm-source.py` reduces a prepared
checkout to a content-verified export when it must cross a machine boundary.
The producer rejects a dirty or unpinned FEX checkout, so a prepared source
carrying a maintained patch series yields the pinned corpus. The
`x86-64-fex-asm-campaign-runner` tooling test keeps the runner's output format
and the campaign in step.

The campaign executes every selected binary. The raw pass rate excludes
only tests disabled upstream. The mode and filter select programs for
execution. Host feature annotations describe what each program exercises.
The policy pass rate also sets aside upstream's `Known_Failures_host`
and the native Intel evidence in [contradicted-expectations.tsv](contradicted-expectations.tsv).

[guest-contract-expectations.tsv](guest-contract-expectations.tsv) records
programs for unadvertised guest extensions or unsupported x87 pointer state.
A row applies only when the runner observes the recorded failure at the
recorded address and opcode after the same number of retired instructions.
Register mismatches must also match the recorded diagnostic. A different
failure stays in the policy pass rate.

The engines emulate x87 at full 80-bit precision, so the campaign removes
FEX's reduced-precision request from the configuration it hands the runner.
