# x86-64 JIT engine

`fex_engine.cpp` runs x86-64 userspace (long64 and compat32) through embedded
FEXCore behind the static MMU. It is in two products, the macOS x86-64 product
and the iOS device build of the `KRuntime_X86_64_*` Kernarium runtime, and in no
other ([architecture](../../../../docs/architecture.md#cpu-execution-and-scheduling)
records the audit). It comes from the pinned FEX dependency and patch series
(`dependencies/patches/fex/`).

## Ownership

| Path | Role |
| --- | --- |
| `fex_engine.cpp`, `fex_engine.hpp` | Per-vCPU FEXCore contexts, inline TLB miss path, exits and embedder hooks. |
| `../fp_model.*` | Shared SIMD FP model for cold exactness checks. |
| `darwin/runtime/x86_jit_runtime.cpp` | Sole runtime seam outside this directory that includes the engine. |

The target is `uml_x86_64_jit` (`UML_BUILD_X86_64_JIT`). It links
`uml_x86_64_target` (`../`, shared with the [gadget engine](../gadgets/README.md))
and the executable-memory owner (`darwin/cpu/jit_memory/executable_memory.cpp`),
never the gadget engine. FEXCore's code allocation and guarded call-return
stack go exclusively through the executable-memory owner; dispatch budgets are
capped (`fex_engine.cpp`) so unbalanced calls cannot leave the call-return stack.

## Selection

On the macOS x86-64 product, `--execution-engine jit` selects the JIT (gadgets
are default) and fails if the host lacks `FEAT_LSE` or `FEAT_LSE2` or the
budget below has no plan. On an iOS device the JIT memory is the
debugger-prepared region, so the JIT is available only once a debugger has
prepared it. The arm64 product builds the engine only for unit tests.

## Sizes on macOS

The macOS x86-64 product runs the JIT by an iOS device's rules: the budget of
the device's process limit and vCPU count, the same plan and translated store,
and the same dropping and starting over. It writes its code through a `MAP_JIT`
window, not the device's region. The cache's figures are therefore a device's;
speed is not. A run states its plan at start on both systems.

`--jit-device=<name>` chooses the device
([`x86_jit_device.hpp`](../../../runtime/x86_jit_device.hpp)); `ipad-mini-8` is
the default, and `--memory-limit=` states another limit when no name is given.
A launch without `ncpus=` takes the device's count, at most the host's.
`--jit-cache-budget=` replaces the derived budget.

It differs from a device in these ways, none of which changes a figure for a
guest of 2 GiB or more:

- The code is written through a window, so there is no region, no debugger and
  no cost per page of retiring written pages. Writing a block through an alias
  and running it takes page faults on a Mac and none on a device.
- The guest's RAM, the GPU budget and the gadget cache are the Mac's unless
  `--memory-limit=` states a limit.
- The host is a Mac: its cores and caches, and no jetsam.

## Tiered execution

`--jit-tier=N` starts each x86-64 address space on the gadget engine and hands
it permanently to the JIT after `N` retired instructions (default 0 runs JIT
from the first instruction). Because neither engine keeps cross-dispatch state,
handover drains active gadget dispatches in the space before opening the JIT
([`x86_tier.hpp`](../../../runtime/x86_tier.hpp)). Each exec starts with an empty
executable lookup for its address space. The LTP runner scales its bounds
([testing](../../../../docs/testing.md#ltp)).
[`tier_switch_exclusions.tsv`](../../../../tests/unit/x86_64/tier_switch_exclusions.tsv)
lists the handover exclusion; x86 guest runners accept `UML_TEST_JIT_TIER=N`.

## Address spaces and memory

- One engine belongs to one vCPU thread and keeps bounded FEXCore contexts
  keyed by address-space generation, execution mode, store order and FP mode
  (`fex_engine.hpp`), recycling dead generations first.
- Segmentation uses [`segments.hpp`](../segments.hpp); compat32 wraps at
  4 GiB, uses `INT 0x80` and raises `#UD` on `SYSCALL`/`SYSENTER`.
- Inline software TLB misses call into the engine (preserving all live
  registers); page/granule crossings use a bounce buffer, and cross-granule
  locked operands use `../split_operand_lock.hpp`. A split locked operand
  checks write access in operand order before it is copied, so it reports
  every fault as a write, at the first page it cannot write; a locked bit
  operation probes the whole operand that holds its bit before it changes a
  byte. An ordered access across a granule within one page copies between
  that buffer and the page through the software TLB, so it asks about code
  only when the entry is filled or its store owes a publication.
- The engine registers each frame and acquires a settled
  [page-registry hold](../code_page_registry.hpp) before decoding. It
  declines a fetch when a hold is unavailable. An unsettled page-registry
  hold backs off briefly and stays retryable. The space fails after
  `registration_failure_limit` consecutive registration failures.
  Pending alias writers can also force invalidation at hand-over. Stores to
  cached code or aliased frames publish, stopping the running unit on
  self-modification.
- Mapping and code-change histories sync on entry. A whole-page code change
  can be skipped when the space's page index is complete and has no entry
  for the page. A space further behind than the code history names ranges
  drops the held pages the history marks as changed since (the marks reserve
  64 KiB per guest address space, resident once written), and everything
  when it cannot tell or more than half of them, or more than 1024, changed.
  `CPUID` and `IRET`
  end the run (`serialized`) to pick up cross-vCPU code changes, while
  `SERIALIZE` raises `#UD`.
- Without guard-page signal handlers, FEXCore code buffers check bounds and
  restart compilation at twice the size on overrun.
- FEXCore writes executable memory only through the owner's `writable_alias`,
  which is the code's own address on a `MAP_JIT` window and the second mapping
  on a region, where the region stays read-execute for good.
  `UML_X86_JIT_MACOS_REGION=ON` gives the macOS product the region, prepared
  without a debugger, so that a Mac runs the device's route. The `-region` variant of every `x86-64-jit-*` and
  `x86-64-tier-switch-*` test prepares one region before `main` on the macOS
  product's own owner; the tests that prepare it themselves take the owner's
  region test hooks.
- All spaces of an engine put their translations into one pool
  (`FexEngineOptions::code_pool_bytes`) of 128 KiB segments. A full pool gives
  one segment up and only its units are lost, with every branch and predicted
  return into them undone: the oldest segment, or another while the units given
  up come straight back. It starts at 4 MiB and doubles while it fills within
  a second of the vCPU thread's CPU time, up to its size. A unit too long for a
  segment is compiled again from fewer instructions, and only an instruction
  that does not fit stops the process. Spaces beyond the awake ones give back
  their software TLB and lookup cache and keep their code. Without a pool size
  and off a debugger-prepared region, FEXCore gives each space its own buffer
  (`x86-64-jit-pool`, `x86-64-jit-code-buffer-wrap`,
  `x86-64-jit-code-buffer-split`, `x86-64-jit-large-unit`).

## Translated code store

The x86-64 JIT shares a bounded in-memory store of relocatable units across
its spaces and vCPUs. Placement requires a held executable destination and
a match for every byte the decoder observed. A placed unit participates in
the ordinary mapping and code invalidation paths.

Funding starts at 272 MiB and requires at least 70% of the class's
executable capacity to remain. The iOS device and the macOS product charge the
store and per-carrier scratch before sizing the engines' code pools. Code-map
recording compiles each destination directly so every page digest is
represented.

With a folder and a 32-byte key (`--x86-code-cache=DIR` with
`--x86-code-cache-key-fd=N`) the store also keeps units in files there for
later starts of the same build (`translated_code_files.cpp`). The emulator reads
the key from that inherited descriptor once, closes it, and keeps the key for
its in-process restarts. The files are data, never mapped executable: a unit is
copied out, matched against the guest's bytes and used only when its keyed tag
verifies over that copy, at every use, and anything else is a miss. The build's
image UUID enters the tag keys, so a new build removes the old files. Writing
stops at 256 MiB; once half full only a unit translated a second time is
written, and an open removes the files that served least recently. What the
file tier keeps in memory (index, write buffers, filter and records, 14 MiB at
the most) comes out of the store's memory, so the funding above does not
change. A measurement may set 512 or 1024 MiB at launch
(`translated_code_files_config.hpp`), which takes 22 or 38 MiB of the store's
memory. The folder is a cache: each file stands alone, so what the system
removes while the application is not running is a miss, and a write that keeps
failing, as on a full disk, ends writing for the run. The writer makes
`translated.opened` in the folder before it reads anything there, and ending
the store waits for the writer at most 10 s. Without both options there is no
file tier.

## Counts for the session record

Each engine counts what it compiles, places, evicts, gives up, loses and keeps
when it drops only changed pages, outside translated code, and times one store
request in 64
([`x86_jit_figures.hpp`](../../../platform/x86_jit_figures.hpp)). The
[session record](../../../runtime/session_record.hpp) reads them at its
checkpoints.

## State at every exit

GPRs, `RFLAGS`, vectors, x87 stack and `TOP` are precise at every exit, and
faults leave state as the instruction found it — with two gaps pinned by
`x86-64-jit-retirement`: a faulting read-modify-write store (and `ST(0)` store
x87 status / `VCVTPS2PH` MXCSR) may report modified flags, and a failed split
`CMPXCHG` writes back its read copy. Single-step (`RFLAGS.TF`) retires one
instruction (or one string-repeat iteration). Fetch faults at
`DARWIN_UML_SIGRETURN_TRAMPOLINE` become `rt_sigreturn` in the runtime seam.

## Guest-visible model

- CPUID comes from `../cpuid.hpp`; AVX/AVX2 lower to 128-bit pairs without
  256-bit SVE; x87 is 80-bit; `RDRAND`/`RDSEED` read host CSPRNG.
- Refused encodings, FEXCore escapes `0F 3E`/`0F 3F` and AMD 3DNow!/FEMMS/SSE4a/CLZERO
  raise `#UD`. System instructions follow the gadget engine's
  [model](../gadgets/README.md#guest-visible-model).
- SIMD FP follows each operation with `EmbedderFPCheck` and falls back to
  `../fp_model.cpp` where arm64 differs; FEXCore's `FEAT_AFP` path stays off
  ([optimization history](../../../../docs/optimization-history.md#floating-point-control-features)).
- Contexts are keyed by FP/exception mode (`DAZ`/`FTZ`, unmasked `MXCSR`/x87,
  `RFLAGS.AC`); mode-changing instructions end the dispatch. `MXCSR`, inexact
  flags, enabled exceptions (`#XM`, `#MF`, `#AC`), x87 transcendentals and
  deviations match the gadget engine's
  [floating-point environment](../gadgets/README.md#floating-point-environment)
  and [exceptions](../gadgets/README.md#exceptions-the-guest-enables), except
  the JIT checks `#AC` on every access.

## Memory order

The JIT enforces x86 TSO (and fences `REP MOVS`/`STOS`) when the kernel marks
the address space shared (`DARWIN_UML_DISPATCH_MM_SHARED`,
[common kernel README](../../../../kernel/common/README.md)) and drops TSO
elsewhere; `MFENCE`, `LOCK` and `XCHG` stay full barriers in both. No switch
overrides the mark; `UML_X86_MM_SHARED_LOG` logs mark transitions and
`x86-64-jit-store-order` pins cross-thread ordering.

## Code map

`DARWIN_UML_X86_JIT_CODE_MAP` (or `FexEngineOptions::code_map_path`) names a
file to which every context appends each compiled block as the content digest
of its entry's page and the entry's offset
([`code_page_digest.hpp`](../code_page_digest.hpp)).
[`tests/perf/symbolize_x86_guest_samples.py`](../../../../tests/perf/symbolize_x86_guest_samples.py)
places the entries in the files of an image by that digest.

## Build and test

```sh
cmake --workflow --preset check-unit
```

Focused tests (macOS): `ctest -R '^x86-64-(jit|tier)-'`,
`x86-64-jit-instruction-corpus` and `x86-64-jit-sse-exactness`.
[`jit_corpus_exclusions.tsv`](../../../../tests/unit/x86_64/jit_corpus_exclusions.tsv)
tracks known failures and fails if a listed record passes (remove rows when
fixing). See [`docs/testing.md`](../../../../docs/testing.md#x86-instruction-conformance).
