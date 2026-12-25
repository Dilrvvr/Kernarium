# A32 instruction coverage

The virtual CPU runs AArch32 EL0 programs of Armv8-A: ARMv7-A and Armv8 A32 and
T32 (Thumb-2, with IT blocks) with VFPv4-D32, Advanced SIMD and the Armv8
additions, for hard-float `armhf` and softfp `armeabi-v7a`. There is no
soft-float-only, VFPv3-D16 or ARMv5/v6 profile. The pinned Arm AArch32 release
defines the catalog (excluding aliases).

`tests/unit/arm64/a32_instruction_inventory.tsv` lists every encoding with its
instruction set, level, optional feature, profile and status.
`validate_a32_instruction_inventory.py` (`arm64-a32-instruction-inventory`)
checks it against the generated decoder table and requires the next two
sentences:

`tests/unit/arm64/a32_instruction_inventory.tsv` lists 2,220 encodings (912 Base and 1,308 FP&SIMD): 38 `pending`, 2,127 `verified` and 55 `absent`.
By level there are 898 `base`, 948 `simd` and 374 `complete` encodings.

## Profile and features

`tests/tooling/arm64/a32_profile_policy.py` and
[`../darwin/cpu/arm64/aarch32/a32_profile.hpp`](../darwin/cpu/arm64/aarch32/a32_profile.hpp)
define the levels (`base`, `simd`, `complete`), optional extensions and EL0
exclusions:

- An engine implements and advertises each optional extension only where the
  host has the A64 feature it lowers onto; an encoding of an absent extension is
  UNDEFINED, except hint-space encodings of absent features, which execute as
  NOPs.
- Every UNPREDICTABLE encoding, privileged or debug form, and excluded legacy
  form (such as `SWP`/`SWPB`, which the guest kernel emulates behind `abi.swp`,
  and `SETEND BE`) is UNDEFINED; the decoder never guesses. The exceptions
  execute because Arm cores run them and code in use holds them. Two come from
  code in use: `CMP` (register, T2) of two low registers (`0x4500`..`0x453f`) is
  the compare, and T32 `STM`, `STMDB`, `LDM` and `LDMDB` of one register move
  that one word. Ten come from a Cortex-A72 measurement: `MOV` (register, T2) of
  `0x0000`..`0x003f` in an IT block is the flagless `MOV<c>`; `CSDB` with a
  condition (A32) or in an IT block (T32) is a NOP; `SSBB` and `PSSBB`, in an IT
  block too, are a `DSB SY` in every engine; `CPSIE`/`CPSID` (A32, T32) outside
  an IT block with `A`, `I` and `F` clear and a zero mode field is a NOP, while
  the T16 forms and any other mode stay UNDEFINED; A32 `LDM` and `STM` of the
  user registers (the `^` form) with write-back clear or set are the plain
  transfer of the same list without a write-back, and with an empty list a NOP
  (an `LDM` of the PC, and an empty list without `^`, stay refused); A32 `LDRD`
  and `STRD` with P clear and W set are the post-indexed instruction; T32
  `STRD` (immediate) with the PC as its base stores at the word-aligned PC,
  plus or minus the offset unless P is clear, and does not write back; `SETEND
  LE` (A32, T16, in an IT block too) is a NOP, while `SETEND BE` stays
  UNDEFINED, as does `MSR` with the `x` field and bit 9 of its value set, since
  the guest has no PSTATE.E (an immediate form is refused at decode time, a
  register form raises the exception when the register's bit 9 is set, at the
  MSR itself with the flags and the IT block as they were, and both execute
  with it clear, the `x` field changing nothing); and `MRC` of
  PMUSERENR (`p15, 0, <Rt>, c9, c14, 0`) and of the Jazelle ID register (`p14,
  7, <Rt>, c0, c0, 0`) read zero. A read of PMUSERENR, TPIDRURO, TPIDRURW or
  CNTFRQ into the PC changes nothing, and a read of JIDR into the PC clears
  the flags.
  Other cores were not measured.
  `tests/unit/arm64/aarch32_decoder/unpredictable_pins.tsv` pins a refused word
  of each kind with the nearest word that executes. It is hand-curated: no
  generator writes it, unlike the other files in that directory. The decoder
  test, the encoding-table tooling test and the corpus generator check every
  row, and the corpus's absent suite runs the refused words on every engine.
- An UNDEFINED word raises the undefined-instruction exception at its own
  address whatever its condition field or IT state, and an IT block does not
  advance past it. All three engines do this for unallocated, profile-excluded
  and absent-feature words and for `UDF`; it follows a Cortex-A72 measurement
  (other cores were not measured).
- System and coprocessor instructions (`MRC`/`MCR`/`MRRC`, `MRS`/`MSR`,
  `VMRS`/`VMSR`) reach only the EL0 registers checked in
  `darwin/cpu/arm64/aarch32/decode.cpp`.

## Status

An entry is `absent` when no word of it executes beyond the measured
exceptions above (`SETEND` and `LDM`/`STM` of the user registers), `pending`
until an engine passes the corpus for it, and `verified` after; entries for
optional extensions stay `pending` until verified on a host that implements
them. Regeneration through
`tests/tooling/arm64/generate_a32_encoding_table.py` preserves
`pending`/`verified` from the checked-in inventory. See
[`../darwin/cpu/arm64/aarch32/README.md`](../darwin/cpu/arm64/aarch32/README.md)
for the decoder and semantic library.
