# AOT rewriter

Build tool for the ahead-of-time component (`darwin/cpu/arm64/aot`). It
unpacks the partitions of an accepted Android release and rewrites the arm64
libraries named by [`libraries.txt`](libraries.txt) and the release's boot
image into one position-independent blob (`rewrite.py`), which
`darwin/cpu/arm64/aot/CMakeLists.txt` wraps in the signed
`UmlArm64Aot.framework`. The contract is in
[`docs/architecture.md`](../../docs/architecture.md#ahead-of-time-code); the
blob and the framework are generated and never committed.

`release_artifact.py` builds, verifies, describes, and installs release
artifacts under `.build/android/aot` (`install-release.py --aot-artifact` does
the same with a release); its docstring and `--help` own the artifact layout
and subcommands. A product build wraps the accepted artifact (or
`UML_AOT_ARTIFACT`) and re-verifies it against the tree's tool inputs and blob
layout at build time.

- Every instruction `rewrite.py` does not inline falls back to the engine, so
  it never refuses for correctness; a library it refuses is left to the engine.
- Unsized assembly in ELF text can gain entries through defined function
  symbols, verified CFI stubs, or direct edges from known code. The rewriter
  follows instruction flow and treats the word after a call as code, while
  respecting data mappings and literal loads.
  The manifest records omitted text ranges and reasons. Indirect targets
  without entries run in the engine.
- Paths in `--library` resolve strictly inside the unpacked image root; a path
  listed twice or two paths with identical bytes are refused because units bind
  by page content.
- Both engines require host `FEAT_DotProd` and `FEAT_SHA512` for the
  accepted AOT artifact.
- The blob magic identifies incompatible changes to the layout or host
  requirements. The runtime accepts version 3 with the legacy magic and
  version 4 or newer with the current magic. A blob older than version 5
  executes XPACLRI as a no-op.
  `rewrite.py`, `release_artifact.py`, and `aot_runtime.hpp` own the binary
  layout; `UML_AOT_INSTANCE_CAPACITY` (a CMake cache value) sizes the runtime's
  library instances and does not affect the blob.

Tools: building an artifact, or a generating build (`UML_AOT_IMAGE`), needs a
Python 3 and an `fsck.erofs` that decodes Zstandard (`UML_AOT_FSCK_EROFS`,
`--fsck-erofs`), as the Android build produces. Wrapping an artifact with
`UML_AOT_GUEST_RELEASE` also requires `UML_AOT_FSCK_EROFS`. The
Homebrew `erofs-utils` is built without libzstd and cannot read the release
(CMake fails the configure step when the tool's `--help` does not list
`zstd`).

Entry points are `ctest -R '^arm64-aot-tools$'` for the encoders, decoder and
assembler, and `ctest -R '^arm64-aot-differential(-jit)?$'` (a configuration with
`UML_AOT_DIAGNOSTICS=ON`) for gadget and JIT differential execution.
`UML_AOT_TEST_FIXTURES=ON` limits a diagnostics unit build to the synthetic libraries.
`ctest -R '^arm64-aot-(illegal|illegal-entries|illegal-host|active-entries|displaced-disposition|native-sites)$'`
covers an illegal instruction in rewritten code (the guest's, per thread) on any
host, and finds each I8MM word of the accepted blob.

Before acceptance, set `UML_AOT_ARTIFACT` and `UML_AOT_GUEST_RELEASE` and
require both AOT guest workload rows to report qualification on a host without
FEAT_I8MM. When a clip or codec changes, use the image diagnostics build on a
host without FEAT_I8MM to verify that each clip still enters a DotProd counterpart.

Licence: the tool is GPL-2.0-or-later. The libraries it rewrites keep their
own licences, and each artifact's `licences.json` records the notice every
library states in the image.
