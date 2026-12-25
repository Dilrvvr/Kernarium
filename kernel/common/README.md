# Shared kernel contracts

This directory holds source-family-independent kernel inputs and contracts
shared by every maintained kernel product:

- [`abi/`](abi/README.md): canonical plain-C host/kernel bridge, identity, and
  import policy;
- `config/darwin-uml.fragment`: shared base kernel configuration extended by
  each product overlay;
- `artifacts/`: prebuilt-kernel bundle schema, read-only verifier, and metadata
  parser;
- `patches/`: generated shared topic series applied first by every line;
- `tooling/`: series replay/export (`kernel_series.py`), fragment composition
  (`config-fragments.sh`), and the standalone build's console PTY check
  (`verify-console-input.py`);
- [`gpu/`](gpu/README.md), [`input/`](input/README.md), and
  [`video/`](video/README.md): private Virtio device wire contracts.

Pinned commits, overlays, toolchains, and build commands live in
[`mainline-6.18`](../mainline-6.18/README.md).

## Series model

Every product builds with `ARCH=um SUBARCH=arm64 UML_HOST_OS=Darwin` (including
the x86_64 userspace slice) and supports only the Darwin host (no
`arch/um/os-Linux` changes). Topics belong in `patches/` unless their behavior
depends on the guest OS or target product, in which case the owning versioned
README records why. Never edit generated patch files.

## Contracts

Each contract below states current guest/host behavior; patch commit messages
and header comments in [`abi/`](abi/) own implementation mechanics, and the
named `guest-*` / `kernel-darwin-*` tests enforce them.

## Console, signals and run end

- Console writes allocate no memory and never discard unread terminal input;
  closing a serial line never closes a host descriptor, and opening never
  blocks on a host reader (`guest-console-write-memory`,
  `guest-console-late-reader`). Queued serial output flushes before console
  text and before exitcalls close the line (`guest-console-queued-output`).
- Host-side kernel code uses `pthread_sigmask()` (never process-wide
  `sigprocmask()`) and fixed-arity bridge wrappers for variadic libc calls
  (enforced by `abi/bridge_imports.py`).
- `uml_curr_cpu()` reads a validated per-carrier Darwin TSD slot; any layout
  mismatch falls back and warns on stderr, which test harnesses treat as boot
  failure.
- Carriers report host signals (pc, fault address, ESR) except recovered
  nofault accesses (`guest-kernel-nofault`). Non-carrier host threads keep
  default fault signal actions and never run guest SIGALRM ticks; embedders
  should keep SIGALRM blocked on their own threads (`guest-run-end-stop`).
- Embedded runs return only after joining all carriers and stopping the RTC
  alarm helper (`guest-run-end-stop`). Before exitcalls run, the kernel reports
  clean shutdown reason (`power-off`, `halt`, `restart`) via
  `darwin_uml_guest_shutdown()`; panics abort without reporting.

## Machine description and host threads

- Every kernel exposes SMBIOS 3.0 tables in guest RAM (`Kernarium` /
  `Virtual Machine` / `Kernarium Virtual CPU`, BIOS version = kernel release,
  no serial/UUID) and omits `/dev/mem` so physical address 0 cannot expose the
  kernel image (`guest-kernel-dmi`).
- Kernel-created host threads name themselves (`uml-vcpu-N-carrier`,
  `uml-irq-notify` raised to user-initiated QoS by the host wrapper,
  `uml-rtc-alarm`; `guest-kernel-thread-names`). The kernel never alters the
  host process's session, process group, or controlling terminal
  (`guest-console-session`).

## Stack traces and user memory

- Stack traces walk frame pointers, so Darwin kernels require frame pointers to
  build; running remote vCPU tasks print no trace (`guest-kernel-nofault`).
- User string copies proceed page by page without overwriting past the
  terminator (`guest-user-strings`).
- Syscall uaccess reaches guest RAM only; mappings of other memory (such as
  Virtio-GPU shared-memory blobs) fail uaccess with `EFAULT` while remaining
  accessible to the user process (`guest-virtgpu-blob-uaccess`).

## arm64 task interface

