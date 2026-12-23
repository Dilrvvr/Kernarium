# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify the r42 disk and export public identities with partition trust labels."""

import hashlib
import json
import os
import re
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

from signing_identities import require, scan_tree

PARTITIONS = ("system", "vendor", "product", "system_ext", "odm")
ARCHIVES = "archives system=86 vendor=23 product=49 system_ext=22 odm=0"
TRUST = (
    "trust system=tracked vendor=layout-verified product=layout-verified system_ext=layout-verified"
)
# From this manifest schema on, a release records the SHA-256 of each of these
# partitions of its system disk (android_image.SYSTEM_PARTITIONS). Stated here
# because the android_image beside this program is the accepted producer's.
RECORD_SCHEMA = 9
RECORDED = ("init_boot", "recovery", "system", "system_ext", "product", "vendor", "odm")
MAX_LAYOUT_BYTES = 1 << 20
SHA = re.compile(r"[0-9a-f]{64}")
RECEIPT_ROLES = {"releasekey", "platform", "media", "shared"}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def unique_keys(pairs):
    value = dict(pairs)
    require(len(value) == len(pairs), "an object repeats a key")
    return value


def checked_json(path, expected):
    require(isinstance(expected, str) and SHA.fullmatch(expected), "invalid SHA-256 pin")
    data = path.read_bytes()
    require(digest(data) == expected, f"{path.name} differs from its accepted digest")
    value = json.loads(data, object_pairs_hook=unique_keys)
    require(isinstance(value, dict), f"invalid {path.name}")
    return value


def pins(descriptor, artifact, release, release_id):
    def field(name):
        rows = [line for line in descriptor.splitlines() if line.startswith(name + "=")]
        require(len(rows) == 1, f"missing or repeated {name}")
        value = re.fullmatch("[A-Z0-9_]+='([^']+)'", rows[0])
        require(value, f"invalid {name}")
        return value[1]

    require(field("LINEAGE24_ACCEPTED_AOT_RELEASE_ID") == release_id, "unexpected AOT release ID")
    description = checked_json(
        artifact / "artifact.json", field("LINEAGE24_ACCEPTED_AOT_ARTIFACT_SHA256")
    )
    bound = description["release"]
    manifest_hash = bound["release_manifest_sha256"]
    system_hash = bound["system_partition_sha256"]
    require(
        bound["release_id"] == release_id and SHA.fullmatch(system_hash),
        "invalid AOT release binding",
    )
    manifest = checked_json(release / "release-manifest.json", manifest_hash)
    require(manifest["release_id"] == release_id, "unexpected release manifest ID")
    layout = next(
        (item for item in manifest["inventory"] if item["path"] == "guest/partition-layout.json"),
        {},
    )
    layout_hash = layout.get("sha256")
    require(layout_hash is None or SHA.fullmatch(layout_hash), "invalid layout pin")
    return (release_id, manifest_hash, system_hash, layout_hash or "-")


def read_layout(release):
    with (release / "guest/partition-layout.json").open("rb") as stream:
        layout = stream.read(MAX_LAYOUT_BYTES + 1)
    require(len(layout) <= MAX_LAYOUT_BYTES, "partition layout is too large")
    return layout


def copy_bytes(source, target, size, expected, label):
    require(isinstance(expected, str) and SHA.fullmatch(expected), f"invalid {label} SHA-256")
    check = hashlib.sha256()
    with target.open("xb") as output:
        while size:
            block = source.read(min(size, 8 << 20))
            require(block, f"short read of {label}")
            check.update(block)
            output.write(block)
            size -= len(block)
    require(check.hexdigest() == expected, f"{label} SHA-256 differs")


def copy_disk(release, layout, target):
    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK
    with os.fdopen(os.open(release / "guest/system.img", flags), "rb") as disk:
        info = os.fstat(disk.fileno())
        require(stat.S_ISREG(info.st_mode), "system.img is not regular")
        require(info.st_size == layout["size_bytes"], "disk size differs from layout")
        copy_bytes(disk, target, info.st_size, layout["sha256"], "system.img")


def copy_partition(disk, disk_size, layout, entries, name, tracked_system, target):
    from android_image import partition_range_in

    start, capacity = partition_range_in(layout, disk_size, name, ValueError)
    entry = next(item for item in entries if item["name"] == name)
    size = entry["image_bytes"]
    require(type(size) is int and 0 < size <= capacity, f"invalid {name} partition image size")
    if name == "system":
        require(
            entry["sha256"] == tracked_system,
            "system partition layout disagrees with tracked SHA-256",
        )
    disk.seek(start)
    copy_bytes(disk, target, size, entry["sha256"], f"{name} partition")


def check_record(disk, manifest, geometry):
    """A release that records its partitions is compared partition by partition."""
    version = manifest.get("schema_version")
    require(type(version) is int, "the release manifest states no integer schema version")
    if version < RECORD_SCHEMA:
        require("partitions" not in manifest, "an older release manifest records partitions")
        return
    recorded = manifest.get("partitions")
    require(
        isinstance(recorded, dict) and set(recorded) == set(RECORDED),
        "the release record does not name exactly the system disk's partitions",
    )
    entries = {entry["name"]: entry for entry in geometry["partitions"]}
    require(
        len(entries) == len(geometry["partitions"]) and set(entries) == set(RECORDED),
        "the partition layout does not name the recorded partitions",
    )
    for name in RECORDED:
        entry = entries[name]
        require(entry["sha256"] == recorded[name], f"{name} differs from the release record")
        disk.seek(entry["start_bytes"])
        check = hashlib.sha256()
        remaining = entry["size_bytes"]
        while remaining:
            block = disk.read(min(remaining, 8 << 20))
            require(block, f"short read of {name} partition")
            check.update(block)
            remaining -= len(block)
        require(check.hexdigest() == recorded[name], f"{name} partition SHA-256 differs")


