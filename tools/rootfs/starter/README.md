# Mainline Linux starter images

This directory owns the producer for writable mainline Linux starter disks and
guest boot base archives. Default products:

- `uml-boot-base-aarch64.cpio.gz` and `uml-boot-base-x86_64.cpio.gz`: static
  BusyBox/e2fsprogs bases ([boot ramdisk contract](../boot-ramdisk/README.md));
- `alpine-3.24.4-minimal.img` (Alpine OpenRC) and `debian-13-minimal.img`
  (Debian systemd), each with an auto-logged-in root shell on `hvc0`;
- `debian-13-plasma-wayland.img`: Plasma on Wayland (`debian`, passwordless
  sudo), Chromium, FFmpeg, PipeWire, and the
  [Virtio video VA-API driver](../../video/va-v4l2/README.md).

An opt-in fourth disk, `debian-13-minimal-armhf.img`, is the 32-bit Arm twin of
`debian-13-minimal.img` (`--product debian-13-minimal-armhf`, published in its
own release).

Every disk has one Linux-filesystem GPT partition ending at the last usable LBA
and owns its networking, accounts, getty, and desktop policy (launchers must not
inject setup scripts). Base archives are compressed cpio initramfs parts (static
executables keep 16 KiB ELF segment alignment, valid on 4 KiB guests), never UBD
or `/dev/ram0` devices. A starter disk boots as `ubd0` through the per-run
`/init` with [`boot.env`](boot.env), which grows ext4 conservatively if a host
tool enlarged the partition.

## Building

Run natively on arm64 Linux with the Buildroot prerequisites. Disk products
require `sudo`, `debootstrap`, `e2fsprogs`, GPT fdisk, and `qemu-user` for
armhf. Containers building disks must allow device-node creation and
`proc`/`sysfs` mounts.

```sh
tools/rootfs/starter/build-all.sh \
  --work /path/to/work --output /path/to/release
```

`--product NAME` (repeatable) builds selected products. A selection containing
only boot bases runs unprivileged. Buildroot cross-compiles the x86-64 base
on the same arm64 host. Each Buildroot release uses its own build outputs
and the maintained Linux 6.18 header series. The boot-base build checks ELF
alignment and required archive members. Run the
[boot base verifier](../boot-ramdisk/README.md#accepting-a-base) before
accepting an archive.

`build-all.sh` pins inputs and writes `release-manifest.json` and package
inventories outside the source tree. The armhf disk runs the 4 KiB ELF
audit (`audit-elf.py`). Only `debootstrap`'s second stage runs ARM code,
offline under `armhf-run.sh` (`qemu-user` without host `binfmt_misc`).

`grow-image.py` transactionally enlarges a copy and its GPT partition (ext4
grows on next boot). Boot a disk with
`uml-darwin --guest-file=/boot.env=tools/rootfs/starter/boot.env ubd0=<disk>`
(or `tools/boot_kde_vnc.py` for the read-only Plasma disk; see its `--help` and
[harness session](../boot-ramdisk/README.md#harness-session)).
