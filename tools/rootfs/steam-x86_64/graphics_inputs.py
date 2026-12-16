#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Bind a guest graphics runtime to the prepared roots it was built in.

`build-graphics.sh` compiles the runtime in one prepared builder root against one prepared base root, both made
for one preparation policy. The runtime's receipt names the pinned sources, not the toolchain, so a runtime
built with an earlier toolchain would pass for the current inputs. The binding is three digests: the policy
(`inputs.json`) and the package inventories of the builder and base roots (`builder.packages.tsv`,
`base.packages.tsv`). The graphics build records them in the receipt; `build.sh`, `provenance.py`, the publisher
and the release verifier compare them with the prepared inputs, or the provenance's copy of those, and refuse a
runtime built against other ones.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from pathlib import Path

__import__("sys").dont_write_bytecode = True

# The receipt's top-level key, and the provenance's: the same three digests.
RECEIPT_KEY = "prepared_roots"
PROVENANCE_KEY = "vulkan_runtime_prepared_roots"
INVENTORIES = {
    "builder_packages_sha256": "builder.packages.tsv",
    "base_packages_sha256": "base.packages.tsv",
}
FIELDS = ("policy_sha256", *INVENTORIES)
LABELS = {
    "policy_sha256": "preparation policy",
    "builder_packages_sha256": "builder package inventory",
    "base_packages_sha256": "base package inventory",
}
SHA256 = re.compile(r"[0-9a-f]{64}")


class BindingError(RuntimeError):
    """The runtime's binding to the prepared roots is missing, malformed or another one."""


def file_digest(path: Path) -> str:
    if path.is_symlink() or not path.is_file():
        raise BindingError(f"the prepared {path.name} is missing or is a link; run preparation")
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def require_digests(value: object, what: str) -> dict[str, str]:
    """`value` is exactly the policy digest and the two inventory digests."""
    if (
        not isinstance(value, dict)
        or sorted(value) != sorted(FIELDS)
        or any(
            not isinstance(digest, str) or SHA256.fullmatch(digest) is None
            for digest in value.values()
        )
    ):
        raise BindingError(
            f"{what} is not exactly the policy and the two package inventory SHA-256 digests"
        )
    return dict(value)


def identity_from_record(record: dict, what: str) -> dict[str, str]:
    """The identity a record of the prepared inputs carries: `inputs.json`, or the provenance that copies it."""
    payloads = record.get("payloads")
    if not isinstance(payloads, list):
        raise BindingError(f"{what} lists no payloads")
    identity = {"policy_sha256": record.get("policy_sha256")}
    for field, name in INVENTORIES.items():
        found = [
            entry.get("sha256")
            for entry in payloads
            if isinstance(entry, dict) and entry.get("file") == name
        ]
        if len(found) != 1:
            raise BindingError(f"{what} lists {name} {len(found)} times, not once")
        identity[field] = found[0]
    return require_digests(identity, what)


def prepared_identity(inputs: Path) -> dict[str, str]:
    """The identity of the prepared inputs below `inputs`, whose inventories are the ones their receipt names."""
    receipt = inputs / "inputs.json"
    if receipt.is_symlink() or not receipt.is_file():
        raise BindingError("the prepared inputs have no receipt; run preparation")
    identity = identity_from_record(
        json.loads(receipt.read_text(encoding="utf-8")), "the prepared inputs receipt"
    )
    for field, name in INVENTORIES.items():
        if file_digest(inputs / name) != identity[field]:
            raise BindingError(
                f"the prepared {name} differs from the prepared inputs receipt; run preparation"
            )
    return identity


def receipt_identity(receipt: object) -> dict[str, str]:
    """The prepared roots a graphics receipt records, which a runtime built before this binding does not."""
    if not isinstance(receipt, dict) or RECEIPT_KEY not in receipt:
        raise BindingError(
            "the graphics receipt records no prepared roots; build the graphics runtime again"
        )
    return require_digests(receipt[RECEIPT_KEY], "the graphics receipt's prepared roots")


def require_same(bound: dict[str, str], current: dict[str, str], subject: str) -> None:
    """Refuse `subject` unless it was built against exactly the `current` roots; name what differs."""
    differing = [field for field in FIELDS if bound[field] != current[field]]
    if differing:
        details = "; ".join(
            f"{LABELS[field]} (built against {bound[field][:12]}, prepared {current[field][:12]})"
            for field in differing
        )
        raise BindingError(f"{subject} was built against other prepared inputs: {details}")


def bind(receipt: Path, identity: dict[str, str]) -> None:
    """Record `identity` in the graphics receipt, replacing the file as the notice measurement does."""
    identity = require_digests(identity, "the identity to record")
    value = json.loads(receipt.read_text(encoding="utf-8"))
    if not isinstance(value, dict) or RECEIPT_KEY in value:
        raise BindingError("the graphics receipt is not a runtime receipt without prepared roots")
    value[RECEIPT_KEY] = identity
    staged = receipt.with_suffix(".bound")
    with staged.open("x", encoding="utf-8") as output:
        json.dump(value, output, indent=2, sort_keys=True)
        output.write("\n")
    staged.chmod(0o444)
    staged.replace(receipt)


def verify_receipt(receipt: Path, inputs: Path) -> dict[str, str]:
    """The receipt's prepared roots, once they are shown to be those of `inputs`."""
    bound = receipt_identity(json.loads(receipt.read_text(encoding="utf-8")))
    require_same(bound, prepared_identity(inputs), "the graphics runtime")
    return bound


def check_provenance(provenance: dict) -> None:
    """The provenance records a graphics runtime built against exactly the prepared inputs it also records."""
    recorded = provenance.get(PROVENANCE_KEY)
    if recorded is None:
        raise BindingError(
            "the provenance records no prepared roots for the guest graphics runtime"
        )
    require_same(
        require_digests(recorded, "the provenance's graphics prepared roots"),
        identity_from_record(provenance, "the provenance"),
        "the guest graphics runtime",
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument(
        "--write-identity",
        type=Path,
        metavar="FILE",
        help="write the identity of the prepared --inputs to FILE (a new file)",
    )
    action.add_argument(
        "--bind",
        type=Path,
        metavar="RECEIPT",
        help="record the --identity file's digests in the graphics receipt",
    )
    action.add_argument(
        "--verify",
        type=Path,
        metavar="RECEIPT",
        help="refuse a graphics receipt that is not bound to the prepared --inputs",
    )
    parser.add_argument("--inputs", type=Path, help="the prepared inputs")
    parser.add_argument("--identity", type=Path, help="the file --write-identity wrote")
    options = parser.parse_args(argv)
    try:
        if options.write_identity is not None or options.verify is not None:
            if options.inputs is None:
                parser.error("--inputs is required")
        if options.write_identity is not None:
            identity = prepared_identity(options.inputs)
            with options.write_identity.open("x", encoding="utf-8") as output:
                output.write(json.dumps(identity, indent=2, sort_keys=True) + "\n")
        elif options.bind is not None:
            if options.identity is None:
                parser.error("--identity is required")
            bind(options.bind, json.loads(options.identity.read_text(encoding="utf-8")))
        else:
            verify_receipt(options.verify, options.inputs)
            print("The graphics runtime was built against the prepared inputs.")
    except (BindingError, OSError, ValueError) as error:
        print(f"graphics_inputs.py: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
