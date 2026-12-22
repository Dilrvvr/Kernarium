# Mainline Linux 6.18 source policy

This directory owns the maintained stable Linux 6.18 source identity, Darwin
UML patch overlays, kernel configuration overlays, standalone build policy, and
accepted artifact descriptors.

[`patches/metadata.env`](patches/metadata.env) pins the upstream commit, tree,
and final patched tree; [`../common/abi/identity.env`](../common/abi/identity.env)
pins the bridge ABI identity. Arm64 slices apply
[`kernel/common/patches`](../common/patches) followed by `patches/series`. The
x86_64 userspace slice applies [`slices/x86_64`](slices/x86_64) after them and
inherits this line's upstream identity. Artifacts are accepted by final tree;
replay commit IDs and binary hashes are observations.

One tree builds two products: the Linux product (arm64 and x86_64 userspace
slices) and the [Android product](#android-product) (arm64 with
`config/android.fragment`). Every guest page is 4 KiB on a 16 KiB Darwin host
page. Shared kernel contracts live in [`../common/README.md`](../common/README.md);
Virtio video wire contracts live in [`../common/video/README.md`](../common/video/README.md).

## Source preparation and replay

Check out Linux on a case-sensitive filesystem. Copy
`source-location.conf.example` to the ignored `source-location.conf` and set
`UML_KERNEL_SOURCE_DIR`.

```sh
kernel/mainline-6.18/scripts/prepare-source.sh
kernel/mainline-6.18/scripts/prepare-source.sh --verify
kernel/mainline-6.18/scripts/prepare-source.sh --slice x86_64
kernel/mainline-6.18/scripts/verify-replay.sh --work-root /case-sensitive/path
```

`--recreate` replaces only a clean stale managed replay, never an arbitrary
checkout. `verify-replay.sh` verifies the shared series and x86_64 overlay and
by default builds all three kernels (see `--help`). Replay commits keep each
topic's author under the caller's Git committer identity; `patch_series.py`
export refuses placeholder or host-derived authors (fix with
`git commit --amend --reset-author`) and strips `Claude-Session:` trailers.

## Patch maintenance

Shared topics end at `codex/linux-6.18-common` and mainline-only topics follow
up to `codex/linux-6.18-darwin`. Amend or reorder topics in the managed replay,
then export with [`kernel_series.py`](../common/tooling/kernel_series.py) via:

```sh
kernel/mainline-6.18/scripts/rebase-patches.sh
kernel/mainline-6.18/scripts/rebase-patches.sh --slice x86_64
```

The arm64 run exports both the shared series and this line's overlay; the
x86_64 run rebases its overlay onto the current arm64 branch first. Because the
x86_64 slice replaces the arm64 port's ptrace, signal, TLS, syscall, and ELF
files wholesale, resolve shared changes to those files against the slice and
rebuild its artifact in the same change. Never edit patch files, `series.tsv`,
or final trees by hand. `check-next-version.sh` (see `--help`) tests rebasing
onto a newer upstream ref. Maintained changes stay local and are never pushed
upstream.

