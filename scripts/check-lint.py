#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""Check pinned lint diagnostics against shrink-only, path-independent allowances."""

import argparse
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shlex
import subprocess
import sys
import tempfile
import threading
import unicodedata

FORMAT = runpy.run_path(str(Path(__file__).with_name("check-formatting.py")))
Selection = FORMAT["Selection"]
invoke = FORMAT["invoke"]
git = FORMAT["git"]
git_blobs = FORMAT["git_blobs"]


def code_identity():
    """The digest of the sources that compute a re-key result."""
    digest = hashlib.sha256()
    for path in (
        Path(__file__),
        Path(__file__).with_name("check-formatting.py"),
        FORMAT["SOURCE"] / "tools/style/sync-excludes.py",
    ):
        digest.update(path.read_bytes())
        digest.update(b"\0")
    return digest.hexdigest()


# The checker as this process loaded it. A kept re-key result is read and written only while the
# files on disk are still these: a file saved since is code this process does not run.
CODE_AT_START = code_identity()


def git_batch(root, queries):
    """The raw `git cat-file --batch` answer to each query, in order."""
    return invoke(
        ["/usr/bin/git", "cat-file", "--batch"],
        root,
        os.fsencode("\n".join(queries) + "\n"),
        timeout=30,
    )


POLICY = FORMAT["POLICY"]
CONFIG = {
    "python": "ruff.toml",
    "swift": ".swiftlint.yml",
    "shell": ".shellcheckrc",
    "markdown": ".rumdl.toml",
}
BASELINES = {language: f"tools/style/baselines/{language}.tsv" for language in CONFIG}
HEADER = "# SPDX-License-Identifier: GPL-2.0-or-later\n# rule\tsource fingerprint\tcount\n"
LEGACY_COLUMNS = "# path\trule\tsource fingerprint\tcount"
POSITIONS = re.compile(r"\b(lines?|columns?)\s+\d+(?:[:-]\d+)?", re.IGNORECASE)
COORDINATES = re.compile(r"(?<=<path>):\d+(?::\d+)?\b|:\d+:\d+\b")
FILE_REFERENCES = re.compile(
    r"""(?<![\w./-])(?:(?:\.{1,2}|[\w.-]+)?/[^\s`'":]+"""
    r"""|[\w.-]+\.(?:pyi?|swift|sh|md|cmake|json|toml|ya?ml)\b)"""
)
QUOTED_PATHS = re.compile(r"""([`'"])(?:[^\n`'"]*/[^\n`'"]+)\1""")
SOURCED_PATH = re.compile(r"(?<=Not following: ).*?(?= was not specified as input)")


def batches(paths):
    # Stay below the exec argument limit even with long repository paths.
    batch = []
    size = 0
    for path in paths:
        length = len(os.fsencode(path)) + 16
        if batch and size + length > 48_000:
            yield batch
            batch, size = [], 0
        batch.append(path)
        size += length
    if batch:
        yield batch


def diagnostics(root, tools, language, jobs, config, stop=None):
    config = str(config)
    commands = {
        "python": [
            tools / "ruff",
            "check",
            "--no-cache",
            "--no-fix",
            "--no-fix-only",
            "--no-respect-gitignore",
            "--no-force-exclude",
            "--output-format",
            "json",
            "--config",
            config,
        ],
        "swift": [
            tools / "swiftlint",
            "lint",
            "--quiet",
            "--no-cache",
            "--config",
            config,
            "--reporter",
            "json",
        ],
        "shell": [tools / "shellcheck", "--rcfile=" + config, "--format=json1"],
        "markdown": [
            tools / "rumdl",
            "check",
            "--no-cache",
            "--no-code-block-tools",
            "--deny-config-warnings",
            "--no-exclude",
            "--config",
            config,
            "--output-format",
            "json",
        ],
    }
    groups = defaultdict(list)
    for path, _, dialect in jobs:
        POLICY["regular_path"](root, path)
        groups[dialect].append("./" + path)
    for dialect, paths in groups.items():
        command = commands[language].copy()
        if dialect:
            command.append("--shell=" + dialect)
        for batch in batches(paths):
            if stop is not None and stop.is_set():
                return
            output = invoke(
                [*command, "--", *batch],
                root,
                accepted=(0, 1, 2) if language == "swift" else (0, 1),
            )
            findings = json.loads(output)
            if language == "shell":
                findings = findings["comments"]
            if not isinstance(findings, list):
                raise ValueError(f"invalid {language} linter output")
            yield from findings


