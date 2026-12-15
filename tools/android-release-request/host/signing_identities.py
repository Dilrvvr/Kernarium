# SPDX-License-Identifier: GPL-2.0-or-later
"""Read public signing identities from the verified Android system tree."""

import io
import os
import re
import struct
import zipfile
from hashlib import sha256
from ssl import PEM_cert_to_DER_cert

SIGNING_MAGIC = b"APK Sig Block 42"
SCHEMES = {0x7109871A: 2, 0xF05368C0: 3, 0x1B93AD61: 3}
SIGNED_DATA = bytes.fromhex("2a864886f70d010702")
MAX_BLOCK = 64 << 20
MAX_INNER = 512 << 20


def require(condition, message):
    if not condition:
        raise ValueError(message)


def der_items(data):
    """Yield tag, contents and the original encoding of each DER element."""
    offset = 0
    while offset < len(data):
        start = offset
        require(len(data) - offset >= 2, "short DER header")
        tag, size = data[offset : offset + 2]
        offset += 2
        require(tag & 31 != 31, "unsupported DER tag")
        if size & 128:
            width = size & 127
            require(1 <= width <= 4 and offset + width <= len(data), "invalid DER length")
            size = int.from_bytes(data[offset : offset + width], "big")
            require(size >= 128 and data[offset] != 0, "noncanonical DER length")
            offset += width
        require(offset + size <= len(data), "truncated DER content")
        yield tag, data[offset : offset + size], data[start : offset + size]
        offset += size


def children(data, tag):
    entries = list(der_items(data))
    require(len(entries) == 1 and entries[0][0] == tag, "wrong DER envelope")
    return list(der_items(entries[0][1]))


def certificate_fields(certificate):
    fields = children(certificate, 0x30)
    require(len(fields) == 3 and fields[0][0] == 0x30, "invalid X.509 certificate")
    tbs = list(der_items(fields[0][1]))
    start = int(tbs[0][0] == 0xA0) if tbs else 0
    require(
        len(tbs) >= start + 6
        and [entry[0] for entry in tbs[start : start + 6]] == [2, 48, 48, 48, 48, 48],
        "invalid X.509 certificate fields",
    )
    return tbs[start + 2][2], int.from_bytes(tbs[start][1], "big"), tbs[start + 5][2]


def pkcs7_certificates(data):
    content = children(data, 0x30)
    require(
        len(content) == 2 and content[0][:2] == (6, SIGNED_DATA) and content[1][0] == 0xA0,
        "invalid PKCS#7 SignedData envelope",
    )
    members = children(content[1][1], 0x30)
    require(
        len(members) >= 5 and members[3][0] == 0xA0 and members[-1][0] == 0x31,
        "missing PKCS#7 certificates or signers",
    )
    certificates = {}
    for tag, _, raw in der_items(members[3][1]):
        require(tag == 0x30, "unsupported PKCS#7 certificate type")
        issuer, serial, _ = certificate_fields(raw)
        require((issuer, serial) not in certificates, "ambiguous PKCS#7 certificate")
        certificates[issuer, serial] = raw
    found = set()
    for tag, info, _ in der_items(members[-1][1]):
        fields = list(der_items(info))
        require(
            tag == 48 and len(fields) >= 2 and fields[1][0] == 48,
            "unsupported PKCS#7 signer identifier",
        )
        identity = list(der_items(fields[1][1]))
        require(
            len(identity) == 2 and identity[0][0] == 48 and identity[1][0] == 2,
            "invalid PKCS#7 issuer/serial",
        )
        key = identity[0][2], int.from_bytes(identity[1][1], "big")
        require(key in certificates, "PKCS#7 signer certificate missing")
        found.add(certificates[key])
    require(found, "empty PKCS#7 signer set")
    return found


def sized(data):
    require(len(data) >= 4, "short APK length field")
    size = int.from_bytes(data[:4], "little")
    require(size <= len(data) - 4, "truncated APK length-prefixed field")
    return data[4 : 4 + size], data[4 + size :]


def sized_items(data):
    while data:
        item, data = sized(data)
        yield item