A topic stays in an overlay rather than the shared series only when it depends
on the guest OS or target product (recorded under [x86_64 userspace
slice](#x86_64-userspace-slice) and [Android product](#android-product)).

## Kernel configuration

Builds start from [`kernel/common/config/darwin-uml.fragment`](../common/config/darwin-uml.fragment),
apply `config/mainline.fragment` (Linux) or `config/android.fragment`
(Android), run `olddefconfig`, and verify every requested symbol resolved as
declared. Fragment comments explain individual options. Loadable modules,
hostfs, and kernel IP autoconfiguration are disabled; zswap allocates no pool
until backing swap is active; Virtio vsock is built in (CID 2 to host, CID 1
loopback). `guest-kernel-config` verifies these settings.

Every product builds in the game-controller interfaces: the shared fragment
enables `UHID`, `HIDRAW`, `INPUT_EVDEV`, `INPUT_UINPUT`, `HID_MICROSOFT`,
`HID_PLAYSTATION`, `NEW_LEDS`, `LEDS_CLASS`, `LEDS_CLASS_MULTICOLOR`, and
`INPUT_FF_MEMLESS`. The Linux overlay adds `INPUT_JOYDEV` and `NTSYNC` for both Linux
slices.

`build/build-kernel.sh --lockdep` applies `config/lockdep.fragment` for
scratch lock-checking builds selected via
`UML_MAINLINE_618_KERNEL_ARTIFACT_DIR`; never accept a lockdep build.

### Kernel self-protection

Every product builds with `CONFIG_STACKPROTECTOR_STRONG` and
`CONFIG_HARDENED_USERCOPY` (checked against the whole stack since UML arm64
lacks `HAVE_ARCH_WITHIN_STACK_FRAMES`). Three Android CTS `KernelConfigTest`
symbols do not exist on `arch/um` and remain documented deviations:

- `CONFIG_ARM64_SW_TTBR0_PAN`: guest user memory lives in a software MMU
  reached only through uaccess; stray kernel accesses fault and panic.
- `CONFIG_UNMAP_KERNEL_AT_EL0`: the software MMU maps no kernel memory into
  guest address space; `meltdown`/`spectre_v2` is not advertised because guest
  and kernel share host predictors.
- `CONFIG_RANDOMIZE_BASE`: the macOS native window uses fixed
  `DARWIN_UML_MACOS_NATIVE_ADDRESS`.

### Kernel stacks

Every product uses 64 KiB virtually mapped task stacks
(`CONFIG_KERNEL_STACK_ORDER=4`) with unmapped guard regions and
`CONFIG_SCHED_STACK_END_CHECK` so overruns panic immediately. Each vCPU carrier
uses a separate 128 KiB host signal stack.

## x86_64 userspace slice

`slices/x86_64/config/userspace.fragment` follows the Linux overlay, and
`slices/x86_64/patches` apply on top. The kernel remains native arm64 while
running x86_64 and i386 userspace (never arm64/AArch32, never Android), turns
off `UML_ARM64_SME`, and enables `UML_DARWIN_MM_SHARED` for the x86-64 JIT.

Signals, `RFLAGS`, exceptions, segment selectors and their bases, ptrace,
and syscall dispatch (plus syscall-user-dispatch for Wine) follow x86 Linux
(`run_guest_x86_64_rflags.py`, `run_guest_x86_64_exceptions.py`,
`run_guest_x86_64_segments.py`, `run_guest_x86_64_int80.py`), with these
deliberate differences:

- `RFLAGS.IF` is always set (signal return restores only `FIX_EFLAGS`).
- Hardware breakpoints are absent: DR7 writes enabling them fail with `EINVAL`.
- `modify_ldt()` refuses 16-bit segments; guest entries pass LDT and i386 TLS
  descriptors through the bridge ([common README](../common/README.md)).
- Host execution limits follow the x86-64 gadget engine
  ([README](../../darwin/cpu/x86_64/gadgets/README.md)); distribution-wide
  compatibility requires separate guest qualification.

Overlay-only reason: x86_64 slice topics (i386 tasks, x86 `/proc/cpuinfo`,
`modify_ldt()`, FS/GS selectors, CS/SS signal state, `RFLAGS.TF`, x86 ptrace,
page-fault P bit, and `flush_dcache_folio()` for x86 code writes) apply only to
x86 userspace and are not built into arm64 or Android kernels.

## Android product

The LineageOS 24 (Android 17) kernel is this line's arm64 tree with
`config/android.fragment`. It is built-in-only (`CONFIG_MODULES=n`), requires
[`config/android-required-builtins.txt`](config/android-required-builtins.txt)
(including `CONFIG_COMPAT` and `CONFIG_KUSER_HELPERS` for 4 KiB-aligned
`armeabi-v7a`) and rejects
[`config/android-forbidden-options.txt`](config/android-forbidden-options.txt).
The Android product keeps NT synchronization disabled.
The rootfs product is independently owned by
[`../../android/lineage-24`](../../android/lineage-24/README.md).

The overlay carries Android's 6.12 base options supported by `arch/um`, plus
`PLAYSTATION_FF` for the host game-controller UHID relay,
and omits other ACK out-of-tree features (ashmem, dm-default-key, per-UID I/O
stats, Binder RT-PI, wakeup reasons): `/dev/ashmem` is absent (`sys.use_memfd`
must be set, including in recovery). Boot keeps RCU expedited until boot
completes ([LineageOS README](../../android/lineage-24/README.md#android-product)).

The shared `CONFIG_DRM_VIRTIO_GPU_UML_COLOR` topic (default n) is enabled only
here; the desktop product keeps the sRGB-only display.

Overlay-only topics stay out of the shared series because they depend on the
Android guest OS or its SELinux policy: `CONFIG_UML_VNC_INPUT_TOUCHSCREEN`
(desktop needs tablet buttons/wheel), `CONFIG_DRM_VIRTIO_GPU_STANDARD_FORMATS`
(Android scans out RGBA/RGBX directly), SELinux `memfd_class`, SELinux-default
PSI trigger privilege, `CONFIG_CGROUP_V1_ATTACH_SYS_NICE`,
`CONFIG_FUSE_CANONICAL_PATH`, `CONFIG_FUSE_PASSTHROUGH_ANDROID`,
`CONFIG_NETFILTER_XT_MATCH_QUOTA2`, `CONFIG_NETFILTER_XT_TARGET_IDLETIMER_NL_MSG`,
`CONFIG_INCREMENTAL_FS`, and Android's `CONFIG_CFG80211`/`CONFIG_VIRT_WIFI`
(omitted from Linux to avoid unused Wi-Fi code and phy). Inert Android-oriented
networking/virt_wifi topics (`XFRM_SPI_PER_DESTINATION`, `accept_ra_rt_table`,
virt_wifi WoWLAN/off-channel/lockdep) stay in the shared series.

The iOS runtime framework is `KRuntime_Android_6_18_4K`
([Kernarium](../../Kernarium/README.md#runtimes-and-runs)).

## Standalone build and publication

Build each kernel out of tree:

```sh
kernel/mainline-6.18/build/build-kernel.sh --slice arm64 --build /case-sensitive/build-arm64
kernel/mainline-6.18/scripts/prepare-source.sh --slice x86_64
kernel/mainline-6.18/build/build-kernel.sh --slice x86_64 --build /case-sensitive/build-x86_64
kernel/mainline-6.18/build/build-kernel.sh --product android --build /case-sensitive/build-android
```

Publish with `build/publish-artifact.py` (`--product android` for Android; see
`--help`), which requires a clean replay at the tracked final tree, validates
policy and ABI/ELF geometry, and strips DWARF.

`artifacts/accepted-4k.env`, `slices/x86_64/artifacts/accepted-4k.env`, and
`artifacts/accepted-android-4k.env` independently select publications under
`.build/kernel/artifacts`; configure fails on any manifest mismatch. The Android
kernel keeps the `android-6.18` family name; advancing it must not rebuild or
invalidate the Android rootfs release or data disk. Apple products consume only
validated bundles and never inspect kernel source or Kbuild state.

On Release archive, [`scripts/check-embedded-artifacts.py`](../../scripts/check-embedded-artifacts.py)
verifies that each descriptor's final tree matches `UML_KERNEL_FINAL_TREE`, the
packaged kernel matches its descriptor and requested config symbols, and the
banner records `kernarium@kernarium`. Note: manifests record no config digest,
so removing a symbol from a fragment is not caught automatically.

### Your own Android kernel

A source build of Andarium can carry a changed Android kernel, for example one
with another root solution compiled in. Such builds are unsupported. The kernel
is part of the signed app, so on iOS it cannot load modules and its code cannot
change while it runs: everything has to be built in, and Android's `init_boot`
holds no kernel to replace.

Commit the change on the replay's `codex/linux-6.18-darwin` branch, export it
with `scripts/rebase-patches.sh`, add options to `config/android.fragment`, then
build and publish the bundle as above, under a release id of your own. Select it
when packaging the device runtime:

```sh
Kernarium/scripts/package-ios-frameworks.sh --runtimes android \
  --configure-arg -DUML_ANDROID17_KERNEL_ARTIFACT_DIR=/path/to/bundle
```

The presets `kernarium-ios-simulator-android` and `macos-android17` take the same
`-D` setting when configured. Keep Andarium's Root switch off when the kernel brings its own root.
Development builds accept the bundle; a Release or AltStore archive refuses a
kernel that is not the accepted one.

## Toolchain

`build/toolchain/darwin.env` owns compiler defaults and Darwin host-tool shims.
Linux 6.18 requires `__counted_by` type-expression support (preflight checks
this; select a matching upstream LLVM via `UML_KERNEL_*` if Apple's compiler
lacks it). BTF generation requires pahole (v1.29+) and static libelf from
`kernel-host-tools` ([dependencies README](../../dependencies/README.md)) via
`UML_KERNEL_HOST_TOOLS_PREFIX` (or `UML_KERNEL_PAHOLE`), never from `PATH`.

Kernels link with full DWARF 5 (for pahole) and frame pointers
([common README](../common/README.md)); publication strips `.debug_*` sections
while retaining `.BTF`, `.dynsym`, function/data symbols, and `System.map`.
Ordinary checks run `kernel/common/abi/sync.sh --verify`
([`../common/abi`](../common/abi/README.md)).