def finding_fields(diagnostic, language):
    if language == "python":
        return (
            diagnostic["filename"],
            diagnostic["code"],
            diagnostic["message"],
            diagnostic["location"]["row"],
        )
    if language == "swift":
        return (diagnostic["file"], diagnostic["rule_id"], diagnostic["reason"], diagnostic["line"])
    if language == "shell":
        return (
            diagnostic["file"],
            f"SC{diagnostic['code']}",
            diagnostic["message"],
            diagnostic["line"],
        )
    return (diagnostic["file"], diagnostic["rule"], diagnostic["message"], diagnostic["line"])


def without_location(message):
    # A tool can include coordinates in the diagnostic prose as well as in
    # its structured location fields. ShellCheck can also name sourced files.
    message = SOURCED_PATH.sub("<path>", message)
    message = QUOTED_PATHS.sub("<path>", message)
    message = FILE_REFERENCES.sub("<path>", message)
    message = COORDINATES.sub("", message)
    return POSITIONS.sub(r"\1 <position>", message)


def scratch_parent(root):
    build = root / ".build"
    if build.is_dir():
        return build
    if os.access(root.parent, os.W_OK):
        return root.parent
    return None


def tracked_directories(root, rev):
    # Ruff resolves first-party packages against directories in the project
    # root, including case-insensitive matches on macOS.
    return [
        POLICY["normalized"](os.fsdecode(path))
        for path in git(root, "ls-tree", "-d", "-r", "--name-only", "-z", rev).split(b"\0")
        if path
    ]


def write_snapshot(work_root, config_name, config_data, directories, blobs):
    (work_root / config_name).write_bytes(config_data)
    for directory in directories:
        (work_root / directory).mkdir(parents=True, exist_ok=True)
    for path, data in blobs.items():
        destination = work_root / path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(data)


def collect_for(root, tools, language, jobs, *, work_root=None, config_path, blobs=None, stop=None):
    if not jobs:
        return 0, Counter(), {}, {}
    selected = {path for path, _, _ in jobs}
    sources = {}
    counts = Counter()
    locations = defaultdict(list)
    grouped = defaultdict(Counter)
    rel_prefix = ""
    if work_root is None:
        work_root = root
    elif work_root.is_relative_to(root):
        rel_prefix = work_root.relative_to(root).as_posix() + "/"
    abs_work = work_root.resolve()

    for finding in diagnostics(work_root, tools, language, jobs, config_path, stop):
        filename, rule, message, line = finding_fields(finding, language)
        path = Path(filename)
        if path.is_absolute():
            if path.is_relative_to(abs_work):
                path = path.relative_to(abs_work)
            elif path.is_relative_to(work_root):
                path = path.relative_to(work_root)
            elif path.is_relative_to(root):
                path = path.relative_to(root)
        posix_path = path.as_posix()
        if rel_prefix and posix_path.startswith(rel_prefix):
            posix_path = posix_path[len(rel_prefix) :]
        path = POLICY["normalized"](posix_path)
        if path not in selected:
            raise ValueError(f"diagnostic from outside selected files: {path}")
        if not rule:
            raise ValueError(f"{path}:{line}: linter could not parse source: {message}")
        if path not in sources:
            data = (
                blobs[path]
                if blobs is not None
                else POLICY["regular_path"](work_root, path).read_bytes()
            )
            sources[path] = data.splitlines()
        lines = sources[path]
        # Count identical findings separately. The key follows the finding
        # through a rename, while the real path and position stay in reports.
        snippet = lines[line - 1].strip() if line and 1 <= line <= len(lines) else b""
        description = without_location(message)
        fingerprint = hashlib.sha256(description.encode() + b"\0" + snippet).hexdigest()
        key = (rule, fingerprint)
        counts[key] += 1
        locations[key].append((path, line, message))
        grouped[path, rule, description][fingerprint] += 1
    return len(jobs), counts, locations, grouped


def collect(selection, tools, language, stop=None):
    jobs = list(selection.select([language]))
    size, counts, locations, _ = collect_for(
        selection.root,
        tools,
        language,
        jobs,
        config_path=selection.config(CONFIG[language]),
        stop=stop,
    )
    return size, counts, locations


def baseline(text, *, legacy=False):
    entries = Counter()
    for number, fields in POLICY["table"](text):
        if len(fields) != (4 if legacy else 3):
            raise ValueError(f"baseline line {number}: invalid number of fields")
        if legacy:
            path, *fields = fields
            POLICY["normalized"](path)
        rule, fingerprint, count = fields
        key = (path, rule, fingerprint) if legacy else (rule, fingerprint)
        if (
            key in entries
            or not re.fullmatch(r"[A-Za-z0-9_-]+", rule)
            or not re.fullmatch(r"[a-f0-9]{64}", fingerprint)
            or not re.fullmatch(r"[1-9][0-9]*", count)
        ):
            raise ValueError(f"baseline line {number}: invalid or duplicate entry")
        entries[key] = int(count)
    return entries


