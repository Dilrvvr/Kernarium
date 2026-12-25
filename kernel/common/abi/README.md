# Darwin UML ABI identities

The installed emulator API and host/Linux bridge are independent ABI domains.
A change in one domain must not advance the other's version or fingerprint.

Each domain's `identity.env` is the only hand-edited copy of its version and
fingerprint; `verify-declarations.py --compute --domain <kernel|public>` prints
the fingerprint of the domain's declarations and rejects a mismatched
`identity.env`. `sync.sh` writes each identity header from its `identity.env`
and copies the canonical bridge headers; `sync.sh --verify` requires every
destination to be byte-identical to what a write would produce. Do not edit a
generated header.

## Installed public API

Canonical declarations live in `darwin/api/include/uml/` and the identity in
`darwin/api/abi/identity.env`, from which `uml/abi_identity.h` is generated.
These headers are installed with `libuml_emulator.a` and are not copied into
Linux.

For an intentional declaration change, set the new version and the computed
public fingerprint in `darwin/api/abi/identity.env`, run
`kernel/common/abi/sync.sh`, and rebuild the external C, C++, and Objective-C
consumers. Public-only changes do not alter the kernel bridge or patch series.

## Host/Linux bridge

Canonical bridge declarations, `identity.env`, and the import policy live in
this directory. `sync.sh` generates `uml_darwin_abi_identity.h` and copies the
other headers to `darwin/include/` and, with `--kernel-source`, to a prepared
kernel replay. The host-only contracts `darwin/include/uml_darwin_guest.h`,
`uml_darwin_static_mmu.h`, and `uml_elf64.h` are authored in place and are not
sync outputs. Field layouts and import semantics are owned by the comments in
the canonical headers.

An arm64 task's FP tail follows its general registers. PACGA reads the generic
key immediately before the FP vectors through the existing saved-vector pointer.

For an intentional bridge declaration change:

1. set the new version and the computed kernel fingerprint in `identity.env`;
2. run `kernel/common/abi/sync.sh --kernel-source <replay>` and regenerate the
   kernel topic that carries the change; and
3. rebuild and re-accept the three kernel artifacts (mainline arm64,
   mainline x86_64, and Android arm64).

A change to what a bridge declaration promises, with no change to its form,
takes the same three steps with a new version and the unchanged fingerprint.

Each artifact descriptor records the bridge identity it was built with, and
configure rejects an artifact whose identity differs from `identity.env`.
`scripts/check-embedded-artifacts.py` fails an archive whose accepted kernel
descriptor (mainline arm64, mainline x86_64, or Android arm64) records another
version or fingerprint than `identity.env`, and no `PENDING_INPUTS_DECISION`
covers it. A change that needs the host and the kernel together therefore
raises the host/kernel ABI version, so the kernels are rebuilt and accepted
before the host that needs them can be archived.
`bridge_imports.py` owns and enforces the import policy (`import-policy.tsv`
and forbidden direct host imports) during every kernel build and artifact
verification.
