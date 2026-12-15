# arm64 gadget engine

The engine executes A64, A32 and T32 guest code as data-only streams of
pointers to handwritten gadgets. It never allocates or publishes executable
memory. The software TLB, guest CPU state and AArch32 decoder are shared with
the [JIT](../jit/README.md). Region placement, exclusives, alignment, SME and
AArch32 profiles are cross-engine contracts in
[`docs/architecture.md`](../../../../docs/architecture.md); the design credit is
[`NOTICE.md`](NOTICE.md).

## Ownership

| Path | Role |
| --- | --- |
| `engine.S`, `engine/*.inc` | Handwritten gadgets; `engine/generate_streaming.py` and `engine/generate_a32.py` generate streaming-mode and AArch32 gadgets at build time. |
| `program_builder*.cpp`, `gadget_*selection*`, `a32/` | Translate decoded A64 and AArch32 instructions into streams. |
| `executor.cpp`, `program_execution.cpp` | Translation cache and run loop. |
| `sme_helpers.cpp`, `software_*_helpers.cpp` | C++ helpers gadgets call (calls leave streaming mode). |

The target is `uml_arm64_gadgets`. A retired gadget stays in the bank
unselected so later entries of the pinned region do not move.
[`gadget_host_frame.inc`](../../gadget_host_frame.inc) owns the host entry/exit
frame for both gadget engines.

## Stream encodings

Memory-transfer gadgets encode their block instruction index rather than a PC
word (`program.hpp`, `resolve_fault_position`), bounding a block to 256
instructions. Direct links (`BlockLink` in `program.hpp`) carry target entry
and stream pointers behind a block header; unlinked links point to `link_exit`.
Fast-path passes for prologue/epilogue/move runs (`engine/run_heads.inc`) and
same-base translation reuse (`engine/same_base.inc`) preserve ordinary fault,
resume and retirement semantics; `x25` is reserved for same-base reuse
(`arm64-gadget-same-base-register`).

## Return ring and target table

Cached returns consult a per-carrier return ring and indirect branches consult
an address-space target table (`cpu_state.hpp`, `engine/control.inc`) only
after site cells miss, so any stale entry falls back to the ordinary miss exit.
The ring is cleared on address-space switches and link sweeps; the table is
retired with the address space's link state.

## Software TLB

TLB geometry and last-byte crossing probes are in `darwin/memory/tlb.hpp`; the
fill path reads the generation's lockless fill index
(`darwin/memory/mmu/fill_index.hpp`), which mapping mutations quiesce before
modifying. Loads also probe the
[displaced read translation](../jit/README.md#software-tlb) after a miss. With
top-byte ignore enabled, all memory-access gadgets strip the
tag (`tbi_strip` in `engine/core_integer.inc`) before alignment checks, TLB
probes, fault reporting and exclusive monitor recording, except that an SP
alignment fault reports the full SP.

## Streaming mode

Both arm64 engines run guest streaming mode on the host's own, and these rules
hold for the [JIT](../jit/README.md#streaming-mode) too (`engine/sme.inc`):

- Translations, caches and links are keyed by `PSTATE.SM` and `PSTATE.ZA`; an
  `SVCR` write ends its block. With `SM = 1` the host runs in streaming mode
  with guest `ZA` (and `ZT0` under SME2) resident when `ZA = 1`.
- No C++ or AdvSIMD runs in streaming mode: helper calls leave streaming mode
  and spill ZA/ZT0 (`arm64-gadget-streaming-safety`).
- Because XNU resets `FPSR` on kernel entry while in streaming mode, guest
  `FPSR` stays in `CpuState` and only guest `FPCR` (trap enables clear) is
  loaded into the host.
- Streaming programs run legal SME1, streaming SVE/SVE2 and streaming FP&SIMD
  forms (SVE prefetches are NOPs); AdvSIMD, SME2 and out-of-profile forms take
  the illegal-instruction exit. Memory forms that cannot run natively go to a
  helper (`sme_helpers.cpp`, JIT `jit/jit_semantic_sme.cpp`).

## AArch32

`a32/` builds A32 and T32 streams (`a32/a32_builder.hpp`) backed by generated
and handwritten gadgets (`engine/a32.inc`) in their own region part after SME.

- Exclusive and ordered transfers reuse the A64 gadgets, so AArch32 register
  slots stay zero-extended.
- A cached block never ends inside an IT block; mid-IT entries and single-step
  run uncached one instruction at a time. Undefined words exit regardless of
  condition.
- Unlowered forms run through the shared AArch32 semantic library via
  `a32_library`, which commits and restores live `FPSR`; unit tests link the
  exit-counting library variant to ensure lowered forms stay out of it.
- VFP runs under guest `FPCR` and Advanced SIMD FP under Standard `FPSCR`,
  switched lazily via `CpuState::a32_fp_standard` (shared by the JIT). Both
  engines decode against the host-derived profile (`a32::decode_profile`).

## Build and test

```sh
cmake --workflow --preset check-unit
```

Focused tests: `ctest -R '^arm64-gadget-'` and `ctest -R '^arm64-tlb'`.
Coverage is in
[`docs/a64-instruction-coverage.md`](../../../../docs/a64-instruction-coverage.md)
and
[`docs/a32-instruction-coverage.md`](../../../../docs/a32-instruction-coverage.md);
suites are in [`docs/testing.md`](../../../../docs/testing.md).
