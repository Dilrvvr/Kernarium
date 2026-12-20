# x86-64 LTP rootfs

This producer creates the immutable x86-64 userspace that runs the LTP
campaign on the dedicated 4 KiB x86_64-userspace kernel slice. It is Debian 13
amd64 with the LTP-relevant runtime packages of the arm64 product rootfs, the
toolchain and debugger that LTP command tests exercise, and the LTP release
that [`ltp-release.env`](../ltp-release.env) pins, built from its tag into
`/opt/ltp`. It contains only x86-family ELF payloads and is not a
general-purpose product image.

`build.sh` bootstraps Debian from a fixed `snapshot.debian.org` timestamp and
pins that snapshot by the digest of its signed `InRelease` index, which it
verifies before anything is unpacked. Like every image producer under
`tools/rootfs`, it fetches on a build host, in one prepare step (the package
download and the LTP clone); the unpack and the LTP build then run without a
network. The `debootstrap` and `mkfs.erofs` versions of the build host, and the
image's own file timestamps, are not pinned.

Run `build.sh --work PATH --output PATH.erofs` as an ordinary user with
passwordless sudo on native x86-64 Debian Linux. The producer publishes the
package inventory, ELF inventory and checksum first and the image last, none of
them replacing an existing file, and only after the LTP version, package state
and ELF audit pass.

Run the campaign with `tests/integration/ltp/run_guest_ltp.py --guest-arch
x86_64` against an emulator built with the `macos-x86_64` preset; see
[`docs/testing.md`](../../../docs/testing.md#ltp).