def scheme_certificates(data, scheme):
    signers, tail = sized(data)
    require(signers and not tail, "invalid APK signing scheme envelope")
    for signer in sized_items(signers):
        signed, tail = sized(signer)
        sdk = tail[:8] if scheme == 3 else b""
        tail = tail[len(sdk) :]
        signatures, tail = sized(tail)
        public, tail = sized(tail)
        require(signatures and public and not tail, "invalid APK signer fields")
        digests, signed = sized(signed)
        certificates, signed = sized(signed)
        require(signed.startswith(sdk) and digests and certificates, "invalid APK signed data")
        # Some signers reserve trailing data after the attribute sequence.
        sized(signed[len(sdk) :])
        chain = list(sized_items(certificates))
        require(chain, "APK signer has no certificate")
        _, _, spki = certificate_fields(chain[0])
        require(spki == public, "APK certificate and signer public key disagree")
        yield chain[0]


def signing_block(stream, central):
    if central < 24:
        return
    stream.seek(central - 24)
    footer = stream.read(24)
    if footer[8:] != SIGNING_MAGIC:
        return
    size = int.from_bytes(footer[:8], "little")
    require(24 <= size <= min(MAX_BLOCK, central - 8), "invalid APK signing block size")
    stream.seek(central - size - 8)
    data = stream.read(size - 16)
    require(
        len(data) == size - 16 and int.from_bytes(data[:8], "little") == size,
        "APK signing block size mismatch",
    )
    blocks = memoryview(data)[8:]
    seen = set()
    while blocks:
        require(len(blocks) >= 12, "short APK signing block pair")
        length, scheme = struct.unpack_from("<QI", blocks)
        require(4 <= length <= len(blocks) - 8, "invalid APK signing block pair")
        if scheme in SCHEMES:
            require(scheme not in seen, "repeated APK signing scheme")
            seen.add(scheme)
            yield from scheme_certificates(bytes(blocks[12 : length + 8]), SCHEMES[scheme])
        blocks = blocks[length + 8 :]


def zip_data(archive, member, limit=MAX_BLOCK):
    files = [info for info in archive.infolist() if info.filename == member]
    require(len(files) == 1 and files[0].file_size <= limit, f"invalid archive member {member}")
    return archive.read(files[0])


def scan_package(stream, suffix, certs, payloads):
    with zipfile.ZipFile(stream) as archive:
        signers = set(signing_block(stream, archive.start_dir))
        for name in archive.namelist():
            if re.fullmatch(r"META-INF/[^/]+\.(RSA|DSA|EC)", name, re.I):
                signers.update(pkcs7_certificates(zip_data(archive, name)))
        require(signers, "archive has no recognized signing certificate")
        certs.update(sha256(cert).hexdigest() for cert in signers)
        if suffix == ".apex":
            key = zip_data(archive, "apex_pubkey")
            require(len(key) >= 8, "short APEX payload public key")
            bits = int.from_bytes(key[:4], "big")
            require(
                bits in (2048, 4096, 8192) and len(key) == 8 + bits // 4,
                "invalid APEX payload public key",
            )
            payloads.add(sha256(key).hexdigest())
        elif suffix == ".capex":
            try:
                scan_package(
                    io.BytesIO(zip_data(archive, "original_apex", MAX_INNER)),
                    ".apex",
                    certs,
                    payloads,
                )
            except (ValueError, zipfile.BadZipFile, OSError) as error:
                raise ValueError(f"original_apex: {error}") from error


def scan_tree(root):
    certs, payloads = set(), set()
    count = 0
    for here, _, names in os.walk(root, followlinks=False):
        for name in names:
            path = root.joinpath(here, name)
            suffix = path.suffix.lower()
            if suffix not in (".apk", ".apex", ".capex") and name != "otacerts.zip":
                continue
            count += 1
            try:
                require(
                    path.is_file() and not path.is_symlink(),
                    "signing archive is not a regular file",
                )
                with path.open("rb") as stream:
                    if name != "otacerts.zip":
                        scan_package(stream, suffix, certs, payloads)
                        continue
                    with zipfile.ZipFile(stream) as archive:
                        entries = archive.namelist()
                        require(entries, "empty OTA certificate archive")
                        for entry in entries:
                            data = zip_data(archive, entry)
                            der = PEM_cert_to_DER_cert(data.decode("ascii"))
                            certificate_fields(der)
                            certs.add(sha256(der).hexdigest())
            except (ValueError, zipfile.BadZipFile, OSError) as error:
                raise ValueError(f"{path.relative_to(root)}: {error}") from error
    return certs, payloads, count
