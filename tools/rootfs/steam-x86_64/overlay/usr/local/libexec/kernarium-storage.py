#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Mount persistent data without making the immutable root writable.

The image is two block devices: the system image (read-only root) and the data
disk (one ext4 partition). The data disk holds the home, so Valve's client
lives there. The data disk's content is versioned by two numbers (see LAYOUT_RECORD); only this
script changes them.

Names the disk reserves for what an image adds later, which no image uses for anything else:
`nix`, `linuxbrew`, `containers` and `var/lib/flatpak`. A path an image does not know is left alone.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import errno
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from typing import Callable, NamedTuple
import uuid

import kernarium_system as system
from kernarium_markers import BOOT_ERRORS, DISK_ERRORS, emit

IMAGE = Path("/usr/share/uml-steam")
DATA = Path("/userdata")
DBUS_STATE = Path("/var/lib/dbus")
RUNTIME = Path("/run")
MOUNTINFO = Path("/proc/self/mountinfo")
DISK_LABEL = "kernarium-data"
NEW_DISK = b"KERNARIUM NEW USER DATA v1\n"
OLD_DISK_MESSAGE = "Game disk is from an earlier system image. Use Erase Game Disk on Home."
NEWER_DISK_MESSAGE = "This data disk is from a newer version. Update the app to use it."
REPAIR_MESSAGE = "Your data needs filesystem repair. The disk has been preserved; it was not erased."
# Keep in sync with metadata/disk-policy.json. DATA_LAYOUT is the layout of the partition, which the app
# passes to the runtime and the runtime checks before the guest starts; what the filesystem holds is
# versioned by the numbers below. Layout 3, which used the deck home and was a bare number in LAYOUT_FILE,
# is read as an earlier disk of this scheme and rewritten on its first start.
DATA_LAYOUT = 3
LAYOUT_FILE = ".layout"
# What an image of this scheme needs of the disk: `min_reader_layout` rises only when an image
# changes the disk in a way an older image cannot read, `schema_revision` rises with every addition an
# older image can ignore. An image refuses a disk whose min_reader_layout is above CURRENT_BREAKING_LAYOUT or
# below SUPPORTED_MIN_LAYOUT; it opens any other, does the steps up to CURRENT_REVISION on a disk below it
# and leaves a disk above it as it is. LAYOUT_FILE keeps the bare LEGACY_LAYOUT so that an image of the
# earlier scheme, which reads bare numbers, refuses the disk as newer.
LAYOUT_RECORD = ".layout.json"
LEGACY_LAYOUT = 4
SUPPORTED_MIN_LAYOUT = 1
CURRENT_BREAKING_LAYOUT = 1
CURRENT_REVISION = 0
# Step `n` takes a disk of revision n-1 to revision n. Each is repeatable: a start that ends in
# the middle of one does it again.
REVISION_STEPS: dict[int, Callable[[Path], None]] = {}
SYSTEM_DIRECTORY = "system"
REFUSAL_TARGET = "kernarium-storage-refused.target"
SYSTEMD = "/usr/lib/systemd/systemd"
USER_VAR = ("log", "cache", "tmp", "spool", "lib/systemd", "lib/private", "lib/dbus", "lib/polkit-1",
            "lib/NetworkManager", "lib/flatpak")
# What a /var subtree the disk cannot supply becomes for one start: a tmpfs of this size seeded from the
# image. The image's subtrees are a few MiB together; the bound caps what a session may write into each.
VAR_TMPFS_SIZE = "32m"
# The system's Flatpak store has no such stand-in: an install needs about a gigabyte, and a store that is
# memory loses what it holds at the next start. Without the disk it stays the image's read-only copy, and
# the store icon binds it from the disk when there is room (`--bind-flatpak`).
DISK_ONLY_VAR = ("lib/flatpak",)
VAR_SCRATCH = Path("/run/kernarium-var")
USER = (1000, 1000)
USER_NAME = "deck"
OLD_USER_NAME = "uml"
# A lookup that fails for any reason but "not there" is retried this often, this far apart, and then stops the boot.
LOOKUP_ATTEMPTS = 3
LOOKUP_PAUSE = 0.5


def run(*args: str, timeout: int = 120) -> None:
    subprocess.run(args, check=True, timeout=timeout)


class Refusal(RuntimeError):
    """The boot stops with this message, and the app is told `reason` (one of the disk errors it knows).

    A failure that carries no reason of its own leaves the disk preserved and needing repair.
    """

    reason = "disk-repair"


class OldDisk(Refusal):
    reason = "old-disk"


class NewerDisk(Refusal):
    reason = "newer-disk"


class DiskFull(Refusal):
    """The data disk has no room for the records this image must write, and the filesystem cannot grow.

    Nothing was erased. The app already knows this reason from the client's own start.
    """

    reason = "disk-full"


