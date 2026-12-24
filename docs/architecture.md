# Architecture

This document states the boundaries and cross-module contracts an agent must
not break. Exact values (budgets, deadlines, sizes, option lists) live in the
header, script or test named beside each rule.

## Dependency direction

The enforced first-party dependency direction is:

```text
app -> emulator / device
emulator -> runtime / device / api
runtime -> cpu / memory / device contracts / platform
cpu -> memory / platform
memory -> platform
device -> memory / platform
```

`darwin/CMakeLists.txt` composes owning subdirectories; each module owns its
targets and source manifest. The neutral CPU factory selects the gadget or JIT
adapter; engines never depend on one another, and shared CPU code depends on
neither (`architecture-audit` enforces target engine kinds and textual
includes).

An emulator archive is self-contained: CMake merges object libraries rather
than linking static archives, and `scripts/build-xcframework.sh` rejects
undefined first-party symbols or exported `uml_emulator_` symbols outside
`darwin/api/include/uml`. Assembly-visible CPU and TLB layout lives in
`darwin/cpu/arm64/layout/assembly_offsets.h`, and the offsets that are no input
of the AOT artifact in `darwin/cpu/arm64/layout/tlb_victim.h`; test-only hooks
stay in test/support targets.

## Runtime ownership

Each `uml_emulator` handle owns its runtime context, engine selection, stop
state and copied network callback table, and admits one run at a time. Runs
across handles serialize through a process address-space gate because an
embedded kernel's fixed host mappings cannot be shared; callers own provider
lifetimes.

A process runs one guest at a time with one JIT cache budget and guest CPU
count. Once a kernel claims guest RAM, later runs are refused until the guest
is handed back (`runtime/guest_hand_back`): automatically on the next run after
a guest restart, or via `uml_emulator_release_guest` after clean power-off or
halt. Failed or host-stopped guests require a fresh process.
`uml_emulator_get_run_end` reports how the run ended plus console-observed
Android boot status (`boot_completed`, `init_observed`). Hand-back refuses with
`UML_EMULATOR_RUNTIME_ERROR` while any host service borrows guest RAM or a
kernel thread runs; otherwise it restores loader resources, signal state,
guest-file records, guest RAM reservation and engine
[domain heaps](#domain-heaps).

## Memory and executable code

All products use a 128 TiB sparse software-MMU guest task range and 4 KiB guest
pages on 16 KiB Apple host pages. The native kernel window
(`runtime/native_kernel_layout.hpp`) is reserved once for the process lifetime:
guest pages map with `MAP_FIXED` and release back to protectionless
reservations (never `munmap`). Pre-boot layout, heap-region and RAM-mapping
trials roll back temporary window growth on failure and return
`-UML_EMULATOR_OUT_OF_MEMORY` (`emulator/src/start_refusal.hpp`), leaving the
process's guest unspent (`KERNARIUM_RUNTIME_RESULT_MEMORY_REFUSED` in
Kernarium). Borrowed guest RAM stays mapped until the last host-service view
releases; disks stay file-backed.

