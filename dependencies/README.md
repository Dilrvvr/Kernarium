# External dependencies

This directory owns external-library source identities, generated patch
series, preparation, offline build recipes, platform contracts, and installed
prefix verification. Kernel provenance is separate under
[`../kernel/`](../kernel/README.md).

[`manifest.tsv`](manifest.tsv) is the source inventory. Production must not
discover libraries from Homebrew, ambient `CMAKE_PREFIX_PATH`, or unrestricted
`pkg-config`; consumers use only verified private prefixes through the CMake
targets in this directory.

## Products

Prepare a product with `prepare.sh --product NAME` and build it with the script
below; per-platform contracts (providers, deployment targets, and recipes) live
under [`platforms/`](platforms).

| Product | Builder |
| --- | --- |
| `macos` | `build.sh` |
| `apple-gpu-vulkan-experiment` | `build-apple-gpu.sh --platform macos\|ios\|ios-simulator` |
| `ios-network` | `build-ios-network.sh --platform ios\|ios-simulator` |
| `ios-x86` | `build-ios-x86.sh --platform ios-simulator` |
| `ios-x86-device` | `build-ios-x86.sh --platform ios` |
| `kernel-host-tools` | `build-kernel-host-tools.sh`, after `prepare.sh --archive-manifest kernel-host-tools/archives.tsv` |
| `lint-tools` | `build-lint-tools.sh`, after `prepare.sh --archive-manifest lint-tools/archives.tsv` and `llvm/archives.tsv` |
| `x86-conformance` | none: prepared only |
| `andarium-accessibility` | none: prepared only |

- `macos`: static macOS host libraries, including FEXCore (the x86-64 JIT) and
  libslirp ([user-network contract](../darwin/README.md)). On Apple, FEXCore
  reaches executable memory only through embedder hooks and writes it only
  through their writable alias, and prefix verification rejects a FEXCore
  archive that toggles JIT write protection itself.
