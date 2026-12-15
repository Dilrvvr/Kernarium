# SPDX-License-Identifier: GPL-2.0-or-later
"""Prove private-key possession without writing key bytes to disk."""

import base64
import os
import struct
import subprocess
from contextlib import contextmanager
from hashlib import sha256

from signing_identities import children, require

OPENSSL = "/usr/bin/openssl"
RSA = bytes.fromhex("2a864886f70d010101")


def crypto(arguments, data, *fds):
    result = subprocess.run(
        [OPENSSL, *arguments],
        input=data,
        capture_output=True,
        pass_fds=fds,
        timeout=15,
        check=False,
    )
    require(result.returncode == 0, "private/public correspondence check failed")
    return result.stdout


@contextmanager
def input_fd(data):
    require(0 < len(data) <= 4096, "unsupported public key or signature size")
    read, write = os.pipe()
    try:
        try:
            require(os.write(write, data) == len(data), "short input pipe write")
        finally:
            os.close(write)
        yield read, f"/dev/fd/{read}"
    finally:
        os.close(read)


def public_key(private, form):
    return crypto(
        ["pkey", "-inform", form, "-passin", "pass:", "-pubout", "-outform", "DER"], private
    )


def prove(private, form, spki):
    challenge = os.urandom(32)
    with input_fd(challenge) as (fd, path):
        signature = crypto(
            ["dgst", "-sha256", "-keyform", form, "-sign", "/dev/stdin", "-passin", "pass:", path],
            private,
            fd,
        )
    pem = b"-----BEGIN PUBLIC KEY-----\n" + base64.encodebytes(spki) + b"-----END PUBLIC KEY-----\n"
    with input_fd(signature) as (sigfd, sig), input_fd(pem) as (pubfd, pub):
        crypto(["dgst", "-sha256", "-verify", pub, "-signature", sig], challenge, sigfd, pubfd)


def avb_public(spki):
    fields = children(spki, 48)
    require(
        len(fields) == 2 and fields[0][0] == 48 and fields[1][0] == 3, "invalid APEX public key"
    )
    algorithm = children(fields[0][2], 48)
    require(
        algorithm and algorithm[0][:2] == (6, RSA) and fields[1][1][:1] == b"\0",
        "APEX payload key is not RSA",
    )
    key = children(fields[1][1][1:], 48)
    require(len(key) == 2 and all(item[0] == 2 for item in key), "invalid RSA key")
    modulus, exponent = (int.from_bytes(item[1], "big") for item in key)
    bits = modulus.bit_length()
    require(
        bits in (2048, 4096, 8192) and modulus % 2 and exponent == 65537,
        "unsupported AVB RSA parameters",
    )
    size = bits // 8
    n0 = -pow(modulus, -1, 1 << 32) % (1 << 32)
    rr = pow(2, bits * 2, modulus)
    return struct.pack(">II", bits, n0) + modulus.to_bytes(size, "big") + rr.to_bytes(size, "big")


def avb_digest(spki):
    return sha256(avb_public(spki)).hexdigest()
