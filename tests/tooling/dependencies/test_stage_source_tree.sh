#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# stage_source_tree stages the verified tree of a repository and nothing of
# its working directory: an edit that Git status does not report (an
# assumed-unchanged file, an ignored one, or an edit after verification)
# never reaches what a builder compiles.
set -eu

ROOT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
TEST_ROOT=$(mktemp -d "${TMPDIR:-/tmp}/uml-stage-source-tree.XXXXXX")
trap 'rm -rf -- "$TEST_ROOT"' EXIT HUP INT TERM

TEST_NAME=test-stage-source-tree.sh
. "$(dirname -- "$0")/../support/expect.sh"
PYTHON=python3
. "$ROOT_DIR/dependencies/build-common.sh"

REPOSITORY="$TEST_ROOT/repository"
git init -q "$REPOSITORY"
mkdir -p "$REPOSITORY/External/lib" "$REPOSITORY/docs"
printf '%s\n' 'committed library' >"$REPOSITORY/External/lib/source.c"
printf '%s\n' 'committed notes' >"$REPOSITORY/docs/notes.txt"
printf '%s\n' 'committed $Id$ line' >"$REPOSITORY/docs/ident.txt"
# A file with CR LF line ends and a byte no text encoding keeps, an executable
# file and a symbolic link: the bytes, modes and link targets that stage.
printf 'line one\r\nline two\r\n\377\000end\r\n' >"$REPOSITORY/docs/binary.dat"
printf '%s\n' '#!/bin/sh' >"$REPOSITORY/External/lib/run.sh"
chmod 755 "$REPOSITORY/External/lib/run.sh"
ln -s source.c "$REPOSITORY/External/lib/link.c"
printf '%s\n' 'docs/ export-ignore' >"$REPOSITORY/.gitattributes"
git -C "$REPOSITORY" add -A
git -C "$REPOSITORY" commit -q -m fixture
TREE=$(git -C "$REPOSITORY" rev-parse 'HEAD^{tree}')

# Every edit below is one a clean-status verification does not see or that
# follows it.
git -C "$REPOSITORY" update-index --skip-worktree External/lib/source.c
printf '%s\n' 'edited after verification' >"$REPOSITORY/External/lib/source.c"
printf '%s\n' 'ignored extra file' >"$REPOSITORY/External/lib/extra.c"
printf '%s\n' extra.c >>"$REPOSITORY/.git/info/exclude"
[ -z "$(git -C "$REPOSITORY" status --porcelain)" ] ||
	fail "the fixture edits are visible to Git status"

# Attributes and configuration of the live checkout, which Git applies when it
# checks a tree out: an encoding, an end-of-line conversion, an ident
# expansion and a smudge filter. None of them changes a committed byte.
cat >"$REPOSITORY/.git/info/attributes" <<'ATTRIBUTES'
External/lib/source.c working-tree-encoding=UTF-16 eol=crlf
docs/ident.txt ident
docs/notes.txt filter=mangle
docs/binary.dat text eol=lf
ATTRIBUTES
GIT_CONFIG_COUNT=2
GIT_CONFIG_KEY_0=core.autocrlf
GIT_CONFIG_VALUE_0=true
GIT_CONFIG_KEY_1=filter.mangle.smudge
GIT_CONFIG_VALUE_1='tr a-z A-Z'
export GIT_CONFIG_COUNT GIT_CONFIG_KEY_0 GIT_CONFIG_VALUE_0 \
	GIT_CONFIG_KEY_1 GIT_CONFIG_VALUE_1

# Git reads the committed objects below without replacement refs: the
# committed bytes are the ones the object IDs name.
committed() {
	git --no-replace-objects -C "$REPOSITORY" "$@"
}

# expect_staged DIRECTORY: every committed entry is staged as committed, with
# its blob's bytes, its mode and its link target.
expect_staged() {
	committed ls-tree -r "$TREE" | while read -r mode type object path; do
		case $mode in
		120000) [ "$(readlink "$1/$path")" = \
			"$(committed cat-file blob "$object")" ] ||
			fail "the link $path was not staged as committed" ;;
		*)
			committed cat-file blob "$object" |
				cmp -s - "$1/$path" ||
				fail "$path was not staged with its committed bytes"
			if [ "$mode" = 100755 ]; then
				[ -x "$1/$path" ] || fail "$path lost its mode"
			else
				[ ! -x "$1/$path" ] || fail "$path gained a mode"
			fi
			;;
		esac
	done
}

# staging ARGUMENTS: stage_source_tree, whose failures end only a subshell.
staging() {
	(stage_source_tree "$@")
}

DESTINATION="$TEST_ROOT/staged"
mkdir "$DESTINATION"
stage_source_tree "$REPOSITORY" "$DESTINATION" "$TREE"
expect_staged "$DESTINATION"
[ "$(cat "$DESTINATION/External/lib/source.c")" = 'committed library' ] ||
	fail "the staged source is the working directory's, not the verified tree's"
[ ! -e "$DESTINATION/External/lib/extra.c" ] ||
	fail "an ignored working file reached the staged tree"
[ -f "$DESTINATION/docs/notes.txt" ] ||
	fail "an export-ignore attribute removed a committed file"
[ ! -e "$DESTINATION/.git" ] || fail "the staged tree carries Git state"
[ -f "$DESTINATION/.gitattributes" ] ||
	fail "the staged tree lost a committed file"

unset GIT_CONFIG_COUNT GIT_CONFIG_KEY_0 GIT_CONFIG_VALUE_0 \
	GIT_CONFIG_KEY_1 GIT_CONFIG_VALUE_1
rm -f -- "$REPOSITORY/.git/info/attributes"