- `apple-gpu-vulkan-experiment`: Mesa (KosmicKrisp + Zink), virglrenderer, and
  libepoxy for macOS and iOS device, or the CPU software variant (llvmpipe and
  lavapipe) for the iOS Simulator ([`../docs/graphics.md`](../docs/graphics.md#ios-simulator-software-renderer)).
  Prefixes must carry matching dSYMs under `dSYMs/` before archiving an iOS app.
- `ios-network`: iOS GLib/libslirp network closure.
- `ios-x86`, `ios-x86-device`: what the `KRuntime_X86_64` frameworks import
  ([`cmake/IosX86Dependencies.cmake`](cmake/IosX86Dependencies.cmake)),
  built from FEX's `External` directory for the iOS Simulator and the iOS
  device: SoftFloat 3e and the 128-bit Cephes functions for the gadget engine,
  and, in the device prefix alone, FEXCore (with its libraries and notices) for
  the JIT. Only the device framework links FEXCore. A prefix is current while
  its product's rows and the patched FEX tree are unchanged; its receipt binds
  every installed header, licence file and archive symbol set by digest
  ([`bind-ios-x86-digests.sh`](bind-ios-x86-digests.sh) rewrites the digest
  rows), and verification refuses a device archive that imports a
  `pthread_jit_write_*` function.
- `kernel-host-tools`: build-host pahole and static libelf for kernel BTF.
- `andarium-accessibility`: TalkBack, eSpeak NG, and libsonic topic checkouts
  built by the [Android producer](../android/lineage-24/README.md#accessibility);
  keep pins in lockstep between `manifest.tsv` and Android metadata.
- `x86-conformance`: test-only FEX and K x86-64 corpora
  ([`../tools/fex-tests/README.md`](../tools/fex-tests/README.md)); one prepared
  FEX source serves both `macos` and `x86-conformance`.
- `lint-tools`: offline arm64 macOS formatting and linting prefix containing
  LLVM `clang-format` (built from `llvm/archives.tsv`), `ruff`, `gersemi`,
  `shfmt`, `shellcheck`, `swiftlint`, and `rumdl` (from
  `lint-tools/archives.tsv`). Both verifiers authenticate the exact
  executable inventory from the tracked pins without executing it. Share an
  existing prefix across worktrees via `UML_LINT_TOOLS_PREFIX`. A new LLVM
  build whose digest is absent from the pins is retained for enrollment.
  After its digest is enrolled, supply that build with `--clang-format`.

Kernarium's serial console uses libghostty-spm's `GhosttyTerminal` pinned in
its Xcode project, outside these prefixes.

## Prepare, build, and verify

`prepare.sh` is the only dependency command allowed to access the network; all
build scripts are offline. Use `--no-fetch` for offline preparation and
`--verify` or `--verify-only` for read-only checks; each script's `--help` owns
options and paths. Additional build-only archives use
`prepare.sh --archive-manifest PATH` (see `kernel-host-tools/archives.tsv` and
`llvm/archives.tsv`).

Two prerequisites cannot be guessed:

- `x86-conformance` requires a case-sensitive `--root` (its K semantics source
  has case-colliding paths) and is refused on a case-insensitive volume.
- Git cache entries must hold complete objects; partial/blob-filtered clones
  are refused and not repaired.

A prepared source is identified by the tree recorded in `series.tsv`;
`prepare.sh --recreate` replaces a clean mismatched checkout only when the
cache holds its branch commits. Installed prefixes are never replaced in place:
build a replacement beside the old one. Prefix verification validates only the
manifest rows a product consumes, along with source trees, platform/deployment
target, payloads, framework install names, and absence of undeclared providers.

## No build-host paths

Shipping binaries must hold no path of the build host or build prefix. Builders
configure prefix-embedding libraries with `NO_HOST_PREFIX`
([`build-common.sh`](build-common.sh)) and stage with `DESTDIR`;
`Andarium/scripts/check-release-archive.py` refuses host, volume, or temporary
paths in archived binaries.

## Apple GPU prefix

`apple-gpu-vulkan-experiment` builds macOS and iOS device from one source
matrix and patch set (`--platform ios-simulator` selects the software variant).
Device and macOS verification require `gl_provider=zink-kosmickrisp` and
`vk_provider=venus-kosmickrisp`; the Simulator requires
`vk_provider=venus-lavapipe`, a lavapipe without ray tracing that exports only
its loader entry points. Verification rejects a second Vulkan provider, an
ambient loader, `dlopen`/`dlsym` imports in the renderer or KosmicKrisp,
duplicate frameworks, or flat-namespace / undefined-library imports
(`Andarium/scripts/check-release-archive.py` enforces the same on archives).

The virglrenderer series and guest Mesa series under `tools/rootfs/vulkan/`
form one compatibility epoch: changing either invalidates both the prefix and
the Vulkan rootfs receipt (not a formal Khronos conformance claim). A Mesa or
virglrenderer series change opens no new epoch for the receipt when the
device and macOS products are proven identical to those built without it in
everything that is loaded or run (code, data, symbols and embedded
frameworks); debug information and the build tools' own unordered or
timestamped resource outputs are outside that comparison.
`tools/rootfs/vulkan/patches/venus-protocol` is the sole owner of the Venus
protocol series (referenced via `rootfs-vulkan:`); it carries generator inputs
only, never generated headers. Host and guest build Mesa from one topic branch
on the same commit: the guest series (`tools/rootfs/vulkan/patches/mesa`) is
the lower segment and `patches/mesa` holds host-only topics after it.

KosmicKrisp's Mesa tests build with `-Dbuild-tests=true -Db_ndebug=false` and
run via `meson test -C BUILD --suite kosmickrisp|vulkan|util|gallium`; host GL
tests run in `check-gpu`. Runtime behaviour is owned by
[`../docs/graphics.md`](../docs/graphics.md#kosmickrisp-driver-contracts).
KosmicKrisp's prebuilt device-kernel SPIR-V is regenerated on the pinned arm64
Debian host via [`kosmickrisp-spirv/generate.py`](kosmickrisp-spirv/generate.py)
and checked by the `dependency-kosmickrisp-spirv` shards; amend regenerated blobs into the
embed topic and re-export the series.

## Patch maintenance

Modify a clean Git topic checkout and regenerate its series:

```sh
dependencies/rebase-patches.sh \
  --dependency NAME --source /path/to/topic-checkout
```

Never edit patch files or `series.tsv` by hand. Export uses
`scripts/patch_series.py` and refuses placeholder Git authors
([`kernel/mainline-6.18/README.md`](../kernel/mainline-6.18/README.md)). A
manifest series field may join layered series with `+` (used for guest+host
Mesa); regenerate the guest segment first with
`tools/rootfs/vulkan/rebase-patches.sh --head GUEST_END`. Changing a consumed
manifest row, build recipe, or resulting tree invalidates the installed prefix;
a series edit that keeps the same tree does not.

### libslirp host forwards

For IPv4 host forwards, removing a listener retires its saved bind identity
and leaves accepted TCP flows available to the caller. The caller can reset
those flows by host port or check each descriptor on return to the foreground.
Libslirp admits up to 64 accepted TCP flows per instance, excluding flows
in TIME_WAIT. An IPv4 UDP bind stages the listener. The caller commits it on the driver thread to release
ordinary UDP sockets for the forward's guest endpoint. A UDP forward can
reply to its 64 most recently active peers for 240 seconds after each peer's
last datagram. Its peer table and reply status belong to the bound socket.

The `slirp-host-forward-*` hosted tooling tests use a macOS configuration with
the network provider enabled and drive libslirp directly. The provider's
[host isolation contract](../darwin/README.md#user-network) applies before
guest traffic reaches libslirp.

## Host prerequisites

Preparation and builds require Apple Command Line Tools, CMake 3.27+, Ninja,
GNU Make, Meson, Python 3.11+, `pkg-config`, Git, rsync, Autoconf, Automake,
gettext, GNU libtool, gperf, and groff. Beyond those:

- Put Python 3.11+ ahead of macOS's Python 3.9 on `PATH` or pass
  `-DPython3_EXECUTABLE=<python>`.
- Configure a Git identity with a real email address (patch export rejects
  host-derived placeholders). `check-tooling` also needs `autopoint`.
- `check-unit`, `check-tooling`, `check-integration` and `check-all` need a JDK
  17 or newer for their Java tooling tests: `$JAVA_HOME/bin` when `JAVA_HOME`
  is set, else that of the first `javac` on `PATH`.
- Apple GPU builds require Xcode's Metal Toolchain
  (`xcodebuild -downloadComponent MetalToolchain`).
- `.build/gpu-tools-venv` (optional) provides Meson, Mako, PyYAML, and
  packaging ahead of `PATH` and `UML_DEPENDENCY_MESON`.

Optional workflow tools (each workflow fails naming any missing tool):

| Tool | Needed by |
| --- | --- |
| `ld.lld` (LLVM lld) | integration guest payloads, x86 probe corpus |
| erofs-utils (`mkfs.erofs`, `fsck.erofs`) and e2fsprogs (`debugfs`, `e2fsck`, `resize2fs`) | `tests/perf/make_geekbench_images.py`; erofs-utils alone for `guest-erofs-lz4` |
| gptfdisk (`sgdisk`) | starter image tools and Steam launcher under `tools/rootfs/` |
| GNU coreutils `timeout` | oracle scripts under `tools/arm64-tests/` |
| OpenSSL (`openssl`) | `tools/rootfs/provision.py` |
| `llvm-mc` (version pinned in `llvm/archives.tsv`) | instruction-table freshness tests (skipped without it) |
