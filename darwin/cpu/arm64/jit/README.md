# arm64 JIT engine

The JIT emits native blocks for A64, A32 and T32 guest code into its executable
arena. It runs on macOS and, in the development configurations, on an iOS
device whose executable memory a debugger prepares
([`docs/architecture.md`](../../../../docs/architecture.md#executable-code)).
The gadget engine includes none of it. Exclusives, alignment, the SME profile,
the AArch32 profile and the semantic slow path's role are cross-engine
contracts in [`docs/architecture.md`](../../../../docs/architecture.md); the
[gadget engine](../gadgets/README.md) states the rules both engines share. This
file records the lowering contracts that are not obvious from the code.

## Ownership

| Path | Role |
| --- | --- |
| `jit_arena.cpp` | The executable arena. It reaches executable memory only through `cpu/jit_memory/executable_memory.cpp`. |
| `jit_compiler_families.*` | Register residency, flag tracking and emission support for AArch32. |
| `jit_compile_arena.hpp` | The storage a compilation's working containers use, one per executor. |
| `jit_runtime_contract.hpp` | The shared compiler result, relocation records and link ABI. |
| `a32/` | Lowers A32 and T32. |
| `jit_a32_cold.S` | The cold paths that AArch32 translations share. |
| `jit_executor*.cpp`, `jit_linking.*` | The translation cache and the links. |
| `jit_semantic_*.cpp` | The semantic slow path for what the compiler does not lower. |
| `v2/`, `jit_executor_v2.cpp` | Lowers and executes A64 units. |

The target is `uml_arm64_jit`.

## Cold code

Translations belong to one address space and one executor. A32 and T32
compilations take their working containers from the executor's compile arena.
A64 uses a bounded unit builder and allocates a refill site table when it places
a unit with memory refill sites.

An AArch32 translation that keeps guest registers across links leaves the
refills, slow helper calls and refused links of its ordinary sites to one
routine (`jit_a32_cold.S`), which a site calls with one `BL`: the code arena
holds a copy of the routine in each slab that has such a call, and storing a
translation aims its calls there. The words behind each call describe the site
([`a32_cold_record.h`](a32/a32_cold_record.h)). The routine also serves a load
that crosses a page end when both pages are in the TLB. A site whose D or S
registers are not yet in their Q registers keeps cold code of its own.

## Cache budget

The whole-process budget is divided by the executor count alone, the same on
every platform: each executor's cache takes min(cap, budget / executors), where
the cap is 256 MiB unless a lower one is configured. A budget beyond the
executors' caps is not allocated, and no translation is shared between
executors ([`jit_cache_geometry.hpp`](jit_cache_geometry.hpp) owns the
derivation and its sizes). The compile arena, link tables, stub records and
saved guest words are charged to each executor's share, and the
code arena takes what they leave. A32 and T32 use saved guest words to
revalidate a stale block exactly. When these words are unavailable, a stale
block is retranslated and tracked stores execute one instruction at a time.
A64 refetches the superblock when it needs to compile a tracked unit. Device
preparation wires each executor's executable region (the code arena and its two
companions) for the process's lifetime, so a larger arena is wired memory; link
records and the other tables are resident only as used
([history](../../../../docs/optimization-history.md#jit-cold-code-per-process)).

In a build that carries the ahead-of-time component, whether or not the run
selects it, the budget also pays for the component's tables
(`jit_cache_aot_charge`: every executor's binder and entry-loop state and the
process's verdict table) before the shares are derived, so the wired memory does
not grow. A budget whose remainder could not give an executor a cache the JIT
can run with is the JIT's alone
([`docs/architecture.md`](../../../../docs/architecture.md#ahead-of-time-code)).

A change to guest code takes out of use the chain links of the translations
whose guest bytes it covers and leaves the others: a link record keeps the
extent of the code its translation was made from, and the address space's
history of code changes names what changed since the executor last looked. When
the history cannot name it (a flush of the whole address space, more changes
than one query takes, a ring that has moved on) every link of the address space
goes, and each block is looked up and validated again before it chains.

In a linked tier, an AArch32 block is stored with the link records that fit,
its own first, and runs unlinked where it has none. An exit whose target has no
record leaves for the dispatcher, and an indirect branch without a site never
trains. The missing records are never made later: a record is an address that
generated code holds, and it leaves with the cache. A full arena recycles the
cache, and so do warm entries into blocks left without a record of their own,
once a fixed number of them since the last clear, so that the code running then
gets records again; the session record counts both.

## Top-byte ignore

When the guest ignores the top byte of data addresses (`CpuState::tbi_enabled`,
which the host turns off with `--guest-no-top-byte-ignore`), a translation is
compiled for it and its key says so (`translation_mode_tbi`), so a block runs
only under the setting it was translated for. Every access, whatever register
is its base, strips bits 63:56 of its final address with one `ubfx` before the
address is translated, and a translation compiled without it holds no check at
all. Translation and access-alignment fault addresses follow the same tag
policy. An SP alignment fault records the full SP before address generation.
Exclusive reservations are keyed by the translated host location.

## Exclusive runs

A block that starts at a load-exclusive runs it with its store-exclusive on the
host's own monitor when the words between are at most four register-only
instructions and conditional branches that leave the run, and the executor's
fetch reaches the store (`jit_exclusive_run.hpp` and `v2/v2_exclusive.cpp`).
A pair (LDXP with STXP) is one such run over two registers. Each guest
register the run touches has a scratch host copy, taken before the load and
written back after the store, so the host interval holds nothing but the run's
own words. A branch that leaves discards the attempt: the load-exclusive
re-executes on the software reservation and the guest takes the branch from
there, so no exit clears the monitor and continues. Tracked units record the
range only after a host store succeeds. A run that discards the store-exclusive
status executes its words separately. A run with no exit that leaves it may
be linked to, and one that can leave is linked to only when its rollback can put
back the guest registers it overwrote before its store; otherwise the executor
alone enters it. A run the decoder or the pool of scratch registers cannot take
is a block of one semantic instruction.

A CLREX ends its unit, so the executor ends the vCPU's software
reservation before the words after it run; a fused run's end clears the
monitor's key with its size.

A software reservation the executor opened ends at the first dispatch end that
finds it older than four dispatches or 64 guest instructions
(`jit_reservation_life.hpp`, which states the dispatch count and the progress
rule). The bound clears the monitor and ends the registration, and nothing else:
a fused run's side exit still leaves the reservation open, which the recursive
lock's second store-exclusive needs. A store-exclusive that runs after the bound
cleared its reservation fails and marks its load-exclusive's site in the vCPU's
filter of sites the bound never cuts, which only grows, so a pair longer than
the bound completes at its second attempt on a vCPU. Until the guest's next
load-exclusive, store-exclusive or CLREX, AOT code stays out of that vCPU and no
other vCPU's stores are tracked. A monitor a run is handed is left alone.

## Ahead-of-time code

A64 dispatch runs the AOT series of entries
([`docs/architecture.md`](../../../../docs/architecture.md#ahead-of-time-code))
after the single-step and trapped-FP checks and before the block lookup, in
`run_block_body<true>`, which the engine picks once per run when the executor
was made with the component on. The host (`AotHost`) lends the series three
things the JIT owns: the block store publication an entry runs inside (refused
while any vCPU holds a reservation, as a tracked block would be), the TLB, and
`resolve_aot_step`, which runs one unchained A64 unit at the PC or one word
when single-step or an enabled FP exception requires precise retirement.
The AOT entry loop serves A64 with SVCR zero.

## A64 units

The A64 compiler emits v2 units. An undecoded
entry word gets an illegal exit with zero retirement in every SVCR mode.
Capacity pressure recovers through a bounded prefix or an unlinked one-word
unit. If execution cannot be placed or its metadata is invalid, the executor
returns fatal at the current PC. The one-word retry fetches under a fresh
store publication and uses its current reservation state.
The executor uses tiered funding down to the minimum admitted budget. The smallest
tier keeps its AArch32 blocks dispatch-only and uses transient compilation
storage. The tier keeps the budget-derived cache set count wherever the smallest
code arena fits. The linked tiers fund one AArch32 direct-link record per 800
arena bytes with a minimum of 20. A64 units use their own link state.
Device preparation takes exactly what the executors allocate from this
geometry, per executor, subject to the region limit.

Guest entry fails if the code or single-instruction arena is unavailable.

**Units.** A unit is a superblock of at most 64 instructions
(`v2/v2_compiler.hpp` lists what v2 lowers and what ends a unit). It goes on past
a conditional branch, up to the sixth. The taken side of a forward conditional
is a linked exit refunding what the unit did not run; a branch to an earlier
instruction of the unit is a back-edge that charges the passes it repeats and
leaves for the dispatcher at its target when the budget cannot pay, so a
dispatch retires at most 4,096 instructions whatever a unit holds, and the
ahead-of-time step returns at a back-edge's target. A unit that overflows the
builder it is lowered into (its words, fixups or stub records) is lowered again
from a shorter prefix, down to one word. The words after the prefix start
subsequent units. The scan decodes each word once and leaves the result as a plan
on the compile's stack (`v2/v2_plan.hpp`), whose primary decodes the lowering
reuses; a unit lowered from its plan is the unit its words lower to alone. That
the words are the ones the plan decoded is the caller's to keep: the lowering
checks the lengths and the tracking, not the words, and fails on a mismatch. The
cold path of a memory run reads its members' forms from the plan too.

**Links.** The dispatcher links a unit's direct exits to the units they lead to,
patching only `nop` to `b` words through the arena's writer and only between
units of the same mode. An indirect branch (BR, BLR and RET through any
register, BLR x30 included, but not XZR) probes a table of targets keyed by
address space and mode; a target with a bit set above 47 (a tag, a non-canonical
address) leaves for the dispatcher with all of it as the PC. A change to guest
code retires the units it touches and takes back the links to them. A full table
of units, of the stubs' records or of links, or a full arena, recycles the cache
once the next unit is compiled, before any unit is entered. If placement
still fails, the executor runs the first word in the single-instruction arena.

**Memory.** A load or store probes the TLB inline; a miss refills and resumes in
the unit, and an access that itself crosses a page end or faults takes the
terminal helper. The accesses of adjacent instructions through one base
register share one probe (`run_length`), and a run whose span can cross a page
end gets a cold path that makes each of its accesses by a call of its slab's
shared check (`run_straddle_wanted` in `v2/v2_memory.hpp` says which runs). The
thunk copy of every slab holds the check, with an entry for each direction and
size of access, so a member costs the words of its call and its access and no
probe or stub of its own. A member spills the guest's x30 to the frame, calls
the entry and reloads it; the entry probes the TLB for the member's address,
touches no other register, flag or stack, and returns with the host's offset
for the access. An access that misses or crosses a page end leaves for the
memory slow path as a stub does, with the guest's x30 restored and the site
named by the word its call returned to, which the table of records finds by
its resume labels. A hit never reads the table. A unit with no room for the
cold path leaves the run's miss to its stub, which hands the first access to
the helper, and is placed all the same. Each other stub carries the number of
its record in the table of records, which
is emptied with the arena (`v2/v2_runtime.hpp`).

A fused FEAT_MOPS triple ends its unit at the epilogue. In a linked,
non-streaming dispatch a shared thunk checks the live operands before
entering the memory bridge. Zero length needs no translation. Other lengths
require untagged operands contained in one guest page each and cached read
and write permissions. The memory bridge stores the chunk as the unit's native
stores run, without the lock the terminal helper takes, and only while the
dispatch's store publication is direct; it then resumes at the unit's
ordinary outgoing link. A declined triple runs from its prologue through the
terminal helper. An independently entered epilogue uses the operands and flags
left by prior execution.

**Floating-point environment.** The refill is C++ and runs under the host's FP
environment, so its bridge saves what the unit has live and no more: the whole
vector file when the dispatch's flags say the unit holds it (with them clear the
guest's vectors are in `CpuState`), and the guest's FPCR and FPSR only while its
environment is live in the host's registers (`CpuState::gadget_fp_active`, which
an ahead-of-time step, an AArch32 block or a dispatch that needed no environment
leaves live whatever the flags say). A terminal exit leaves the host's pair
installed, commits the guest's FPSR to `CpuState` and ends the environment
before its helper runs. A SIMD&FP word needs the environment unless `v2_fp.cpp`
lists its class as free of it, in which case it needs the vectors alone. The
saturating words set FPSR.QC, and FABS, FNEG, BFCVT and every word that rounds,
compares or converts as floating point read the FPCR, so a class that is not
listed, including one a later change to the decoder adds, is a user of the
environment. A unit that holds SIMD&FP words tests at its entry that its
dispatch set up the vectors and, where a word needs it, the environment, and
leaves before it ran anything when it did not; so a link or an indirect hit may
enter it from a unit that set up less, and the dispatcher enters it again. A
dispatch keeps the vectors loaded for sixteen dispatches after one that held
them, while the guest's image is loaded, and advertises an installed
environment with them unless the AArch32 engine's Standard mode
(`CpuState::a32_fp_standard`) is on.

**Reservations.** Every dispatch that may run a store holds the block store
publication, so the store is no link requirement. While a reservation is held, a
unit with stores runs as its tracked unit, and one without chains only to
units without stores: its budget fails the charge of every unit with
stores, which leaves at its entry before it ran anything, and the dispatcher
runs that unit tracked. A tracked unit is the same superblock lowered again from
the code in memory, cached under the key with `translation_mode_tracked` set and
retired with the plain unit by a change to the code. It has no link and no
back-edge, so every exit leaves to the dispatcher, and each store writes the
host range it wrote into the context's 64 store records (`UML_V2_CTX_STORES`) at
its instruction's index, after the access and before a writeback. The executor
zeroes the records before the entry and publishes them when the unit returns,
before the reservation is looked at.
Load-exclusive and store-exclusive words that no run fuses, and CASP, end their
unit, and the dispatcher runs the word once the unit's publication has ended.

**Single instructions.** A single step, and an instruction that an enabled
floating-point trap runs alone, run as a unit of one word, lowered unlinked into
the single-instruction arena (which holds nothing else while it runs) and
entered past its charge: nothing is cached or linked, and every exit leaves to
the dispatcher. Its one memory access has its record in the runtime context
under `single_site_number`. It runs under the store publication as any unit's
stores do, as its tracked unit while a reservation is held, and a load-exclusive
or atomic it leaves to the dispatcher runs once the publication has ended. A
word of a trap transaction (register-only floating point) runs on the isolated
copy of the state that the executor commits or discards by the trap decision;
the host's floating-point environment is restored after the unit, whatever it
ended with, and the reservation is the real state's, reconciled at the commit.

## Software TLB

A64 and AArch32 share the executor's one TLB
([`darwin/memory/tlb.hpp`](../../../memory/tlb.hpp)). A miss is filled through
the executor's execution context (`Tlb::execution_context`), which the executor
sets when it makes the context for a generation and clears before it drops one,
as the gadget engine does: the page is resolved in the generation's own state
while the context is entered, not through the calling thread's address space.

Beside its direct-mapped table the TLB keeps one displaced read translation,
the read entry that the last read fill replaced, so that two pages sharing an
entry do not walk on every access. A read of that page may be served from it, a
store never is, and every flush, discard and range invalidation drops it.

## Streaming mode

The JIT follows the streaming-mode rules that the
[gadget engine](../gadgets/README.md#streaming-mode) states for both engines.
What is the JIT's own:

- Every translation, link and indirect site is keyed by the guest's SVCR mode as
  well as its PC, so a block runs only in the mode it was translated for; mode 0
  translations share the non-streaming lowering with ZA-only translations.
  SM=0 runs with the host's SME off. The v2 backend uses the 16-byte
  non-streaming length for its VL arithmetic and Z spills, and two-byte
  accesses for P spills. SVL arithmetic and ZA and ZT0 accesses use the
  guest SME register file's streaming length. Writes to SVCR return to the
  dispatcher after spilling the current vectors, so the next unit starts
  in the new mode.
- The common v2 entry and exit trampolines enter and leave host streaming mode.
  They transfer Z, P, ZA and ZT0 between the guest register file and the
  identically numbered host registers as enabled by the guest mode and
  profile. The transitions preserve NZCV and the caller's FP environment.
  A streaming unit keeps FPSR in CpuState. A floating-point word retries on
  the saved inputs when its host FPSR indicates a kernel interruption.
- A load or store can execute as the guest's own word when it fits within one
  translated guest page. The streaming refill bridge leaves streaming mode
  for the walker and re-enters it to resume an in-page access that refills
  successfully. A crossing, failed refill or misaligned SP takes the
  terminal path. A predicated store under a held reservation uses its
  terminal helper to publish the granules touched by its active lanes.
  An encoding that is unsupported by the guest profile or mode exits as an
  illegal instruction.

## AArch32

`A32Compiler` ([`a32_compiler.hpp`](a32/a32_compiler.hpp)) uses the shared
register residency, flag machine, cold paths, direct and indirect links,
tracked stores and publication. The comments of `a32/` state each
family's lowering; these contracts span them.

- R0-R14 are resident host registers (`resident_gpr_hosts` in
  `jit_compiler_families.hpp`). A linked translation keeps them there from
  block to block: the registers are loaded before the block's internal entry,
  which only the executor reaches, a link leaves them in their hosts, and every
  return to the executor, a refused link included, writes all fifteen back.
  Link sequences therefore use x10 and x11, and no lowering may use a host
  register of a core register as scratch. An unlinked translation (the
  tracked-store variant, a single instruction) loads at first use and writes
  back at every exit.
- At the start of a block a load-exclusive, up to four register instructions,
  conditional branches that leave the run, a DMB and the store-exclusive on the
  same address become one host load-exclusive and store-exclusive, so the
  guest's monitor is the host's. The DMB is no instruction of the host pair (a
  barrier inside it may end the monitor): the store becomes a store-release and
  the barrier follows it. LDREXD followed by CLREX is one atomic host load that
  opens no reservation. The tracked-store variant fuses the same runs
  (`a32_compiler_exclusive.cpp` says what fuses and what it declines).
- Every dispatch holds the block store publication, so a chain runs on from a
  block without stores into one with stores. While a vCPU holds a reservation a
  dispatch that begins at a block with stores runs its tracked-store variant,
  and one that begins at a block without runs a chain that links to no block
  with stores. A load-exclusive or store-exclusive the lowering leaves to the
  semantic library never runs inside the publication, since its helper waits for
  every other vCPU's: the block ends (`deferred_exclusive_instruction`) and the
  executor runs the instruction once the publication has ended.
- What the lowering declines, and an access that cannot translate, leaves the
  block through `uml_arm64_jit_a32_execute`, a terminal helper that runs the one
  instruction in the AArch32 semantic library over the TLB, with the library's
  fault ordering. An entry in the middle of an IT block and a single step run one
  instruction in the single-instruction arena, with the IT state the exit
  recorded.
- VFP and Advanced SIMD keep Q0-Q15 in the shared vector residency, and
  the switches between the guest's FPCR and the Standard FPSCR value follow the
  [gadget engine's rule](../gadgets/README.md#aarch32). The executor installs
  the guest's FPCR and FPSR for a block that holds a VFP instruction. An odd D
  register that an unconditional double-precision instruction reads or writes
  lives in a host vector register of the resident bank no Q register holds (a D
  shadow), and its Q register lags behind it until something reads that Q
  register or the translation is left: every path that stores the vector
  registers goes through `flush_vectors`, whose prelude writes the shadows into
  their Q registers, so an exit that bypassed it would lose them.
- The JIT presents the Armv8 extensions where the host has their A64 feature,
  decoding against the same profile as the gadget engine
  (`a32_decode_profile`), so a form of an extension the host lacks is UNDEFINED
  and never reaches the semantic library. It lowers the forms that are the
  host's own instruction (`a32_compiler_armv8.cpp`) and runs the rest in the
  semantic library.

## Measurement build

`-DUML_JIT_MEASUREMENT=ON` at configure compiles `jit_measurement.{hpp,cpp}`
into the executor a product links. It counts, per path and per exit, what the
JIT retires and what each exit costs (`jit_measurement.hpp` lists the counters)
and reports their sum over the process's executors to stderr as one `JITMEAS`
line ten seconds after the wake that took the previous one (the interval
drifts: it is no fixed rate), at exit and, tagged `snap`, whenever the
process receives SIGINFO. The reporter's thread watches SIGINFO on a kqueue and
installs no handler, so nothing of the host's or the guest kernel's signal
handling changes. On macOS the line ends with the instructions and cycles the
host counted for the process and its user and system time, which do not depend
on the load of the machine. The sum reads the executors' counters while they
run. A counter that stands alone is read as it is. What a request leaves (its
elapsed time, its parts and the work they paid for, a stored translation's
census included) is published in one window of a few stores on the executor's
own thread, with no lock, and the reporter copies an executor's counters
only when no window overlapped the copy, so a line holds a request whole or
not at all. A window that stayed open for the reporter's bound is counted in
`torn`, which the proof runs require to be zero. It also runs code in every page
of the region a debugger prepares, not the first and the last alone, so a
debugger that skips a page fails the preparation. It is the build for a phone
measurement and holds no test hook. `scripts/check-no-aot-diagnostics.py`
refuses it in every package that does not name it
(`package-ios-frameworks.sh --jit-measurement`), the Andarium archive and the
XCFrameworks included. The unit tree tests the counters
(`arm64-jit-measurement-executor`) on measured copies of the JIT and executor
objects, `uml_arm64_jit_measured` and `uml_arm64_jit_measured_executor`,
whatever its own `UML_JIT_MEASUREMENT` is; the product objects are unchanged.

The final measurement reports A64 entries and patch-table insertion refusals
for each SVCR mode. A refusal is counted even
when a recycle lets the retry succeed.

A `JITTIME` line reports the A32 and v2 compile and publication times in
nanoseconds alongside the host uptime, wall time and process CPU time.
`v2_guest_instructions` counts every installed unit's instructions, and
`v2_timed_instructions` those of the compiles the outer timer
(`compile_ticks_v2`) covers: a unit tracked under a held reservation is
compiled with no outer timer. A rate over `compile_ticks_v2` divides by the
second.
`UML_JIT_MEASUREMENT_TICK_MS` sets its interval from 10 to 10000 ms, with
the `JITMEAS` schedule as the default.
`UML_JIT_MEASUREMENT_TRAFFIC=0` disables A32's generated traffic increments.
`UML_JIT_MEASUREMENT_PHASES=1` adds nested emission, finish, copy and
instruction-cache invalidation timings.

## Build and test

```sh
cmake --workflow --preset check-unit
```

The JIT's tests run on macOS, which also runs the iOS region route on a host
variant of the owner (`arm64-jit-debugger-region`, `arm64-jit-debugger-footprint`,
`arm64-jit-memory-preparation`): `ctest -R '^arm64-jit-'` (the AArch32 ones are
`arm64-jit-a32-*` and `arm64-jit-executor-paths`). Instruction coverage is in
[`docs/a64-instruction-coverage.md`](../../../../docs/a64-instruction-coverage.md)
and [`docs/a32-instruction-coverage.md`](../../../../docs/a32-instruction-coverage.md);
the suites are in [`docs/testing.md`](../../../../docs/testing.md).
