# SPDX-License-Identifier: GPL-2.0-or-later
"""Deterministic in-memory ustar and the sealed names/types manifest."""

import hashlib
import importlib.util
import io
import os
import random
import re
import stat
import subprocess
import sys
import tarfile
from pathlib import Path
from ssl import PEM_cert_to_DER_cert

sys.path.insert(0, str(Path(__file__).resolve().parent))
from inventory import parse_inventory  # noqa: E402
from signing_crypto import avb_digest, prove, public_key  # noqa: E402
from signing_identities import certificate_fields  # noqa: E402


def records(path, *, metadata_only=False):
    root = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_DIRECTORY)
    try:
        info = os.fstat(root)
        if info.st_uid != os.getuid() or info.st_mode & 0o077:
            raise ValueError("key source permissions")
        result = {}
        for name in sorted(os.listdir(root)):
            info = os.stat(name, dir_fd=root, follow_symlinks=False)
            if stat.S_ISLNK(info.st_mode):
                result[name] = (True, os.readlink(name, dir_fd=root))
            elif stat.S_ISREG(info.st_mode) and not info.st_mode & 0o077:
                if metadata_only:
                    result[name] = (False, b"")
                    continue
                with os.fdopen(
                    os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=root), "rb"
                ) as f:
                    result[name] = (False, f.read(1 << 20))
            else:
                raise ValueError("invalid key member metadata")
        return result
    finally:
        os.close(root)


class SelectedKeyError(ValueError):
    pass


def private_inventory(path):
    with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), "rb") as stream:
        info = os.fstat(stream.fileno())
        if (
            not stat.S_ISREG(info.st_mode)
            or info.st_uid != os.getuid()
            or stat.S_IMODE(info.st_mode) != 0o600
        ):
            raise ValueError("signing inventory must be an owner-only regular file")
        return parse_inventory(stream.read((256 << 10) + 1).decode("ascii"))


def selected_keys(signer, metadata, source):
    # Consume the frozen routing result rather than reproducing the APEX rules.
    certificates = {str(source / role) for role in signer.PLATFORM_KEYS}
    payloads = set()
    flags = signer.key_arguments(metadata, source)
    for option, mapping in zip(flags[::2], flags[1::2], strict=True):
        _, sep, path = mapping.partition("=")
        if not sep or option not in ("--extra_apks", "--extra_apex_payload_key"):
            raise ValueError("unknown publisher signing key route")
        (certificates if option == "--extra_apks" else payloads).add(path)

    def leaf(path):
        name = Path(path).name
        if path != str(source / name) or not re.fullmatch(r"[A-Za-z0-9_-][A-Za-z0-9_.-]*", name):
            raise ValueError("invalid publisher signing member")
        return name

    return {leaf(path) for path in certificates}, {leaf(path) for path in payloads}


def check_members(members, certificates, payloads, approved):
    def data(member):
        link, value = members.get(member, (True, b""))
        if link or not value:
            raise SelectedKeyError(f"signing member missing or linked: {member}")
        return value

    for base in sorted(certificates):
        member = base + ".x509.pem"
        try:
            der = PEM_cert_to_DER_cert(data(member).decode("ascii"))
            if hashlib.sha256(der).hexdigest() not in approved["cert"]:
                raise SelectedKeyError(f"signing identity absent from r37 image: {member}")
            _, _, spki = certificate_fields(der)
            member = base + ".pk8"
            prove(data(member), "DER", spki)
        except SelectedKeyError:
            raise
        except (ValueError, OSError, subprocess.SubprocessError) as error:
            raise SelectedKeyError(f"cannot verify signing member: {member}") from error
    for member in sorted(payloads):
        try:
            private = data(member)
            spki = public_key(private, "PEM")
            if avb_digest(spki) not in approved["payload"]:
                raise SelectedKeyError(f"signing identity absent from r37 image: {member}")
            prove(private, "PEM", spki)
        except SelectedKeyError:
            raise
        except (ValueError, OSError, subprocess.SubprocessError) as error:
            raise SelectedKeyError(f"cannot verify signing member: {member}") from error


def bound_archive(tools, metadata, source, inventory):
    approved = private_inventory(inventory)
    spec = importlib.util.spec_from_file_location("sign_release", tools / "sign_release.py")
    signer = importlib.util.module_from_spec(spec)
    import_paths = sys.path[:]
    sys.path.insert(0, str(tools))
    try:
        spec.loader.exec_module(signer)
        signer.check_private_directory(source)
        certificates, payloads = selected_keys(signer, metadata, source)
        members = records(source)
        check_members(members, certificates, payloads, approved)
        return archive(members)
    finally:
        sys.path[:] = import_paths


def dummy(seed):
    generator = random.Random(seed)
    result = {
        f"{name}.{extension}": (False, generator.randbytes(size))
        for name in ["releasekey", *[f"fixture{i:02d}" for i in range(66)]]
        for extension, size in (("pk8", 1217), ("x509.pem", 1675))
    }
    for ext in ("pk8", "x509.pem"):
        result["testkey." + ext] = (True, "releasekey." + ext)
    return result


def validate_members(members):
    if sum(link for link, _ in members.values()) != 2 or len(members) != 136:
        raise ValueError("key member count")
    for name, (link, value) in members.items():
        if (
            not re.fullmatch(r"[A-Za-z0-9_.-]+", name)
            or name in (".", "..")
            or (link and (value not in members or members[value][0]))
        ):
            raise ValueError("key member or link shape")


def archive(members):
    validate_members(members)
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w", format=tarfile.USTAR_FORMAT) as bundle:
        for name, (link, value) in sorted(members.items()):
            member = tarfile.TarInfo(name)
            member.mode = 0o600
            if link:
                member.type = tarfile.SYMTYPE
                member.linkname = value
                bundle.addfile(member)
            else:
                member.size = len(value)
                bundle.addfile(member, io.BytesIO(value))
    head = "".join(
        f"{'l' if link else 'f'} {name}\n" for name, (link, _) in sorted(members.items())
    ).encode()
    return out.getvalue(), head + b"self=" + hashlib.sha256(head).hexdigest().encode() + b"\n"


if __name__ == "__main__":
    mode, *args = sys.argv[1:]
    data, manifest = archive(dummy(args[0] if args else "dry"))
    if mode == "--check-only":
        if len(data) != 317440:
            raise SystemExit("dummy archive shape")
        print("PASS dummy key archive 134+2 members, 317440 bytes")
    elif mode in ("--dummy", "--manifest"):
        sys.stdout.buffer.write(manifest if mode == "--manifest" else data)
    else:
        raise SystemExit(64)
