# Deckarium image producer

This producer builds the Deckarium image: an Arch Linux x86-64 Steam appliance
with Gamescope, Xwayland and Valve's own native x86-64 Linux Steam client
started in its Deck mode, and a KDE Plasma desktop, as one read-only EROFS image
and the release that accepts it. It installs no compatibility tool: the
guest runs the client Valve ships for this architecture, and Steam manages
Proton itself. For 32-bit games it carries a small 32-bit half in `/usr/lib32`
alone: the C library and loader, the OpenGL and Vulkan loaders, our own Mesa for
i386 and what they need. It carries no 32-bit sound, font or video-decoding
libraries. The audit rejects a non-x86 ELF.

`system.erofs` is the Arch root with the guest graphics runtimes. The guest session downloads Valve's
installer and client onto the data disk at first start. The image carries
neither. The client updates itself thereafter.

The images are built for the accepted 4 KiB x86-64 kernel (a separate artifact,
`kernel/mainline-6.18/slices/x86_64/artifacts/accepted-4k.env`; the release
records its identity as provenance) and the `uml-darwin` emulator.

## Inputs

[`sources.json`](sources.json) pins one Arch Linux Archive day by the SHA-256
of its `core`, `extra` and `multilib` lists and of the `archlinux-keyring`
package (with the five master key fingerprints it must carry), the Debian snapshot
that supplies the four host packages running pacman, and the guest graphics
source list (`../vulkan/sources.tsv`). [`packages/`](packages) lists the
packages the image (`base.txt`, `desktop.txt`, `fonts.txt` and the 32-bit
libraries of `lib32.txt`) and its builder root (`builder.txt`) name;
`first.txt` names the packages a first transaction installs before the rest,
so the install scripts of the others find systemd and a shell. The Arch Linux
Archive and the pinned Debian snapshot are the only package sources.

[`metadata/omitted.tsv`](metadata/omitted.tsv) lists what the image leaves out
of the packages its lists install: a package that only a dependency pulls in,
a file of another package that needs it, and the libraries nothing left may
need. `build.sh` removes the packages (files and database entry) and the files
from the root first, against the versions the list pins; the audit of the tree
and of the sealed image refuses a package or file that is still there and any
ELF file that needs a listed library; the package inventory of a release may
not name an omitted package. [`omitted.py`](omitted.py) is the one reader.

`prepare-inputs.py` fetches the pinned lists first, checks them against the
lock, resolves both package lists against them and writes `packages.tsv`
(name, version, repository, download and installed size, SHA-256, licences and
root of every package) before it fetches anything else, the guest graphics
sources included; `--list-packages` stops there, and with `--offline` it reads
the cached lists and makes no request. Each package is then fetched with its
signature and checked against the SHA-256 and the signature its list row
records. The lists are unsigned: the lock's digests pin them, and a list pins
every package it names. The resolver (`arch_repo.py`) follows pacman's rules
for `depends` and refuses a dependency that several packages provide until a
package list names one.

`resolve-pins.py` proposes a lock for a newer day. It stops on a Debian
Release file whose signature `gpgv` rejects, and exits 3 with the pins marked
incomplete when the signature could not be checked. Both tools refuse a day
whose Gamescope is outside the 3.16 series: the 3.17 series asks the guest
Vulkan driver to export a timeline semaphore as a file descriptor, which it
cannot do, and the compositor crashes in every session. `prepare-base.sh` makes
the roots with pacman from the pinned Debian packages, unpacked privately and
installed nowhere: `prepare-inputs.py` names exactly the lock's four and the
script unpacks only those, after rechecking them against the lock's digests;
a Debian package of another pin stays in the cache's `host/` directory, so
that returning to the earlier pin needs no download. It trusts only the
lock's master keys, verifies the `archlinux-keyring` package's own signature
with the keys they trust, as of the end of the pinned day and before any
transaction, verifies every package signature as of the same moment, and
installs inside private mounts. The base root is the shipped root; the builder
root adds the toolchain and never ships. Build-only archives are pinned in
[`../vulkan/archives.tsv`](../vulkan/archives.tsv). `prepare-base.sh` records
the digests of the root archives as it makes them; a kept archive is reused
only when its sums file names exactly the archives and their package lists,
each once and none a link, in strict checksum syntax (a bare name is no row),
and all still match. Any other root, including archives whose publication did
not finish (no complete policy digest beside them), is rebuilt, never reused or
extracted, and only recorded digests are receipted. The roots are made for one
policy digest, which covers the lock, the package lists, `prepare-base.sh`,
`run-in-root.sh`, `arch_repo.py` and `steam_inputs.py`.
`prepare-inputs.py --root PATH --verify` (or `--no-fetch`) re-hashes every
prepared payload and reads every prepared source without the network, and
`--offline` rebuilds the roots from a prepared cache without it. Payload names
in the receipt are relative to the prepared root, so a verified cache can be
relocated.
Preparation takes an exclusive lock on the resolved input cache and fails
immediately when it is busy. Verification uses the existing cache lock in
shared, read-only mode to avoid reading an in-progress publication.

A package that fails its checksum or its signature, a list that differs from
the lock and an input that is missing stop the build; the build host's own
package state is never read or changed.

