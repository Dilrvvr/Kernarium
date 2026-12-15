# Android guest storage

`uml_android_boot` (`UML::AndroidBoot`) is the host side of an Android guest's
disks and launcher-owned boot arguments. An Android guest has exactly two block
devices: the release's read-only **system disk** (`ubd0r`) and the instance's
writable **data disk** (`ubd1`). The producer's disk policy and layout file are
owned by the
[Android README](../../../android/lineage-24/README.md#static-disk-and-boot-contract);
this file owns what the host guarantees. Only the macOS launcher
(`darwin/app/macos/android17_main.cpp`) and the
[Kernarium runtime](../../../Kernarium/README.md) touch a guest's disks.

The library also owns launcher-set display density, the hardware timeout
multiplier (`android_boot.hpp`), safe-mode boot selection, and the display
edges argument (`androidboot.kernarium.edges=`, `android_display_edges.hpp`,
golden vectors in `tests/unit/andarium/fixtures/edges-golden.txt`). A release's
command line may not carry those prefixes, except legacy
`androidboot.hw_timeout_multiplier=5` and `androidboot.serialno=umlandroid17`,
which `readKernelCommandLine` drops.

## The layout file and partition tables

`readLayout` and `parseLayout` strictly parse `guest/partition-layout.json`
(schema 2) using the same rules as `tools/ubd-disk.py`; an unparseable layout
refuses to boot. `buildGpt` builds disk metadata and `verifyGpt` verifies both
disks' GPT metadata byte-for-byte against the layout (`tools/ubd-disk.py`
parity). Payload bytes are not read at boot.

## Data disk

`prepareDataDisk` is the shared entry point: create when absent, grow when a
larger whole-GiB capacity within the template's range is requested, and keep
otherwise (a smaller request keeps the disk and reports its capacity).

- A data disk is a sparse file containing only partition tables; the guest
  formats `metadata` and `userdata` and grows its filesystem on boot.
- Creation and clone growth fully sync their stage before publishing. They
  serialize recovery and publication on the parent directory. Keeping the
  current disk needs no staging directory. The preparer refuses unrecognized
  staging entries before removing any names. Growth locks and clones the existing file by descriptor, then renames the
  completed clone over it. Android retains in-place growth on volumes that
  cannot clone.
- While running, a full host volume holds guest disk I/O until space returns
  ([kernel contract](../../../kernel/common/README.md#block-devices-and-filesystems)).

## Sparse GPT disks and the image data disk

`sparse_gpt_disk.hpp` is the one writer of a guest's persistent disk: create,
grow, validate and prepare a sparse GPT file of whole GiB, parametrised by what
the disk is. The Android data disk above is one such value; the data disk of an
image boot (`image_data_disk.hpp`, `UML::ImageBoot`) is the other.

An image data disk has one data partition with the marker that tells
the guest's init to format it. The GPT partition name is `kernarium-data` for
layout 2 and `kernarium-data-v<number>` for other layouts. The host checks the
layout before any writes. The host never formats such a disk:
one that is not exactly this layout is an error, a larger request grows the
disk and its partition on a volume that supports file cloning, and a smaller
one keeps the disk as it is. A volume without cloning refuses growth with the
disk unchanged. Layout 2 is byte-compatible with the disks
`tools/rootfs/steam-x86_64/boot.py` makes
(`tests/unit/block/data-disk-golden`).

## Installation identity

`android_identity.hpp` assigns each installation a random serial number
(`androidboot.serialno=`) and `eth0` MAC address stored in `identity.json`
(schema 1) beside the data disk. Once valid, it is never rewritten, so it
follows the data disk across updates, resizes, snapshot restores and guest
factory resets and is removed with the instance.

A companion `identity.json.bluetooth` (sibling `<identity>.bluetooth`, schema
1) stores the Bluetooth controller address and peer-address salt for the host
application alone; the guest never receives them. It is bound to `serialno` and
regenerated if absent, invalid or mismatched without altering `identity.json`.
Non-regular, oversized, or foreign identity files at that path are never
overwritten; a start that cannot persist values uses ephemeral values for that
run only.

`prepareInstallation` serializes disk preparation and identity resolution under
`identity.lock` (`flock`, never removed) and refuses starts whose identity or
Bluetooth path clashes with any disk, boot image or lock file
(`android_identity.hpp`). Explicitly stated launcher values bypass identity
files. Host messages and session records mask serial numbers, MAC addresses,
ADB keys, echoed time zones, and Bluetooth identity values; guest-generated
output (such as Android bug reports) carries the serial number and `eth0` MAC
as on any Android device.

## Folders locked with Andarium's key store

A guest locked with Andarium's key store is Andarium's alone to start.
`inspectGuestFolder` (`android_identity.hpp`) reports what a data disk's
folder holds: a `keystore.json` or `keystore-` file in any letter case, and
whether `instance.json` is absent (no entry at all), a record of the tools'
own schemas (1 or 2), or anything else (a link to nothing included). The
policy is the launcher's: the macOS Android launcher refuses the folders of
the data disk and of the identity file the launch names, as named and where
their links lead, unless they hold no key store file and no record or a record
of the tools, before it validates the release or prepares, reads or writes
anything. `tools/boot_android.py` refuses the same folders before it acts, in
a dry run too. `tests/support/android/key_store_refusal_cases.txt` holds the
cases both readers are tested against.

## Exactly two disks

`Storage` validates the release root and data disk and is the sole source of
`ubd` and ramdisk `kernelArguments`. Because first-stage init selects
partitions by name across any attached Android GPT disk, the library refuses:

- host or release kernel arguments naming block devices or ramdisks (`ubd*`,
  `initrd*`, `root=`, `rootfstype=`);
- a release command line lacking exact
  `androidboot.boot_devices=uml-blkdev.0,uml-blkdev.1`;
- a system disk or data disk that does not match the layout, or an unusable UBD
  path.

Both disks are re-validated on every boot and guest restart.

## Boot selection

Ramdisks are read in place from the system disk's `init_boot` and `recovery`
partitions. Automatic mode reads `misc`'s bootloader message (`boot-recovery`
selects recovery). Because there is no bootloader, a restart clears one-shot
`bootonce-bootloader` and always selects in automatic mode regardless of the
first boot's mode.

`RootMode::on` takes the normal-boot ramdisk on every boot and restart solely
from the release's `root/init_boot-magisk.img` (regular file inside a real
`root/` directory, opened without following links, validated as a kernel-less
v4 boot image; kernel and command line ignored). Recovery always uses the
release's recovery ramdisk, and a release without the root image refuses
`RootMode::on`.
