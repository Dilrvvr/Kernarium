# SPDX-License-Identifier: GPL-2.0-or-later
"""Generated signing keys used only by the kit fixtures."""

import hashlib
import subprocess
from contextlib import nullcontext
from functools import cache
from ssl import PEM_cert_to_DER_cert

from inventory import format_inventory

PLATFORM = ("releasekey", "platform", "media", "shared")


def openssl(*args, data=b""):
    return subprocess.run(
        ["/usr/bin/openssl", *args], input=data, capture_output=True, check=True, timeout=15
    ).stdout


@cache
def material(label):
    pem = openssl("genrsa", "2048")
    pk8 = openssl("pkcs8", "-topk8", "-nocrypt", "-outform", "DER", data=pem)
    crt = openssl(
        "req",
        "-new",
        "-x509",
        "-key",
        "/dev/stdin",
        "-subj",
        f"/CN={label}",
        "-days",
        "2",
        data=pem,
    )
    digest = hashlib.sha256(PEM_cert_to_DER_cert(crt.decode())).hexdigest()
    return pem, pk8, crt, digest


def setup(H, K, root, seed, *, apex=False):
    tools = root / "fixture-tools"
    H.D1(tools)
    H.D2(
        tools / "sign_release.py",
        b"""PLATFORM_KEYS=("releasekey","platform","media","shared")

def check_private_directory(keys):
    assert keys.is_dir()

def key_arguments(target,keys):
    assert target.read_bytes()
    return []
""",
    )
    entries = K.dummy(seed)
    for role, fixture in zip(PLATFORM[1:], ("fixture00", "fixture01", "fixture02"), strict=True):
        for suffix in (".pk8", ".x509.pem"):
            entries[role + suffix] = entries.pop(fixture + suffix)
    _, pk8, crt, digest = material("fixture-platform")
    for role in PLATFORM:
        entries[role + ".pk8"] = (False, pk8)
        entries[role + ".x509.pem"] = (False, crt)
    payload_digest = "f" * 64
    if apex:
        pem, pk8, crt, _ = material("fixture-apex")
        for suffix in (".pk8", ".x509.pem"):
            entries.pop("fixture03" + suffix)
        entries.pop("fixture04.pk8")
        entries.update(
            {
                "com.example.apex.pk8": (False, pk8),
                "com.example.apex.x509.pem": (False, crt),
                "com.example.apex.pem": (False, pem),
            }
        )
        payload_digest = K.avb_digest(K.public_key(pem, "PEM"))
    source = root / "keys/lineage-24"
    H.D1(source)
    for name, (link, value) in entries.items():
        path = source / name
        if link:
            path.symlink_to(value)
        else:
            H.D2(path, value)
    inventory = root / "certificate-inventory"
    certificates = {digest}
    if apex:
        certificates.add(material("fixture-apex")[3])
    H.D2(inventory, format_inventory(certificates, {payload_digest}).encode())
    return source, inventory, tools


def pin(transport, tools):
    transport.check_producer = lambda: None
    transport.producer_tools = lambda _run: nullcontext(tools)