class DiskUnreadable(Refusal):
    """A lookup on the data disk failed for a reason other than "not there": it cannot be read right now.

    Nothing was changed, and nothing may be inferred from it (an empty home, an older layout), so the boot
    stops with this message.
    """

    reason = "disk-unreadable"


def lookup(path: Path) -> os.stat_result | None:
    """`lstat` of `path`, or None when it is not there.

    Only FileNotFoundError means "not there". Any other error is retried a few times, then raises
    DiskUnreadable: a disk that cannot be read must never look like one that holds nothing.
    """
    failure: OSError | None = None
    for attempt in range(LOOKUP_ATTEMPTS):
        try:
            return os.lstat(path)
        except FileNotFoundError:
            return None
        except OSError as error:
            failure = error
            if attempt + 1 < LOOKUP_ATTEMPTS:
                time.sleep(LOOKUP_PAUSE)
    raise DiskUnreadable(f"The data disk could not be read at {path}: {failure}. "
                         "Nothing on it was changed. Restart to try again.")


def present(path: Path) -> bool:
    return lookup(path) is not None


def read_record(path: Path) -> str:
    """The text of the regular file `path`; a read that keeps failing raises DiskUnreadable."""
    failure: OSError | None = None
    for attempt in range(LOOKUP_ATTEMPTS):
        try:
            return path.read_text()
        except OSError as error:
            failure = error
            if attempt + 1 < LOOKUP_ATTEMPTS:
                time.sleep(LOOKUP_PAUSE)
    raise DiskUnreadable(f"The data disk could not be read at {path}: {failure}. "
                         "Nothing on it was changed. Restart to try again.")


def seed_tree(source: Path, destination: Path) -> None:
    """Copy `source` to the absent `destination`, owner and mode kept, atomically."""
    if present(destination):
        return
    temporary = destination.with_name("." + destination.name + ".kernarium-seed")
    if present(temporary):
        # Only this interrupted first-copy staging entry is disposable, and never followed.
        if temporary.is_symlink() or not temporary.is_dir():
            temporary.unlink()
        else:
            shutil.rmtree(temporary)

    def copy(src: str, dst: str) -> str:
        with open(src, "rb") as incoming, open(dst, "wb") as outgoing:
            while chunk := incoming.read(4 << 20):
                outgoing.write(chunk)
        shutil.copystat(src, dst)
        info = os.stat(src)
        os.chown(dst, info.st_uid, info.st_gid)
        return dst

    temporary.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(source, temporary, symlinks=True, copy_function=copy)
    for base, directories, names in os.walk(source):
        for entry in [Path(base), *(Path(base) / name for name in directories + names)]:
            target = temporary / entry.relative_to(source)
            info = entry.lstat()
            os.chown(target, info.st_uid, info.st_gid, follow_symlinks=False)
    os.sync()
    temporary.rename(destination)
    os.sync()


def check_filesystem(device: Path) -> bool:
    try:
        # A read-only ext4 mount can still perform orphan cleanup on a writable
        # block device. Keep the partition read-only until the probe is unmounted.
        run("blockdev", "--setro", str(device), timeout=15)
        identified = subprocess.run(["blkid", "-p", "-s", "TYPE", "-o", "value", str(device)],
                                    capture_output=True, text=True, timeout=15)
        filesystem = identified.stdout.strip()
        new = identified.returncode in (0, 2) and not filesystem
        if not new:
            identified.check_returncode()
        unfinished = False
        if new:
            with device.open("rb") as stream:
                stream.seek(1024)
                marker = stream.read(len(NEW_DISK))
            if marker != NEW_DISK:
                raise RuntimeError("User-data filesystem is unrecognized. The disk has been preserved for repair.")
        elif filesystem != "ext4":
            raise RuntimeError("User-data partition is not ext4. The disk has been preserved.")
        else:
            # Preen can write even when it later diagnoses truncated geometry.
            try:
                checked_geometry(device)
            except (RuntimeError, ValueError) as error:
                print(f"Kernarium: data disk check refused: {error}", flush=True)
                raise RuntimeError(REPAIR_MESSAGE) from error
            unfinished = probe_layout(device)
        run("blockdev", "--setrw", str(device), timeout=15)
    except DiskUnreadable:
        # A read that kept failing says nothing about the filesystem: the app is told the disk
        # is unreadable, not that it needs repair.
        raise
    except (OSError, subprocess.SubprocessError) as error:
        print(f"Kernarium: data disk check refused: {error}", flush=True)
        raise RuntimeError(REPAIR_MESSAGE) from error

    if new:
        # Write the layout during mkfs so even the first mount knows the layout.
        with tempfile.TemporaryDirectory(dir=RUNTIME) as template:
            (Path(template) / LAYOUT_RECORD).write_text(layout_text(CURRENT_BREAKING_LAYOUT, CURRENT_REVISION))
            (Path(template) / LAYOUT_FILE).write_text(f"{LEGACY_LAYOUT}\n")
            run("mkfs.ext4", "-q", "-b", "4096", "-m", "0", "-L", DISK_LABEL, "-d", template,
                "-E", "lazy_itable_init=1,lazy_journal_init=1", str(device))
    checked = subprocess.run(["e2fsck", "-p", str(device)], timeout=180)
    if checked.returncode not in (0, 1):
        raise RuntimeError(REPAIR_MESSAGE)
    return unfinished