def parse_committed_baseline(data):
    text = data.decode()
    return baseline(text, legacy=LEGACY_COLUMNS in text.splitlines())


def baseline_blob(root, oid):
    return parse_committed_baseline(git(root, "cat-file", "blob", oid))


def by_rule(entries):
    counts = Counter()
    for key, count in entries.items():
        counts[key[-2]] += count
    return counts


def grew(current, previous):
    if previous is None:
        return False
    if not any(len(key) == 3 for key in current) and any(len(key) == 3 for key in previous):
        # One schema migration changes every digest. Cap enrollment at the
        # old committed per-rule totals until the new identities take over.
        return bool(by_rule(current) - by_rule(previous))
    return bool(current - previous)


def ignore_revs(root, rev="HEAD"):
    if not git(root, "ls-tree", "-z", rev, "--", ".git-blame-ignore-revs"):
        return set()
    revs = set()
    for raw in git(root, "show", f"{rev}:.git-blame-ignore-revs").decode().splitlines():
        line = raw.split("#", 1)[0].strip()
        if line and re.fullmatch(r"[0-9a-fA-F]{40,64}", line):
            revs.add(line.lower())
    return revs


def format_python_together(selection, tools, jobs, config, scratch):
    """(each Python job's source, as Ruff formats it, and as it is), by path, or
    None when the files cannot be formatted together. Ruff formats a copy of
    the sources below `scratch` in place, in as few runs as the argument limit
    allows, where `format_one` runs it once for each file on standard input. A
    source that cannot be read, a run that does not end cleanly (a source Ruff
    cannot parse, say) or two paths that one directory entry would hold leave
    each file to `format_one` and its errors."""
    originals = {}
    try:
        for path, _, _ in jobs:
            originals[POLICY["normalized"](path)] = selection.read(path)
    except ValueError:
        return None
    if len({unicodedata.normalize("NFC", path).casefold() for path in originals}) != len(originals):
        return None
    for path, original in originals.items():
        destination = scratch / path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(original)
    command = [tools / "ruff", *FORMAT["RUFF_FORMAT"], "--config", config, "--"]
    try:
        for batch in batches(originals):
            invoke([*command, *("./" + path for path in batch)], scratch)
    except ValueError:
        return None
    return {path: (scratch / path).read_bytes() for path in originals}, originals


def formatter_only_of(after_selection, together):
    """The test of whether a job's source after the change is what the formatter
    makes of its source before it, from `format_python_together`'s results, as
    `format_one` and the test it feeds decide it."""
    formatted, originals = together

    def is_formatter_only(job):
        path = job[0]
        if originals[path].strip() and not formatted[path].strip():
            return False
        return after_selection.read(path) == formatted[path]

    return is_formatter_only


