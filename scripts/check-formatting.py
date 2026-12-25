#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check, preview or apply the pinned formatters to tracked source files."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import ctypes
import difflib
import errno
from functools import cache
import hashlib
import os
from pathlib import Path
import re
import runpy
import shlex
import stat
import subprocess
import sys

SOURCE = Path(__file__).resolve().parents[1]
POLICY = runpy.run_path(str(SOURCE / "tools/style/sync-excludes.py"))
LANGUAGES = ("cpp", "swift", "python", "cmake", "shell")
CONFIG = {
    "cpp": ".clang-format",
    "swift": ".swift-format",
    "python": "ruff.toml",
    "cmake": ".gersemirc",
}
SWIFT_FORMAT = ["/usr/bin/xcrun", "swift-format"]
# What Ruff's formatter is told apart from the configuration and the files.
RUFF_FORMAT = ("format", "--no-cache", "--no-respect-gitignore", "--no-force-exclude")
# The Xcode builds the style checks are validated with, each with the swift-format it
# ships. repository-environment-portability refuses a build named anywhere else.
XCODE_BUILDS = {
    ("27.2", "27B52"): "6.4.4",
    ("27.3", "27C47"): "6.4.4",
}
GIT_BLOB_BATCH_SIZE = 64


def invoke(command, root, data=None, *, accepted=(0,), timeout=25):
    result = subprocess.run(
        command,
        cwd=root,
        input=data,
        capture_output=True,
        timeout=timeout,
        env={**os.environ, "PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "GIT_OPTIONAL_LOCKS": "0"},
    )
    if result.returncode not in accepted:
        message = (result.stderr or result.stdout).decode(errors="replace").strip()
        raise ValueError(message or f"{command[0]} exited {result.returncode}")
    return result.stdout


def git(root, *args):
    return invoke(["/usr/bin/git", *args], root)


def git_blobs(root, queries):
    queries = list(dict.fromkeys(queries))
    if any("\n" in query or "\0" in query for query in queries):
        raise ValueError("invalid path in git blob query")
    blobs = {}
    for start in range(0, len(queries), GIT_BLOB_BATCH_SIZE):
        batch = queries[start : start + GIT_BLOB_BATCH_SIZE]
        blobs.update(read_blob_batch(root, batch))
    return blobs


def read_blob_batch(root, queries):
    raw = invoke(
        ["/usr/bin/git", "cat-file", "--batch"],
        root,
        os.fsencode("\n".join(queries) + "\n"),
        timeout=30,
    )
    blobs = {}
    offset = 0
    for query in queries:
        newline = raw.find(b"\n", offset)
        if newline < 0:
            raise ValueError(f"truncated git cat-file response for {query}")
        header = raw[offset:newline]
        offset = newline + 1
        parts = header.split()
        if len(parts) != 3 or parts[1] != b"blob":
            raise ValueError(f"expected blob at {query}, got: {os.fsdecode(header)}")
        end = offset + int(parts[2])
        if raw[end : end + 1] != b"\n":
            raise ValueError(f"truncated git blob for {query}")
        blobs[query] = raw[offset:end]
        offset = end + 1
    return blobs


def index_entries(root):
    for entry in git(root, "ls-files", "--stage", "-z").split(b"\0"):
        if entry:
            metadata, path = entry.split(b"\t", 1)
            mode, oid, stage = metadata.split()
            yield os.fsdecode(path), mode, oid, stage


def paths_out(data):
    return {os.fsdecode(path) for path in data.split(b"\0") if path}


def verify_tools(root, override=None):
    location = override or os.environ.get("UML_LINT_TOOLS_PREFIX")
    prefix = Path(location) if location else root / ".build/dependencies/lint-tools-arm64"
    if not prefix.is_absolute():
        prefix = Path.cwd() / prefix
    # Leave the final component unresolved so the verifier sees symlinks.
    try:
        invoke(
            [
                "/bin/sh",
                str(SOURCE / "dependencies/build-lint-tools.sh"),
                "--verify-only",
                "--prefix",
                str(prefix),
            ],
            root,
        )
    except (ValueError, OSError, subprocess.TimeoutExpired) as error:
        raise ValueError(
            "Lint tools prefix missing or unverified. Publish it with "
            "dependencies/build-lint-tools.sh."
        ) from error
    return prefix / "bin"


def verify_xcode(root):
    """The build of the selected Xcode and its swift-format, both from XCODE_BUILDS."""
    command = ["/usr/bin/xcrun", "xcodebuild", "-version"]
    found = invoke(command, root, timeout=5).decode(errors="replace").strip()
    for (version, build), swift_format in XCODE_BUILDS.items():
        if found == f"Xcode {version}\nBuild version {build}":
            return build, swift_format
    raise ValueError(
        f"{' '.join(found.split())} is not a validated build: add its row to XCODE_BUILDS in "
        "scripts/check-formatting.py with the version `xcrun swift-format --version` prints, "
        "and commit the row only after `cmake --workflow --preset check-style` passes with it"
    )


def verify_swift(root):
    """The selected Xcode build, once its swift-format is the one recorded for it."""
    build, expected = verify_xcode(root)
    if invoke([*SWIFT_FORMAT, "--version"], root).strip() != expected.encode():
        raise ValueError(f"Xcode swift-format {expected} is required")
    return build


def revision(root, value):
    return (
        git(root, "rev-parse", "--verify", "--end-of-options", f"{value}^{{commit}}")
        .decode()
        .strip()
    )


def diff_paths(root, *args):
    return paths_out(
        git(root, "diff", "--no-ext-diff", "--no-renames", "--name-only", "-z", *args, "--")
    )


def shell_of(data, mapped=None):
    if mapped:
        return mapped
    first = data.split(b"\n", 1)[0]
    if first.startswith(b"#!"):
        words = first[2:].decode(errors="replace").split()
        if words:
            interpreter = Path(words.pop(0)).name
            if interpreter == "env":
                # env -S splits the shebang into arguments.
                words = shlex.split(" ".join(words))
                interpreter = (
                    words[1]
                    if words[:1] == ["-S"] and len(words) > 1
                    else (words[0] if words else "")
                )
            if interpreter in {"sh", "bash", "dash", "ksh"}:
                return interpreter
    return None


class Selection:
    def __init__(
        self,
        root,
        *,
        scope="all",
        base=None,
        rev_range=None,
        tree=None,
        paths=(),
        ignore_unmerged=(),
    ):
        self.root = root
        self.tree = tree
        self.staged = scope == "staged"
        self.blobs = {}
        self.unmerged = set()
        if rev_range:
            left, sep, right = rev_range.partition("..")
            if not sep or not left or not right or right.startswith("."):
                raise ValueError("--rev-range requires two revisions as LEFT..RIGHT")
            base, self.tree = revision(root, left), revision(root, right)
        if self.tree:
            self.tracked = POLICY["tracked_paths"](root, self.tree)
            policy_paths = (POLICY["MANIFEST"], POLICY["DIALECTS"])
            for path in policy_paths:
                POLICY["require_regular"](self.tracked, path)
            self.prefetch(policy_paths)
        else:
            self.tracked = {}
            for path, mode, _, stage in index_entries(root):
                if stage == b"0":
                    self.tracked[path] = mode.decode()
                elif path not in ignore_unmerged:
                    raise ValueError(f"unmerged path: {path}")
                else:
                    self.unmerged.add(path)
        self.excludes = POLICY["read_manifest"](self.read(POLICY["MANIFEST"]).decode())
        self.excluded_trees = tuple(p for p in self.excludes if p.endswith("/"))
        self.dialects = {}
        for number, fields in POLICY["table"](self.read(POLICY["DIALECTS"]).decode()):
            if len(fields) != 2 or fields[1] not in {"sh", "bash"}:
                raise ValueError(f"{POLICY['DIALECTS']}:{number}: invalid dialect row")
            path = POLICY["normalized"](fields[0])
            if path in self.dialects:
                raise ValueError(f"{POLICY['DIALECTS']}:{number}: duplicate path")
            self.dialects[path] = fields[1]
        if self.staged:
            candidates = diff_paths(root, "--cached")
        elif scope == "changed":
            if not base:
                raise ValueError("--scope changed requires --base or --rev-range")
            candidates = diff_paths(root, revision(root, base), *([self.tree] if self.tree else []))
        else:
            candidates = self.tracked.keys()
        requested = [POLICY["normalized"](p.removesuffix("/")) for p in paths]
        self.candidates = sorted(
            path
            for path in candidates
            if self.tracked.get(path) in POLICY["REGULAR_MODES"]
            and path not in self.excludes
            and not path.startswith(self.excluded_trees)
            and (not requested or any(POLICY["covered"](path, p) for p in requested))
        )

    def read(self, path):
        if self.tree or self.staged:
            POLICY["require_regular"](self.tracked, path)
            if path in self.blobs:
                return self.blobs[path]
            return git(self.root, "show", f"{self.tree or ''}:{path}")
        return POLICY["regular_path"](self.root, path).read_bytes()

    def config(self, path):
        config = POLICY["regular_path"](self.root, path)
        if (self.staged or self.tree) and config.read_bytes() != self.read(path):
            raise ValueError(f"working configuration differs from selected snapshot: {path}")
        return str(config)

    def prefetch(self, paths):
        if self.tree:
            queries = {f"{self.tree}:{path}": path for path in paths}
            self.blobs.update(
                (queries[query], data) for query, data in git_blobs(self.root, queries).items()
            )

    def warn(self, message):
        """Say why a path is left out; a caller may hold it back."""
        print(message, file=sys.stderr)

    def matching_candidates(self, languages):
        for path in self.candidates:
            file = Path(path)
            suffix = file.suffix
            if POLICY["suffix_is"](path, POLICY["C_EXTENSIONS"]):
                family = "cpp"
            elif file.name in {"CMakeLists.txt", "CMakeLists.txt.in"} or path.endswith(
                (".cmake", ".cmake.in")
            ):
                family = "cmake"
            else:
                family = {
                    ".swift": "swift",
                    ".py": "python",
                    ".pyi": "python",
                    ".sh": "shell",
                    ".bash": "shell",
                    ".md": "markdown",
                }.get(suffix)
            if family not in languages and not (
                family is None and "shell" in languages and not suffix
            ):
                continue
            if not (self.staged or self.tree):
                # A tracked path may have been deleted or replaced locally.
                # Detect a symlink even when its target is missing.
                try:
                    source = POLICY["safe_path"](self.root, path)
                except ValueError as error:
                    if str(error).startswith("refusing symlink:"):
                        self.warn(str(error))
                        continue
                    raise
                if not source.exists():
                    continue
            yield path, family

    def select(self, languages):
        return self.jobs(self.matching_candidates(languages))

    def jobs(self, candidates):
        for path, family in candidates:
            dialect = None
            if family in {None, "shell"}:
                if self.staged or self.tree:
                    data = self.read(path)
                else:
                    with POLICY["regular_path"](self.root, path).open("rb") as stream:
                        data = stream.readline(4096)
                dialect = shell_of(data, self.dialects.get(path))
                if not dialect:
                    if family == "shell":
                        raise ValueError(f"unknown shell dialect: {path}")
                    continue
                family = "shell"
            yield path, family, dialect


def format_one(selection, tools, job, ranges, config):
    path, family, dialect = job
    original = selection.read(path)
    if family == "cpp":
        command = [
            tools / "clang-format",
            f"--style=file:{config}",
            "--Werror",
            f"--assume-filename={path}",
        ]
        command.extend(f"--lines={start}:{end}" for start, end in ranges)
    elif family == "swift":
        command = [*SWIFT_FORMAT, "format", "--configuration", config, "--assume-filename", path]
        for start, end in ranges:
            command.extend(("--lines", f"{start}:{end}"))
    elif family == "python":
        command = [
            tools / "ruff",
            *RUFF_FORMAT,
            "--config",
            config,
            "--stdin-filename",
            path,
        ]
        for start, end in ranges:
            command.extend(("--range", f"{start}-{end + 1}"))
        command.append("-")
    elif family == "cmake":
        command = [
            tools / "gersemi",
            "--no-cache",
            "--no-warn-about-unknown-commands",
            "--safe",
            "-w",
            "1",
            "--config",
            config,
            "--stdin-filepath",
            path,
        ]
        for start, end in ranges:
            command.extend(("--line-ranges", f"{start}-{end}"))
        command.append("-")
    else:
        formatter_dialect = {"sh": "posix", "dash": "posix", "ksh": "mksh"}.get(dialect, dialect)
        command = [tools / "shfmt", "-ln", formatter_dialect, "-i", "0", "--filename", path]
    try:
        formatted = invoke(command, selection.root, original)
    except ValueError as error:
        raise ValueError(f"{path}: {error}") from error
    if original.strip() and not formatted.strip():
        raise ValueError(f"{path}: formatter returned empty output")
    return path, original, formatted


def dirty_paths(root, changes):
    object_format = git(root, "rev-parse", "--show-object-format").decode().strip()
    head = {}
    for entry in git(root, "ls-tree", "-rz", "HEAD").split(b"\0"):
        if entry:
            metadata, path = entry.split(b"\t", 1)
            mode, _, oid = metadata.split()
            head[os.fsdecode(path)] = (mode, oid)
    index = {path: (mode, oid) for path, mode, oid, stage in index_entries(root) if stage == b"0"}

    # Diff can omit assume-unchanged or skip-worktree files. Hash exactly the
    # bytes sent to the formatter, without attributes or clean filters.
    dirty = diff_paths(root, "--cached", "HEAD") | diff_paths(root)
    for path, original, _ in changes:
        digest = hashlib.new(object_format, f"blob {len(original)}\0".encode())
        digest.update(original)
        entry = index.get(path)
        if entry is None or entry != head.get(path) or entry[1] != digest.hexdigest().encode():
            dirty.add(path)
    return dirty


class WriteConflict(ValueError):
    pass


@cache
def exchange_function():
    # Darwin's descriptor-relative renamex_np and Linux's renameat2 use
    # the same argument types and flag value for their exchange operation.
    if sys.platform == "darwin":
        symbol = "renameatx_np"
    elif sys.platform == "linux":
        symbol = "renameat2"
    else:
        raise ValueError("write mode requires atomic file exchange on this platform")
    library = ctypes.CDLL(None, use_errno=True)
    try:
        exchange = getattr(library, symbol)
    except AttributeError as error:
        raise ValueError(
            f"write mode requires atomic file exchange ({symbol} unavailable)"
        ) from error
    exchange.argtypes = [
        ctypes.c_int,
        ctypes.c_char_p,
        ctypes.c_int,
        ctypes.c_char_p,
        ctypes.c_uint,
    ]
    exchange.restype = ctypes.c_int
    return exchange


def exchange_paths(directory, temporary, name):
    if exchange_function()(directory, os.fsencode(temporary), directory, os.fsencode(name), 2):
        error = ctypes.get_errno()
        if error in {errno.ENOSYS, errno.ENOTSUP, errno.EOPNOTSUPP, errno.EINVAL}:
            raise ValueError("write mode requires atomic file exchange on the target filesystem")
        raise OSError(error, os.strerror(error), name)


def still_published(directory, name, formatted_stat):
    try:
        found = os.stat(name, dir_fd=directory, follow_symlinks=False)
    except FileNotFoundError:
        return False
    return os.path.samestat(found, formatted_stat)


def restore_displaced(directory, temporary, name, formatted_stat):
    if not still_published(directory, name, formatted_stat):
        return False
    exchange_paths(directory, temporary, name)
    if still_published(directory, temporary, formatted_stat):
        return True
    # Another save raced with rollback. Put it back and keep the older
    # save under the temporary name; neither inode can be discarded.
    exchange_paths(directory, temporary, name)
    return False


def replace_source(root, path, original, formatted):
    # Open each directory relative to its already-open parent. A hard link
    # to the source is safe because the original inode is never overwritten.
    nofollow = os.O_RDONLY | os.O_NOFOLLOW
    with ExitStack() as handles:
        directory = os.open(root, nofollow | os.O_DIRECTORY)
        handles.callback(os.close, directory)
        parts = path.split("/")
        for part in parts[:-1]:
            directory = os.open(part, nofollow | os.O_DIRECTORY, dir_fd=directory)
            handles.callback(os.close, directory)
        name = parts[-1]
        fd = os.open(name, nofollow | os.O_NONBLOCK, dir_fd=directory)
        with os.fdopen(fd, "rb") as source:
            source_stat = os.fstat(source.fileno())
            if not stat.S_ISREG(source_stat.st_mode) or source.read() != original:
                raise WriteConflict(f"source changed during formatting: {path}")
        # NamedTemporaryFile cannot open relative to a directory descriptor.
        temporary = f".format-{os.urandom(12).hex()}"
        fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600, dir_fd=directory)
        output = handles.enter_context(os.fdopen(fd, "wb"))
        formatted_stat = os.fstat(output.fileno())
        discard_temporary = False
        try:
            output.write(formatted)
            output.flush()
            os.fchmod(output.fileno(), stat.S_IMODE(source_stat.st_mode))
            current = os.stat(name, dir_fd=directory, follow_symlinks=False)
            if (current.st_ino, current.st_dev, current.st_mtime_ns, current.st_ctime_ns) != (
                source_stat.st_ino,
                source_stat.st_dev,
                source_stat.st_mtime_ns,
                source_stat.st_ctime_ns,
            ):
                raise WriteConflict(f"source changed during formatting: {path}")
            exchange_paths(directory, temporary, name)
            try:
                fd = os.open(temporary, nofollow | os.O_NONBLOCK, dir_fd=directory)
                with os.fdopen(fd, "rb") as displaced:
                    mode = os.fstat(displaced.fileno()).st_mode
                    discard_temporary = mode == source_stat.st_mode and displaced.read() == original
            except OSError:
                pass
            if not discard_temporary:
                recovery = str(Path(path).with_name(temporary))
                message = f"source changed during formatting: {path}"
                try:
                    discard_temporary = restore_displaced(
                        directory, temporary, name, formatted_stat
                    )
                except (OSError, ValueError):
                    raise WriteConflict(f"{message}; displaced file kept at {recovery}") from None
                if not discard_temporary:
                    message += f"; displaced file kept at {recovery}"
                raise WriteConflict(message)
        finally:
            if discard_temporary or still_published(directory, temporary, formatted_stat):
                os.unlink(temporary, dir_fd=directory)


