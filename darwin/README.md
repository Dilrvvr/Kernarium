# Darwin UML host runtime

The arm64 Apple host that boots User-Mode Linux kernels: platform
capabilities, guest address spaces, CPU engines, devices, and the products that
compose them. [`../docs/architecture.md`](../docs/architecture.md) owns the
dependency direction and cross-module runtime contracts.

## Ownership

```text
api/       installed C API and ABI identity
include/   host copies of the host/Linux bridge and host-only guest contracts
platform/  Apple capabilities, VM, files, signals, sockets, camera, and
           hardware video encoder and decoder
memory/    guest address spaces, software MMU, and TLBs
cpu/       gadgets, JIT, executable memory, shared decode, and neutral
           engine selection
runtime/   guest-entry composition
device/    block, console, GPU, input, audio, video, camera, vsock, GNSS, and
           network providers, and the shared vhost-user transport
emulator/  options and product composition
app/macos/ standalone process adapter
app/initramfs/ host tool that writes a guest's per-run initramfs
```

Targets and source lists belong to these directories; `CMakeLists.txt` here
only composes them. Subsystem contracts live in the nearest README:
[platform](platform/README.md), the CPU engines
([arm64 gadgets](cpu/arm64/gadgets/README.md),
[arm64 JIT](cpu/arm64/jit/README.md),
[AArch32](cpu/arm64/aarch32/README.md),
[x86_64 gadgets](cpu/x86_64/gadgets/README.md),
[x86_64 JIT](cpu/x86_64/jit/README.md)), and the devices
([audio](device/audio/README.md), [block](device/block/README.md),
[video](device/video/README.md), [camera](device/camera/README.md),
[vsock](device/vsock/README.md), [GNSS](device/gnss/README.md)).

## Products and defaults

