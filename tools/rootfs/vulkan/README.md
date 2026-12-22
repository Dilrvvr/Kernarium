# Patched Vulkan guest userspace

This directory owns the source inputs (`sources.tsv`, `patches/`,
`exclusions.txt`) and sealing tools for the separately authorized Vulkan rootfs
derivative; it does not alter `rootfs.erofs` or the sealed GL/GLES derivative.
The image is accepted only when its checked receipt, read-only attachment, CTS
identity, and platform gates all pass.

The host backend is Venus over KosmicKrisp. The guest uses an ordinary Vulkan
ICD manifest rather than a portability-subset driver. Guest and renderer codecs
are generated offline into build directories from the same patched Venus
protocol and pinned SDK registry (never committed in patch series). The Android
Vulkan HAL port is the one carrier of a generated codec and must be regenerated
whenever the protocol series or pinned Vulkan-Headers tree changes
([Android producer](../../../android/lineage-24/README.md#graphics)).

The guest Mesa series ([`patches/mesa/series.tsv`](patches/mesa/series.tsv)) is
intentionally downstream (transport, reporting, and sharing fixes; each topic
commit states its contract; swapchain sharing is in
[`graphics.md`](../../../docs/graphics.md#vulkan)). Passing this project's
receipt-gated CTS campaign is not by itself a Khronos conformance claim.

## Patch series and receipts

Regenerate a series from a topic checkout with
`tools/rootfs/vulkan/rebase-patches.sh --component NAME --source CHECKOUT`.
The Mesa series is also the lower segment of the host Mesa series in
[`dependencies/patches/mesa`](../../../dependencies/README.md#apple-gpu-prefix),
so a guest Mesa change also invalidates the host prefixes.

Each `series.tsv` records the patched tree its patches produce; accepted CTS
images and receipts bind to that tree (`tests/integration/gpu/vulkan_cts_receipt.json`,
and `vk_gl_cts_derivative_rootfs.json` for `--include-opengl-cts`, which never
replaces the Vulkan-only image). A tree-changing series edit invalidates the
receipts (`accepted CTS image is stale` in CTS runners and
`vulkan-guest-rootfs-safety`); clear it only by sealing new images, never by
relaxing a verifier.

## Sealing

Run in a native arm64 Debian VM or unprivileged arm64 Debian container under
`fakeroot` against new stage, image, and receipt paths (refuses existing
outputs; never mounts or boots an image writable; `--help` lists options):

```sh
sudo tools/rootfs/vulkan/seal-in-vm.py --work-root WORK \
  --base-rootfs WORK/input/rootfs.erofs --stage-root NEW-STAGE \
  --output NEW.ext4 --receipt NEW.receipt.json
tools/rootfs/vulkan/verify-receipt.py \
  --image .build/rootfs/rootfs-vulkan-venus.ext4
```

The build root supplies the pkg-config inputs that Debian 13 lacks, each in a
private prefix on `PKG_CONFIG_PATH`: the pinned `venus-protocol` checkout, and the
`wayland-protocols` release of [`archives.tsv`](archives.tsv), fetched with
`dependencies/prepare.sh --archive-manifest`.

## Relocatable guest runtime

`build-runtime.py` builds the runtime's components from the generated series in
the Debian or Arch root whose libraries they link, with no network. It gives
Mesa the pinned Venus protocol build's paired generated headers and pkg-config
metadata, and installs only the Wayland protocol XML and pkg-config metadata
from `archives.tsv` in a private build-only prefix. Mesa generates its own
protocol bindings with the root's scanner. The builder then runs
`stage-runtime.py`, which stages an architecture's guest runtime and receipt
(without CTS or image identity) against a target distribution base root.
`install-runtime.py` authenticates every file before modifying a target image,
removes other ICD manifests so software drivers cannot mask Venus failures,
refuses unresolved dynamic dependencies, and writes
`/usr/share/uml-vulkan/guest-runtime.json`. `architecture_profile()` in
`seal-in-vm.py` owns the per-architecture layout: `--layout debian` (the
default) keeps libraries in the multiarch `usr/lib/<triplet>` and reads the
root's dpkg database, `--layout arch` keeps them in `usr/lib` and reads
pacman's. The receipt's architecture records an Arch layout, which
`install-runtime.py` follows and refuses to install under another.

An Arch amd64 root also carries an i386 runtime for 32-bit programs, built from
the same sources and series with `gcc -m32` (`--architecture i386 --layout
arch`) into `usr/lib32`, with its own receipt and
`/usr/share/uml-vulkan/guest-runtime-i386.json`. It has no Vulkan loader of its
own, the image supplies `lib32-vulkan-icd-loader`, and it leaves `usr/share` to
the amd64 runtime, so `install-runtime.py` installs it after that one and only
if those files are byte for byte what its build made.