def line_range(value):
    match = re.fullmatch(r"([1-9][0-9]*)[:-]([1-9][0-9]*)", value)
    if not match or int(match[1]) > int(match[2]):
        raise argparse.ArgumentTypeError("expected START:END with inclusive positive lines")
    return int(match[1]), int(match[2])


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--language", choices=(*LANGUAGES, "all"), default="all")
    parser.add_argument("--mode", choices=("check", "fix", "diff"), default="check")
    parser.add_argument("--scope", choices=("all", "changed", "staged", "paths"), default="all")
    parser.add_argument(
        "--paths", nargs="+", help="literal repository-relative paths or directories"
    )
    delta = parser.add_mutually_exclusive_group()
    delta.add_argument("--base", help="compare the working tree to this revision")
    delta.add_argument("--rev-range", help="compare LEFT..RIGHT and read the RIGHT tree")
    parser.add_argument("--line-range", action="append", type=line_range, default=[])
    parser.add_argument("--tools-prefix")
    parser.add_argument(
        "--report-only", action="store_true", help="allow formatting drift in check/diff"
    )
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--allow-empty-diff", action="store_true")
    parser.add_argument(
        "--allow-dirty", action="store_true", help="allow fix mode to edit dirty files"
    )
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if args.scope == "changed" and not (args.base or args.rev_range):
        parser.error("--scope changed requires --base or --rev-range")
    if (args.base or args.rev_range) and args.scope != "changed":
        parser.error("--base and --rev-range require --scope changed")
    if args.scope == "paths" and not args.paths:
        parser.error("--scope paths requires --paths")
    if args.mode == "fix" and (args.scope == "staged" or args.rev_range or args.report_only):
        parser.error("fix mode requires working-tree input and forbids --report-only")
    return args