def rekey_transitions(root, tools, language, before_rev, after_rev):
    if language not in FORMAT["LANGUAGES"]:
        return []
    if before_rev == "HEAD":
        before_rev = FORMAT["revision"](root, before_rev)
    if after_rev is None:
        changed = FORMAT["diff_paths"](root, before_rev)
        label = "working tree"
    else:
        changed = FORMAT["diff_paths"](root, before_rev, after_rev)
        label = after_rev
    if not changed:
        return []
    guarded = {CONFIG[language], POLICY["MANIFEST"], POLICY["DIALECTS"]}
    if language in FORMAT["CONFIG"]:
        guarded.add(FORMAT["CONFIG"][language])
    for protected in sorted(guarded):
        if protected in changed:
            raise ValueError(f"{label}: re-key cannot modify {protected}")
    ordered = sorted(changed)
    before_selection = Selection(
        root,
        scope="all",
        tree=before_rev,
        paths=ordered,
    )
    after_selection = Selection(
        root,
        scope="all",
        tree=after_rev,
        paths=ordered,
    )
    before_paths = dict(before_selection.matching_candidates([language]))
    after_paths = {path for path, _ in after_selection.matching_candidates([language])}
    paired = [
        (path, before_paths[path])
        for path in sorted(before_paths.keys() & after_paths & changed)
        if before_selection.tracked[path] == after_selection.tracked[path]
        and (after_rev is not None or (root / path).is_file())
    ]
    before_selection.prefetch(path for path, _ in paired)
    after_selection.prefetch(path for path, _ in paired)
    before_map = {job[0]: job for job in before_selection.jobs(paired)}
    after_map = {job[0]: job for job in after_selection.jobs(paired)}
    candidates = [
        before_map[path]
        for path in sorted(before_map.keys() & after_map.keys())
        if before_map[path] == after_map[path]
    ]
    if not candidates:
        return []
    if language == "swift":
        FORMAT["verify_swift"](root)
    fmt_config_name = FORMAT["CONFIG"].get(language)
    with (
        tempfile.TemporaryDirectory(dir=scratch_parent(root), prefix="check-lint-fmt-")
        if fmt_config_name
        else nullcontext()
    ) as temp_dir:
        if fmt_config_name:
            fmt_config_path = Path(temp_dir) / fmt_config_name
            query = f"{before_rev}:{fmt_config_name}"
            fmt_config_path.write_bytes(git_blobs(root, [query])[query])
            fmt_config = str(fmt_config_path)
        else:
            fmt_config = None

        def is_formatter_only(job):
            try:
                _, _, formatted = FORMAT["format_one"](
                    before_selection,
                    tools,
                    job,
                    (),
                    fmt_config,
                )
            except ValueError:
                return False
            return after_selection.read(job[0]) == formatted

        together = (
            format_python_together(
                before_selection, tools, candidates, fmt_config, Path(temp_dir) / "formatted"
            )
            if language == "python"
            else None
        )
        if together is not None:
            is_formatter_only = formatter_only_of(after_selection, together)
        with ThreadPoolExecutor(max_workers=4) as executor:
            flags = list(executor.map(is_formatter_only, candidates))
    fmt_jobs = [job for job, matched in zip(candidates, flags, strict=True) if matched]
    if not fmt_jobs:
        return []
    config_name = CONFIG[language]
    query = f"{before_rev}:{config_name}"
    config_data = git_blobs(root, [query])[query]
    # Ruff weighs a first-party import by the directories below the project
    # root. No other linter looks at a directory that holds no selected file,
    # so the snapshot of another language leaves them out.
    directories = language == "python"
    before_dirs = tracked_directories(root, before_rev) if directories else []
    after_dirs = None
    if after_rev is not None:
        after_dirs = tracked_directories(root, after_rev) if directories else []
    before_blobs = {job[0]: before_selection.read(job[0]) for job in fmt_jobs}
    formatted_blobs = {job[0]: after_selection.read(job[0]) for job in fmt_jobs}

    def snapshot_groups(directories, blobs):
        with tempfile.TemporaryDirectory(
            dir=scratch_parent(root), prefix="check-lint-"
        ) as temp_dir:
            work_root = Path(temp_dir)
            write_snapshot(work_root, config_name, config_data, directories, blobs)
            return collect_for(
                root,
                tools,
                language,
                fmt_jobs,
                work_root=work_root,
                config_path=work_root / config_name,
                blobs=blobs,
            )[3]

    def working_tree_groups():
        return collect_for(
            root,
            tools,
            language,
            fmt_jobs,
            config_path=after_selection.config(config_name),
        )[3]

    # Each lint run reads its own copy of the sources and waits for its own
    # linter process, so the runs go side by side.
    with ThreadPoolExecutor(max_workers=3) as executor:
        before = executor.submit(snapshot_groups, before_dirs, before_blobs)
        formatted = executor.submit(snapshot_groups, before_dirs, formatted_blobs)
        after = None
        if after_rev is None:
            after = executor.submit(working_tree_groups)
        elif after_dirs != before_dirs:
            after = executor.submit(snapshot_groups, after_dirs, formatted_blobs)
        before_groups = before.result()
        formatted_groups = formatted.result()
        # The protected config and selected blobs are already the child
        # versions. An identical directory layout gives the same lint inputs.
        after_groups = formatted_groups if after is None else after.result()
    transitions = []
    for key in sorted(before_groups.keys() | formatted_groups.keys()):
        path, rule, _ = key
        before_fps = before_groups.get(key, Counter())
        fmt_fps = formatted_groups.get(key, Counter())
        if sum(fmt_fps.values()) > sum(before_fps.values()):
            raise ValueError(
                f"{label}: {path}: {rule} findings increased "
                f"({sum(before_fps.values())} -> {sum(fmt_fps.values())})"
            )
        common = before_fps & fmt_fps
        old_fps = before_fps - common
        new_fps = fmt_fps - common
        if old_fps or new_fps:
            transitions.append(
                (
                    Counter({(rule, fp): count for fp, count in old_fps.items()}),
                    Counter({(rule, fp): count for fp, count in new_fps.items()}),
                )
            )
    for key in sorted(formatted_groups.keys() | after_groups.keys()):
        path, rule, _ = key
        fmt_fps = formatted_groups.get(key, Counter())
        after_fps = after_groups.get(key, Counter())
        if sum(after_fps.values()) > sum(fmt_fps.values()):
            raise ValueError(
                f"{label}: {path}: {rule} findings increased "
                f"({sum(fmt_fps.values())} -> {sum(after_fps.values())})"
            )
        if after_fps - fmt_fps:
            raise ValueError(f"{label}: {path}: {rule} findings changed outside formatted source")
    return transitions