## Build

Build on native x86-64 Debian 13 as an ordinary user with passwordless sudo.
Each stage's output path must be absent.

```sh
tools/rootfs/steam-x86_64/prepare-inputs.py --root /work/inputs --packages
tools/rootfs/steam-x86_64/build-packages.sh --inputs /work/inputs --work /work/packages \
  --output /work/packages-out
tools/rootfs/steam-x86_64/build-graphics.sh --inputs /work/inputs --work /work/graphics \
  --output /work/graphics-out
tools/rootfs/steam-x86_64/build.sh --inputs /work/inputs --graphics /work/graphics-out \
  --packages /work/packages-out --work /work/image --output-dir /work/candidate
```

`build-packages.sh` builds the package bases of
[`metadata/rebuilt-packages.tsv`](metadata/rebuilt-packages.tsv) from Arch's
pinned recipes for x86-64-v3, preferring 128-bit vectors, in a build root of
their own without a network, each recipe seeing only what it names. They
replace Arch's at the same version with pkgrel `.1` and add no package to the
image. A package whose build fails, whose check fails twice, or whose files or
libraries differ from Arch's takes Arch's signed package of that version, and
the receipt and the release's provenance say so; the 32-bit and the 64-bit
package of a library are taken from the same side. A library that another
library of the package brings in may go unnamed; a bytecode cache of a source
that both packages have, and a name that carries our release number for Arch's,
are no difference. Its output is kept: it is
run again until every row has a result, and a row is built again when what it
was made from has changed. A run works from a copy of the stage's files in its
work root and writes no receipt once the checkout's files differ from it.