- Arm64 tasks receive a `[vdso]` (`AT_SYSINFO_EHDR`) exporting
  `__kernel_clock_gettime`, `__kernel_gettimeofday`, and
  `__kernel_clock_getres` as syscalls (sealed when
  `CONFIG_MSEAL_SYSTEM_MAPPINGS` is set); AArch32 and x86_64-slice tasks have
  no vDSO (`guest-vdso-*`, `android-vdso`).
- Signal handlers without `SA_RESTORER` return via the read-only `[sigpage]`
  trampoline with native arm64 unwind frames (`guest-signal-unwind`); syscall
  restart applies only when the task is still in a syscall
  (`guest-signal-restart`); task stack pointers stay isolated
  (`guest-stack-pointer`).
- Ptrace syscall conventions match native arm64 (`PTRACE_SET_SYSCALL_INFO`,
  `NT_ARM_SYSTEM_CALL`, x7/r12 entry/exit; `guest-ptrace-syscall-args-*`), while
  the x86_64 slice keeps x86 conventions.
- On every slice a system call number is an `int` and -1 alone is no call: any
  other number without a call returns `ENOSYS`, and a call runs and restarts by
  the low half of its number.
- Only a pending signal restarts a call: without one, an `-ERESTART*` result
  that a tracer or a seccomp filter gave it reaches the program. On arm64 a
  call's number reads -1 once nothing can restart it.
- Arm64 tasks see `paca` and `pacg`. The four address keys stay disabled.
  Exec draws a generic key, children inherit it, and `PR_PAC_RESET_KEYS`
  can replace it. `PR_PAC_GET_ENABLED_KEYS` returns zero and
  `PR_PAC_SET_ENABLED_KEYS` accepts disable requests. Ptrace and core files
  expose the instruction and data PAC masks and the zero enabled-key mask.
- The tagged-address ABI (without MTE, and without tag bits in `si_addr`) is
  offered only while `darwin_uml_guest_top_byte_ignore()` is 1
  (`guest-tagged-addr-*`).
- When `darwin_uml_guest_sme_vector_length()` is non-zero, arm64 tasks receive
  fixed-SVL SME state (no non-streaming SVE: `NT_ARM_SVE` absent, `PR_SVE_*`
  returns `EINVAL`; `guest-sme-*`). Because XNU delivers signals without
  leaving streaming mode, SME carriers block SIGUSR1 and process-directed
  SIGINT/SIGTERM/SIGHUP/SIGQUIT/SIGCHLD throughout execution.

## Memory and address space

- The native mapping window holds guest RAM, an auxiliary vmalloc allowance,
  the vhost-user shared-memory reservation (`UML_NATIVE_VHOST_USER_SHMEM_RESERVATION`),
  and stub pages (`UML_NATIVE_STUB_PAGES`), sized identically on host and kernel;
  `mmap()` refuses user mappings entering it.
- Any non-`PROT_NONE` user mapping is readable by both userspace and uaccess
  (`guest-write-only-mapping`).
- The kernel negotiates `VHOST_USER_PROTOCOL_F_SHMEM_MAP` with a 1 GiB guarded
  aperture aligned to 16 KiB host pages for host-visible GPU blobs.
- Guest RAM commits on demand and releases free chunks via free-page reporting;
  a page never reaches its caller before commit returns (`guest-ram-commit-order`),
  and physical iOS wires only committed chunks. `page_cache_trim` reclaims
  inactive page cache above `page_cache_trim.floor_mb` only on mconsole `trim`
  commands (`guest-page-cache-trim`).
- User `mm` mappings replay in epoch-checked batches; `init_mm` shares a 16 KiB
  host slot only for four congruent 4 KiB PTEs (`guest-tlb-replay-runs`), so
  vmalloc/`vmap()` allocate in four-page vmap groups, `flush_cache_vunmap()`
  publishes private aliases, and io_uring rejects non-aligned user rings with
  `EINVAL` (`guest-kernel-user-shared-memory`, `guest-erofs-lz4`).
- Fork invalidates on the host only the parent's writable private VMAs; all
  other flushes cover the whole `mm` (`guest-fork-flush-*`, `guest-mmu-stress`).