# What the re-key result of a formatting sweep is kept as, below `.build`: it is
# a function of the two commits, of the tools that linted them and of the code
# `code_identity` reads, as this process loaded it, so a sweep that was checked
# once is not linted again by every run.
CACHE_SCHEMA = "1"


def dump_transitions(transitions):
    return [
        [
            [[rule, fingerprint, count] for (rule, fingerprint), count in old.items()],
            [[rule, fingerprint, count] for (rule, fingerprint), count in new.items()],
        ]
        for old, new in transitions
    ]


def load_transitions(data):
    """The transitions `dump_transitions` made, in their order, or None for anything else."""
    if not isinstance(data, list):
        return None
    transitions = []
    for pair in data:
        if not isinstance(pair, list) or len(pair) != 2:
            return None
        counters = []
        for rows in pair:
            counter = Counter()
            if not isinstance(rows, list):
                return None
            for row in rows:
                if (
                    not isinstance(row, list)
                    or len(row) != 3
                    or not isinstance(row[0], str)
                    or not isinstance(row[1], str)
                    or not isinstance(row[2], int)
                    or isinstance(row[2], bool)
                    or row[2] < 1
                    or (row[0], row[1]) in counter
                ):
                    return None
                counter[row[0], row[1]] = row[2]
            counters.append(counter)
        transitions.append(tuple(counters))
    return transitions


def sweep_transitions(root, tools, language, before_rev, after_rev):
    """rekey_transitions of a commit and its parent, from the result an earlier run
    kept when the tools and the code are the ones that made it. Only a result is
    kept (never an error), and only below an existing `.build`. Once a file of the
    checker differs from the one this process loaded, no kept result is read or
    written: the code that runs is not the code on disk."""
    build = root / ".build"
    if not build.is_dir() or not all(
        re.fullmatch(r"[0-9a-f]{40,64}", rev) for rev in (before_rev, after_rev)
    ):
        return rekey_transitions(root, tools, language, before_rev, after_rev)
    try:
        current = code_identity()
        digest = hashlib.sha256()
        for part in (
            CACHE_SCHEMA,
            language,
            before_rev,
            after_rev,
            (tools.parent / "receipt.env").read_bytes().decode(),
            FORMAT["SWIFT_VERSION"].decode(),
            CODE_AT_START,
        ):
            digest.update(part.encode() + b"\0")
        key = digest.hexdigest()
        entry = build / "style-cache" / f"rekey-{language}-{after_rev[:16]}.json"
    except (OSError, UnicodeError):
        return rekey_transitions(root, tools, language, before_rev, after_rev)
    if current != CODE_AT_START:
        return rekey_transitions(root, tools, language, before_rev, after_rev)
    try:
        kept = json.loads(entry.read_bytes())
        transitions = load_transitions(kept["transitions"]) if kept["key"] == key else None
    except (OSError, ValueError, KeyError, TypeError):
        transitions = None
    if transitions is not None:
        if language == "swift":
            FORMAT["verify_swift"](root)
        return transitions
    transitions = rekey_transitions(root, tools, language, before_rev, after_rev)
    try:
        if code_identity() != CODE_AT_START:
            return transitions
        entry.parent.mkdir(exist_ok=True)
        scratch = entry.with_name(f"{entry.name}.{os.getpid()}.tmp")
        scratch.write_text(json.dumps({"key": key, "transitions": dump_transitions(transitions)}))
        os.replace(scratch, entry)
    except OSError:
        pass
    return transitions


def verify_history_complete(root, filename):
    shallow, graft_path = (
        git(root, "rev-parse", "--is-shallow-repository", "--git-path", "info/grafts")
        .rstrip(b"\n")
        .split(b"\n", 1)
    )
    if shallow == b"true":
        raise ValueError(f"{filename}: shallow repository lacks full baseline ancestry")
    graft_candidates = [os.fsdecode(graft_path)]
    env_graft = os.environ.get("GIT_GRAFT_FILE")
    if env_graft:
        graft_candidates.append(env_graft)
    for candidate in graft_candidates:
        graft_path = Path(candidate) if Path(candidate).is_absolute() else root / candidate
        if graft_path.is_file() and any(
            line.strip() and not line.lstrip().startswith("#")
            for line in graft_path.read_text(errors="replace").splitlines()
        ):
            raise ValueError(f"{filename}: graft file obscures baseline ancestry")
    replace_base = os.environ.get("GIT_REPLACE_REF_BASE", "refs/replace/")
    if git(root, "for-each-ref", replace_base).strip():
        raise ValueError(f"{filename}: replace refs obscure baseline ancestry")