`build-graphics.sh` builds the guest Venus/Zink runtime inside the builder root
through [`../vulkan/build-runtime.py`](../vulkan/README.md#relocatable-guest-runtime),
for x86-64 (`runtime`) and for i386 (`runtime-i386`), each with its receipt.
The replay commits carry the author and committer Git resolves for the user
running the script, so that user needs a configured identity. The graphics
receipt records the preparation policy and the package inventories of the
builder and base roots it was built in
([`graphics_inputs.py`](graphics_inputs.py)). `build.sh` refuses a graphics
directory built in other roots, naming what differs, before it extracts
anything, then assembles the root and seals the image and its inventories. The
VA-API backend is compiled in the builder root, so it links exactly the
libraries the image ships; the builder never enters the image.

## Release

A candidate becomes a release in steps, none of which accepts it:

```sh
tools/rootfs/steam-x86_64/publish-release.py --candidate /work/candidate \
  --variant zstd15-64k --release-id ID
tools/rootfs/steam-x86_64/verify-release.py --release PUBLISHED_DIRECTORY
tools/rootfs/steam-x86_64/accept-release.py --source PUBLISHED_DIRECTORY --print-acceptance
tools/rootfs/steam-x86_64/accept-release.py --source PUBLISHED_DIRECTORY --install
tools/rootfs/steam-x86_64/stage-system-image.py
```

When the image and its kernel are candidates together, pass the kernel
candidate's descriptor with `--kernel-descriptor` to the publisher,
verifier and `--print-acceptance`.

[`image_release.py`](image_release.py) owns the manifest and the verifier;
[`metadata/release-manifest.schema.json`](metadata/release-manifest.schema.json)
describes the manifest, which records a candidate and the digest of every
payload. `build.sh` extracts each sealed image and audits the extraction; the
candidate carries that audit's receipt, which names the image's digest. The
publisher hashes the image once as it stages it and refuses the candidate unless
that digest is the candidate's sum and the receipt's, the receipt names this
commit's audit script and lock, the image's superblock accounts for the whole
file, and the build consumed exactly this commit's input files and built both
guest graphics runtimes from the pinned sources, in the prepared roots the
provenance records; verification checks that record again. Both also require
each runtime's record to be of its architecture and staged from the receipt the
build supplied, the i386 one built with the tree's cross file and listed as i386
in the binary inventory. New verification
and acceptance require schema 6, the Arch image. An older release can be
installed against its committed acceptance descriptor. A candidate may carry pending licences;
acceptance, staging and verification against a descriptor refuse a release that
does. Accepting is the commit of
[`metadata/accepted-release.env`](metadata/accepted-release.env), whose text
`--print-acceptance` records the release ID, the manifest and image digests,
the data layout, the kernel and the Git object ID of
every path in [`metadata/input-paths.tsv`](metadata/input-paths.tsv). The
manifest's disk policy is the tracked one. `--install` copies the
accepted release below `.build/deckarium/releases`, and
`stage-system-image.py` stages it as `.build/deckarium-system` (the manifest,
the image, `guest/disk-policy.json` and the licence inventory), which an
application bundles as `deckarium-system`.
The licence inventory identifies installed Arch packages and directly
installed components. The Wayland protocols archive and private prefix are
build-only inputs, not shipped components. A graphics receipt carries the
notices measured from the Mesa Venus and Vulkan Loader source trees (the i386
runtime has no loader of its own); Mesa's is its licence page followed by the
licence texts of its tree. Assembly verifies these against the prepared pinned
Git objects. The sealed image audit records the version,
identifier and notice digest for each directly installed component with a
notice in the image. Publication compares those records with the licence
inventory, the pinned graphics provenance and the tracked project notices.
Release inventories reconcile licence rows against the package inventory and
bind these three files through the release manifest.

| File | Contract |
| --- | --- |
| `inventory/packages.tsv` | Tab-separated header and columns `package`, `version`, `architecture`. One row per installed pacman tuple. |
| `inventory/licences.tsv` | Tab-separated header and columns `package`, `version`, `architecture`, `licences`, `notice_sha256`. The pacman tuples match the package inventory. Direct components use architecture `-`. |
| `inventory/copyrights.tar.gz` | Gzip-compressed tar with one regular file per distinct notice, named by its lowercase SHA-256. File contents are the exact notice bytes. |

Canonical licence identifiers or expressions appear in `licences`, with
multiple declarations separated by semicolons. For pacman rows these come from
the `License` fields of the package database, as SPDX identifiers the reviewed
list in `licences.py` accepts, and only where the notice holds the evidence:
an identifier whose text names no holder (MIT, the BSD licences, ISC and the
like) needs a licence file of the package with a copyright statement that names
a holder (a year alone and a GNU licence text name none), and only one such
identifier may hold at once: several are pending until a person has read the
notice, since a count of files does not say which is whose. Any other
identifier needs its SPDX text in the notice, and each `WITH` exception needs
its SPDX exception text or the licence file of the package that carries it, and
stands only with the licences it is an exception of. Every term of an `AND` needs
its evidence; of an `OR`, one. `metadata/reviewed-licences.tsv` holds the terms
read from the notice of a package by a person, by package and notice digest,
and outranks the declaration; a package with a row for another notice is pending
again, and so is a held package (`HELD_PACKAGES`, whose licence the owner
settles) without a row for this one. The pairs and `LicenseRef-` names the
terms may use are the catalogue's, which the acknowledgements read
(`scripts/deckarium-image-licence-names.tsv`). A blank licence name means catalogue review is
pending and the row still names its original notice digest; the manifest lists
the pending packages. In build output the three inventories are in `common/`
with the same basenames. An accepted release has an empty pending licence list.
`scripts/check-embedded-artifacts.py --deckarium-image` compares the installed,
staged and packaged copies with the descriptor and the work tree. A change to an
input that the accepted release does not carry is pending until a release
carries it (`AGENTS.md`, "Release builds").

## Image and startup contract

`overlay/` holds what the producer adds to the Arch root: the image-owned
init and its storage preparation, the Gamescope session and its supervisor, the
`steam` launcher, the shutdown unit, and the udev rules for
the V4L2 decoder, Steam's controllers and the host's pointer (a touchscreen to
Gamescope, which only then moves its cursor; the launcher moves the cursor out
of Gamescope's parking pixel so the keyboard reaches Big Picture before any
click). A further rule keeps the runtime's absolute "Kernarium Pointer" from
libinput, so the runtime's relative mouse is the only mouse Gamescope sees.
The session's processes run in the login scope, not in `steam-gaming.service`,
so a power-off orders that scope after `steam-shutdown.service`
(`overlay/etc/systemd/system/session-.scope.d`). The unit asks the client that
has shown Big Picture to exit, then signals the session supervisor and gives
its reaper a bounded wait; with the client gone it gives the compositor
4 seconds to leave and then ends it, before systemd stops the login scope.
Gamescope's seat release can otherwise wait out logind's 25 second D-Bus
timeout, although logind has answered, and hold the power-off that long.
One supervisor owns the session state and, on TERM or HUP, can clear a
Steam crash marker created after launch once the client group stops cleanly,
with no Big Picture window or update phase observed in the session.
`enabled-units.txt` lists the units the build enables. The guest draws no boot or
installation screen: the app shows the start's progress from the console records
below. The audit (`verify-image.py`) requires Gamescope, the
guest graphics runtime and the VA-API backend with its
session wiring and the Plasma desktop. It rejects files named for Valve's client
and copies of the previously bundled installer, including copies under other
names, and any other desktop environment, display manager or software centre.

The audit runs on the tree that is sealed and, in `build.sh`, on the extraction
of the sealed file. 32-bit code is held to five rules: an i386 ELF is in
`/usr/lib32` alone and named by a `lib32-` package or the i386 runtime's
record; no 64-bit ELF is there; every library a 32-bit file needs is there; so
are the libraries of
[`metadata/required-lib32.txt`](metadata/required-lib32.txt); and
`/usr/lib/ld-linux.so.2` links to the loader. The linker's configuration names
`/usr/lib32` and its cache lists the required libraries. The audit also
requires the tracked overlay byte for byte, as regular files of the tracked
mode owned by root, and refuses a 32-bit ELF of any other machine (an x86-64
one in a 32-bit class included), a setuid or setgid file outside the set Arch's
packages ship, a file writable beyond its owner (the rule is by group: only a
file whose group is `utmp` may be group-writable, whoever owns it, and none is
writable by others), an entry that belongs to anyone but root, the system
account of its package or the login user's own home (which is exempt from that
rule alone, never from the type, privilege and write checks), and a special
file outside `/dev`. Every program and library (an ELF or executable file,
wherever it is) and every file in a program directory (`usr/bin`, `usr/sbin`,
`usr/games`, `usr/libexec`, `usr/local`, `opt`, `srv`, and the image's own
`usr/share/uml-steam` and `usr/share/uml-vulkan`) must be named by an installed
package's file list, the overlay, a guest graphics runtime's record or the
build's own outputs. Data the system generates (caches, catalogs, byte code)
outside those directories is not accounted for.