- User code PTEs carry the immutable bit (`guest_code` bit 1, `abi/darwin_uml_memory.h`)
  only for up-to-date EROFS page-cache pages, enabling host AOT execution and
  cross-space verification sharing (`aot-guest-workloads`).
- Each carrier keeps one active address-space generation activated before
  uaccess, userspace entry, and fault retry (`kernel-darwin-userspace-generation`).
- In the x86_64 slice only (`UML_DARWIN_MM_SHARED`), guest entries carry
  `DARWIN_UML_DISPATCH_MM_SHARED` while the `mm` may be observed by another
  agent (`run_guest_x86_64_mm_shared.py`, `run_guest_x86_64_tso_litmus.py`), and
  pass LDT/`compat_tls` descriptors as documented in `abi/darwin_uml_abi.h`.

## CPU identity and AArch32

- Arm64 `/proc/cpuinfo` matches native 64-bit arm64 Linux with `Features`
  matching `AT_HWCAP`/`AT_HWCAP2` (`guest-gadgets-smoke`, `guest-jit-smoke`).
  The virtual CPU name is `Kernarium Virtual CPU` across `/proc/cpuinfo`,
  CPUID, SMBIOS, and Android `ro.soc.*` (verified by tooling).
- Arm64 kernels (mainline and Android; disabled in x86_64) run AArch32 tasks
  when `darwin_uml_guest_compat_hwcap()` is non-zero (`tests/integration/aarch32`);
  otherwise 32-bit ELFs return `ENOEXEC`, `PER_LINUX32` returns `EINVAL`, and
  AArch32 entries are fatal. `abi.cp15_barrier` maps to
  `DARWIN_UML_DISPATCH_A32_CP15BEN`, `abi.swp` (default 0; Android sets 1)
  controls SWP/SWPB emulation, `SETEND BE` is always UNDEFINED, and `PER_LINUX32`
  reports `armv8l`.

## Scheduling and interrupts

- Darwin's cooperative scheduler services timers and IPIs at safe quiescent
  boundaries (`cond_resched()`, `schedule()`, retry/TLB walks). Idle vCPUs wait
  in one `kevent()` with a critical one-shot deadline timer, never blocking
  with pending IPIs (`kernel-darwin-ipi-drain`).
- The timer poll, the idle wait, and IRQ dispatch read the sleep-inclusive
  Darwin continuous clock and compare it only with deadlines made from it
  (`kernel-darwin-ipi-drain`). The guest's clocksource and scheduler clock
  stay on `CLOCK_MONOTONIC`, which follows the host's rate adjustment because
  a guest has no NTP; the persistent wall clock uses `CLOCK_REALTIME`.
- Host descriptor events are dispatched by one CPU at a time under a
  non-blocking token: CPU0 normally dispatches (and skips sleeping if its
  pre-idle dispatch handled an event, `kernel-darwin-irq-edge`), while another
  online CPU takes over if CPU0 has not dispatched for two ticks
  (`guest-irq-takeover`). `uml-irq-notify` wakes idle CPUs without taking
  CPU-held locks.
- The dispatch queue is registered and polled through `kevent64()` alone, and
  the poll that CPU0 makes on both sides of an idle wait passes
  `KEVENT_FLAG_IMMEDIATE`, so an empty question returns at once. A queue keeps
  the call flavour of its first use, and the other queues stay on `kevent()`.
  An event that is pending, arrives between the question and the wait, or
  arrives during the wait is handled, and a timer that falls due in between is
  not slept on (`kernel-darwin-irq-edge`, `kernel-darwin-idle-dispatch`). A
  poll that fails is reported once; one that is interrupted is asked again.
- Sleeping uaccess retries faults until refused or dying, and futex updates are
  atomic against native userspace on other vCPUs (`guest-futex-atomic`).

## Block devices and filesystems

- CRC32 and CRC32C, which check ext4 and btrfs, use the arm64 CRC32
  instructions on every slice without probing: every supported host is Armv8.1
  or later (`guest-kernel-crc32c`).
