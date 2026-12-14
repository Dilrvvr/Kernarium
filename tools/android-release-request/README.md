# Attended Android release request

The sealed request uses an invocation-bound signing gate, durable run
records and operator settlement for interrupted runs. It checks the frozen
producer and proves that each selected key matches a public identity from the
accepted earlier release before transfer. Where that release has manifest schema 9
or later, every system disk partition is compared with its
[release record](../../android/lineage-24/README.md#release-installation). Under
an older one the system partition has a tracked digest, while vendor, product,
and system_ext are verified against the release layout and a byte-for-byte match
of the operator and builder copies, a consistency check without a tracked pin.

These source members are staged with a release's frozen input manifests and
build and comparison payloads. The staged request's `dry-check.sh` verifies
the seal before qualification. The offline fixtures use generated data and
transport shims. The live fixtures use the builder's user manager and run
under the operator's job lock. The loopback challenge samples the SSH login
context for local substitutes, and each row reports its result after its own
teardown. Selected qualification rows and retained failure logs support
diagnosis without qualifying a partial run. Selected rows can be repeated
with fresh tokens after each verified teardown.

Live qualification runs the release probe sequence through the builder's user
manager and exercises the post-probe unit gates with generated artifacts.

`run-release.sh preflight-observe` reports the launch preflight and read-only
admission checks against the current builder and operator state. Run it with
the job lock free and the builder idle. The command leaves the release locks,
builder installation, and signing key contents untouched.

The manager may carry `QT_ACCESSIBILITY`, `GPG_AGENT_INFO` and
`SSH_AUTH_SOCK`. Every unit clears these names before its first executable
starts, and the payload fingerprint still requires the exact declared
environment.

[Android release signing](../../android/lineage-24/README.md#release-signing)