# A replacement ref of the repository, for a blob, for a subtree and for the
# commit itself, changes what a reader that honors it returns while the
# receipt keeps the verified tree's ID. None of them reaches the stage.
BLOB=$(committed rev-parse HEAD:docs/notes.txt)
SUBTREE=$(committed rev-parse HEAD:External/lib)
COMMIT=$(committed rev-parse HEAD)
EMPTY_TREE=$(git -C "$REPOSITORY" mktree </dev/null)
REPLACEMENT_BLOB=$(printf '%s\n' 'replacement bytes' |
	git -C "$REPOSITORY" hash-object -w --stdin)
REPLACEMENT_COMMIT=$(git -C "$REPOSITORY" commit-tree -m replacement \
	"$EMPTY_TREE")
git -C "$REPOSITORY" replace "$BLOB" "$REPLACEMENT_BLOB"
git -C "$REPOSITORY" replace "$SUBTREE" "$EMPTY_TREE"
git -C "$REPOSITORY" replace "$COMMIT" "$REPLACEMENT_COMMIT"
[ "$(git -C "$REPOSITORY" rev-parse 'HEAD^{tree}')" = "$EMPTY_TREE" ] ||
	fail "the fixture's replacement refs do not apply"
REPLACED="$TEST_ROOT/replaced"
mkdir "$REPLACED"
stage_source_tree "$REPOSITORY" "$REPLACED" "$TREE"
expect_staged "$REPLACED"
git -C "$REPOSITORY" replace -d "$BLOB" "$SUBTREE" "$COMMIT" >/dev/null

# An object whose stored content is not what its ID names, of the length the
# object header gives, is what a damaged store, an alternate or a graft of
# another object returns to a reader that does not hash: a blob and a tree.
loose() {
	printf '%s\n' "$REPOSITORY/.git/objects/$(printf '%s' "$1" | cut -c 1-2)/$(printf '%s' "$1" | cut -c 3-)"
}
swap_loose() {
	loose_original=$(loose "$1")
	[ -f "$loose_original" ] || fail "the fixture object $1 is not loose"
	rm -f -- "$TEST_ROOT/original-object"
	cp -p "$loose_original" "$TEST_ROOT/original-object"
	rm -f -- "$loose_original"
	cp "$(loose "$2")" "$loose_original"
}
restore_loose() {
	rm -f -- "$(loose "$1")"
	cp -p "$TEST_ROOT/original-object" "$(loose "$1")"
}
SAME_LENGTH_BLOB=$(printf '%s\n' 'COMMITTED NOTES' |
	git -C "$REPOSITORY" hash-object -w --stdin)
[ "$(committed cat-file -s "$BLOB")" = "$(committed cat-file -s "$SAME_LENGTH_BLOB")" ] ||
	fail "the fixture's wrong blob is not of the right length"
swap_loose "$BLOB" "$SAME_LENGTH_BLOB"
[ "$(committed cat-file blob "$BLOB")" = 'COMMITTED NOTES' ] ||
	fail "the fixture's damaged blob is not read back"
CORRUPT="$TEST_ROOT/corrupt-blob"
mkdir "$CORRUPT"
expect_diagnostic "does not match its object ID" \
	staging "$REPOSITORY" "$CORRUPT" "$TREE"
restore_loose "$BLOB"

SOURCE_BLOB=$(committed rev-parse HEAD:External/lib/source.c)
RUN_BLOB=$(committed rev-parse HEAD:External/lib/run.sh)
SAME_LENGTH_TREE=$(committed ls-tree "$SUBTREE" |
	sed -e "s/$SOURCE_BLOB/@SOURCE@/" -e "s/$RUN_BLOB/$SOURCE_BLOB/" \
		-e "s/@SOURCE@/$RUN_BLOB/" | git -C "$REPOSITORY" mktree)
[ "$(committed cat-file -s "$SUBTREE")" = "$(committed cat-file -s "$SAME_LENGTH_TREE")" ] ||
	fail "the fixture's wrong tree is not of the right length"
swap_loose "$SUBTREE" "$SAME_LENGTH_TREE"
CORRUPT_TREE="$TEST_ROOT/corrupt-tree"
mkdir "$CORRUPT_TREE"
expect_diagnostic "does not match its object ID" \
	staging "$REPOSITORY" "$CORRUPT_TREE" "$TREE"
restore_loose "$SUBTREE"
DESTINATION_AGAIN="$TEST_ROOT/staged-again"
mkdir "$DESTINATION_AGAIN"
stage_source_tree "$REPOSITORY" "$DESTINATION_AGAIN" "$TREE"
expect_staged "$DESTINATION_AGAIN"

# A repository that has moved off the verified tree is refused.
git -C "$REPOSITORY" update-index --no-skip-worktree External/lib/source.c
git -C "$REPOSITORY" add External/lib/source.c
git -C "$REPOSITORY" commit -q -m moved
MOVED="$TEST_ROOT/moved"
mkdir "$MOVED"
(stage_source_tree "$REPOSITORY" "$MOVED" "$TREE") >/dev/null 2>&1 &&
	fail "a repository at another tree than the verified one was staged"
[ -z "$(ls -A "$MOVED")" ] || fail "a refused staging wrote files"

# The x86 builder stages what its series verified, by this one function.
grep -q 'stage_source_tree "\$SOURCE_ROOT/fex" "\$FEX_SOURCE" "\$FEX_TREE"' \
	"$ROOT_DIR/dependencies/build-ios-x86.sh" ||
	fail "build-ios-x86.sh does not stage its FEX source from the verified tree"
if grep -q 'rsync' "$ROOT_DIR/dependencies/build-ios-x86.sh"; then
	fail "build-ios-x86.sh copies a working directory"
fi

printf '%s\n' "stage_source_tree tests passed"