def device_mounts(device: Path) -> list[list[str]]:
    """Match mountinfo by device number, including mounts made through aliases."""
    info = device.stat()
    if not stat.S_ISBLK(info.st_mode):
        raise RuntimeError(f"{device} is not a block device")
    number = f"{os.major(info.st_rdev)}:{os.minor(info.st_rdev)}"
    return [fields for line in MOUNTINFO.read_text().splitlines()
            if (fields := line.split())[2] == number]


def filesystem_header(device: Path) -> str:
    result = subprocess.run(["dumpe2fs", "-h", str(device)], check=True,
                            capture_output=True, text=True, timeout=15,
                            env={**os.environ, "LC_ALL": "C"})
    return result.stdout


def filesystem_size(device: Path) -> tuple[int, int]:
    header = filesystem_header(device)
    count = re.findall(r"^Block count:[ \t]+([1-9][0-9]*)$", header, re.MULTILINE)
    size = re.findall(r"^Block size:[ \t]+([1-9][0-9]*)$", header, re.MULTILINE)
    if len(count) != 1 or len(size) != 1:
        raise RuntimeError("could not read the ext4 block count and size")
    return int(count[0]), int(size[0])


def checked_geometry(device: Path) -> tuple[int, int]:
    count, size = filesystem_size(device)
    capacity = subprocess.run(["blockdev", "--getsize64", str(device)], check=True,
                              capture_output=True, text=True, timeout=15)
    target = int(capacity.stdout.strip()) // size
    if target < count:
        raise RuntimeError("the data partition is smaller than its filesystem")
    return count, target


def grow_filesystem(device: Path) -> str:
    # PID 1 owns this mount and has not started systemd or exposed the disk
    # through any bind mount. Accept only that one mount of this device.
    mounts = device_mounts(device)
    if len(mounts) != 1 or mounts[0][3:5] != ["/", str(DATA)]:
        raise RuntimeError("the data disk is not mounted exclusively by the storage stage")
    mount = mounts[0]
    filesystem, _, super_options = mount[mount.index("-") + 1:]
    if filesystem != "ext4" or any("rw" not in opts.split(",") for opts in (mount[5], super_options)):
        raise RuntimeError("the data disk is not mounted exclusively read-write by the storage stage")
    count, target = checked_geometry(device)
    if target == count:
        return "unchanged"
    # An explicit target uses filesystem blocks. Online ext4 resize cannot shrink.
    run("resize2fs", str(device), str(target), timeout=180)
    if filesystem_size(device)[0] <= count:
        raise RuntimeError("resize2fs did not increase the ext4 block count")
    return "grown"


def real_directory(path: Path) -> None:
    """`path` is a directory and not a link; a disk whose persistent paths are otherwise is not ours."""
    info = lookup(path)
    if info is None:
        raise DiskUnreadable(f"{path} on the data disk vanished while it was checked. "
                             "Nothing on it was changed. Restart to try again.")
    if not stat.S_ISDIR(info.st_mode):
        raise RuntimeError(f"{path} on the data disk is not a directory. The disk has been preserved.")


def real_ancestors(root: Path, relative: Path) -> None:
    """Every component of `relative` below `root` that exists is a real directory, the last one included.

    `lstat` follows the links of the components before the last, so each one is
    asked for itself: a link anywhere on the way is a disk that is not ours.
    """
    current = root
    for part in relative.parts:
        current = current / part
        if not present(current):
            return
        real_directory(current)


def persistent_directory(path: Path, mode: int = 0o755) -> None:
    """`path` of the data disk is a real directory: an existing one is checked, an absent one is made."""
    if present(path):
        real_directory(path)
        return
    try:
        os.mkdir(path, mode)
    except FileExistsError:
        real_directory(path)


