# Native oracle archives

What an arm64 Linux host with SVE2 (a Neoverse V2, vector length 16 bytes)
did with cases the Apple hosts cannot run. The virtual CPU has no
non-streaming SVE, SM3, SM4, limited-ordering or random number registers, and
neither Mac executes them, so these archives are the only observed results
for those instructions. Each is an observation, not an expectation of any
engine: the engines treat these encodings as undefined and advertise none of
the features.

| Directory | Holds | Generator |
|---|---|---|
| `sve-vl16` | The SVE rows of the encoding table at a vector length of 16 bytes, outside streaming mode, with the full output state (see [Coverage](#coverage)) | [`sve-native-corpus.py`](../../../../tools/arm64-tests/sve-native-corpus.py) |
| `a64-cloud` | SM3, SM4, LDLAR and STLLR cases and the RNDR and RNDRRS reads | [`a64-cloud-corpus.py`](../../../../tools/arm64-tests/a64-cloud-corpus.py) |
| `a64-differential` | Seeded register-only data-processing cases (integer, scalar floating point, Advanced SIMD, crypto, dot products), the response and the engine comparison | [`a64-differential-corpus.py`](../../../../tools/arm64-tests/a64-differential-corpus.py) |
| `sm0-vl16` | The SM = 0 family: the word cases (CNT, INC, DEC, RDVL, ADDVL, ADDPL) and the Z and P spill scenarios of the A64 corpus, each checked against the corpus's pseudocode expectation | [`sm0-native-corpus.py`](../../../../tools/arm64-tests/sm0-native-corpus.py) |
| `corpus-replay` | The A64 corpus cases the host can run, the response and every difference from the corpus's expectation with the rule that explains it | [`native-corpus-replay.py`](../../../../tools/arm64-tests/native-corpus-replay.py) |
| `kernel-visible` | What the kernel shows a program: `/proc/cpuinfo`, the auxiliary vector, ID registers, FPCR and FPSR bits, `prctl` vector-length controls and their inheritance across fork and exec, signal frames, what a signal return does with an edited frame, and ptrace regsets with the requests the kernel refuses | [`linux_cpu_snapshot.cpp`](../../../../tools/arm64-tests/linux_cpu_snapshot.cpp), [`native_snapshot.py`](../../../../tools/arm64-tests/native_snapshot.py) |

## Coverage

`sve-vl16` runs each SVE row with edge and random inputs at each element
size, predicate profiles per element size, the FPCR modes of a
floating-point row and, for a row that accesses memory, aligned, misaligned,
page-crossing, unmapped and read-only shapes. First-fault loads run with
part-way faults from several initial FFR values, gathers and scatters with
32-bit and 64-bit offsets, negative and out-of-range lanes, the immediate
forms and partial predicates over index vectors that stay in range. The
generator's docstring lists the inputs. Limits that remain:

- a vector length of 16 bytes only, and no streaming mode or ZA state;
- the prefetch rows that take a 32-bit offset execute but have no
  architectural effect to observe;
- what a faulting access leaves in Z, P, FFR and in memory it partly wrote is
  implementation behaviour, not architecture: the archive records the host's
  bytes, and no engine is required to reproduce them;
- the elements of a first-fault or non-fault load whose first-fault bit was
  cleared are architecturally UNKNOWN: the archive records what the host left
  there.

`kernel-visible` is one kernel's account, Linux 6.12 on the host that took it.
Which `prctl` arguments, ptrace buffer sizes and signal-frame edits the kernel
refuses or takes is that version's ABI behaviour, not an architectural rule,
and another kernel may differ; the ID registers and capability bits are the
kernel's sanitized view of the hardware.

`a64-cloud` keeps RNDR and RNDRRS as observed: the destination register
differs on every read and a read may fail (zero and NZCV 0100), so a consumer
compares such a case by that relation, never by the raw value.

`a64-differential` runs the witness encoding of each allocation in
`tests/unit/arm64/a64_instruction_allocations.tsv`, so a form with several
encodings runs one of them: a base form whose allocation has a clear `sf` bit
has no 64-bit case, and a floating-point form has the scalar or the vector
encoding of its allocation only. FPCR.AHP and FPCR.FZ16 are never set. Memory,
control flow, system, CSSC, MOPS, HBC, PAuth and SME instructions,
PSTATE.DIT, floating-point traps, FEAT_AFP, FEAT_RPRES and multi-instruction
sequences are outside it. The only differences from the engines are the words
with a wrong should-be-zero or should-be-one field, which the host executes
and the engines refuse (the architecture leaves the choice open).
`a64-differential-corpus.py pack` turns the archive into a corpus pack that
`uml_arm64_instruction_corpus_tests` runs through the gadget and JIT lanes,
and `compare` classifies that run into `differences.tsv.xz`.

`corpus-replay` skips what the host cannot or need not run: SME state, cases
with a validator or an event the oracle cannot observe, features the host
lacks, programs outside the replay page, allocation tags, regions the host
cannot map, and system instructions beyond hints, barriers, cache
maintenance and accesses to NZCV, FPCR and FPSR (MSR immediate, CFINV, AXFLAG
and XAFLAG among them). Its comparison covers the event, the fault address,
X, V, NZCV, FPCR, FPSR and memory; it does not compare the pc, the retired
count, the access kind, the syndrome, DIT, TLS or exclusive-monitor state.
Each rule that explains a difference names the events and fields it was
written for. A case whose two runs differ (a store-exclusive, whose monitor
the hardware can lose at any time) is listed in the manifest.

The host agrees with the SM = 0 expectation on every case but the stores of P
with a nonzero predicate: the virtual CPU stores zeros, the host the
predicate. The cases with ZA enabled cannot run on the host.

## Verification

An archive's response holds only what the host changed, so it decodes only
against the request it answered. A request is a pure function of its generator
and the inputs below, and every capture ran twice with identical results,
apart from the random reads and the one store-exclusive that the manifests name.

- `sve-vl16`, `a64-cloud` and `a64-differential` keep the inputs their
  generator reads (the encoding table, the instruction inventory and
  allocations, the feature table of `host_capabilities.hpp`) as compressed
  copies in [`inputs`](inputs), named by digest and listed in the manifest. `check` regenerates the request from those copies, so
  a later change to a live file leaves the archive readable, while a change to
  a generator that changes its request fails the check.
- `sm0-vl16` and `corpus-replay` keep their request (`request.xz`). The replay
  check decodes the response against it and recounts its differences table;
  with `--pack` it also requires the pack the archive was captured from,
  rebuilds the request and reclassifies every case with the current rules.
- `check` recomputes each manifest's digests, sizes, host, run count and
  summary from the response.

[`sve_native_oracle.cpp`](../../../../tools/arm64-tests/sve_native_oracle.cpp)
runs a request on a Linux host and
[`sve_native_wire.py`](../../../../tools/arm64-tests/sve_native_wire.py) owns
the request and response formats. `arm64-native-oracle-archives`
([`test_native_oracle_archives.py`](../../../tooling/arm64/test_native_oracle_archives.py))
checks the formats, runs every archive's `check` (the replay one against the
pack it makes from the corpus source) and breaks each part to see it refused.