- Releasing ext4 inode preallocation allocates no memory, and index/extent-status
  inserts use non-failing atomic allocations (`guest-ext4-prealloc-reclaim`).
- Direct UBD images advertise discard ranges up to 128 MiB as host hole punches
  and accept/run requests without allocating memory (`guest-ubd-request-memory`);
  Apple launchers never use UML COW pairs.
- UBD reads and `iterate_bvec()` call `flush_dcache_page()` so x86-64 code
  pinned across reads (`O_DIRECT`, io_uring, loop) invalidates stale host
  translations (`run_guest_x86_64_pinned_code_write.py`).
- On host `ENOSPC`, direct UBD writes/flushes/write-zeroes back off and retry
  indefinitely while the guest runs (without triggering watchdogs or failing
  the filesystem) until space returns or exitcalls begin; discards and COW
  disks fail immediately, and a host stop does not wait (`kernel-darwin-ubd-hold`).

## Shutdown and device removal

- The UBD exitcall quiesces all disks before destroying its workqueue
  (`guest-ubd-poweroff`).
- Console halt/reboot, unbind, and lost vhost-user backends invoke driver
  removal without `device_shutdown()`. Virtio video removal resets the device,
  fails pending commands, and retains state until open files close
  (`guest-video-teardown`, `guest-video-late-answer`). Virtio-uml exitcalls
  cancel connection-broken work before removing devices so backend loss during
  power-off never double-unregisters (`guest-vhost-user-power-off`).

## Devices

- Darwin networking uses NAPI; the display-mapped absolute pointer is a direct
  touchscreen.
- Host location is exposed as `/dev/gnssN` (Virtio ID 65534;
  [`darwin/device/gnss/README.md`](../../darwin/device/gnss/README.md);
  `guest-gnss-receiver`), powered from first open to last close and not a wake
  source.
- Hot-pluggable Virtio-input keyboard, mouse, and pointer follow configuration
  changes and send the registration notice ([`input/README.md`](input/README.md);
  `guest-hardware-input`).