def baseline_commits(root, filename):
    raw = git(
        root,
        "--no-replace-objects",
        "log",
        "--full-history",
        "-m",
        "--format=__COMMIT__%n%H %P%n",
        "--raw",
        "--no-abbrev",
        "--no-renames",
        "-z",
        "HEAD",
        "--",
        filename,
    )
    commits = {}
    for chunk in raw.split(b"__COMMIT__\n")[1:]:
        header, _, rest = chunk.partition(b"\n")
        if not rest.strip(b"\0\n"):
            continue
        fields = header.decode().split()
        commit = fields[0]
        if commit not in commits:
            commits[commit] = tuple(fields[1:])
    return list(commits.items())


def commit_parents(root, rev):
    fields = (
        git(root, "--no-replace-objects", "rev-list", "--parents", "-n", "1", rev).decode().split()
    )
    return tuple(fields[1:])


def topo_sweeps_between(root, parent, commit, ignored):
    if not ignored:
        return []
    revs = (
        git(
            root,
            "--no-replace-objects",
            "rev-list",
            "--reverse",
            "--topo-order",
            f"{parent}..{commit}",
        )
        .decode()
        .splitlines()
    )
    return [rev for rev in revs if rev in ignored]


def apply_transitions(base, transitions, target):
    allowed = base.copy()
    for old_fps, new_fps in transitions:
        if old_fps <= allowed:
            allowed -= old_fps
            allowed += new_fps
        else:
            available = 0
            for key, count in old_fps.items():
                take = min(allowed[key], count)
                if take:
                    allowed[key] -= take
                    available += take
            for key, count in new_fps.items():
                give = min(available, target[key], count)
                if give:
                    allowed[key] += give
                    available -= give
    return +allowed


def committed_baseline_oid(root, rev, filename):
    entry = git(root, "ls-tree", "-z", rev, "--", filename)
    if not entry:
        return None
    return entry.split(b"\t", 1)[0].split()[2].decode()


# Below this many revisions the batch reads cost more processes than they save.
BASELINE_BATCH_MINIMUM = 4


def committed_baseline_oids(root, revisions, filename):
    """committed_baseline_oid of each revision. The history of a baseline runs to
    dozens of revisions, so their entries are read as the baseline directory's
    tree objects through one `git cat-file --batch`, not by one `git ls-tree`
    each. A revision whose directory is not a readable tree is read by
    `git ls-tree` as before, so an entry that names a missing object is still
    told from a revision that has no entry."""
    revisions = list(dict.fromkeys(revisions))
    if len(revisions) < BASELINE_BATCH_MINIMUM:
        return {rev: committed_baseline_oid(root, rev, filename) for rev in revisions}
    directory, _, name = filename.rpartition("/")
    queries = [f"{rev}:{directory}" if directory else f"{rev}^{{tree}}" for rev in revisions]
    if any("\n" in query for query in queries):
        raise ValueError("invalid revision in baseline query")
    raw = git_batch(root, queries)
    oids = {}
    offset = 0
    target = os.fsencode(name)
    for rev, query in zip(revisions, queries, strict=True):
        newline = raw.find(b"\n", offset)
        if newline < 0:
            raise ValueError(f"truncated git cat-file response for {query}")
        header = raw[offset:newline].split()
        offset = newline + 1
        if len(header) != 3 or header[1] != b"tree":
            oids[rev] = committed_baseline_oid(root, rev, filename)
            continue
        end = offset + int(header[2])
        entries = raw[offset:end]
        offset = end + 1
        width = len(header[0]) // 2
        position = 0
        found = None
        while position < len(entries):
            space = entries.index(b" ", position)
            nul = entries.index(b"\0", space)
            if entries[space + 1 : nul] == target:
                found = entries[nul + 1 : nul + 1 + width].hex()
                break
            position = nul + 1 + width
        oids[rev] = found
    return oids


