<!-- SPDX-License-Identifier: GPL-2.0-or-later -->

# Style policy

The style runners use `excludes.tsv` for generated, carried and byte-pinned
inputs and release holds. A path ending in `/` covers that tree. Exact rows
record any independent holds. Tool ignore files use tree patterns as well.

Adding eligible source or files covered solely by an existing tree row needs
no exclusion refresh. After adding an independently excluded generated output
or a digest record pinning source, or renaming or deleting a listed file, run
`python3 tools/style/sync-excludes.py --write`. The
`repository-style-excludes-sync` tooling shards check the manifest and tool
projections. The static root EditorConfig supplies editing hints.

`sync-excludes.py --verify-commit <revision>` checks a commit for changes to
[Android release](../../android/lineage-24/README.md),
[Deckarium image](../rootfs/steam-x86_64/README.md),
[AOT artifact](../../docs/architecture.md#ahead-of-time-code), and other
byte-pinned inputs. `shell-dialects.tsv` gives the dialect of sourced scripts.
The [lint tools prefix](../../dependencies/README.md) owns the tool versions.
`scripts/check-formatting.py` lists the validated Xcode builds; the Swift
formatting and Apple metadata checks fail under another, and
`repository-environment-portability` refuses a build named anywhere else.

Lint baselines count findings by rule, normalized diagnostic and source
line. Moving an unchanged finding or renaming its file preserves its
allowance. A fixed or deleted finding leaves a stale allowance. The lint
check prints the in-place refresh command for that family. During a merge,
the refresh can resolve baseline contents once the source files are merged
and only keeps allowances present on both sides of a baseline conflict.
Replacing a finding with an identical occurrence in another file in the same
change passes because counts are path-independent. Formatting sweeps listed
in `.git-blame-ignore-revs` may re-key affected rows and drop rows whose
findings formatting resolved for changed files whose blobs match the pinned
formatter's output from the parent commit when evaluated under the parent
directory layout and no changed file adds or alters findings under the child
layout, while remaining shrink-only otherwise and failing on shallow or grafted
history. A sweep commit fails lint
until a follow-up commit records its ID in `.git-blame-ignore-revs`. A sweep's
re-key result depends only on its two commits, the pinned tools and the checker,
so `.build/style-cache` keeps it for the next run under those three. The
checker is the files the process loaded; one saved since reads and writes no
kept result.