def cross_check(receipt, certs):
    seen = set()
    prefix = "signing_certificate_sha256_"
    for row in receipt.splitlines():
        if not row.startswith(prefix):
            continue
        field, sep, value = row.partition("\t")
        role = field.removeprefix(prefix)
        require(sep and role in RECEIPT_ROLES - seen, "invalid receipt signing identity row")
        require(value in certs, f"receipt certificate absent from verified image: {role}")
        seen.add(role)
    require(seen == RECEIPT_ROLES, "incomplete receipt signing identities")


def format_inventory(certs, payloads):
    return (
        TRUST
        + "\n"
        + "".join(
            f"{kind} {value}\n"
            for kind, values in (("cert", certs), ("payload", payloads))
            for value in sorted(values)
        )
    )


def parse_inventory(raw):
    require(raw and raw.endswith("\n") and len(raw) <= 256 << 10, "invalid signing inventory")
    found = {"cert": set(), "payload": set()}
    trust, *entries = raw.splitlines()
    require(trust == TRUST, "missing partition trust labels")
    for row in entries:
        match = re.fullmatch(r"(cert|payload) ([0-9a-f]{64})", row)
        require(match and match[2] not in found[match[1]], "invalid signing inventory row")
        found[match[1]].add(match[2])
    require(all(found.values()), "incomplete signing inventory")
    return found


def remote_inventory(
    work, release, release_id, manifest_hash, system_hash, layout_hash, local_layout
):
    from extract_image import unpack

    fsck = shutil.which("fsck.erofs")
    require(fsck, "fsck.erofs unavailable")
    result = subprocess.run(
        [fsck, "--version"],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=10,
        check=True,
        text=True,
    )
    versions = re.findall(r"^available decompressors:\s*(.*)$", result.stdout, re.M)
    require(
        len(versions) == 1 and "zstd" in [name.strip() for name in versions[0].split(",")],
        "fsck.erofs lacks zstd decompression",
    )
    manifest = checked_json(release / "release-manifest.json", manifest_hash)
    require(
        manifest["release_id"] == release_id and SHA.fullmatch(system_hash),
        "wrong baseline release",
    )
    layout = read_layout(release)
    require(layout == local_layout, "partition layout bytes differ from the accepted operator copy")
    if layout_hash != "-":
        require(digest(layout) == layout_hash, "partition layout SHA-256 differs")
    geometry = json.loads(layout, object_pairs_hook=unique_keys)["system_disk"]
    os.umask(0o077)
    counts = {}
    certs, payloads = set(), set()
    with tempfile.TemporaryDirectory(prefix="r38-inventory-", dir=work) as scratch:
        root = Path(scratch)
        image = root / "system.img"
        # Verify the entire disk, then extract exclusively from this private snapshot.
        copy_disk(release, geometry, image)
        with image.open("rb") as disk:
            check_record(disk, manifest, geometry)
            for name in PARTITIONS:
                source = root / f"{name}.erofs"
                copy_partition(
                    disk,
                    geometry["size_bytes"],
                    layout,
                    geometry["partitions"],
                    name,
                    system_hash,
                    source,
                )
                unpack(Path(fsck), source, root / name)
                found_certs, found_payloads, counts[name] = scan_tree(root / name)
                certs.update(found_certs)
                payloads.update(found_payloads)
                source.unlink()
                shutil.rmtree(root / name)
        require(certs and payloads, "incomplete signing identity inventory")
        cross_check((release / "provenance/build-receipt.tsv").read_text(), certs)
    return (
        "archives "
        + " ".join(f"{name}={n}" for name, n in counts.items())
        + "\n"
        + format_inventory(certs, payloads)
    )


def remote_program(modules, source, layout):
    """Keep the verified extractor, metadata reader and this command in one SSH process."""
    return (
        "import signal, sys, types\n"
        f"OPERATOR_LAYOUT = {layout!r}\n"
        f"for name, source in {list(modules.items())!r}:\n"
        "    module = types.ModuleType(name)\n"
        "    module.__file__ = '/sealed/modules/' + name + '.py'\n"
        "    sys.modules[name] = module\n"
        "    exec(compile(source, module.__file__, 'exec'), module.__dict__)\n"
        f"exec(compile({source!r}, '<sealed inventory>', 'exec'))\n"
    ).encode()


def interrupted(signum, _frame):
    raise SystemExit(128 + signum)


if __name__ == "__main__":
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, interrupted)
    work, release, *pins_on_mac = sys.argv[1:]
    try:
        sys.stdout.write(
            remote_inventory(Path(work), Path(release), *pins_on_mac, globals()["OPERATOR_LAYOUT"])
        )
    except ValueError as error:
        # The relative archive path and failing construct are useful to the operator.
        message = str(error).replace("\n", " ")
        sys.stdout.write("inventory-refused " + message[:512] + "\n")
        raise SystemExit(69) from None
