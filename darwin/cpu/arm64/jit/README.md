# arm64 JIT engine

The JIT emits native blocks for A64, A32 and T32 guest code into its executable
arena. It runs on macOS and, in the development configurations, on an iOS
device whose executable memory a debugger prepares
([`docs/architecture.md`](../../../../docs/architecture.md#executable-code)).
The gadget engine includes none of it. Exclusives,
alignment, the SME profile, the AArch32 profile and the semantic slow path's
role are cross-engine contracts in
[`docs/architecture.md`](../../../../docs/architecture.md). This file records
the lowering contracts that are not obvious from the code; the
[gadget engine](../gadgets/README.md) states the rules both engines share.

## Ownership

| Path | Role |
| --- | --- |
| `jit_arena.cpp` | The executable arena. It reaches executable memory only through `cpu/jit_memory/executable_memory.cpp`. |
| `jit_compiler*.cpp` | Lower A64. |
| `jit_compile_arena.hpp` | The storage a compilation's working containers use, one per executor. |
| `a32/` | Lowers A32 and T32 beside the A64 compiler and without changing it. |
| `jit_executor*.cpp`, `jit_linking.*` | The translation cache and the links. |
| `jit_semantic_*.cpp` | The semantic slow path for what the compiler does not lower. |
| `v2/`, `jit_executor_v2.cpp` | The default A64 backend (below). |

The target is `uml_arm64_jit`.

## Cold code

The JIT compiles a block the first time an address space runs it, and no
translation serves another process: the cache is keyed by the address space,
and the guest's ASLR moves every image anyway. Each exec'd process therefore compiles its whole startup path
again, several times what it costs the gadget engine, and the LTP runner
scales its case bounds for it
([testing](../../../../docs/testing.md#ltp)). An Android guest never stops
translating: its processes' working sets together outgrow the cache at any
budget a device can afford, so the arena is emptied every few seconds and the
guest's boot, launches and background work run several times slower than on
gadgets, while a long single-process computation runs faster in CPU time. The
JIT's products are macOS and iOS device builds that a debugger serves, so the
cold path is not optimized beyond one thing: a compilation takes its working
containers from the executor's arena and a block that fits it allocates
nothing from the heap
([history](../../../../docs/optimization-history.md#jit-cold-code-per-process)).

## Cache budget

The cache's whole-process budget is divided by the budget and the executor
count alone, the same on every platform. Each executor's cache takes
min(cap, budget / executors), where the cap is 256 MiB unless a lower one is
configured; a budget beyond the executors' caps is not allocated, and no
translation is shared between executors
([history](../../../../docs/optimization-history.md#jit-cold-code-per-process)).
The compile arena (64 KiB)
and the link tables are charged to each executor's share, and a link record is
funded for every 400 bytes of code arena, so the accounted budget does not
change and the code arena takes what the link tables leave. Device preparation
wires each executor's executable region (the code arena and its two
companions) for the process's lifetime, so a larger arena is wired memory: at
four vCPUs and a 256 MiB budget the region is 191.63 MiB, while link records
and the other tables are resident only as used. A block's saved guest words,
which validate it exactly after an unrelated code change, are kept at their
length in one arena per executor, 192 bytes for each cache set; a block that
finds the arena full runs without them, is retranslated when stale, and runs
its stores one instruction at a time while another vCPU reserves. The
smallest budget one executor accepts is 825,944 bytes
([`jit_cache_geometry.hpp`](jit_cache_geometry.hpp)).

A change to guest code takes out of use the chain links of the translations
whose guest bytes it covers and leaves the others: a link record keeps the
extent of the code its translation was made from, and the address space's
history of code changes names what changed since the executor last looked.
When the history cannot name it (a flush of the whole address space, more
changes than one query takes, a ring that has moved on) every link of the
address space goes, and each block is looked up and validated again before
it chains.

In every JIT run of a build that carries the ahead-of-time component, whether
the run selects it or not, the budget also pays for its tables where it funds
them: every executor's binder and entry-loop state and the process's verdict
table (`jit_cache_aot_charge`) come out of the budget before the shares are
derived, so the wired memory does not grow. A budget whose remainder could not
give an executor a cache the JIT can run with is the JIT's alone
([`docs/architecture.md`](../../../../docs/architecture.md#ahead-of-time-code)).

## Top-byte ignore

When the guest ignores the top byte of data addresses (`CpuState::tbi_enabled`,
which the host turns off with `--guest-no-top-byte-ignore`), a translation is
compiled for it and its key says so (`translation_mode_tbi`), so a block runs
only under the setting it was translated for. Every access, whatever register
is its base, then strips bits 63:56 of its final address with one `ubfx` before
the address is translated, and a translation compiled without it holds no check
at all. The TLB, a page fault and the fault address a signal reports therefore
see the untagged address, as the semantic path reports it. Exclusives, atomics
and ordered accesses strip before they translate and record the host address,
so the monitor guards the location and not the pointer.

## Exclusive runs

A block that starts at a load-exclusive runs it with its store-exclusive on the
host's own monitor when the words between are at most four register-only
instructions (move wide, add and subtract, logical, in immediate and register
forms) and conditional branches that leave the run, and the executor's fetch
reaches the store (`jit_exclusive_run.hpp` judges the words, one decoder for
the fetch and for the compiler; the fetch reads on across at most one page
boundary). A pair (LDXP with STXP, eight or sixteen bytes) is one such run over
two registers. Each guest register the run touches has a scratch host copy,
taken before the load and written back after the store, so the host interval
holds nothing but the run's own words; a run may write a register it also
reads, never the base. A branch that leaves discards the attempt: the
load-exclusive re-executes on the software reservation and the guest takes the
branch from there, so no exit clears the monitor and continues. The
tracked-store variant fuses the same runs and records the store's range only
after a host store that succeeded. A run the decoder or the pool of seven
scratch registers cannot take is a block of one semantic instruction.
`jit_compiler_exclusive_run.cpp` states what fuses.

A CLREX ends its block, so the executor ends the vCPU's software reservation
before the words after it run, and a fused run's end clears the monitor's key
with its size. Both clear the evidence of a bound's cut as well, since the pair
that ended there is not the one the cut ended.

A software reservation ends at the first dispatch end that finds it older than
four dispatches or 64 guest instructions (`jit_reservation_life.hpp`): a
dispatch is one return to the executor, the one that ran the load-exclusive
does not count, and a call or a return counts as the instructions it runs. The
bound clears the monitor and ends the registration, and nothing else: a fused
run's side exit still leaves the reservation open, which the recursive lock's
second store-exclusive needs. A store-exclusive that runs after the bound
cleared its reservation fails, and marks the load-exclusive's site in the
vCPU's filter of sites the bound never cuts, which only grows. The cut leaves
the rest of the attempt as it was before the bound: until the guest's next
load-exclusive, store-exclusive or CLREX, or the end of the run, AOT code
stays out of that vCPU (rewritten code charges tens of units per return, so a
long pair would end its slice between the cut and its store-exclusive), and no
other vCPU's stores are tracked. The cut attempt has spent its slice, so a
store-exclusive that marks a site no store-exclusive had marked also ends the
run, as a spent budget does (`JitExecutor::renewal_pending`, once for each of
the filter's 256 bits in a vCPU's life), and the retry starts with a fresh
slice. A pair longer than the bound therefore completes on its second attempt
on a vCPU (a carrier that has not learned the site cuts once more), or at the
first attempt after the slice ends that the code before the bound would also
have met, whatever other tasks, signals or moves intervene; nothing is
remembered across a slice's end. A pair longer than the bound whose own retry
path can never fit a pair into one slice (a failure path that yields and backs
off for most of a slice, or calls that rewritten code charges at tens of units
before the pair) only ever completed at its first try, which the cut now
spends, so it does not complete, and the renewal cannot change that.
A reservation abandoned within its slice never runs a store-exclusive (a CLREX
or another pair in between ends the evidence), so it is cut every time, and
its vCPU runs the engine's blocks until its next exclusive or the end of the
run. Only a reservation the executor opened in the run under way ages;
a monitor a run is handed is left alone.

## Ahead-of-time code

A64 dispatch runs the AOT series of entries
([`docs/architecture.md`](../../../../docs/architecture.md#ahead-of-time-code))
after the single-step and trapped-FP checks and before the block lookup, in
`run_block_body<true>`, which the engine picks once per run when the executor
was made with the component on. The host (`AotHost`) lends the series three
things the JIT owns: the block store publication an entry runs inside (refused
while any vCPU holds a reservation, as a tracked block would be), the TLB, and
`resolve_aot_step`, which runs the JIT's one block at the PC with chaining
stopped (`unlinked_chain_selector`) so the series ends after a step. A32 and
T32 never reach it, and neither does a guest in an SME mode.

## Backends

An executor compiles A64 into the units of `v2/` where it can, which is the
default; `DARWIN_UML_A64_JIT_BACKEND=legacy` is a diagnostics switch that makes
it use the legacy backend alone, and any word but `v2` does the same. The units
of v2 hold the integer and the floating-point and Advanced SIMD
data-processing words, ADR, ADRP, the loads and stores (SIMD&FP, structure,
ordered and atomic accesses and DC ZVA among them), the exclusive runs above,
the barriers and the system registers of the thread pointer and the
floating-point state, every HINT word (a NOP for a guest with none of the
extensions they belong to, as the legacy backend lowers them), the prefetches
PRFM and PRFUM in the forms it lowers (a NOP too), and the branches. A unit is a superblock of at most 64
instructions: it goes on past a conditional branch, up to the sixth, and ends
after B, BL, BR, BLR, RET, a conditional branch that is always taken, a write
to FPCR (the mode its following words run in), a word it does not lower and
the end of the fetched words. The taken side of a forward conditional is a
linked exit refunding what the unit did not run; a branch to an earlier
instruction of the unit is a back-edge that charges the passes it repeats and
leaves for the dispatcher at its target when the budget cannot pay, so a
dispatch retires at most 4,096 instructions whatever a unit holds, and the
ahead-of-time step returns at a back-edge's target. The accesses of adjacent
instructions through one base register in one direction share one probe (a
run, split at a back-edge's target; the helper runs its first access alone and
the unit leaves), and SP's alignment is tested once on each path through a
unit. The dispatcher
links a unit's direct exits to the units they lead to, patching only `nop` to
`b` words through the arena's writer, to a unit of the same mode; an indirect
branch probes a table of targets keyed by address space and mode; a unit that
holds SIMD&FP words tests at its entry that its dispatch set up the guest's
vectors and, where it computes in floating point, its FP environment, and
leaves before it ran anything when it did not, so a link or an indirect hit
may enter it from a unit that set up less and the dispatcher enters it again;
a change to guest code
retires the units it touches and takes back the links to them; a full table
of units recycles the cache when the next unit is compiled, and a full table
of links at the next dispatch, each before any unit is entered. A
load or store probes the TLB inline; a miss refills and resumes in the unit,
a crossing or a fault takes the legacy terminal helper. Every dispatch that
may run a store holds the block store publication, so the store is no link
requirement. While a reservation is held a unit with stores runs as the legacy
tracked variant, and one without chains as a legacy block without stores does,
holding no publication: its budget fails the charge of every unit with stores,
which leaves at its entry before it ran anything, and the dispatcher runs that
unit tracked. The
table of the stubs' records is bounded by the arena's size, and a unit that
would pass it stays on the backend above. The linking tables, the context the
units reach through the frame and that table of records, at its capacity, are
charged to the executor's budget, which is the legacy executor's: the code
arena takes what they leave, and one whose budget cannot fund them beside the
smallest code arena runs the legacy backend.
Every other word, a guest in an SME mode, a single step and trapped floating
point run on the legacy backend, which compiles a block from the PC that v2
hands over; so does AArch32.

## Streaming mode

The JIT follows the streaming-mode rules that the
[gadget engine](../gadgets/README.md#streaming-mode) states for both engines.
What is the JIT's own:

- Every translation, link and indirect site is keyed by the guest's SVCR mode as
  well as its PC, so a block runs only in the mode it was translated for; mode 0
  translations are unchanged. SM=0 translations run with the host's SME off and
  hold no SVE or SME instruction.
- An SM=1 translation keeps the guest's Z, P, ZA and ZT0 in the identically
  numbered host registers: its external prologue enters streaming mode and
  fills them from the register file, and every epilogue and host helper call
  first leaves streaming mode and spills them. Helpers are terminal, so no SM=1
  code runs after one, and a TLB miss takes a streaming bridge that leaves and
  re-enters around the walker. The transitions preserve NZCV, and SM=1 code
  emits no AdvSIMD instruction of its own.
- A load or store runs as the guest's own word when every byte it can span
  lies in one guest page the TLB holds; a crossing, a TLB miss, a failed
  translation or a misaligned SP base takes a terminal helper that does the
  whole access. SME2, every other SVE and SME word, and AdvSIMD and the
  FEAT_LSFE and FEAT_LSUI loads and stores in streaming mode are the
  illegal-instruction exit.

## AArch32

`A32Compiler` ([`a32_compiler.hpp`](a32/a32_compiler.hpp)) reuses the A64
compiler's register residency, flag machine, cold paths, direct and indirect
links, tracked stores and publication. The comments of `a32/` state each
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
- At the start of a block a load-exclusive, up to four register instructions
  (flag-setting forms and ADC, SBC and RSC included) and the store-exclusive on
  the same address become one host load-exclusive and store-exclusive, so the
  guest's monitor is the host's; a doubleword run (LDREXD with STREXD) uses a
  host exclusive pair, and LDREXD followed by CLREX is one atomic host load that
  opens no reservation. The tracked-store variant fuses the same runs in a
  window of scratch hosts (`a32_compiler_exclusive.cpp` says what fuses and
  what it declines).
- What the lowering declines leaves the block through
  `uml_arm64_jit_a32_execute`, a terminal helper that runs the one instruction
  in the AArch32 semantic library over the TLB, with the library's fault
  ordering. An entry in the middle of an IT block and a single step run one
  instruction in the single-instruction arena, with the IT state the exit
  recorded.
- VFP and Advanced SIMD keep Q0-Q15 in the A64 compiler's vector residency, and
  the switches between the guest's FPCR and the Standard FPSCR value follow the
  [gadget engine's rule](../gadgets/README.md#aarch32). The executor installs
  the guest's FPCR and FPSR for a block that holds a VFP instruction.
- The JIT presents the Armv8 extensions where the host has their A64 feature,
  decoding against the same profile as the gadget engine (`a32_decode_profile`),
  so a form of an extension the host lacks is UNDEFINED and never reaches the
  semantic library. It lowers the forms that are the host's own instruction
  (`a32_compiler_armv8.cpp`) and runs the rest in the semantic library.

## Measurement build

`-DUML_JIT_MEASUREMENT=ON` at configure compiles `jit_measurement.{hpp,cpp}`
into the executor a product links: counters of the guest instructions each
path retires (v2 units, legacy blocks, the ahead-of-time series and its
steps), the cost of compiling on each backend, how often each table
recycled the cache, and the links v2 made and refused (by whether the
target is of another mode), the indirect misses and the (estimated) exits at
a unit's entry test, the dispatches that begin under a held reservation with
what they retired, by whether the unit has stores, with a reporter that
writes their sum over the process's executors to stderr as one `JITMEAS` line
every ten seconds and at exit. It is the build for a phone measurement and
holds no test hook.
`scripts/check-no-aot-diagnostics.py` refuses it in every package that does
not name it (`package-ios-frameworks.sh --jit-measurement`), the Andarium
archive and the XCFrameworks included.

## Build and test

```sh
cmake --workflow --preset check-unit
```

The JIT's tests run on macOS, which also runs the iOS region route on a host
variant of the owner (`arm64-jit-debugger-region`, `arm64-jit-debugger-footprint`,
`arm64-jit-memory-preparation`):
`ctest -R '^arm64-jit-'` (the AArch32 ones
are `arm64-jit-a32-*` and `arm64-jit-executor-paths`). Instruction coverage is
in [`docs/a64-instruction-coverage.md`](../../../../docs/a64-instruction-coverage.md)
and [`docs/a32-instruction-coverage.md`](../../../../docs/a32-instruction-coverage.md);
the suites are in [`docs/testing.md`](../../../../docs/testing.md).