The files the packages install are read from the pinned package files and
compared with the tree: none is missing or differs, and neither a package's
database entry nor `/usr/lib32` holds another. The overlay, the guest graphics
runtimes and the build's own edits under `/etc` take a package's place.

The audit also reads the settings the image relies on as the services read
them: each enabled unit is a link to its unit file in the image, the wired
profile and the NetworkManager, logind and sleep configuration are taken
with their drop-ins in order and their comments ignored, every zone of the
time zone index is data the system accepts, and every locale of the
languages is compiled. Each program the desktop's session and launchers run is
an executable file, the Flathub remote is Flatpak's own definition with
Flathub's address and key, and each font file has the glyphs of its script
(its character map is read). Each layer that the Vulkan Loader settings turn
off is named, at the absolute path the settings give, by a manifest the loader
takes, and no entry of the settings leaves it on.

- **Devices.** The system image is `ubd0` and the data disk `ubd1`.
- **Storage.** The EROFS root stays read-only. The data disk is a raw GPT disk
  with one ext4 partition mounted at `/userdata`, whose `home` and `root` are
  bind mounted at `/home` and `/root`; `/run` and `/tmp` are tmpfs. Only the
  user-owned subtrees of `/var` (log, cache, tmp, spool and the state of
  systemd, dbus, polkit and NetworkManager) come from the disk; the package
  database and the rest belong to the image and change with it.
  A home or root home that a full disk could not supply is not bound. The
  image's own empty directories stay and boot continues. A
  `/var` subtree is seeded on the disk staged and renamed into place when
  whole, and a completeness record beside it (outside the subtree) is written
  after the rename. A subtree the disk cannot supply is a 32 MiB tmpfs seeded
  from the image for that start; the system's Flatpak store (`var/lib/flatpak`)
  is the exception, and stays the image's read-only copy until the disk can
  supply it (the Bazaar icon binds it then, or asks the person to free some
  space). A subtree that is there without the record (an
  earlier image's, possibly interrupted) is topped up from the image, copying
  only what is missing, each entry staged beside its place and renamed into it,
  and overwriting or removing nothing, and then recorded; if that fails it is
  bound as it is and logged. The layout record and the
  bind sources are opened the same way. Only a lookup that answers "not found"
  means a path is absent: any other answer is retried a few times and then
  stops the boot with a message that the disk could not be read and was not
  changed, so a healthy home or layout is never replaced by an empty or older
  one.
- **First start.** The supervisor fetches the installer over HTTPS only when
  the data disk has no runnable client. It checks the download against the
  vendor manifest and publishes the native executable atomically on the disk.
  A retained client or installer is reused. The supervisor tells the app how
  the fetch and the client's bootstrap go and why a start cannot go on (see the
  records below). It retries unavailable network connections and bounds starts
  that stall after reaching the server. SIGTERM and SIGHUP stop the active
  subprocess group.