- Host cameras expose `/dev/video10`+ capture and metadata nodes (Virtio ID
  65533; [`video/README.md`](video/README.md#camera-device-id-65533);
  `guest-v4l2-capture`, `guest-v4l2-capture-suspend`).
- Virtio-GPU contracts:
  - PRIME exports are always read-write; a 3D device refuses foreign dma-buf
    imports with `-ENODEV` (do not restore the upstream stable change that
    routed foreign imports to the generic importer).
  - Resource/blob creation ioctls wait freezably for host status and fail with
    `-ENOMEM`/`-EINVAL` before creating a handle (`guest-virtgpu-blob-refusal`);
    classic 3D dma-bufs stay coherent around `DMA_BUF_IOCTL_SYNC`
    (`guest-gbm-dmabuf`).
  - CRTCs pace flips with a phase-preserving DRM vblank timer
    (`guest-drm-vblank`).
  - Context debug names end in `|pid=<tgid>|comm=<comm>` (initial PID
    namespace, truncated from the prefix to fit 64 bytes;
    [`docs/graphics.md`](../../docs/graphics.md#device-memory-budget);
    `guest-virtgpu-context-owner`).
  - With `VIRTIO_GPU_F_UML_MEMORY_REPORT` ([`gpu/README.md`](gpu/README.md)),
    `/sys/class/drm/card0/gpu_memory_report` (mode 0600) formats the host's
    latest report without blocking, accepts `arm <min_bytes> <min_idle_ms>`,
    `refresh`, and `disarm`, and signals updates via `sysfs_notify()`
    (`guest-virtgpu-memory-report`).
  - With `VIRTIO_GPU_F_UML_COLOR` and `CONFIG_DRM_VIRTIO_GPU_UML_COLOR`
    (default n, enabled for Android), each connector has the `Colorspace` and
    `HDR_OUTPUT_METADATA` properties, and an atomic commit that changes either
    queues `VIRTIO_GPU_CMD_UML_SET_SCANOUT_DESCRIPTION` before its own scanout
    update and flush, so the host applies the description to the flushes that
    follow it in control-queue order; a commit that changes nothing sends
    nothing, and the first commit after a resume sends one again (the host keeps
    it through a suspend). With `VIRTIO_GPU_F_UML_SCANOUT_10BIT` the primary plane also
    lists `XBGR2101010` and `ABGR2101010`. The connector refuses HDR metadata
    other than static type 1 with an EOTF of 0 to 3
    ([`gpu/README.md`](gpu/README.md#colour-description-virtio_gpu_f_uml_color)).
  - With `VIRTIO_GPU_F_UML_VIRGL_CTX_FENCE`, a DRM file whose Virgl context
    names no rings has its own fence timeline for its `EXECBUFFER` fences, so
    a client's fence is not signalled with, or after, another client's earlier
    one; a submission that takes another file's fence as an input waits for it
    in the ioctl, and a Venus context keeps its rings
    ([`gpu/README.md`](gpu/README.md#virgl-fence-timelines-virtio_gpu_f_uml_virgl_ctx_fence);
    `guest-virtgpu-fence-timeline`).
  - Pre-context handles attach on context creation; the primary plane accepts
    XRGB8888 and ARGB8888 (plus additional 32-bit RGB orders on
    [Android](../mainline-6.18/README.md#android-product)).
- In-band vhost-user kicks omit replies for every device except the console
  (which serves backend requests while waiting).
- Virtio sound runs elapsed-period work on a per-device real-time kthread
  worker (`virtsnd-<device>`), restarts substreams across suspend, and pads
  drain tails with silence (`guest-virtio-sound-suspend`).

## Suspend, wake and the management console

- Lifecycle quiesce uses full Linux system suspend via mconsole
  (`/tmp/uml-<umid>-mconsole` or `<uml_dir>/mconsole`, refusing paths over
  Darwin's 104-byte `sun_path`). Mconsole acknowledges suspend only at the
  suspend entry boundary (`suspended, synced` when `sync_on_suspend` ran,
  `suspended, not synced` when disabled, or `suspended` when answered by a
  guest-initiated suspend).
- With `mconsole.fd=<descriptor>` mconsole serves the connected Unix datagram
  socket that the host passes in and opens none of its own, and sends no
  notification: it greets with identifier 0, and each request (protocol 3)
  carries a non-zero identifier that its reply echoes. A request that is not
  whole, or carries no identifier, is dropped; one of another version is
  refused. A kernel without the parameter serves the path console (protocol 2).
  Neither end opens or closes a socket per request, which a Darwin host needs.
- Mconsole commands: `mem` replies `total=<n> available=<n> free=<n>` in bytes;
  `sync` runs asynchronously on its own work item and replies `synced in <n> ms`
  after writeback returns (independent of SysRq); `sysrq`/`stack` stream kernel
  console output and end with an explicit status line (`guest-mconsole-console-clients`).
- Mconsole, UML RTC alarm, VNC input, and wakeup-enabled vhost-user devices
  wake any suspend. Darwin networking wakes only guest-initiated suspends
  (`darwin_net_kern.guest_wake=0` disables it); Virtio input is not a wake
  source (the host sends an explicit wake with forwarded keys). `virt_wifi`
  stays associated across suspend via wake-on-WLAN.
- A client that closes while its reply is being sent leaves `ECONNRESET` on
  the console socket. It is no wake, and it does not cost the next reply
  (`kernel-darwin-irq-edge`, `kernel-darwin-mconsole-suspend`).
- A wake request arriving during or queued ahead of a host-requested suspend
  cancels it (`Suspend failed: -16`), and `-EBUSY` retries up to three times
  (assuming `CONFIG_PREEMPT_NONE=y`; `guest-suspend-holds`,
  `kernel-darwin-mconsole-suspend`).

## BPF

The kernel exposes BTF at `/sys/kernel/btf/vmlinux` for CO-RE and runs BPF on
the interpreter (no BPF JIT). Callback helpers (`bpf_loop`) share a fixed pool
of 1024 entry points (`ENOSPC` when exhausted); kfuncs (`bpf_wq`), tail calls
in programs with callbacks/subprograms, and `CONFIG_BPF_EVENTS` tracing types
are unavailable.