`mem=` is a ceiling, not a reservation: the guest dynamically commits and
releases RAM (`memory/guest_ram_commitment.cpp`), leaving the process footprint
on release (physical iOS wires committed pages except during
[hibernation](#hibernation)). Page-cache trimming happens only on host request
(`uml_emulator_trim_page_cache()`, quiesce, or gradual trimming). Host GPU
memory is separate from guest RAM, and there is no Virtio balloon device.
Kernel-range TLB flushes (`flush_tlb_kernel_range()`) panic on persistent host
failure; software-MMU batches reject concurrent invalidations.

Where the host's C++ code copies guest memory, for an engine (an instruction
fetch included) or for a kernel's write to user memory, each naturally aligned
element is one load or one store (`memory/guest_copy.hpp`), so another vCPU never
reads it half old and half new.

**Memory pressure.** Only critical system pressure acts
(`runtime/memory_pressure_response.hpp`): it enables the guest's gradual
page-cache trimmer (never a frame-stalling full trim) and frees host GPU driver
caches. Warning, normal, or a quiet-period return turns pressure trimming off
without disturbing application-requested trimming
(`uml_emulator_set_page_cache_trimming`). Quiesced guests are skipped and
updated on resume; transient failures retry with bounded attempts. Every level
is reported in order to the application (`set_memory_pressure_callback`) with
rate-limited stderr diagnostics.

**Budgets.** The launch's planning limit `L` drives the fixed host GPU budget
`B` (`platform/gpu_budget.hpp`). By default `L` is the process memory limit
(`platform::process_memory_limit_bytes()`), simulated on macOS via
`--memory-limit=` and `runtime/virtual_jetsam.hpp`.

```text
B = max(L - A - G - E - S, 352 MiB)
E(v, G) = c(v, G) + x(v) + 4 MiB * v + E_rest
c(v, G) = min(derive_budget(G, L), cap(v))      (cap applies only when L is set)
```

`G` is guest RAM, `E` guest-side host memory (gadget cache budget `c`, burst
excess `x`, per-vCPU tag tables and `E_rest`), `A` app ceiling and `S` headroom;
without `L`, `B = G` and JIT cache defaults to `G / 2` (with `L`, JIT cache is
`c(v, G)`). Launches under the 352 MiB floor warn rather than fail. Live camera
sessions subtract their reserve (`device/camera/camera_tiers.hpp`) from `B` to
form the GPU pool (a zero pool refuses launch); [`graphics.md`](graphics.md)
owns what `B` bounds.

`runtime/guest_memory_budget.hpp` is the single source of truth for admitted
guest RAM sizes (`G_max(v)`, conservative and default RAM, and host ceilings),
shared by the runtime, loader and iOS apps. On iOS apps signed without Extended
Virtual Addressing, the loader measures available contiguous address space at
launch (`platform/apple/os_address_space.hpp`,
`platform/apple/os_process_entitlements.hpp`) and bounds the ceiling accordingly;
a limited address space offers no more than 1536 MiB
(`limited_address_space_guest_memory_maximum_mib`), and a saved guest above it is
taken down to it when it loads.
The application vCPU default and limit (`application_vcpu_limit`) is physical
cores capped at 8 (`emulator/src/options.hpp`; explicit `ncpus=` on macOS
launchers overrides).

### Domain heaps

Guest metadata (MMU indexes, native address-space state, engine program/record
tables, batch plans) allocates from per-domain heaps (`memory/domain_heap.hpp`)
carved from a reserved region and freed whole on owner retirement rather than
the default malloc zone. GPU, Metal, system frameworks, devices, process
objects and arm64 code-holder tables stay in the default zone.

### x86-64 frame accounting

Compiled only for the x86-64 guest, `memory/mmu/frame_accounting.hpp` tracks
per-4-KiB-frame writable locations, registered code holders and generation
flush serials (metadata in the domain heap, stripe-locked with no allocation
under lock) so aliased writes, kernel remote writes
(`darwin_uml_vm_invalidate_code_frame()`), `invalidate_code()`, and x86 kernel
page-cache writes (`flush_dcache_folio()`/`flush_dcache_page()`) publish to
every holder of the frame. Three limits remain: kernel stores into
user-supplied `IORING_SETUP_NO_MMAP` rings are unannounced, softirq loop-device
EOF zero-fills are warned once and unannounced, and post-write announcement
leaves a brief window for another vCPU's already-started instructions.
`UML_X86_ACCOUNTING_LOG` appends process counts at run end.

### Executable code

Gadget streams, MMU backing and shadow mappings are non-executable data. Only
`darwin/cpu/jit_memory/executable_memory.cpp` may allocate executable memory,
publish RW-to-RX pages, toggle JIT write protection or flush instruction
caches; arm64 JIT and FEXCore reach executable memory solely through it,
enforced by target engine kinds and `architecture-audit`. The sole exception is
Mesa llvmpipe's LLVM JIT, under Mesa's OpenGL and its lavapipe Vulkan driver,
in the iOS Simulator product (rejected in macOS and iOS device packaging). On macOS, JIT memory allocates from a near-image window.

The [x86-64 JIT cache class](../darwin/cpu/x86_64/jit/README.md)
funds its process store and per-carrier scratch. The iOS device and the macOS
x86-64 product reserve that charge before deriving the native geometry. On
macOS that product takes an iOS device's sizes, the iPad mini 8's unless
`--jit-device=` names another.

On physical iOS devices (`UML_IOS_DEBUGGER_JIT`), where `MAP_JIT` is
unavailable without a debugger launch, `cpu/jit_memory/executable_memory.cpp`
prepares one wired RX region via an attached debugger (`prepare_debugger_region`), sized
once per process from the first guest's JIT cache budget, and retires
writable-alias PTEs (`retire_written_pages`) so pages are charged once in the
footprint. The debugger-prepared region never exceeds 400 MiB.
A debugger that leaves without preparing usable pages can be replaced in the
same process.
`jit_matches_prepared` checks whether a guest configuration matches
the prepared region; starts that cannot use JIT fall back cleanly to gadgets
(Andarium selects explicitly via `use_jit`, ignoring
`KERNARIUM_EXECUTION_ENGINE`). The region serves the arm64 runtimes' JIT arena
and the `KRuntime_X86_64_*` runtime's FEXCore alike, both writing through
`writable_alias`. The debugger protocol (`brk #0xf00d`, `P_TRACED`
and `SIGTRAP` handling) is served by StikDebug and
`tests/integration/support/ios_jit_debugger.py`.

Embedded kernels live in a host-page-aligned Mach-O `__TEXT,__uml_elf` section
run in place (immutable executable pages aliased, data/BSS copied; writable
executable segments or text relocations rejected; AArch64 images only).
Kernarium embeds all selectable runtime frameworks and loads one flavour per
process.

Minimum deployment targets are macOS 27.0 and iOS/Simulator 26.0
(`cmake/toolchains/Apple.cmake`; iPad apps set `LSMinimumSystemVersion` to
27.0); newer iOS APIs sit behind availability checks. Apple products consume
accepted prebuilt kernel bundles (arm64 mainline, x86_64 mainline slice,
and `android-6.18` mainline Android artifact) and never invoke Kbuild.
Kernarium and Andarium ([`../Kernarium/README.md`](../Kernarium/README.md),
[`../Andarium/README.md`](../Andarium/README.md)) run on iOS devices, Macs in
Designed for iPad mode, and Simulator with the CPU renderer
([`graphics.md`](graphics.md)).

## CPU execution and scheduling

Darwin owns one persistent carrier pthread per configured vCPU
(`uml-vcpu-N-carrier`); Linux tasks migrate on guest kernel stacks without
creating host threads. An embedded run returns only after joining all carriers
and stopping the RTC alarm helper.

**Exit contract.** Because iOS apps and XCTest can call `exit()` while carriers
still run, state touched by carriers until process exit must be
constant-initialized or never destroyed (`arm64-gadget-exit`).

Darwin signals wake carriers rather than executing Linux IPIs asynchronously.
Application and launcher threads keep `SIGALRM` blocked (only vCPU0 unmasks it
for calibration; Kernarium runs guests on `uml-launcher`, never main). Before
unmapping the kernel image, the loader disarms `ITIMER_REAL`, discards pending
kernel-handled signals and restores host signal dispositions and masks.

Two selectable arm64 engines exist: data-only gadgets and native JIT. Both must
agree on exceptions, fault priority, retirement and advertised features against
the A64 corpus. JIT semantic slow paths stay inside the JIT (never invoking
gadgets) and treat unrouted words as fatal internal errors; per-engine rules
live in [`../darwin/cpu/arm64/gadgets/README.md`](../darwin/cpu/arm64/gadgets/README.md)
and [`../darwin/cpu/arm64/jit/README.md`](../darwin/cpu/arm64/jit/README.md)
(FP trap-enable semantics: `darwin/cpu/arm64/detail/floating_exception.hpp`;
A64 compiler: `darwin/cpu/arm64/jit/v2/`).

Arm64 and x86-64 gadget code each occupy a pinned region ordered first in
`__TEXT,__text` by `UML::GadgetRegionLayout` (`darwin/cpu/arm64/gadgets/engine.S`,
`darwin/cpu/x86_64/gadgets/engine/region.inc`,
[`../darwin/cpu/x86_64/gadgets/README.md`](../darwin/cpu/x86_64/gadgets/README.md)),
using Mach-O `L` temporary labels within 8 MiB of a named symbol.

Data-alignment faults preserve effective address and PC and deliver
`SIGBUS/BUS_ADRALN`. Both engines advertise USCAT iff the host has `FEAT_LSE2`
(16-byte-granule misaligned atomics succeed; cross-granule accesses fault).

**Exclusive monitor.** Load/store-exclusive loops make progress across TLB
misses (`engine/exclusive.inc`, JIT 16-byte-granule software reservations plus
fused native pairs with side-exit rollback so no exit silently clears the
monitor). The monitor clears on store-exclusive, `CLREX`, exceptions, or stores
to the reserved granule. JIT software reservations also age out under
`cpu/arm64/jit/jit_reservation_life.hpp` so abandoned pairs stop forcing store
tracking and blocking AOT, exempting sites on retry so valid long pairs
complete.

Both engines complete `WFE`/`WFI` immediately and treat `SEV`/`SEVL` as NOPs
(deliberately deviating from arm64 Linux's EL0 `WFI` `SIGILL`, so `AT_HWCAP`
always advertises `EVTSTRM`).

### SME and SVE

The SME profile (`cpu/arm64/sme_profile.hpp`) runs at the host's streaming
vector length (`DARWIN_UML_GUEST_SME=0` disables) and advertises SME1 only;
only M4 64-byte SVL is hardware-validated and iOS SME is unvalidated on
hardware. Non-streaming SVE is absent and unadvertised (`platform::without_sve`)
except the deliberate SM=0 128-bit vector-length family
(`cpu/arm64/detail/sm0_vector_length.hpp`) needed by armv9-a locally-streaming
code.

### AArch32 and top-byte ignore

Both arm64 engines run Armv8-A AArch32 EL0 (`cpu/arm64/aarch32/a32_profile.hpp`,
A32/T32 with VFPv4-D32 and Advanced SIMD) using ISA-tagged PC keys
(`cpu/arm64/aarch32/guest_key.hpp`) and host-derived compat `AT_HWCAP*`.
Invalid entry states and >32-bit fault addresses are fatal. One shared decoder
and C++ semantic library (`cpu/arm64/aarch32/semantics.hpp`,
[`../darwin/cpu/arm64/aarch32/README.md`](../darwin/cpu/arm64/aarch32/README.md))
serve both engines without depending on either; unrouted words are fatal.

Top-byte ignore is on unless `--guest-no-top-byte-ignore` is passed: engines
strip data-address tags before translation, so kernel `segv()` does not untag
and exposes the tagged-address ABI only while TBI is active
([`../kernel/common/README.md`](../kernel/common/README.md)).

### x86-64 userspace

The 4 KiB x86 compatibility slice runs a native arm64 kernel with x86_64 and
i386 userspace (no arm64 userspace) on data-only gadgets by default
([`../darwin/cpu/x86_64/gadgets/README.md`](../darwin/cpu/x86_64/gadgets/README.md))
over shared `uml_x86_64_target`, validated against the pinned FEX corpora
(AVX-512+, RTM/MPX, 16-bit code segments and privileged/virtualization
instructions are excluded). Normal mainline and Android kernels carry no x86_64
overlay.

The slice is a macOS executable and, on the iOS device and Simulator, the
Kernarium runtime `KRuntime_X86_64_6_18_4K` (guest flavour
`KERNARIUM_RUNTIME_GUEST_LINUX_X86_64`), which boots as the Linux runtime does
from the x86_64 boot base. Both iOS builds run the gadget engine. The `ios-x86`
dependency prefix carries SoftFloat and Cephes, and on the device FEXCore.

On macOS `--execution-engine jit` selects embedded FEXCore
([`../darwin/cpu/x86_64/jit/README.md`](../darwin/cpu/x86_64/jit/README.md)),
and the iOS device runtime also holds it, which a start uses only when a
debugger has prepared the executable-memory region
([Executable code](#executable-code)). Only the `macos` and the device `ios-x86`
prefixes carry FEXCore and only those two products link it;
`UML_BUILD_X86_64_JIT` is rejected elsewhere. `architecture-audit`,
`scripts/check-no-fexcore.py` and `scripts/check-no-x86-engine.py` keep FEXCore
out of every other tree and package (the Simulator runtime's slice may carry
FEX's numeric library `FEXCore::cephes_128bit`, which the gadget engine links,
and nothing else of it) and the x86-64 engine out of every package but the
x86_64 runtime. The Kernarium and Andarium archives carry neither; an
application that embeds the x86-64 runtime (Deckarium) is held to the same as
the runtime (`--x86-64-application`).

### Translation caches and guest debugging

Translation caches are address-space-scoped and tied to their runtime memory
domain ([`../darwin/README.md`](../darwin/README.md)). Single-stepping sets
`PSTATE.SS` / `RFLAGS.TF` so every engine retires one instruction and reports
`SIGTRAP`. Kernel remote writes (`ptrace`, `/proc/pid/mem`, `process_vm_writev`)
call `darwin_uml_vm_invalidate_code_frame()` naming the frame; AArch32
`cacheflush()` calls `darwin_uml_vm_invalidate_code()`.

For cross-process arm64 `IC IVAU` and remote writes, each mapped-backing frame
carries an atomic holder word (`darwin/memory/mmu/code_holders.hpp`, ordinary
allocator): instruction fetch registers before reading bytes, and sync/remote
writes move the code-page stamp, take the word and publish whole-space
invalidations to the generations it names (to every live generation on overflow
or unnamed frames). A generation whose own code synchronization finds the word
naming it alone, with the one guest page it fetched the frame at, is told of
that page and of the page it synchronized. x86 engines use
[x86-64 frame accounting](#x86-64-frame-accounting) instead.

The x86-only product publishes mapping changes to translated code when the
departing frame may have a code holder. Map replacement, unmap and loss of
execute still advance the backing stamp and retire cached address translations.
Code histories use host pages made resident by publication. The x86 JIT
runtime keeps a deeper history for its replay buffer and marks changed pages
for a vCPU that has fallen further behind than it reaches. There the writers
of one history take turns and count a change after writing its record, so a
reader never finds a counted change it cannot read; other builds publish
without waiting.

### Ahead-of-time code

`tools/aot` rewrites the Android image's arm64 libraries
(`tools/aot/libraries.txt`) and compiled `boot*.oat` code into one read-only,
relocation-free blob wrapped in `UmlArm64Aot.framework` (no data segment, no
executable allocation), built as an accepted release artifact
(`android/lineage-24/metadata/accepted-aot.env`; `UML_AOT_MODE=AUTO|ON|OFF`).
`darwin/cpu/arm64/aot` is `shared` CPU code instantiated by both arm64 engines
via `cpu/arm64/aot/aot_entry_loop.hpp`, reaching memory only through the
executor's TLB and `StaticGuestMemory::fetch`.

- **Selection and release binding:** Enabled when a build carries the blob and
  its release ID, manifest SHA-256 and system SHA-256 match the booted release
  (`--aot-release=`, refused by Linux launchers; overridden by `--aot=on|off`,
  `DARWIN_UML_AOT=0`, or iOS `android_aot_disabled`). Decided once per guest
  session before executors exist; every start logs one public-only status line
  to stderr (`cpu/arm64/aot/aot_start_line.hpp`). Andarium Release archives
  include AOT only when `LINEAGE24_ACCEPTED_AOT_ARCHIVES=yes`, verified by
  `scripts/check-embedded-artifacts.py --aot`.
- **Memory and budget:** Per-executor binder tables live in one bounded mapping
  (`UML_AOT_PAGE_STATE_RING`). JIT runs charge AOT tables out of the JIT cache
  budget before deriving executor shares (falling back to JIT-only if the
  remainder is too small); gadgets charge nothing to a JIT budget.
- **Verification and shared verdicts:** Every guest text page authorizes native
  entry only when its mapping carries the kernel's immutable flag (`guest_code`
  bit 1) and its full untruncated SHA-256 (`CC_SHA256`) matches the blob's
  stored hash, registering as a frame holder before reading stamps so code sync
  and remote writes invalidate it. Cross-library branches resolve via a
  per-executor cross table and verify target pages. Verified immutable physical
  pages may share verdicts across address spaces keyed by frame identity and
  epoch.
- **Execution boundary:** Enters only in canonical engine-equivalent state (no
  single-step, `PSTATE.SM=0`, no FP traps or AFP controls, no open exclusive
  monitor, TBI on, 16-byte SP); uninlined instructions and faults exit cleanly
  to the engine, and `SVC` exits directly. Dispatch series are bounded in
  entries and instructions (`cpu/arm64/aot/aot_entry_loop.hpp`) so interrupts,
  shootdowns and stops are polled promptly; the JIT host refuses AOT while any
  vCPU holds a reservation. FP/SIMD runs under guest `FPCR`/`FPSR`.
- **Illegal instruction:** The host runs the I8MM instructions of rewritten code
  natively. Only a host without FEAT_I8MM installs a SIGILL handler (decided at
  a boot's first entry); a host with it leaves SIGILL alone and its entries do
  no extra work. There, a trap whose saved syndrome is exactly the undefined
  instruction, at one of those words, taken on the stack of an entry in
  progress, is the guest's illegal instruction at that guest address, for that
  vCPU thread alone, on both engines (`Reason::illegal`; the engine never steps
  it). An executor leases one slot of a fixed table at its first entry and
  keeps it until its binder is destroyed, so the limit (256) is the live
  executors that have entered, not the entries running at one time; with no
  slot free, or inside an entry of the same executor, there is no AOT entry and
  the engine runs the code itself. The handler matches the saved stack against
  the frames of the slots in use before it reads anything through it, and marks
  the nearest only. It reads no thread-local data and allocates nothing. Every other SIGILL goes to the disposition in place
  before, published once per install with its mask and flags (`SA_RESTART`
  included): a handler is called, a sent signal that was ignored stays ignored,
  and the default ends the process, as does an ignored trap of any
  instruction-trap class (which would otherwise run again for ever). The
  accepted residual is a signal sent from another thread that arrives by
  interrupt on a core whose last trap was an undefined instruction: on one of
  those words it is taken as the trap, and elsewhere, under a default or
  ignored disposition, it takes the path of a trap.
- **Diagnostics isolation:** `UML_AOT_DIAGNOSTICS` (default off) compiles
  separate instrumented AOT and MMU targets; product targets carry none
  (enforced by `scripts/check-no-aot-diagnostics.py`), and vCPU threads never
  allocate or do file I/O inside rewritten code.

Build and tests: [`../tools/aot/README.md`](../tools/aot/README.md).

## Kernel and Android ownership

`kernel/mainline-6.18` owns pinned source identity, configuration, patch series
and standalone build policy for both Linux and Android kernels; `kernel/common`
owns shared contracts. Apple CMake imports compact artifacts and checks bridge
ABI, product family, `6.18` series and 4 KiB page size only.

`android/lineage-24` owns the Android product, static GPT layout, ramdisks,
rootfs release and producer tools; kernel and rootfs releases are selected
independently. Apple emulator builds consume only the Android kernel artifact.
Guest bundles, disk capacity and compressed delivery belong to the application
([`../Kernarium/README.md`](../Kernarium/README.md)); runtime frameworks reject
GPT/file size mismatches without rewriting either.

## Devices and graphics

`darwin/device/vhost_user` owns connection framing and deferred used-ring
publication; device providers are independent (only GPU depends on
`UML_BUILD_GPU`). Disabled rings drop request buffers and reset devices with
deferred requests unless the device opts to keep them
(`keepsDeferredRequestsWhileDisabled()`: GPU, video, camera), delivering
completions in order on re-enable; a device whose ring resumes is told
(`ringEnabledAgain()`: the stylus leads with its neutral report);
`GET_FEATURES` after teardown resets such devices and retires disabled rings. Synchronous backend-request waits use a
bounded poll budget (`backendAcknowledgementBound` in
`device/vhost_user/vhost_user_server.hpp`); GPU queue-call notifications stay
non-blocking so renderer timers keep running.

Launchers own in-process guest endpoints during boot construction and give
them to the emulator with each run attempt. The emulator transfers them at
kernel entry and closes them on earlier refusal. A restart retry retires the
refused attempt's services and constructs fresh endpoints.
In-process services report startup waits every 30 seconds on a best-effort basis.

**Idle transport and request gate.** In-process transports block while idle
(`device/vhost_user/in_process_vhost_user_service.hpp`), waking only on guest
messages, device event descriptors, the request gate, `stop()`, or 100 ms
config-change retries; devices must signal their event descriptor for
non-guest-initiated work. A request gate (`device/vhost_user/request_gate.hpp`)
lets callers hold requests (used by Kernarium on iOS backgrounding so Metal is
not touched after GPU revocation; GPU parks unanswerable requests;
`holdWhenQuiet()` closes once requests are idle and the device has drained
what it queued to the host GPU, or at deadline). On
`darwin_uml_guest_shutdown()`, a closed GPU gate switches to discarding so a
shutting-down guest cannot hang.

Subsystem contracts: [video](../darwin/device/video/README.md),
[vsock](../darwin/device/vsock/README.md) (host-to-guest only, e.g. `adbd`),
[GNSS](../darwin/device/gnss/README.md), and
[camera](../darwin/device/camera/README.md).

**Lost backend and control socket.** EOF or non-would-block errors on virtqueue
or backend-request descriptors break virtqueues and unregister the device
(`guest-vhost-user-backend-gone`), coordinated with teardown
(`guest-vhost-user-power-off`). Only console kicks request a reply; other kicks
are asynchronous so vCPUs with interrupts off never block on backends. GPU and
sound suppress kicks (`VRING_USED_F_NO_NOTIFY`) while draining; the guest
endpoint serves backend requests during any synchronous wait.

**Graphics and sound.** Graphics support, memory budgets and Vulkan boundaries
live in [`graphics.md`](graphics.md). Rendering stays off the UI thread with
bounded host writes into guest memory; the independent Venus route rides the
same deferred-fence pipeline with two-window fence expiry so wedged submissions
do not wedge guest shutdown. The in-process GPU service keeps display lifetime
separate from per-guest connections (`startNextConnection()` resets display to
idle across guest restarts; new guests' host-visible blobs are not guaranteed
zeroed). The sound device ([`../darwin/device/audio/README.md`](../darwin/device/audio/README.md))
exposes process-scoped background modes, audio activity callbacks, guest-hold
pausing and microphone control through the runtime API.

### Local stream sockets

On Apple hosts, never wait for EOF on a local (`AF_UNIX`) stream socket with a
blocking `read`/`recv`: `shutdown()` (`SHUT_WR`/`SHUT_RDWR`, or self-shutdown)
can lose the wakeup and block indefinitely (or yield false `EAGAIN` with
`SO_RCVTIMEO`). Always wait for readiness (`poll`, kqueue, Dispatch source, or
Python `socket.settimeout()`) before reading.

## Guest lifecycle

The platform tracks all writable host guest descriptors. `uml_emulator_sync()`,
`uml_emulator_quiesce()`, `uml_emulator_quiesce_resident()`,
`uml_emulator_resume()` and `uml_emulator_wake()` coordinate guest writeback,
page-cache trimming, Linux system suspend and host flushing (bounds and
protocol details live in
[`darwin/api/include/uml/emulator.h`](../darwin/api/include/uml/emulator.h) and
[`../kernel/common/README.md`](../kernel/common/README.md)). Unconfirmed or
timed-out suspends are aborted, never hibernated, and woken on resume
(mconsole `stop` halts only one vCPU and is never a fallback). Storage is
reported confirmed in `uml_emulator_settle` only on an explicit guest reply in
that call; applications never log "settled" otherwise. A guest's page cache is
host process memory, so `prepare_emulator_options` gives every guest a
two-second dirty-page expiry and flusher period
(`darwin/device/block/guest_writeback.hpp`); an abrupt end of the application
then loses only the newest writes, not half a minute of them.

An end of the process settles the host's GPU and video work in a bounded order
(the exit drain, in [`darwin/device/gpu`](../darwin/device/gpu/README.md)): the
macOS launcher's clean stop, the guest kernel's exit, a termination signal, a
fault, and on iOS the application's termination edge, which reaches the drain
through `settle_for_termination` of the runtime API after the guest is
quiesced.

Resume reports success after an accepted wake or when no wake was owed.
Android app forwards close before quiescence and reopen after a successful
resume.

Before driver teardown, the kernel reports power-off, halt or restart via
`darwin_uml_guest_shutdown()`. A kernel panic remaps kernel stack frames into
`__TEXT,__uml_elf` (`runtime/kernel_crash_frames`) for dSYM symbolization and
aborts.

**Session record and stall watch.** `--session-record=PATH` maintains a
fixed-layout in-place text file (`runtime/session_record.hpp`): `"running"`
from boot until overwritten by any in-process end (so lingering `"running"` at
next launch indicates external termination such as jetsam). A host fault ends
the record as `host-fault` before the signal is re-raised, a restart loop the
guard stopped as `restart-loop`, and a returned kernel keeps its status and the
loader's reason. Quoted console
output strips installation identifiers (`androidboot.serialno`, `adb_key`,
`timezone`, MAC addresses). An image guest's console and panic text name the
programs it runs, so its record quotes neither, nor a library's words: a host
fault keeps its signal and register values, the loader's reason is a fixed
one, and the state says why a boot that asked for the JIT runs on gadgets.
State checkpoints finish on their own file before the runtime reuses its
descriptor for the next session. Fixed slots carry
periodic memory/run-figures checkpoints, storage settle counts, camera
presentation/still failures,
numeric-only user-network counters ([`../darwin/README.md`](../darwin/README.md)),
vCPU stall events from `uml-stall-watch` (`runtime/stall_watch.hpp`), which
sleeps with no wakeups while all carriers are idle and calls no frameworks on
the watch thread, and long graphics waits from `uml-gpu-watch`
(`runtime/graphics_wait_watch.hpp`), which sleeps with no wakeups while the
graphics queue is idle and no Vulkan ring thread runs, and reads only the
figures the GPU service publishes (`platform/graphics_wait_figures.hpp`), the
service thread's stack and, while that thread waits on a queue of the GPU
driver's, the stacks of the driver's queue threads, and the CPU time of the
renderer's Vulkan ring threads, with the stack of one that has waited a second
inside a command.

**Restarts and background holds.** Because iOS cannot re-exec or respawn, a
restarting guest reboots in-process under a boot-loop guard
(`emulator/src/restart_loop_guard.hpp`,
`Kernarium/Runtime/KernariumRestartLoop.hpp`), re-reading Android's BCB
([`../android/lineage-24/README.md`](../android/lineage-24/README.md)) and
releasing the guest via `uml_emulator_release_guest` after clean power-off
of an Android or image guest. Backgrounding holds GPU requests (`set_gpu_hold`,
`hold_gpu_when_idle` in `Kernarium/Runtime/KernariumRuntime.h`) before
quiescing—blocking restarts while held and stopping Android camera video
streams first (`darwin/device/camera/README.md`) within the edge deadline.

**Disk locks and console.** Whole-file disk locks go through
`platform/guest_files`: macOS locks host files, while iOS/iPadOS/Simulator/Designed
for iPad track them in-process without host locks because iOS terminates
suspended apps holding file locks. Confirmed suspension holds guest threads and
releases locks; resume and stop reacquire and verify disk identity and metadata,
aborting the process on mismatch. The management console binds under a per-run
`0700` `uml-kern<pid>` directory (`uml_dir=`) cleaned up on exit and next launch,
refusing paths that exceed Darwin's `sun_path`. The host passes the guest one
end of a datagram socket pair (`mconsole.fd=`), and reaches a kernel that does
not take it over the path on one connected socket, one request at a time
(`darwin/device/mconsole`; a wake that aborts a suspend is the exception). A
caller that names `uml_dir=` itself owns the console, and the host sends the
guest nothing on it.

### Statistics

Guest load is read on demand with no background sampler:
`uml_emulator_get_statistics()` sums carrier CPU time and held guest RAM, and
`uml_emulator_get_guest_memory()` queries the console `mem` command (skipped
while quiesced or busy so it cannot wake a suspended guest). `--stats=<ms>`
prints the same on macOS; GPU budget, usage, refusals and per-process holders
live in [`graphics.md`](graphics.md).

### Hibernation

On physical iOS devices (where guest RAM is wired), a confirmed quiesce
hibernates guest RAM (`runtime/guest_hibernation.hpp`, controlled by
`--guest-hibernation=auto|off|on`). The order is strict:

- **Hold:** Mach-suspend all threads that can touch guest RAM (`uml-*` services
  and `runtime/kernel_threads`) only when none holds allocator, libc, runtime
  or guest-file-registry locks and the registered `guest_hold_participant` has
  yielded; timeout leaves the guest resident.
- **Write:** Stream held pages into an unlinked, unlocked `$TMPDIR` image in
  hashed chunks, evicting each from footprint.
- **Restore:** `uml_emulator_resume()` (and `uml_emulator_request_stop()`
  before stopping) restores and verifies every chunk before releasing threads
  and waking the guest.
- **Failure:** Any verification failure aborts the process without waking the
  guest.

Unconfirmed suspends, guests without a console, resident quiesces and
kept-running guests (Picture in Picture, background jobs) never hibernate, and
a guest's first hold state sticks across repeated quiesces.

## Tests and structural audit

Test suites and workflows live in [`testing.md`](testing.md).
`architecture-audit` validates the CMake File API graph, dependency direction,
implementation includes, source ownership (Xcode owns `Andarium/` and
`GuestHost/`), test registration, and absence of `x18` outside comments
(`arm64-emitted-registers` and `x86-64-jit-emitted-registers` check emitted
code). No C/C++ implementation file is included except by the gadget
composer, whose `.ipp` decode families stay in one compiler-visible translation
unit, and the host project has no C implementation except the external package
consumer `tests/consumer/apple/main.c`. Host/kernel ABI contracts live in
[`../kernel/common/abi`](../kernel/common/abi/) and fail closed on drift.