def verify_shrinkage(
    root, tools, language, filename, allowances, merge_cap=None, extra_ignored=None
):
    verify_history_complete(root, filename)
    history = baseline_commits(root, filename)
    head = FORMAT["revision"](root, "HEAD")
    revisions = [head, *(rev for commit, parents in history for rev in (commit, *parents))]
    # A tree entry can name a missing object. Only an absent entry means
    # this revision predates enrollment.
    oids = committed_baseline_oids(root, revisions, filename)
    tracked_oid = oids[head]
    if tracked_oid is None:
        if history:
            raise ValueError(f"{filename}: committed baseline was deleted")
        return
    if not history:
        raise ValueError(f"{filename}: committed baseline history is unavailable")
    blobs = git_blobs(root, (oid for oid in oids.values() if oid is not None))
    parsed = {oid: parse_committed_baseline(data) for oid, data in blobs.items()}
    tracked = parsed[tracked_oid]
    cap = tracked if merge_cap is None else merge_cap
    if grew(allowances, cap):
        raise ValueError(f"{filename}: working baseline grew relative to HEAD")
    ignored = ignore_revs(root) | (extra_ignored or set())
    rekey_cache = {}
    for commit, parents in history:
        current = parsed.get(oids[commit])
        if not parents and current:
            raise ValueError(f"{filename}: root commit {commit[:12]} lacks parent baseline history")
        for parent in parents:
            previous = parsed.get(oids[parent])
            if previous is None:
                continue
            if current is None:
                raise ValueError(f"{filename}: committed baseline was deleted")
            if current == previous or not grew(current, previous):
                continue
            sweeps = topo_sweeps_between(root, parent, commit, ignored)
            if not sweeps or any(len(key) == 3 for key in previous):
                raise ValueError(
                    f"{filename}: committed baseline grew relative to an earlier version"
                )
            allowed = previous.copy()
            for sweep in sweeps:
                if sweep not in rekey_cache:
                    sweep_parents = commit_parents(root, sweep)
                    if len(sweep_parents) != 1:
                        raise ValueError(f"{sweep}: re-key sweep must have one parent")
                    rekey_cache[sweep] = sweep_transitions(
                        root,
                        tools,
                        language,
                        sweep_parents[0],
                        sweep,
                    )
                allowed = apply_transitions(allowed, rekey_cache[sweep], current)
            if grew(current, allowed):
                raise ValueError(
                    f"{filename}: committed baseline grew relative to an earlier version"
                )


def merge_allowances(root, tools, language, filename):
    # Both sides must still allow a finding. Project across any listed sweeps
    # since the merge base so a formatting sweep can merge with a lint fix.
    ours = baseline(git(root, "show", f":2:{filename}").decode())
    theirs = baseline(git(root, "show", f":3:{filename}").decode())
    merge_head = subprocess.run(
        ["/usr/bin/git", "rev-parse", "--verify", "--quiet", "MERGE_HEAD^{commit}"],
        cwd=root,
        capture_output=True,
        text=True,
        timeout=10,
    )
    if merge_head.returncode == 0:
        other = merge_head.stdout.strip()
        head = git(root, "rev-parse", "HEAD").decode().strip()
        base = git(root, "merge-base", head, other).decode().strip()
        for source_rev, target_map, peer_map in (
            (head, theirs, ours),
            (other, ours, theirs),
        ):
            ignored = ignore_revs(root, source_rev)
            for sweep in topo_sweeps_between(root, base, source_rev, ignored):
                sweep_parents = commit_parents(root, sweep)
                if len(sweep_parents) != 1:
                    raise ValueError(f"{sweep}: re-key sweep must have one parent")
                transitions = sweep_transitions(
                    root,
                    tools,
                    language,
                    sweep_parents[0],
                    sweep,
                )
                projected = apply_transitions(target_map, transitions, peer_map)
                if target_map is theirs:
                    theirs = projected
                else:
                    ours = projected
    return ours & theirs, ours


