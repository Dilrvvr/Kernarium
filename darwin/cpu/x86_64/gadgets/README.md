# x86-64 gadget engine

The engine runs x86-64 userspace (long64 and compat32) as data-only streams of
pointers to handwritten arm64 gadgets. It is the x86-64 product's default
engine and the only engine on other products that run x86 code; the design
credit for both gadget engines is [`NOTICE.md`](../../arm64/gadgets/NOTICE.md).

## Ownership

| Path | Role |
| --- | --- |
| `engine.S`, `engine/*.inc` | Handwritten gadgets; `engine/region.inc` assigns group slots. |
| `engine/generate_baked.py`, `engine/fit_slots.py` | Build-time register-baked bank generator and slot-sizing helper. |
| `native_builder.cpp`, `native_baked.hpp`, `native_entry.hpp` | Instruction-to-stream translation. |
| `executor.cpp`, `program.cpp`, `translation_*` | Translation cache, sharing and budget. |
| `native_memory.cpp`, `exception_checks.*`, `x87_math.*` | Software TLB C++ path, checked exception runs and x87 helpers. |
| `guest_sampler.*`, `guest_sampler_core.hpp` | The guest code sampler ([profiling](#profiling)): the executor's hooks, the sampler behind them and its data types. |

The target is `uml_x86_64_gadgets`. Shared x86 state, decoder, CPUID, TLB
entries, code-page registry, split-operand lock, segmentation and SIMD FP model
live in `uml_x86_64_target` (`../`). Streams are data; executable memory
belongs solely to `darwin/cpu/jit_memory/executable_memory.cpp`
([architecture](../../../../docs/architecture.md#cpu-execution-and-scheduling)).

## Engine selection

The gadget engine is the default. On macOS `--execution-engine jit` routes
long64 and compat32 tasks to the [x86-64 JIT](../jit/README.md) per dispatch,
with no cross-engine dependency.

## Region layout

The bank and cold sections use fixed per-group slots in `engine/region.inc`
([architecture](../../../../docs/architecture.md#cpu-execution-and-scheduling)).
Rules for changing the region:

- A group's phase never changes. If a group outgrows its slot, run
  `engine/fit_slots.py --build-dir <tree>` and update the affected slot sizes
  (preserving phases). Append new groups in `engine.S` order at phase 0.
- Private labels use Mach-O's `L` temporary prefix.
- External C++ helpers go through `helper_call` appended to `engine/common.inc`;
  no gadget may keep live values in `x2`-`x17` across a helper call
  (`x86-64-gadget-helper-clobbers`).

## Gadget banks

The ordinary bank handles every decoded shape; the register-baked bank
(`engine/generate_baked.py`, `native_baked.hpp` — enumeration orders must
change together) handles plain forms without `FS` or `GS`, address-size or `LOCK`
overrides, in long mode and in compatibility mode. A task whose `DS`, `ES` or
`SS` is not flat keeps the ordinary bank, one instruction at a time, and
`execute` refuses it.

A 32-bit program's addresses wrap at 4 GiB, whatever 64-bit code left above
bit 31 of a register: ESP, register bit offsets and an access that runs across
4 GiB included. Code that a store running across 4 GiB writes in page 0 is not
seen as changed; Linux maps no page there. A fused entry it can name has a
second entry 16 bytes before it that sums in 32 bits (`compat32_entry` in
`engine/common.inc`), and its indexed addresses, `PUSH` and `POP` have entries
of their own; the 16-bit stack forms it shares with long mode have twins in
`engine/narrow_address.inc`.

## Stream and block contracts

- Faulting/trapping gadgets carry a 10-bit block-relative offset (`instruction_rip`
  in `engine/common.inc`), bounding block byte length to 1024 bytes.
- Blocks chain across conditional branches up to an unconditional transfer or
  the 64-instruction fetch window via data-only `BlockLink` pairs (`program.hpp`).
- Dispatch budgets are block-granular except single-step and `POPF`/`IRET`
  setting `TF`, which replay exact steps from saved source bytes. Repeated
  string instructions retire once and yield periodically
  (`UML_X86_64_STRING_REPEAT_BUDGET`); `RF` is cleared on entry and set by the
  runtime on fault exits.
- Assembly and C++ materializers must agree on `DeferredFlagOperation` and
  `CpuState::carry_slot`.

## Guest-visible model

- Both x86-64 engines advertise LAHF/SAHF in long mode, XSAVEOPT, PREFETCHW
  and PREFETCHWT1 through the shared [CPUID table](../cpuid_features.hpp).
  Linux reports PREFETCHW as `3dnowprefetch` and has no flag name for
  PREFETCHWT1. VAES, VPCLMULQDQ and RDTSCP execute without their CPUID
  bits set. RDTSCP still raises `#GP` when guest timestamp reads are disabled.
  RDTSC and RDTSCP read the host counter scaled to at least 1 GHz. Each read
  exceeds the last one made through the same state, so reads that share a tick
  run ahead of the counter by one unit each: the JIT keeps the last value in
  the live JIT frame (one per vCPU, address space, execution mode and
  floating-point mode), the gadget engine in the vCPU's `CpuState`.
- System instructions match CPL 3 on Linux with UMIP (privileged forms raise
  `#GP` before memory access; `RDPID`/`RDTSCP` report CPU 0, node 0).
  `CMPXCHG16B` raises `#GP(0)` when unaligned.
- Segmentation is shared in [`segments.hpp`](../segments.hpp): 16-bit segments
  are refused; compat32 checks `FS`/`GS` limits and steps non-flat `ES`/`SS`/`DS`
  singly.
- Faulting stores leave registers, flags and x87/MXCSR state unchanged (except
  prior iterations of a repeated string instruction).
- The engine requires host `FEAT_LSE2`. Cross-granule/page locked operands use
  `../split_operand_lock.hpp`; a failed split `CMPXCHG` checks write
  permissions without writing back. A split locked operand checks write
  access in operand order before it reads, so it reports every fault as a
  write, at the first page it cannot write.
- Every gadget touching guest memory exits through `dmb ish` for TSO
  (`x86_marks_guest_memory` in `engine/common.inc` is textual, so any new
  memory path must mark itself).
- A TLB miss does not preserve host vector registers, so gadgets never hold
  guest values in them across translation (`x86-64-instruction-corpus-clobbered-calls`).
- Software TLB layout and stack fast-path rules live in `../software_tlb.hpp`
  and `engine/common.inc` (`stack_fast`; `x22` holds the TLB base,
  `x86-64-gadget-tlb-register`).

## Floating-point environment

Entry maps `MXCSR` rounding onto `FPCR`, and leave restores round-to-nearest.
SSE/AVX/FMA match x86 NaN/DAZ/FTZ/estimate results (`../fp_model.hpp`), with
sticky `MXCSR` flags via `FPSR`; three masked flags stay inexact as pinned by
`x86-64-masked-flags` (denormal with DAZ clear, tiny-normal underflow, and
`inf*0+qNaN` FMA invalid). x87 runs in SoftFloat and FEX's transcendental
helpers. No gadget uses `x18` (Darwin platform register; enforced by
`architecture-audit`).

## Exceptions the guest enables

Unchecked code runs when `#XM`, `#MF` and `#AC` are all disabled; otherwise
candidate instructions exit to `execute_checked` (`exception_checks.hpp`) and
instructions that can change enabled masks exit the block so linked code never
runs past them unchecked. Known deviations from x86:

- Both engines zero the saved x87 opcode, instruction and data pointers, and
  their selectors.
- A partly mapped `XRSTOR` reports the first inaccessible byte or the operand
  base rather than the end of the read extent.
- Misaligned aligned-SSE forms (e.g. `MOVAPS`) do not raise `#GP`.
- The gadget engine checks `#AC` only on an instruction's first access; the JIT
  checks every access.

## Code pages and cached translations

- [`../code_page_registry.hpp`](../code_page_registry.hpp) tracks pages with
  cached translations per generation so stores publish only for code pages
  (and writable aliases under
  [`docs/architecture.md`](../../../../docs/architecture.md#x86-64-frame-accounting)).
  Pages whose frame registration does not settle run uncached (`../registration_memo.hpp`).
- Every store to a cached code page or alias owes a publication before the next
  store; a store into the currently running block exits after storing.

### Keeping a cached translation

Cached blocks are reused while page stamps match, or after exact byte
validation against saved source bytes (`executor.cpp`). Stamps are always read
before source bytes. A page without a settled registry hold is decoded for
a single transient instruction. Writers store, bump the stamp, then bump the code-change
sequence. Syscall, `CPUID` and `IRET` act as code-change checkpoints; mapping
changes or interrupts abandon validation, and whole-space changes reset links.

### Sharing and budget

Executors share an address space's bodies unless
`DARWIN_UML_GADGET_SHARED_BODIES=0` (partitioned by checked-exception mode),
retire destroyed generations at run start, and charge the process gadget-cache
budget (`cpu/gadget_cache_budget.hpp`, [`darwin/README.md`](../../../README.md)).
`UML_GADGET_CACHE_CENSUS=ON` enables cache census dumps
([`tests/perf/README.md`](../../../../tests/perf/README.md#cache-census)).

## Profiling

Every gadget build carries a statistical profiler of the guest code that needs
nothing from the guest. `DARWIN_UML_X86_GUEST_SAMPLES=PATH[:HZ]` starts a host
thread that suspends each carrier and reads the guest block its run is in, and
the executor records each translation's pages and byte ranges by content
digest (`../code_page_digest.hpp`), so a sample names the content its page held
when it was taken. A sample that cannot be attributed to one content is counted
as ambiguous and listed in no block. Every table is bounded, the profile says
what each refused, and the file is replaced only by a complete new one. Off, an
executor holds a null slot; the sampler does not survive a fork. The x86-64 JIT
records its blocks the same way ([code map](../jit/README.md#code-map)), and
[`tests/perf/README.md`](../../../../tests/perf/README.md) has the tool that
ranks an image's files by them.

The product object exports only the executor's hooks (a tooling test reads its
symbols). The sampler's own tests run on `uml_x86_64_guest_sampler_test_variant`,
the same source built with `UML_X86_GUEST_SAMPLER_TESTING`, which is linked
into nothing else.

## Build and test

```sh
cmake --workflow --preset check-unit
```

Focused tests: `ctest -R '^x86-64-gadget-'`, `x86-64-guest-sampler-`,
`x86-64-masked-flags`, `x86-64-sse-exactness`. The corpus acceptance gate and FEX campaign are in
[`docs/testing.md`](../../../../docs/testing.md#x86-instruction-conformance).