def write_record(directory: Path, name: str, text: str) -> None:
    """Replace the regular file `name` of `directory` with `text`, through no link and atomically."""
    staged = name + ".new"
    descriptor = os.open(directory, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        with contextlib.suppress(FileNotFoundError):
            os.unlink(staged, dir_fd=descriptor)
        out = os.open(staged, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644,
                      dir_fd=descriptor)
        try:
            with os.fdopen(out, "w") as stream:
                stream.write(text)
                stream.flush()
                os.fsync(stream.fileno())
            os.rename(staged, name, src_dir_fd=descriptor, dst_dir_fd=descriptor)
        except BaseException:
            # A write that ran out of room must not keep the blocks it did get.
            with contextlib.suppress(OSError):
                os.unlink(staged, dir_fd=descriptor)
            raise
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


class Layout(NamedTuple):
    """What the disk says about itself: the bare number of LAYOUT_FILE (0 when absent), and the two numbers
    of LAYOUT_RECORD (None when absent)."""

    bare: int
    needs: int | None
    revision: int | None

    @property
    def complete(self) -> bool:
        return self.bare == LEGACY_LAYOUT and self.needs is not None


def layout_text(needs: int, revision: int) -> str:
    return json.dumps({"min_reader_layout": needs, "schema_revision": revision}) + "\n"


def read_layout_record(data: Path) -> tuple[int, int] | None:
    marker = data / LAYOUT_RECORD
    info = lookup(marker)
    if info is None:
        return None
    unreadable = RuntimeError("The data layout record is unreadable. The disk has been preserved.")
    if not stat.S_ISREG(info.st_mode):
        raise unreadable
    try:
        document = json.loads(read_record(marker))
    except ValueError:
        raise unreadable from None
    if not isinstance(document, dict):
        raise unreadable
    needs, revision = document.get("min_reader_layout"), document.get("schema_revision")
    # A number, not a flag; a newer image may add more keys, which this one ignores.
    if type(needs) is not int or needs < 1 or type(revision) is not int or revision < 0:
        raise unreadable
    return needs, revision


def disk_layout(data: Path) -> Layout:
    marker = data / LAYOUT_FILE
    info = lookup(marker)
    bare = 0
    if info is not None:
        if not stat.S_ISREG(info.st_mode):
            raise RuntimeError("The data layout record is not a regular file. The disk has been preserved.")
        try:
            bare = int(read_record(marker).strip())
        except ValueError:
            raise RuntimeError("The data layout record is unreadable. The disk has been preserved.") from None
    numbers = read_layout_record(data)
    return Layout(bare, *(numbers if numbers is not None else (None, None)))


def require_reader(found: Layout) -> None:
    """Refuse a disk whose JSON record names a reader this image does not support, whatever else it holds.

    The record is checked wherever it is found: beside a bare 3 an interrupted writer of a later scheme may have
    left it, and on an empty filesystem it says what the disk was formatted for.
    """
    if found.needs is None:
        return
    if found.needs > CURRENT_BREAKING_LAYOUT:
        raise NewerDisk(NEWER_DISK_MESSAGE)
    if found.needs < SUPPORTED_MIN_LAYOUT:
        raise OldDisk(OLD_DISK_MESSAGE)


def require_layout(data: Path, found: Layout) -> None:
    if found.bare > LEGACY_LAYOUT:
        raise NewerDisk(NEWER_DISK_MESSAGE)
    if found.bare in (1, 2):
        raise OldDisk(OLD_DISK_MESSAGE)
    require_reader(found)
    if found.complete:
        return
    home = data / "home"
    if present(home):
        real_directory(home)
        old_home = lookup(home / OLD_USER_NAME)
        if old_home is not None and stat.S_ISDIR(old_home.st_mode):
            raise OldDisk(OLD_DISK_MESSAGE)
        if old_home is not None:
            raise RuntimeError(REPAIR_MESSAGE)
    if found.bare != DATA_LAYOUT:
        raise RuntimeError(REPAIR_MESSAGE)


def empty_filesystem(data: Path) -> bool:
    """Nothing on the disk but its layout records, whichever of the two it has, and the lost+found."""
    if {entry.name for entry in data.iterdir()} - {LAYOUT_FILE, LAYOUT_RECORD} != {"lost+found"}:
        return False
    directory = data / "lost+found"
    return stat.S_ISDIR(directory.lstat().st_mode) and next(directory.iterdir(), None) is None


def unfinished_filesystem(device: Path, data: Path) -> bool:
    if not empty_filesystem(data):
        return False
    # An unreplayed journal can hide files. Only a clean filesystem with our
    # formatter's label can be completed from the unmarked, empty state.
    header = filesystem_header(device)
    features = re.search(r"^Filesystem features:[ \t]+(.+)$", header, re.MULTILINE)
    return (features is not None and "needs_recovery" not in features[1].split()
            and re.search(r"^Filesystem state:[ \t]+clean$", header, re.MULTILINE) is not None
            and re.search(rf"^Filesystem volume name:[ \t]+{DISK_LABEL}$", header, re.MULTILINE) is not None)


def probe_layout(device: Path) -> bool:
    run("mount", "-t", "ext4", "-o", "ro,noload,noatime,nodev,nosuid,noexec", str(device), str(DATA))
    try:
        found = disk_layout(DATA)
        require_reader(found)
        if started_by_us(found) and unfinished_filesystem(device, DATA):
            return True
        require_layout(DATA, found)
        return False
    finally:
        run("umount", str(DATA))


def started_by_us(found: Layout) -> bool:
    """A disk that may be one this image formatted whose records were not both written."""
    return not found.complete and found.bare in (0, LEGACY_LAYOUT)


def write_layout_record(data: Path, name: str, text: str) -> None:
    """`write_record` for the layout records: a disk with no room left says so, as its own reason."""
    try:
        write_record(data, name, text)
    except OSError as error:
        if error.errno in (errno.ENOSPC, errno.EDQUOT):
            raise DiskFull("The game disk is full: this image cannot record its layout on it. "
                           "Nothing was erased. Make room or enlarge the disk, then start again.") from error
        raise


def publish_layout(data: Path, needs: int, revision: int) -> None:
    """Write both records, the one the image reads first, so an older image never meets a half."""
    write_layout_record(data, LAYOUT_RECORD, layout_text(needs, revision))
    write_layout_record(data, LAYOUT_FILE, f"{LEGACY_LAYOUT}\n")


def inspect_layout(data: Path, *, unfinished: bool = False) -> Layout:
    """Read what the mounted disk says of itself and refuse what this image may not open; nothing is written.

    The storage stage calls it before the filesystem grows, on the disk as the filesystem check left it.
    """
    found = disk_layout(data)
    if unfinished and started_by_us(found) and empty_filesystem(data):
        require_reader(found)
        return found
    require_layout(data, found)
    return found


def settle_layout(data: Path, *, unfinished: bool = False) -> Layout:
    found = inspect_layout(data, unfinished=unfinished)
    if unfinished and started_by_us(found) and empty_filesystem(data):
        # Publish before seeding a home so an older image refuses this disk. A record that is already there
        # stays what its writer made it, and only the marker it lacks is written.
        if found.needs is None:
            publish_layout(data, CURRENT_BREAKING_LAYOUT, CURRENT_REVISION)
        else:
            write_layout_record(data, LAYOUT_FILE, f"{LEGACY_LAYOUT}\n")
        return disk_layout(data)
    if found.needs is None:
        # A disk of layout 3: now of this scheme, so that an image that reads bare numbers refuses it.
        publish_layout(data, CURRENT_BREAKING_LAYOUT, CURRENT_REVISION)
        return found
    assert found.revision is not None
    if found.revision < CURRENT_REVISION:
        for step in range(found.revision + 1, CURRENT_REVISION + 1):
            REVISION_STEPS[step](data)
            publish_layout(data, found.needs, step)
    elif found.bare != LEGACY_LAYOUT:
        # A record of a compatible reader, possibly of a later revision, beside a marker still short of this
        # scheme's: only the marker is brought up, and the record stays what its writer made it.
        write_layout_record(data, LAYOUT_FILE, f"{LEGACY_LAYOUT}\n")
    return found


def seed_var(image: Path, persistent: Path) -> None:
    """Seed the absent `persistent` with the image's subtree: staged beside it, renamed into place when complete.

    A start that ends before the rename (a full disk, or the app ended while the copy ran) leaves only a
    staging entry, which the next start removes first, so `persistent` is never half copied. A staging
    entry that is not a real directory is a disk that is not ours and raises. The completeness record is
    written after the rename; a tree renamed but not yet recorded is topped up, and recorded, at the next start.
    """
    staged = persistent.with_name("." + persistent.name + ".kernarium-seed")
    persistent.parent.mkdir(parents=True, exist_ok=True)
    if present(staged):
        real_directory(staged)
        shutil.rmtree(staged)
    try:
        os.mkdir(staged, 0o700)
        subprocess.run(["cp", "-a", f"{image}/.", str(staged)], check=True, timeout=120)
        info = image.stat()
        os.chown(staged, info.st_uid, info.st_gid)
        os.chmod(staged, stat.S_IMODE(info.st_mode))
        os.sync()
        os.rename(staged, persistent)
    except BaseException:
        with contextlib.suppress(OSError):
            shutil.rmtree(staged)
        raise
    os.sync()
    try:
        mark_complete(persistent)
    except OSError as error:
        print(f"Kernarium: {persistent} is whole but its completeness record was not written: {error}", flush=True)


def complete_record(persistent: Path) -> Path:
    """Where the record that `persistent` was seeded whole is kept: beside it, so the session never sees it."""
    return persistent.with_name("." + persistent.name + ".kernarium-complete")


def is_complete(persistent: Path) -> bool:
    """Whether this image seeded `persistent` whole. A record that is not a regular file is a disk that is not ours."""
    info = lookup(complete_record(persistent))
    if info is None:
        return False
    if not stat.S_ISREG(info.st_mode):
        raise RuntimeError(f"{complete_record(persistent)} on the data disk is not a regular file. "
                           "The disk has been preserved.")
    return True


def mark_complete(persistent: Path) -> None:
    record = complete_record(persistent)
    write_record(record.parent, record.name, f"{DATA_LAYOUT}\n")


def discard(path: Path) -> None:
    """Remove the staging entry `path`, a directory or anything else, following no link."""
    if path.is_dir() and not path.is_symlink():
        shutil.rmtree(path)
    else:
        path.unlink()


def copy_entry(source: Path, target: Path) -> None:
    """Copy the image's entry `source` to the absent `target`, whole or not at all.

    The copy is staged beside `target` and renamed into place, so a copy that fails or is cut leaves no
    partial entry under the real name, which a later top-up would take for the user's. A staging entry an
    interrupted copy left is this stage's own and is removed first.
    """
    staged = target.with_name("." + target.name + ".kernarium-seed")
    if present(staged):
        discard(staged)
    try:
        subprocess.run(["cp", "-a", str(source), str(staged)], check=True, timeout=120)
        os.sync()
        os.rename(staged, target)
    except BaseException:
        with contextlib.suppress(OSError):
            discard(staged)
        raise


def top_up(image: Path, persistent: Path) -> None:
    """Copy into `persistent` what the image's subtree holds and it lacks.

    Nothing that exists is overwritten or removed, and no link is followed: an entry that is there, of
    whatever kind, is the user's. A directory both have is entered; a missing entry is copied whole.
    """
    for entry in sorted(os.scandir(image), key=lambda found: found.name):
        target = persistent / entry.name
        info = lookup(target)
        if info is None:
            copy_entry(Path(entry.path), target)
        elif entry.is_dir(follow_symlinks=False) and stat.S_ISDIR(info.st_mode):
            top_up(Path(entry.path), target)


def complete_var(image: Path, name: str, persistent: Path) -> None:
    """Make a subtree this image did not record as whole (an earlier image's, possibly interrupted) whole.

    A failure leaves the subtree as it is, to be bound with one log line: the user's data wins, and a
    subtree that cannot be topped up is still better than none.
    """
    try:
        top_up(image, persistent)
        mark_complete(persistent)
    except (OSError, subprocess.SubprocessError, DiskUnreadable) as error:
        print(f"Kernarium: /var/{name} on the data disk was not completed from the image and is bound as it is: {error}",
              flush=True)


def memory_var(image: Path, name: str, scratch: Path = VAR_SCRATCH) -> bool:
    """Put a tmpfs seeded from the image's own `image` subtree at its path, for a start whose disk cannot supply it.

    The image is read-only, so a subtree the disk does not hold would otherwise be unwritable. The tmpfs is
    VAR_TMPFS_SIZE at most, takes memory only as it is used, and is gone at the next start, which seeds the
    disk again. False, with the image's read-only subtree left in place, when the tmpfs itself cannot be made.
    """
    mount = scratch / name.replace("/", "-")
    mounted = False
    try:
        mount.mkdir(parents=True, exist_ok=True)
        run("mount", "-t", "tmpfs", "-o", f"size={VAR_TMPFS_SIZE}", "tmpfs", str(mount))
        mounted = True
        subprocess.run(["cp", "-a", f"{image}/.", str(mount)], check=True, timeout=120)
        info = image.stat()
        os.chown(mount, info.st_uid, info.st_gid)
        os.chmod(mount, stat.S_IMODE(info.st_mode))
        run("mount", "--bind", str(mount), str(image))
    except (OSError, subprocess.SubprocessError) as error:
        print(f"Kernarium: /var/{name} stays the image's read-only copy: {error}", flush=True)
        if mounted:
            with contextlib.suppress(OSError, subprocess.SubprocessError):
                run("umount", str(mount))
        return False
    # The bind keeps the tmpfs; the scratch name is only the way it was filled.
    with contextlib.suppress(OSError, subprocess.SubprocessError):
        run("umount", str(mount))
    with contextlib.suppress(OSError):
        mount.rmdir()
    return True


def bind_var_subtree(data: Path, name: str, image: Path, scratch: Path | None) -> bool:
    """Bind the /var subtree `name` from the disk, whole, at `image`; True when it is.

    One the disk cannot supply (a full disk: it cannot be made, copied or renamed into place) is not bound
    from the disk. With a `scratch` it is memory seeded from the image instead; without one it stays the
    image's read-only copy. A subtree already there that this image did not record as whole is topped up
    from the image and recorded, nothing overwritten. A disk that is not ours raises.
    """
    persistent = data / "var" / name
    # Every directory of the path that exists must be a real one, whether or not
    # the subtree itself does, or the bind and the copy would go through a link.
    real_ancestors(data, persistent.relative_to(data))
    if not present(persistent):
        try:
            seed_var(image, persistent)
        except (OSError, subprocess.SubprocessError) as error:
            if scratch is None:
                print(f"Kernarium: /var/{name} was not seeded on the data disk and stays the image's read-only copy: "
                      f"{error}", flush=True)
            else:
                print(f"Kernarium: /var/{name} was not seeded on the data disk, so it is memory this start: {error}",
                      flush=True)
                memory_var(image, name, scratch)
            return False
    elif not is_complete(persistent):
        complete_var(image, name, persistent)
    run("mount", "--bind", str(persistent), str(image))
    return True


def bind_user_var(data: Path, var: Path = Path("/var"), scratch: Path = VAR_SCRATCH) -> list[str]:
    """Bind each user-owned /var subtree from the disk, whole; the image keeps the rest.

    A subtree the disk cannot supply is memory seeded from the image for this start, and the boot goes on;
    the Flatpak store (DISK_ONLY_VAR) is the exception and stays the image's own. A disk that is not ours
    (a link on the way, a staging entry or a record that is not what it should be) raises, and so does a
    lookup that keeps failing. The names bound from the disk are returned.
    """
    bound = []
    for name in USER_VAR:
        image = var / name
        if not image.is_dir() or image.is_symlink():
            continue
        if bind_var_subtree(data, name, image, None if name in DISK_ONLY_VAR else scratch):
            bound.append(name)
    return bound


def bind_flatpak_store(data: Path = DATA, var: Path = Path("/var")) -> int:
    """Bind the system's Flatpak store from the disk after the start left it out; 0 when it is bound.

    The store icon runs this before an install when `/var/lib/flatpak` is not a mount of the disk, so that a
    person who made room on a full disk need not restart. It does what the start does for the one subtree.
    """
    name = DISK_ONLY_VAR[0]
    image = var / name
    if os.path.ismount(image):
        return 0
    try:
        if not image.is_dir() or image.is_symlink():
            print(f"Kernarium: {image} is not the image's directory; nothing was bound", flush=True)
            return 1
        if not bind_var_subtree(data, name, image, None):
            return 1
    except (Refusal, RuntimeError, OSError, subprocess.SubprocessError) as error:
        print(f"Kernarium: the Flatpak store was not bound from the data disk: {error}", flush=True)
        return 1
    # Flatpak's helper may hold the image's directory from before; it is started again by its next request.
    with contextlib.suppress(OSError, subprocess.SubprocessError):
        run("systemctl", "stop", "flatpak-system-helper.service", timeout=30)
    return 0


DIRECTORY_FLAGS = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC


def prepare_home(data: Path) -> bool:
    """The home is a real directory of the disk, and holds its skeleton.

    The skeleton is what a new home holds besides Steam itself: a few links.
    True means `data/home` may be bound at /home. False means the disk could
    not supply it (a full disk, logged): nothing is to be bound, so the image's
    own empty home stays and the session starts. The next boot does all of it again. A disk whose home is
    not a real directory is not ours, and one whose home cannot be looked up is
    unreadable: both raise, so the empty home never covers a library.
    """
    home = data / "home"
    try:
        persistent_directory(home)
    except OSError as error:
        print(f"Kernarium: the home was not made on the data disk: {error}", flush=True)
        return False
    try:
        seed_tree(IMAGE / "home-skel" / USER_NAME, home / USER_NAME)
    except OSError as error:
        print(f"Kernarium: the home skeleton was not placed on the data disk: {error}", flush=True)
        return False
    info = lookup(home / USER_NAME)
    if info is None or not stat.S_ISDIR(info.st_mode):
        print("Kernarium: the user's home on the data disk is not a directory; it is left as it is", flush=True)
        return False
    return True


def prepare_root(data: Path) -> bool:
    """The root home is a real directory of the disk: True to bind it, False when a full disk could not make it."""
    try:
        persistent_directory(data / "root", 0o700)
    except OSError as error:
        print(f"Kernarium: the root home was not made on the data disk: {error}", flush=True)
        return False
    return True


def bind_persistent(data: Path, home: Path = Path("/home"), root: Path = Path("/root"),
                    machine_id: Path = DBUS_STATE / "machine-id") -> None:
    """Bind the user's home and the root home from the disk, each only when the disk supplied it.

    A full disk binds nothing it could not fill and never stops the boot: the
    image's own empty directories stay, and the session says what is missing.
    """
    if prepare_home(data):
        run("mount", "--bind", str(data / "home"), str(home))
    else:
        print("Kernarium: no home is bound; the session starts on the image's empty home", flush=True)
    if prepare_root(data):
        run("mount", "--bind", str(data / "root"), str(root))
    try:
        # A machine id that cannot be looked up or read is not a missing one: that stops the boot, unchanged.
        if lookup(machine_id) is None or not read_record(machine_id).strip():
            machine_id.parent.mkdir(parents=True, exist_ok=True)
            machine_id.write_text(uuid.uuid4().hex + "\n")
    except OSError as error:
        print(f"Kernarium: the machine id was not written: {error}", flush=True)


def prepare_system(data: Path, run: Path = system.RUN) -> None:
    """The settings area of the session user, and the system pointed at the choices kept in it.

    The directory is the user's, because Steam's own time zone and language pages write there through
    helpers of the session. What they wrote is checked by the module that reads it, and a full disk only
    leaves the defaults: the boot goes on.
    """
    directory = data / SYSTEM_DIRECTORY
    try:
        persistent_directory(directory)
        os.chown(directory, *USER)
    except OSError as error:
        print(f"Kernarium: the settings directory was not made on the data disk: {error}", flush=True)
    try:
        # A marker left by the last session asks for what this does already.
        system.take_pending(directory)
        zone, locale = system.apply(directory, run)
        print(f"Kernarium: time zone {zone}, locale {locale}", flush=True)
    except OSError as error:
        print(f"Kernarium: the time zone and language were not set: {error}", flush=True)


def grow_if_needed(device: Path) -> str:
    """Grow the filesystem to its partition; `refused`, said once, when it cannot, which never stops the boot."""
    try:
        return grow_filesystem(device)
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        print(f"Kernarium: data disk growth refused: {error}", flush=True)
        return "refused"


def prepare() -> None:
    device = Path("/dev/ubdb1")
    deadline = time.monotonic() + 30
    growth: str | None = None
    try:
        while not device.exists():
            if time.monotonic() >= deadline:
                raise DiskUnreadable("User-data disk is missing. Attach the Kernarium data disk and restart.")
            time.sleep(0.1)
        if device_mounts(device):
            print("Kernarium: the data disk is already mounted", flush=True)
            raise RuntimeError(REPAIR_MESSAGE)
        unfinished = check_filesystem(device)
        run("mount", "-t", "ext4", "-o", "noatime", str(device), str(DATA))
        # The disk is read as the filesystem check left it, and refused or accepted before anything is
        # written. A person who enlarged a full disk has room only once the filesystem grows, so the
        # filesystem grows before this image writes its first record.
        inspect_layout(DATA, unfinished=unfinished)
        growth = grow_if_needed(device)
        emit(f"disk-growth {growth}")
        settle_layout(DATA, unfinished=unfinished)
    except Exception:
        # main logs the reason and leaves the existing recovery path in charge.
        if growth is None:
            emit("disk-growth refused")
        raise
    prepare_system(DATA)
    bind_user_var(DATA)
    bind_persistent(DATA)
    emit("stage game-disk-ready")


def boot_refusal() -> None:
    # The image's /etc/machine-id points into this subtree. Supply a transient
    # identity while keeping the refused disk and the read-only root untouched.
    run("mount", "-t", "tmpfs", "-o", "mode=0755,nosuid,nodev,noexec", "tmpfs", str(DBUS_STATE))
    write_record(DBUS_STATE, "machine-id", uuid.uuid4().hex + "\n")
    # The normal logind state lives under /var. A rejected disk may leave /var
    # on the read-only root. Leave linger state unset for this boot; logind
    # still has /run for session state and can handle the ordinary power key.
    drop_in = RUNTIME / "systemd/system/systemd-logind.service.d"
    drop_in.mkdir(parents=True, exist_ok=True)
    (drop_in / "storage-refused.conf").write_text("[Service]\nStateDirectory=\n")
    os.execv(SYSTEMD, [SYSTEMD, f"--unit={REFUSAL_TARGET}"])


def refusal_reason(error: Exception) -> str:
    """The reason the app is told for a refused boot; a failure with none of its own needs repair."""
    reason = getattr(error, "reason", "disk-repair")
    return reason if reason in BOOT_ERRORS else "disk-repair"


def main() -> None:
    try:
        prepare()
    except Exception as error:
        # The English line is for the console log; the app shows its own words for the reason.
        print(f"Kernarium boot failed: {error}", flush=True)
        emit(f"boot-error {refusal_reason(error)}")
        boot_refusal()
    else:
        os.execv(SYSTEMD, [SYSTEMD])


if __name__ == "__main__":
    if sys.argv[1:] == ["--bind-flatpak"]:
        raise SystemExit(bind_flatpak_store())
    main()