- **Deck mode.** The client starts with its Deck options (`-steamos3
  -steamdeck -gamepadui`), so it shows its Deck interface and power menu.
  Until the person has been through the client's first-start pages (welcome,
  language, time zone, network and update), the supervisor adds the client's
  test mode, the only way the client shows them on this platform, and records
  the end of the pages on the data disk (`~/.local/state/kernarium/first-start`)
  when the client's web helper log says they are complete. That word is kept
  until it is acted on: the record is written again until it is written, and
  the log is read to its end when the client exits. However the client then
  ends, the next one starts without the test mode, once no process of the old
  one is left in the session: the client is first asked to exit (only a client
  that has shown Big Picture and has its web helper is asked, as the power-off
  asks), and what stays is ended by its identity, TERM and then KILL. A client
  that cannot be removed ends the session as failed, which its unit starts
  again; so does one that ends without ever showing a window. A disk that holds
  a signed-in client skips the pages. The image is no factory image
  (`/etc/steamos-oobe-image` stays absent). Where the client calls a handheld's
  tool it finds an answer: `steamos-update` reports that no update exists
  (system updates come with the app) and `steamos-select-branch` the one
  branch, `stable`. The Network page reads NetworkManager, which brings up the
  guest's one wired link, ready when the app starts the guest; without a link
  the page stays and says so. The system never suspends (logind ignores the
  suspend and hibernate keys and `AllowSuspend=no`), and the power key keeps
  logind's clean power-off. The client's "Switch to Desktop" runs
  `steamos-session-select` (see [The desktop](#the-desktop)).
  Two words of the kernel command line, which the app never passes, are
  timing hooks: `kernarium.deck=0` starts the client without `-steamos3
  -steamdeck`, and `kernarium.oobe=1` or `=0` shows or leaves out the first-start
  pages whatever the data disk says. The bench's `--image-extra` hands them over.
- **Language and time zone.** The root is read-only, so the choices of the
  first-start pages live on the data disk in `/userdata/system`
  (`timezone`, `locale.conf`), a directory of the session user. The client's
  time zone page runs the image's `steamos-set-timezone`, which keeps a
  zone name that is a zone file of the image. The language comes from the
  client's registry file; the supervisor starts the client with the matching
  `LANG` and keeps it, and with the chosen zone as `TZ`. The desktop session
  reads the registry file itself at its start, so a language chosen in the
  first-start pages is the desktop's before the client has started again, and
  writes it to Plasma's own locale file, which Plasma prefers to the
  environment. The language is Steam's choice: one set in Plasma's settings
  does not stay.
  A choice that changed leaves a marker in that directory, and
  `kernarium-system.path` starts `kernarium-system.service` for as long as the
  marker exists (nothing runs between two choices). The service switches the
  running system, and the storage stage does so on every boot,
  through `/run/kernarium/localtime` and `/run/kernarium/locale.conf`, to which
  `/etc/localtime` and `/etc/locale.conf` link. `kernarium_system.py` reads
  both files back as untrusted: a zone must be a plain zone name inside the
  zoneinfo directory and a locale must be one the image generates. The image
  generates exactly the locales of Steam's 30 languages. Its fonts are Noto
  (every script but Chinese, Japanese and Korean, and emoji), Adobe's Source Han
  Sans for those three, and DejaVu and Adwaita; `verify-image.py` requires one
  for each script. `timedatectl` does not show or set the zone.
- **Idle processes.** Only what a session uses runs, and a service that is
  used now and then starts when it is used. The Gamescope session's bus
  (`/etc/dbus-1/gaming-session.conf`) is the distribution's without the
  accessibility bus, which nothing in that session uses; WirePlumber manages
  the sound hardware only (the image has no Bluetooth and no camera); the
  desktop starts neither the polkit agent (the rule grants every request) nor
  the global menu proxy (the panel has none); and `kernarium-system.service`
  runs only when a choice changed.
- **Crashes.** A program that crashes leaves no dump, as on the Debian image:
  `/etc/sysctl.d/50-coredump.conf` has the name of the file systemd-coredump
  ships, so it replaces it, and sets the kernel's own `core` pattern instead of
  the pipe to `systemd-coredump`. The two session units, `steam-shutdown.service`
  and the user's service manager (`user.conf.d`) set the core limit to zero, so
  that no program of a session can write a core file.
- **User database.** `systemd-userdbd` is masked: every user and group is in
  `/etc/passwd` and `/etc/group`, and its socket would start it at the first
  lookup of nsswitch's `systemd` entry.
- **Data layout.** `metadata/disk-policy.json` sets `data_layout` to 3: the
  layout of the partition, which the app passes to the runtime and the host
  checks before growth. What the filesystem holds is versioned by two numbers
  in `/userdata/.layout.json`: `min_reader_layout` rises only when an image
  changes the disk in a way an older image cannot read, `schema_revision` rises
  with every addition an older image can ignore. The policy's
  `supported_min_layout`, `current_breaking_layout` and `current_revision` are
  the numbers the storage stage carries. The storage stage refuses a disk
  whose `min_reader_layout` is above its own (`newer-disk`) or below the
  supported minimum (`old-disk`) and opens any other. A disk of a lower
  `schema_revision` gets the steps up to the current one and is recorded after each; a disk of
  a higher one is opened and left as it is, and the keys of the record it does not know are
  ignored. The record is read wherever it is found, beside a bare number 3
  as well, and a reader this image does not support refuses the disk before
  anything is written. `/userdata/.layout` keeps the bare number 4, so that an
  image that reads bare numbers (this image's predecessor, layout 3) refuses
  the disk as newer. A disk of that earlier scheme, bare number 3 with the deck
  home, is opened and rewritten to this one on its first start, after which
  the earlier image no longer opens it; layouts 1 and 2 are refused as old
  disks, and so is a disk without complete records whose home is the `uml`
  home (a disk with both records does not look at its home). The storage
  stage grows the filesystem to its partition before it writes its first
  record, so that a full disk that a person enlarged has room for them; a disk
  that has none even then is refused as `disk-full`, and nothing is erased.
  The names `nix`, `linuxbrew` and `containers` on the disk are reserved for
  what an image adds later.
  The image carries the partition layout as the integer text in
  `/usr/share/uml-steam/data-layout`.
  The release and the bundled `deckarium-system` carry `guest/disk-policy.json`
  and `release-manifest.json`, where `image.data_layout` repeats the value.
  The acceptance descriptor records `DECKARIUM_IMAGE_ACCEPTED_DATA_LAYOUT`.
  The host reads the bundled policy and refuses an older disk before growth.
  Formatting writes both records. A clean disk
  with only the formatter's initial contents, whichever of the two records
  it has, can finish initialization.
  The guest checks existing disks with the block device set read-only and
  journal replay disabled. On refusal, the guest logs the reason on the
  console, tells the app with a `boot-error` record and runs the services
  needed for orderly power-off. An older disk must be
  erased on Home before it can be used with this image.
- **Data-disk safety.** The image-owned init formats only a new partition
  carrying the launcher's initialization marker, repairs existing ext4 with
  `e2fsck -p`, and stops boot with a visible recovery message rather than
  erasing an unrecognized disk. Before systemd starts, the storage stage grows
  ext4 online only on its own exclusive mount, after a successful check and
  layout validation. It leaves a filesystem that already fits its partition
  alone. It logs a failed growth attempt and continues on its mounted disk.
  Recognized filesystems whose geometry exceeds the partition are refused
  before preen can write. Later boots never replace an existing home's files.
- **Session.** `steam-gaming.service` starts a Gamescope session as the
  image-owned `deck` user (UID and GID 1000), whose home is `deck` under
  the `/home` mount. The session is ready when the client's X window
  (`Steam Big Picture Mode` in English; found by its class in any language)
  becomes viewable. After a failure, such as a Gamescope crash, systemd waits
  two seconds before trying again, subject to three starts per five-minute
  interval including the initial start. Each attempt tries to stop a recorded
  supervisor, then waits up to 12 seconds for an existing lock; failing to
  acquire it fails that attempt. The session does not wait for the network:
  the image's own `systemd-user-sessions.service` leaves `network.target` out
  of its order, so NetworkManager starts beside the session, not before it.
- **Controllers.** The `/dev/uhid` udev event activates
  `kernarium-gamepad.service` under a dedicated unprivileged account with
  access to that device. It uses the shared
  [Android relay sources](../../../android/lineage-24/overlay/gamepad) and
  their AGP1 protocol on vsock port 5558. Only the host CID can connect.
  Host HID descriptors and reports create the guest controllers, and HID output
  reports return to the host for rumble. The relay carries its Apache-2.0 notice.
- **vCPUs.** With four vCPUs or more the supervisor keeps apart programs that
  would push each other's translated code out of a vCPU. While Steam runs a
  game, the game, which is everything below Steam's `reaper SteamLaunch AppId=`,
  is placed away from the last vCPU or two. While a window of an app other than
  Steam is in front and no overlay takes its input, the sound and the rest of
  the session are bound to those last vCPUs, a sound service that restarts too.
  While Steam or its overlay is in front of a game the rest has every vCPU again
  and the sound keeps its own, and when the last game ends everything has every
  vCPU. An X server that has not answered for two seconds frees everything until
  it answers again. The image binds nobody else: the supervisor moves a thread
  only while it has what the supervisor gave it or what it inherited of that
  and, every half minute, one that has gone back to an earlier such mask short
  of all vCPUs, so a thread that chooses other vCPUs keeps them.
  `kernarium.affinity=0` on the kernel command line turns all of this off.
- **Shutdown.** `steam-shutdown.service` stops before the session and asks the
  client to exit (`steam -shutdown`, at most 40 seconds), then ends a compositor
  that has not left 4 seconds after it, before systemd powers the machine off.

The host scans raw guest console bytes for a record separator (hex 1E),
the exact ASCII payload below, and a unit separator (hex 1F). A fresh record
separator starts a new frame even in the middle of console output. Match only
the payloads below with both delimiters and preserve incomplete frames across
reads. These records convey progress. Steam emits each of its stages once per
gaming session, including sessions that retry bootstrap; `steam-progress` and
`boot-error` come as often as the start's state changes and carry at most 64 bytes.

| Stage | Frame payload (between 1E and 1F) | When emitted |
| --- | --- | --- |
| Disk growth | `DECKARIUM disk-growth grown` | The checked ext4 filesystem's block count increased. |
| Disk growth | `DECKARIUM disk-growth unchanged` | Ext4 already occupies all whole blocks in the partition. |
| Disk growth | `DECKARIUM disk-growth refused` | The disk could not be checked, mounted or accepted, or the growth attempt failed. |
| Game disk ready | `DECKARIUM stage game-disk-ready` | The storage stage has prepared the data disk and its bind mounts. |
| Steam starting | `DECKARIUM stage steam-starting` | The supervisor starts working on the client, before any installer fetch. |
| Steam ready | `DECKARIUM stage steam-ready` | The supervisor first sees the Big Picture window viewable. |
| Steam progress | `DECKARIUM steam-progress <phase>[ <done> <total>]` | Steam's setup is in this phase: `fetch`, `check`, `download`, `install`, `launch` or `offline`. Only `fetch` and `download` may state how many bytes are done of the total. |
| Boot error | `DECKARIUM boot-error <reason>` | The start cannot go on. The storage stage names `old-disk`, `newer-disk`, `disk-repair`, `disk-unreadable` or `disk-full`; the session names `server`, `damaged`, `tls`, `update-needed`, `disk-full`, `timeout` or `failed`. |

The session writes its status as one line into `steam-status` in its runtime
directory, replaced atomically; `kernarium_markers.py`, run as root by a path
unit, turns it into a record. The directory belongs to the session user, so the
reader takes the file by rename, opens it without following a link, and
accepts only a regular file of at most 64 bytes that names one of the allowed
phases or session reasons. Whatever it finds is gone afterwards once it has been
written to the console whole, and a status that waits together with
`steam-ready` is dropped. A record the console could not take stays where it
is, and the reader's next run, a few seconds later, writes it again. The
session queues `steam-starting` and `steam-ready` in that order and writes a
marker the filesystem refused again with a growing pause. The reader's units
lift the start and trigger limits, so quick changes cannot rate-limit away
`steam-ready`. The session writes nothing after readiness. A new try at the
installer fetch and each download pass start their counts again. The app lists
the same phases and reasons (`SteamBootProgress.swift`); a tooling test keeps
the lists equal.

## The desktop

Every image carries KDE Plasma, Flatpak and the fonts of Steam's languages
(`packages/desktop.txt`, `packages/fonts.txt`). Nothing starts them with the
system. The desktop is `kernarium-desktop.service`, which nothing enables:
Steam's "Switch to Desktop" calls `steamos-session-select`, which starts
`kernarium-session-switch@desktop.service`. The desktop's "Return to Gaming
Mode" is Plasma's own logout (`kernarium-desktop-return`): applications may ask
to save, the person may cancel and the desktop stays, and when the session ends
the desktop service's success path starts Steam. A running install (Bazaar's
own first one, or a pull of Flatpak's, in the store or from a command: its
client holds the lock files of a child repository under `/var/tmp`; a store
that is only open does not count; a look at the locks or processes that fails
counts as an install) is named first, and the person chooses to stay or to
return. A desktop that does not answer is ended through the switch unit only
when the person says so in a question of ours. A question that cannot be shown
leaves the first request on the desktop, remembered for five minutes for that
question alone (a request that cannot be remembered stays too), and a second
request for it in that time goes on. `kernarium-session`
ends the session that has the seat, waits until none of its processes is left
(twice, before it gives up) and starts the other, under one lock and one bound,
so the Gamescope and KWin sessions never run together. A switch that ends in
the middle, a worker that is killed and a desktop that fails are answered by
the one failure handler, `kernarium-session-recover.service`. A switch records
the session it goes to before Steam is asked to exit, and the handler, under
the same lock, finishes a switch whose record it finds (Steam may still be
saving with its unit active, and then exits on its own); without a record, and
unless a session runs or is starting or the system shuts down, it starts Steam,
else the desktop. It says on the console when neither starts. A deliberate switch
resets the start limit of the unit it starts, so no number of returns is a
crash loop. A desktop whose session manager is gone (KWin restarts itself, the
shell does not) is ended, so the screen is never left black. An application
that locks the person's own session is answered by the desktop's wrapper, which
unlocks it a bounded number of times (the account has no password); a session
that stays locked is ended. The desktop service drops `CAP_WAKE_ALARM` from its
bounding set, which logind gives a session and Flatpak's bubblewrap refuses. The
records the app reads are Steam's: they say nothing while the desktop runs.

The root is read-only, so Plasma, Flatpak and AppImage keep their data in the
home and in `/var/lib/flatpak`, both on the data disk. polkit answers every
authorisation of an active local session's wheel user (one user, no password,
the person's own system) and, outside a session, only the store's own Flatpak
install, update, uninstall and appstream actions for the image's account. No prompt
waits for a password; the lock screen, the wallet, file indexing, dimming and
suspend are off (`/etc/xdg`), and neither a menu nor a shortcut offers the lock
screen, which an account without a password cannot leave again. There is no
software centre or system updater: updates come with the app. The Bazaar icon
on the desktop installs Bazaar from Flathub on its first click
(`kernarium-bazaar`). The launchers and the dialogs of both scripts speak the
language chosen in Steam (English, Japanese, Simplified and Traditional
Chinese; any other is English): the launchers by the locale keys of their
`.desktop` files, the dialogs by `kernarium-messages.sh`, which the scripts
source. A launcher copy on the desktop folder that is still byte for byte one
an earlier image placed there is refreshed at the desktop's start; one the
person changed or deleted is left as it is. Flatpak apps use the GTK 4
Vulkan renderer (a user override the desktop session sets unless the person
chose one): through the default renderer their window is transparent. The
panel is the image's own layout, pinning only programs the image has.
A fontconfig rule (`overlay/etc/fonts/conf.d/55-kernarium-noto-sans-first.conf`)
ranks Noto Sans before the font of the interface language for the generic
sans-serif, so that Latin, Greek and Cyrillic never come from the Japanese,
Korean or Chinese font's full-width forms while Hangul, kana and Han still do.
The Steam launcher copies it to `~/.config/fontconfig/conf.d`, the one place
Steam's own runtime reads, at each start of the client, and replaces a copy
there only when its text is one an image shipped: an edited one stays. A rule
that stops shipping has its copy removed on the same terms.
A second rule (`overlay/usr/share/uml-steam/fontconfig/56-kernarium-font-cache.conf`),
copied the same way, keeps that runtime's font list in `~/.cache/fontconfig`:
its containers are new at each start of a Windows game, which would otherwise
read every font file again.
A Vulkan Loader settings file
(`overlay/etc/vulkan/loader_settings.d/vk_loader_settings.json`) turns
Gamescope's WSI layer off for Steam's own UI processes (`steam`,
`steamwebhelper`, `gldriverquery`) alone by exact executable path, keeping
`ENABLE_GAMESCOPE_WSI=1` for launched games; the Steam launcher copies it to
`~/.config/vulkan/loader_settings.d`, which Steam's runtime shares, replacing
a copy there only when its text is one an image shipped.

## Battery

The app feeds the device's battery to [`battery/`](battery), which the builder
root compiles into `kernarium-battery`. It owns `org.freedesktop.UPower` in
place of UPower's own daemon, and UPower's clients (seen: `upower`, KDE's Solid
and SDL) read the battery there; Steam's interface and a Plasma session have not
been checked with it. `kernarium-battery.socket` listens on vsock port 5559 and
serves the host CID only; the socket and the bus each start the service, nothing
enables it, and it sleeps until the host or a client speaks. It runs as its own
unprivileged user.

The host sends the level and the charge on connecting and at each change, in
the frame [`battery_state.hpp`](battery/battery_state.hpp) reads. While no host
is connected there is no battery. Nothing in the image is set to act on a low
battery: the service answers `Ignore` as UPower's critical action, and
`/etc/xdg/powerdevilrc` turns PowerDevil's off.

## Text of the host's keyboard

The key codes of a device's keyboard reach a guest one key at a time, so a word
with letters that no US key has cannot be typed that way. [`text/`](text), which
the builder root compiles into `kernarium-text`, types such text into the window
that has the focus, in both sessions. `kernarium-text.socket` listens on vsock
port 5560 and serves the host CID only; the service runs as the person's user,
writes no log, leaves no core file and overwrites a text's buffers when the text
is done. The requests are in [`text_protocol.hpp`](text/text_protocol.hpp): text,
presses of backspace and of Enter, and a request that gives the usual key map back
before the host presses a key of its own.

The service lends the ordinary letter and digit key codes of the X server to the
letters of a text (`XChangeKeyboardMapping`), asks the window that has the focus
twice whether it has caught up (`_NET_WM_PING`; a window that takes no such
question gets 0.3 seconds instead), presses the codes and, after five seconds
without text, gives the usual map back. In the gaming session it presses them
through XTEST, on the X server gamescope names as the one with the keyboard; in
the desktop session through KWin's fake input, which KWin offers it because of
[its desktop entry](overlay/usr/share/applications/kernarium-text.desktop)
(XTEST raises a permission dialog there), and a Wayland program there takes the
keysyms without any map.

A text goes in parts of at most 32 letters. Before each the service asks again
who would get it, and ends the text, with the answer that it was refused, when
another window or the other way has the focus, or when Control, Alt or Super is
held. A part of it may then have arrived. A Wayland program is asked for once
per text, because the question waits for Xwayland, which is busy for seconds
with the keysyms: a switch of windows while such a text arrives (about a second
for 100 letters), or Control, Alt or Super pressed then, is not seen, and the
rest of the text goes to the window that has the focus, also an X program's.
From one Wayland program to another is a change it never sees. One press of
backspace or Enter that follows such a text asks nothing while Xwayland is still
behind with it, so Control, Alt or Super held then make a command of it; a text,
or two or more presses of backspace in one request, waits for Xwayland first.
Caps Lock is off while a text of letters is typed; where Xwayland is still behind
with a Wayland program's text, or is gone, the Caps Lock key is pressed back
through KWin without asking it. A text also ends when the host closes the
connection, or only its sending side, when a newer connection waits and when the
service stops. A step that X or KWin does not answer within 15 seconds ends the
service, and while Xwayland is behind with a Wayland program's keysyms it gets up
to two minutes more; a stop of the service waits as long, so that the note of
Caps Lock is read.

The usual map and Caps Lock are noted on the X server while they are changed,
and come back when the service stops or dies (`--restore`). Steam's page loses a
key when about 50 reach it without a pause, so to a window of Steam (by its
`WM_CLASS`) at most 40 keys go together, and the next ones wait 2.5 seconds.

A game that has no text field takes a letter that is not on a US key for the key
it was lent, and may act on it.

## Video decode

Valve's x86-64 CEF has no stateful V4L2 decoder, so its only hardware path is
VA-API, and neither Arch nor upstream has a VA driver for this device. The
image builds and installs its own,
[`tools/video/va-v4l2`](../../video/va-v4l2/README.md#in-the-steam-x86-64-image),
which also records how the session selects it.

## Interactive boot

```sh
python3 tools/rootfs/steam-x86_64/boot.py \
  --emulator /path/to/uml-darwin \
  --rootfs /path/to/guest/system.erofs \
  --userdata /path/to/your-userdata.img --size-gib 32 \
  -- --video --gpu-display=native
```

The launcher owns the storage, init, console, memory and engine arguments and
rejects them in the trailing pass-through list. The image and the data disk
are named on the kernel command line, so it refuses a path with whitespace, a
double quote, a comma or a colon. It creates a sparse GPT disk only when
`--userdata` is absent and holds an exclusive launch lock; the size option
applies at creation only and never resizes or resets existing data. Keep the
data disk backed up separately from the replaceable image. The first start
on a new disk needs the network and a few GiB of the disk; the disk policy's
minimum and default capacities (`metadata/disk-policy.json`) leave room for games.

## Tests

`tests/tooling/rootfs/test_steam_x86_64_*.py` cover the lock and inputs, the
audit, the storage stage, the release tools and the embedded-artifact check on
synthetic trees (see [`docs/testing.md`](../../../docs/testing.md#rootfs-contract)).
