# Guest boot ramdisk

Linux guests boot through a throwaway initramfs instead of a startup script
typed onto the kernel command line or edited into the image. This directory
owns that contract: the accepted base archives, the generic per-run `/init`
and the parameters it reads.

## Archive layout

The initrd is `pad4(base) || segment`:

- the **base** is the accepted `uml-boot-base-<arch>.cpio.gz` for the guest's
  userspace architecture ([starter producer](../starter/README.md)): static
  BusyBox, e2fsprogs, and a stub `/init` that prints `UML_BOOT_BASE_ERROR:` and
  exits so a boot without a per-run segment stops;
- the **segment** is an uncompressed newc archive (`UML::BootInitramfs`) holding
  `/init`, `/boot.env`, and any `/payload/...` files.

The kernel unpacks both into one ramfs root (segment files replace base files of
the same name). The segment must follow a 4-byte-padded base or the kernel drops
it. Keep payloads small: the whole initrd sits in boot memory during unpack.

## Per-run `/init`

[`init`](init) mounts devtmpfs/proc/sysfs and the root image, installs `/payload`,
and `switch_root`s into the entry as PID 1 (`UML_BOOT_SWITCH_ROOT:<entry>` or
`UML_BOOT_ERROR:<reason>`). It owns the `/boot.env` keys and defaults (unknown
keys fail). Root overlay modes: `tmpfs` (throwaway overlay, Kernarium's
default), `ext4` (formatted afresh on the named device, erasing prior contents),
and `none` (read-write root directly, as in [`../starter/boot.env`](../starter/boot.env)).

A payload replaces an image file at the same path and must not traverse an image
symlink (for merged `/usr`, target `/usr/lib/...`, not `/lib/...`).

## Harness session

[`session`](session) prepares a disposable run on images that do not configure
one themselves: installed at `/usr/local/libexec/uml-session` with parameters at
`/etc/uml-session.env` (`session` owns the `UML_SESSION_*` keys) and run as PID 1.
It prints `UML_SESSION_READY:<entry>` (or `UML_SESSION_ERROR:<reason>`) and
execs `/bin/sh` or `systemd`, or runs any other entry as a workload, prints
`UML_SESSION_EXIT:<status>`, syncs, and powers off. Because it mounts over `/tmp`
and `/run`, payloads read by a session live elsewhere (conventionally
`/usr/local/libexec`).

## Launchers

`uml-darwin` and Kernarium's Linux runtime
([Kernarium/README.md](../../../Kernarium/README.md#guest-boot)) embed the
accepted base and default `init` (`--guest-init` and `--guest-file` customize
them; `uml-initramfs` writes the same archive standalone). Naming `init=` or
`initrd=` on the kernel command line leaves boot to the caller; combining
`initrd=` with `--guest-*` is an error. Android boots its own ramdisk and does
not use this.

## Licences

[`licences-x86_64`](licences-x86_64/inventory.tsv) holds the licence texts and
source-file notices of what the accepted x86-64 base carries, and its
inventory names that base's SHA-256. A new base needs its own inventory, taken
from the sources it was built from: without one, a Release build of Deckarium is
refused, and
[`deckarium_acknowledgements.py`](../../../scripts/deckarium_acknowledgements.py)
leaves these entries out of the list.

## Accepting a base

`accepted-<arch>.env` pins each base's release, file, size, and SHA-256; builds
read from `.build/rootfs/<release>/<file>` or `UML_BOOT_BASE_ARCHIVE` and refuse
mismatches. Publish a new release under a new name rather than replacing an
accepted one. The verifier checks the archive's entry names, modes, owners
and device numbers, the required link targets, and the static ELF programs:

```sh
tools/rootfs/boot-ramdisk/verify_base.py --descriptor accepted-aarch64.env \
  --archive /path/to/uml-boot-base-aarch64.cpio.gz
```