def main():
    args = parse_args()
    if args.mode == "fix":
        exchange_function()
    root = Path(os.fsdecode(git(Path.cwd(), "rev-parse", "--show-toplevel").rstrip(b"\n")))
    tools = verify_tools(root, args.tools_prefix)
    languages = LANGUAGES if args.language == "all" else (args.language,)
    if "swift" in languages:
        verify_swift(root)
    selection = Selection(
        root, scope=args.scope, base=args.base, rev_range=args.rev_range, paths=args.paths or ()
    )
    jobs = list(selection.select(languages))
    if args.line_range and (
        len(jobs) != 1
        or jobs[0][1] == "shell"
        or (jobs[0][1] == "python" and len(args.line_range) != 1)
    ):
        raise ValueError(
            "--line-range requires one selected C/C++, Swift, Python or CMake file "
            "(Python accepts one range)"
        )
    if not jobs and args.scope != "all" and not args.allow_empty_diff:
        raise ValueError("no eligible files selected (use --allow-empty-diff to allow this)")
    configs = {
        family: selection.config(CONFIG[family]) if family in CONFIG else None
        for _, family, _ in jobs
    }
    with ThreadPoolExecutor(max_workers=args.jobs) as executor:
        changes = [
            result
            for result in executor.map(
                lambda job: format_one(selection, tools, job, args.line_range, configs[job[1]]),
                jobs,
            )
            if result[1] != result[2]
        ]
    conflicted = False
    if args.mode == "fix":
        if changes and not args.allow_dirty:
            dirty = sorted(dirty_paths(root, changes) & {path for path, _, _ in changes})
            if dirty:
                raise ValueError("refusing to format dirty paths: " + ", ".join(dirty))
        for path, original, formatted in changes:
            try:
                replace_source(root, path, original, formatted)
            except (WriteConflict, FileNotFoundError) as error:
                print(f"{path}: write conflict: {error}", file=sys.stderr)
                conflicted = True
    elif args.mode == "diff":
        for path, original, formatted in changes:
            lines = difflib.diff_bytes(
                difflib.unified_diff,
                original.splitlines(keepends=True),
                formatted.splitlines(keepends=True),
                os.fsencode(f"a/{path}"),
                os.fsencode(f"b/{path}"),
            )
            for line in lines:
                sys.stdout.buffer.write(line)
                if not line.endswith(b"\n"):
                    sys.stdout.buffer.write(b"\n\\ No newline at end of file\n")
    else:
        for path, _, _ in changes:
            print(f"{path}: formatting differs")
    print(
        f"{args.language}: {len(jobs)} eligible files, {len(changes)} formatting differences "
        f"({args.scope}, {args.mode})",
        file=sys.stderr,
    )
    return int(conflicted or (bool(changes) and args.mode != "fix" and not args.report_only))


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        sys.exit(f"check-formatting: {error}")