The standalone macOS application supports the arm64-userspace Linux kernel, the
separate x86_64-userspace kernel (`cmake --preset macos-x86_64`, defaulting to
`cgroup.memory=nokmem`), and the Android composition, all with 4 KiB guest
pages. Launcher `mem=` and `ncpus=` defaults live in `app/macos` (`ncpus=`
follows the [applications' vCPU limit](../docs/architecture.md#memory-and-executable-code));
explicit kernel arguments override them. The same x86_64 slice is the iOS
device and Simulator `KRuntime_X86_64_6_18_4K` runtime, which runs the gadget
engine and, on the device alone, the x86-64 JIT
([Kernarium](../Kernarium/README.md#runtimes-and-runs)).

Each macOS executable embeds an `Info.plist` (`app/macos/Info.plist.in`) naming
its bundle identifier for the [Metal shader cache](../docs/graphics.md#metal-shader-cache).
Privacy permissions use code-signing identifier `uml-darwin` (attributed to the
launching app/terminal) unless re-signed with `codesign` to bind the bundle
identifier.

To time first shader compiles, give a test launcher (`uml-darwin-input-test`
and its like) `--cold-metal-cache`: the launch compiles into an empty Metal
shader cache of its own and removes it as it ends, leaving the launchers'
shared cache as it is. Product launchers refuse the option.

The emulator library chooses no guest init or network. Linux products embed the
boot base archive and build a per-run initramfs unless `init=` or `initrd=` is
passed ([boot ramdisk contract](../tools/rootfs/boot-ramdisk/README.md)). The
Android macOS composition consumes an Android kernel artifact, takes a rootfs
directory and one directly writable GPT image, and never discovers Linux
desktop images. Kernarium's iOS frameworks and defaults live in
[`../Kernarium/README.md`](../Kernarium/README.md).

## Runtime, memory, and kernel loading

Owned by [`../docs/architecture.md`](../docs/architecture.md):
[runtime ownership](../docs/architecture.md#runtime-ownership),
[memory and executable code](../docs/architecture.md#memory-and-executable-code),
and [CPU execution and scheduling](../docs/architecture.md#cpu-execution-and-scheduling).

## CPU engines

Engine selection, executable-memory ownership, JIT slow-path boundaries and the
x86_64 profile are in [architecture](../docs/architecture.md#cpu-execution-and-scheduling);
lowering contracts are in each engine's README. Shared cache contracts:

- **Gadget cache and sharing.** Slots index per-address-space arenas tagged by
  resident space ID (`cpu/gadget_cache_geometry.hpp`; uncompactable keys run
  once uncached). Executors share bodies and links per address space unless
  `DARWIN_UML_GADGET_SHARED_BODIES=0` (`cpu/gadget_shared_space.hpp`).
- **Bounded growth.** Shared spaces renew when mostly freed, destroyed spaces
  release on next entry, and `cpu/gadget_cache_budget.hpp` enforces a
  process-wide byte budget (`--gadget-cache-budget=`, also the gadget-cache
  term of the GPU budget in
  [architecture](../docs/architecture.md#memory-and-executable-code)) by
  shedding idle/least-active spaces with shed storage freed once the last
  holder lets go.
- **Code writes.** Cross-vCPU and cross-process code synchronization follows
  [architecture](../docs/architecture.md#translation-caches-and-guest-debugging)
  (and `flush_dcache_folio()` for x86_64 page-cache writes).
  `DARWIN_UML_CODE_HOLDER_COUNTERS=<path>` logs holder counters;
  `UML_GADGET_EXECUTION_HISTOGRAM` is a default-off instruction-mix diagnostic
  build.
- **JIT.** Per-executor caches derive from one process budget
  (`cpu/arm64/jit/jit_cache_geometry.hpp`) with address-space-scoped links in
  private writable data; semantic slow-path atomic/exclusive/ordered accesses
  are single-copy atomic host accesses.

## Devices

The vhost-user transport and graphics stack live in
[architecture](../docs/architecture.md#devices-and-graphics) and
[`../docs/graphics.md`](../docs/graphics.md) (the host Venus route fails closed
on invalid memory/range/ownership/ack/reconnect state). Kernarium's attached
devices and display geometry live in
[`../Kernarium/README.md`](../Kernarium/README.md#devices-and-display).

### User network

The SLiRP provider (`device/network/slirp/`) owns the user network using the
maintained libslirp series ([`../dependencies/README.md`](../dependencies/README.md)).
The macOS launcher's `--no-network` disables the host network provider and
leaves the guest's `eth0` without carrier or a default route.

- **Forwards and link:** host forwards survive provider reopen without removing
  the guest NIC, filesystem socket paths clean up on exit, guest MAC is
  configurable (`--net-mac`, `uml_slirp_net_set_mac`) and reflected in
  ARP/DHCP/DNS, and transmits into a full ring wait briefly (`provider.hpp`).
  Android app forwards are reconciled by the SLiRP worker and gated by the
  guest lifecycle. Closing the gate for a pause keeps accepted TCP flows.
  The macOS Android launcher can submit a loopback TCP forward after boot
  with `--app-net-forward`.
- **DNS and path changes:** the provider answers guest DNS via the host system
  resolver with SLiRP's DNS proxy off (avoiding Local Network prompts for
  router queries; negative lookups return `SERVFAIL` while the host has no
  network path; a missing name is `NXDOMAIN` when it has neither an A nor an
  AAAA record and `NOERROR` with no answer otherwise, because the system
  resolver reports both as "no such record"; for the root name that report is
  always `NOERROR`). A service name under `.local` (one with a label that
  begins with `_`) is `NXDOMAIN` with no look up, so that only local discovery
  asks the local network; a host name under `.local` is looked up. Guest TCP connections bound to lost host interface
  addresses are reset after a stability hold (`slirp/address_reset.hpp`).
- **Counters and multicast:** DNS, DHCP and TCP outcomes are counted as numbers
  only—never addresses, ports or names—for the session record
  (`slirp/network_counters.hpp`). Guest IPv4 multicast never leaves the virtual
  link; Local Network permission is triggered only when the guest reaches the
  local network.
- **Local discovery:** off until the host names DNS service types
  (`uml_slirp_net_set_discovery`, also while the guest runs). The guest's
  multicast DNS questions about those types are then answered from the system's
  DNS service discovery (`slirp/mdns_bridge.hpp`); its announcements and its
  questions about other types are dropped. The host asks the system only after
  the guest does, and stops some time after the guest's last question. It looks
  up only names of the local domain, over the local link, and takes back what it
  told the guest about a type that leaves the list. An iOS application declares
  the same types under `NSBonjourServices`.
- **Host isolation:** the guest cannot reach the host machine
  (`disable_host_loopback` plus refusal of TCP, UDP and ICMP to any host
  interface address, broadcast or `127.0.0.1`, failing closed if the host
  address table goes stale; `slirp/host_addresses.hpp`). Only SLiRP's own
  gateway/DNS/DHCP services and explicit host forwards cross the boundary;
  guest forwards to Unix sockets exist only in the unpackaged test build
  (`UML_TEST_SLIRP_GUEST_FORWARD`).

## Guest storage and lifecycle

Sync, quiesce, resume and the management console are owned by
[architecture](../docs/architecture.md#guest-lifecycle). The runtime validates
that a GPT matches its file without rewriting either; disk growth belongs to
the application ([Android static disk contract](../android/lineage-24/README.md#static-disk-and-boot-contract),
[`../Kernarium/README.md`](../Kernarium/README.md#lifecycle)).

## API and validation

The installed public C API lives under `api/include/uml/`, independent of the
host/kernel bridge under `../kernel/common/abi` (follow the ABI README for
changes). Use the workflows in [`../docs/testing.md`](../docs/testing.md);
`architecture-audit` checks source ownership, dependency direction,
executable-memory ownership, test registration and platform isolation.