def render(entries):
    return HEADER + "".join(
        "\t".join((*key, str(count))) + "\n" for key, count in sorted(entries.items())
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--language", required=True, choices=CONFIG)
    parser.add_argument("--tools-prefix")
    output = parser.add_mutually_exclusive_group()
    output.add_argument(
        "--initialize",
        action="store_true",
        help="print initial baseline to stdout when the baseline is absent",
    )
    output.add_argument(
        "--refresh", action="store_true", help="atomically remove stale allowances in place"
    )
    output.add_argument(
        "--rekey",
        action="store_true",
        help="atomically re-key allowances changed only by formatting",
    )
    parser.add_argument(
        "--pending-sweep",
        action="append",
        default=[],
        help="with --rekey, treat an earlier sweep commit as pending ignore",
    )
    args = parser.parse_args()
    if args.pending_sweep and not args.rekey:
        parser.error("--pending-sweep requires --rekey")
    root = Path(os.fsdecode(git(Path.cwd(), "rev-parse", "--show-toplevel").rstrip(b"\n")))
    filename = BASELINES[args.language]
    tools = FORMAT["verify_tools"](root, args.tools_prefix)
    selection = Selection(root, ignore_unmerged=BASELINES.values())
    refresh_args = ["python3", "scripts/check-lint.py", "--language", args.language, "--refresh"]
    if args.tools_prefix:
        refresh_args.extend(("--tools-prefix", args.tools_prefix))
    refresh = shlex.join(refresh_args)
    original = None
    merging = False
    rekey_count = 0
    dropped_count = 0
    if args.initialize:
        verify_history_complete(root, filename)
        if (
            (root / filename).exists()
            or (root / filename).is_symlink()
            or baseline_commits(root, filename)
        ):
            raise ValueError(f"{filename}: baseline already exists")
        allowances = Counter()
        size, current, locations = collect(selection, tools, args.language)
    else:
        original = POLICY["regular_path"](root, filename).read_bytes()
        merging = filename in selection.unmerged
        allowances, merge_cap = (
            merge_allowances(root, tools, args.language, filename) if merging else (None, None)
        )
        if merging and not args.refresh:
            raise ValueError(f"{filename}: baseline merge conflict. Refresh with: {refresh}")
        if not merging:
            allowances = baseline(original.decode())
        pending = {FORMAT["revision"](root, rev).lower() for rev in args.pending_sweep}
        # The tree is linted beside the check of the baseline's history: after a
        # formatting sweep each takes seconds of a linter. The history stays in
        # this thread, so that its error is reported before one of the tree's
        # lint and an interrupt ends it. Nothing is printed or written for a
        # baseline whose history does not hold, the tree selection's warnings
        # among it.
        warnings = []
        selection.warn = warnings.append
        stop = threading.Event()
        with ThreadPoolExecutor(max_workers=1) as executor:
            tree = executor.submit(collect, selection, tools, args.language, stop)
            try:
                verify_shrinkage(
                    root,
                    tools,
                    args.language,
                    filename,
                    allowances,
                    merge_cap,
                    extra_ignored=pending,
                )
                if args.rekey:
                    if args.language not in FORMAT["LANGUAGES"]:
                        raise ValueError(f"{args.language}: re-key requires a pinned formatter")
                    head_entry = git(root, "ls-tree", "-z", "HEAD", "--", filename)
                    if not head_entry:
                        raise ValueError(f"{filename}: re-key requires a committed baseline")
                    tracked = baseline_blob(root, head_entry.split(b"\t", 1)[0].split()[2].decode())
                    if allowances != tracked:
                        raise ValueError(f"{filename}: working baseline differs from HEAD")
                    transitions = rekey_transitions(root, tools, args.language, "HEAD", None)
                    allowances = apply_transitions(tracked, transitions, Counter())
                    rekey_count = sum(sum(new_fps.values()) for _, new_fps in transitions)
                    dropped_count = sum(
                        sum(old_fps.values()) - sum(new_fps.values())
                        for old_fps, new_fps in transitions
                    )
                try:
                    size, current, locations = tree.result()
                finally:
                    for warning in warnings:
                        print(warning, file=sys.stderr)
            except BaseException:
                stop.set()
                raise
    new = current - allowances
    stale = allowances - current
    if args.initialize:
        print(render(current), end="")
        return 0
    if args.rekey and not new and not stale:
        updated = render(allowances).encode()
        if updated != original:
            FORMAT["replace_source"](root, filename, original, updated)
        suffix = f", dropped {dropped_count}" if dropped_count else ""
        print(f"{filename}: re-keyed {rekey_count} allowances{suffix}")
        return 0
    if args.refresh and not new:
        updated = render(current).encode()
        if updated != original:
            FORMAT["replace_source"](root, filename, original, updated)
        print(
            f"{filename}: refreshed {sum(stale.values())} stale allowances"
            + (" and resolved baseline contents" if merging else "")
        )
        return 0
    for (rule, fingerprint), count in sorted(new.items()):
        occurrences = sorted(locations[rule, fingerprint])
        if count < len(occurrences):
            print(f"{rule}: {count} additional findings among these identical occurrences")
        for path, line, message in occurrences:
            print(f"{path}:{line}: {rule}: {message}")
    for (rule, fingerprint), count in sorted(stale.items()):
        print(f"{filename}: stale baseline for {rule} ({fingerprint}, {count})")
    if stale and not new:
        print(f"Refresh with: {refresh}")
    print(
        f"{args.language}: checked {size} files, {sum(current.values())} findings, "
        f"{sum(new.values())} new, {sum(stale.values())} stale"
    )
    return int(bool(new or stale))


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, KeyError, TypeError, subprocess.TimeoutExpired) as error:
        sys.exit(f"check-lint: {error}")
