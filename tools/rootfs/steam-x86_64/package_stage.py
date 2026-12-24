#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Fetch the inputs of the image's own packages and build them.

`fetch` is called by `prepare-inputs.py --packages` alone, the one network stage: it takes each recipe of
`metadata/rebuilt-packages.tsv` at its pinned commit, installs the build-only root the recipes need (Arch's
`base-devel` and what they name, from the pinned lists, with every signature checked) and lets makepkg
fetch and verify the sources in it. `build` (`build-packages.sh`) has no network: it builds each row in that
root and writes `results/BASE.json` per row and, once every row has one, `receipt.json`. A row that cannot be
built takes Arch's signed package and the receipt says why; a recipe that is not the pinned one stops the
stage. Nothing of that root or of these recipes is part of the image.
"""

from __future__ import annotations

import argparse
import configparser
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

__import__("sys").dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import arch_repo  # noqa: E402
import package_files  # noqa: E402
import rebuilt_packages as own  # noqa: E402
import steam_inputs as lockfile  # noqa: E402

RECIPE_URL = "https://gitlab.archlinux.org/archlinux/packaging/packages/{}.git"
# The inputs of this stage, below the prepared inputs.
DIRECTORY = "own-packages"
BUILD_USER = 1500
PACKAGER = "Deckarium image build"
CHECK_FAILED = "==> ERROR: A failure occurred in check()."
# The most parallel parts one LTO link compiles.
LINK_JOBS = 4
# What the wraps of all rows may hold together, and the shape of one that is pinned.
WRAP_LIMIT = 40 * 1024 * 1024
WRAP_URL = re.compile(r"^https://[A-Za-z0-9][A-Za-z0-9./_-]*$")
RULES = 2  # raised when the way a package is built changes, so that nothing built before is reused

# Run inside new mount, PID and (unless the sources are fetched) network namespaces:
# ROOT NETWORK COMMAND VIEW. With a VIEW, /usr is seen through its whiteouts (Chroot.view).
ENTER = r"""
set -e
root=$1 network=$2 command=$3 view=$4
if [ -n "$view" ]; then
	mount -t overlay overlay -o "lowerdir=$root/usr,upperdir=$view/upper,workdir=$view/work" "$root/usr"
fi
mount --rbind /dev "$root/dev"
mount --make-rslave "$root/dev"
mount -t tmpfs -o mode=1777,nosuid,nodev tmpfs "$root/dev/shm"
mount -t sysfs -o ro,nosuid,nodev,noexec sysfs "$root/sys"
mount -t tmpfs -o mode=1777,nosuid,nodev tmpfs "$root/tmp"
if [ "$network" = yes ]; then
	touch "$root/etc/resolv.conf"
	mount --bind "$(readlink -f /etc/resolv.conf)" "$root/etc/resolv.conf"
else
	ip link set lo up
fi
exec chroot "$root" /usr/bin/setpriv --reuid=1500 --regid=1500 --clear-groups /usr/bin/env -i HOME=/build/home \
	PATH=/usr/local/bin:/usr/bin:/usr/bin/site_perl:/usr/bin/vendor_perl:/usr/bin/core_perl LANG=C.UTF-8 \
	TERM=dumb /usr/bin/bash -c "$command"
"""


# Run by root: LOWER UPPER, the names to hide below LOWER on stdin; each gets an overlayfs whiteout in UPPER.
WHITEOUTS = r"""
import os, stat, sys
lower, upper = sys.argv[1], sys.argv[2]
for line in sys.stdin:
    name = line.rstrip(chr(10))
    parts = name.split("/")
    for depth in range(1, len(parts)):
        directory = "/".join(parts[:depth])
        if not os.path.isdir(os.path.join(upper, directory)):
            os.mkdir(os.path.join(upper, directory))
            os.chmod(os.path.join(upper, directory), stat.S_IMODE(os.stat(os.path.join(lower, directory)).st_mode))
    if os.path.lexists(os.path.join(lower, name)):
        os.mknod(os.path.join(upper, name), 0o600 | stat.S_IFCHR, os.makedev(0, 0))
"""


def visible_names(recipe: own.Recipe, selection: list, built_with: set[str]) -> list[str]:
    """What the root holds for `recipe`: what Arch's build had installed (`built_with`, which includes the
    multilib tools no recipe names), and base-devel, what the recipe names and all those need."""
    chosen = {item.package.name: item.package for item in selection}
    names = ["base-devel"]
    for text in recipe.needs:
        dependency = arch_repo.parse_dependency(text)
        if dependency.name in chosen:
            names.append(dependency.name)
        else:
            names += [n for n, p in chosen.items() if arch_repo.satisfies(p, dependency)]
    return sorted(arch_repo.closure(selection, names) | (built_with & chosen.keys()))


def hidden_files(root: Path, visible: set[str]) -> list[str]:
    """What is below usr/ in `root` for packages outside `visible` alone: their files, and whole the
    directories no visible package has (Python imports an empty one as a package). Relative to usr/, none
    below another."""
    seen, hidden = set(), set()
    for entry in sorted((root / "var/lib/pacman/local").iterdir()):
        if not entry.is_dir():
            continue
        name = (
            (entry / "desc").read_text(encoding="utf-8").split("%NAME%\n", 1)[1].split("\n", 1)[0]
        )
        listing = (entry / "files").read_text(encoding="utf-8", errors="surrogateescape")
        section = listing.partition("%FILES%\n")[2].partition("\n\n")[0]
        (seen if name in visible else hidden).update(
            line.removeprefix("usr/").rstrip("/")
            for line in section.splitlines()
            if line.startswith("usr/") and line != "usr/"
        )
    only = hidden - seen
    return sorted(name for name in only if name.rpartition("/")[0] not in only)


def read_wrap(path: Path, base: str) -> tuple[str, str]:
    """(url, revision) of a meson wrap that names one commit; anything else stops the stage."""
    wrap = configparser.ConfigParser(interpolation=None)
    wrap.read_string(path.read_text(encoding="utf-8"))
    url = wrap.get("wrap-git", "url", fallback="")
    revision = wrap.get("wrap-git", "revision", fallback="")
    if WRAP_URL.fullmatch(url) is None or own.COMMIT.fullmatch(revision) is None:
        raise own.RebuiltError(f"{base}: {path.name} does not name one commit of a git repository")
    return url, revision


def tree_size(path: Path) -> int:
    return sum(item.stat().st_size for item in path.rglob("*") if item.is_file())


def policy(root_policy: str, packages: list[str]) -> str:
    """What the build-only root is made from: the lock's policy and the package files it installs."""
    return lockfile.sha256_bytes("\n".join([root_policy, *packages]).encode())


def sudo(*command: str) -> None:
    subprocess.run(["sudo", "-n", *command], check=True)


class Chroot:
    """The build-only root, extracted into `work`."""

    def __init__(self, archive: Path, digest: str, work: Path):
        self.path = work / "packages-root"
        marker = work / ".packages-root"
        if not marker.is_file() or marker.read_text() != digest:
            if lockfile.sha256_file(archive) != digest:
                raise own.RebuiltError("the build root is not the one that was prepared")
            sudo("rm", "-rf", "--", str(self.path), str(marker))
            self.path.mkdir(parents=True)
            sudo(
                "tar",
                "--zstd",
                "--xattrs",
                "--xattrs-include=*",
                "--numeric-owner",
                "-xf",
                str(archive),
                "-C",
                str(self.path),
            )
            self.add_user()
            marker.write_text(digest)

    def add_user(self) -> None:
        for name, line in (
            ("passwd", f"deckbuild:x:{BUILD_USER}:{BUILD_USER}::/build/home:/usr/bin/bash"),
            ("group", f"deckbuild:x:{BUILD_USER}:"),
        ):
            subprocess.run(
                ["sudo", "-n", "tee", "-a", str(self.path / "etc" / name)],
                input=line + "\n",
                text=True,
                check=True,
                stdout=subprocess.DEVNULL,
            )
        self.directories(
            "build",
            "build/home",
            "build/work",
            "build/recipes",
            "build/sources",
            "build/out",
            "build/logs",
        )

    def directories(self, *names: str) -> None:
        for name in names:
            sudo(
                "install", "-d", "-o", str(BUILD_USER), "-g", str(BUILD_USER), str(self.path / name)
            )

    def put(self, source: Path, name: str) -> Path:
        """A fresh copy of a directory of the host below the root, owned by the build user."""
        target = self.path / name
        sudo("rm", "-rf", "--", str(target))
        sudo("cp", "-a", "--", str(source), str(target))
        sudo("chown", "-R", f"{BUILD_USER}:{BUILD_USER}", str(target))
        return target

    def write(self, name: str, text: str, *, append: bool = False) -> None:
        subprocess.run(
            ["sudo", "-n", "tee", *(["-a"] if append else []), str(self.path / name)],
            input=text,
            text=True,
            check=True,
            stdout=subprocess.DEVNULL,
        )

    def view(self, visible: set[str]) -> Path:
        """A fresh view of /usr without the files of any package outside `visible`, for run()."""
        view = self.path.parent / "view"
        sudo("rm", "-rf", "--", str(view))
        sudo("install", "-d", str(view), str(view / "upper"), str(view / "work"))
        subprocess.run(
            [
                "sudo",
                "-n",
                "python3",
                "-I",
                "-B",
                "-c",
                WHITEOUTS,
                str(self.path / "usr"),
                str(view / "upper"),
            ],
            input="".join(f"{name}\n" for name in hidden_files(self.path, visible)),
            text=True,
            errors="surrogateescape",
            check=True,
        )
        return view

    def run(
        self,
        command: str,
        *,
        network: bool = False,
        log: Path | None = None,
        timeout: int = 3600,
        view: Path | None = None,
    ) -> tuple[int, str]:
        """`command` in the root as the build user: (status, output). A command past `timeout` is stopped."""
        namespaces = [
            "--mount",
            "--pid",
            "--fork",
            "--kill-child",
            f"--mount-proc={self.path}/proc",
        ]
        if not network:
            namespaces.append("--net")
        argv = [
            "sudo",
            "-n",
            "timeout",
            "--signal=KILL",
            str(timeout),
            "unshare",
            *namespaces,
            "--",
            "sh",
            "-c",
            ENTER,
            "sh",
            str(self.path),
            "yes" if network else "no",
            command,
            str(view or ""),
        ]
        if log is None:
            done = subprocess.run(
                argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False
            )
            return done.returncode, done.stdout.decode("utf-8", "replace")
        with log.open("wb") as stream:
            status = subprocess.run(
                argv, stdout=stream, stderr=subprocess.STDOUT, check=False
            ).returncode
        return status, log.read_text(encoding="utf-8", errors="replace")[-20000:]

    def arch_flags(self) -> tuple[str, str]:
        status, output = self.run(
            "source /etc/makepkg.conf; for f in /etc/makepkg.conf.d/*.conf; do "
            'source "$f"; done; printf "%s\\n" "${CFLAGS//$\'\\n\'/ }" '
            "\"${CXXFLAGS//$'\\n'/ }\""
        )
        lines = output.strip().splitlines()
        if status != 0 or len(lines) != 2:
            raise own.RebuiltError(f"Arch's makepkg.conf could not be read: {output[-500:]}")
        return lines[0], lines[1]


def makepkg_conf(cflags: str, cxxflags: str, jobs: int) -> str:
    """Arch's makepkg.conf with our flags; its hardening, LTO and check settings stay."""
    return f"""source /etc/makepkg.conf
for f in /etc/makepkg.conf.d/*.conf; do source "$f"; done
CFLAGS='{cflags}'
CXXFLAGS='{cxxflags}'
OPTIONS=("${{OPTIONS[@]/#debug/!debug}}")
MAKEFLAGS=-j{jobs}
NINJAFLAGS=-j{jobs}
# Arch's -flto=auto takes every CPU for each link, however many links run.
LTOFLAGS=-flto={min(jobs, LINK_JOBS)}
PACKAGER='{PACKAGER}'
PKGDEST=/build/out
SRCDEST=/build/sources/current
BUILDDIR=/build/work
SRCPKGDEST=/build/out
LOGDEST=/build/logs
"""


@dataclass
class Attempt:
    """One run of makepkg: whether it made packages, which function failed, and the package files."""

    ok: bool
    failed_in: str = ""
    files: list[Path] = field(default_factory=list)
    detail: str = ""


class MakepkgBuilder:
    """Runs makepkg for one row in the root."""

    def __init__(
        self,
        chroot: Chroot,
        inputs: Path,
        output: Path,
        flags: dict[str, tuple[str, str]],
        jobs: int,
        timeout: int,
        record: dict,
    ):
        self.chroot, self.inputs, self.output, self.flags = chroot, inputs, output, flags
        self.jobs, self.timeout, self.record = jobs, timeout, record

    def __call__(self, row: own.Row, attempt: int) -> Attempt:
        chroot, base = self.chroot, row.base
        source = self.inputs / DIRECTORY
        chroot.write("build/makepkg.conf", makepkg_conf(*self.flags[row.setting], self.jobs))
        sudo("rm", "-rf", "--", str(chroot.path / "build/out"), str(chroot.path / "build/work"))
        chroot.directories("build/out", "build/work")
        recipe = chroot.put(source / "recipes" / base, f"build/recipes/{base}")
        sudo("rm", "-rf", "--", str(recipe / ".git"))
        chroot.put(source / "sources" / base, "build/sources/current")
        sudo("sed", "-i", r"s/^pkgrel=\(.*\)$/pkgrel=\1.1/", str(recipe / "PKGBUILD"))
        if row.offline.startswith("meson:"):
            option = row.offline.removeprefix("meson:")
            chroot.write(
                f"build/recipes/{base}/PKGBUILD",
                f'arch-meson() {{ command arch-meson "$@" -D {option}; }}\n',
                append=True,
            )
        mirrors = ""
        if row.wraps:
            settings = []
            for index, name in enumerate(row.wraps):
                url = self.record["wraps"][base][name]["url"]
                mirror = f"url.file:///build/sources/current/wrap-{name}.git.insteadOf"
                settings.append(f"GIT_CONFIG_KEY_{index}={mirror} GIT_CONFIG_VALUE_{index}={url}")
            mirrors = f"export GIT_CONFIG_COUNT={len(settings)} {' '.join(settings)} && "
        log = self.output / "logs" / (f"{base}.log" if attempt == 1 else f"{base}.second.log")
        status, text = chroot.run(
            f"{mirrors}cd /build/recipes/{base} && makepkg --config /build/makepkg.conf --holdver --noconfirm --force "
            "--cleanbuild --clean --skippgpcheck --log",
            log=log,
            timeout=self.timeout,
            view=chroot.view(set(self.record["visible"][base])),
        )
        if status != 0:
            where = "check" if CHECK_FAILED in text else "build"
            return Attempt(False, where, detail=f"status {status}")
        return Attempt(True, files=sorted((chroot.path / "build/out").glob("*.pkg.tar.zst")))


def check_recipe(row: own.Row, directory: Path) -> own.Recipe:
    """The recipe checkout is the pinned commit, unchanged, with the pinned PKGBUILD. Anything else stops."""
    environment = {**os.environ, "GIT_NO_LAZY_FETCH": "1"}
    head = subprocess.run(
        ["git", "-C", str(directory), "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
        env=environment,
        check=True,
    ).stdout.strip()
    changed = subprocess.run(
        ["git", "-C", str(directory), "status", "--porcelain"],
        capture_output=True,
        text=True,
        env=environment,
        check=True,
    ).stdout.strip()
    if head != row.commit or changed:
        raise own.RebuiltError(f"{row.base}: the recipe is not the pinned commit, unchanged")
    if lockfile.sha256_file(directory / "PKGBUILD") != row.pkgbuild:
        raise own.RebuiltError(f"{row.base}: the PKGBUILD digest changed")
    recipe = own.read_srcinfo((directory / ".SRCINFO").read_text(encoding="utf-8"))
    if recipe.base != row.base:
        raise own.RebuiltError(f"{row.base}: the recipe is of {recipe.base}")
    return recipe


def before_build(
    row: own.Row, recipe: own.Recipe, installed: dict, archives: Path
) -> tuple[str, str] | None:
    """(reason, detail) when Arch's package is taken without a build."""
    versions = sorted({package.version for package in installed.values()})
    if versions != [recipe.version]:
        return "version", f"recipe {recipe.version}, pinned {' '.join(versions)}"
    try:
        own.rebuilt_version(recipe.version)
    except own.RebuiltError as error:
        return "pkgrel", str(error)
    archive = archives / next(iter(installed.values())).filename
    found = own.buildinfo_digest(archive)
    if found != row.pkgbuild:
        return "recipe", f"{archive.name} names {found}"
    return None


def entry_for(row: own.Row, outcome: str, **more) -> dict:
    return {
        "base": row.base,
        "commit": row.commit,
        "pkgbuild": row.pkgbuild,
        "setting": row.setting,
        "outcome": outcome,
        "fallback": None,
        "detail": "",
        "attempts": 0,
        "files": {},
        **({"offline": row.offline, "reason": row.reason} if row.offline != "-" else {}),
        **more,
    }


def arch_entry(row: own.Row, reason: str, detail: str, attempts: int = 0) -> dict:
    return entry_for(row, "arch", fallback=reason, detail=detail, attempts=attempts)


def build_row(
    row: own.Row, recipe: own.Recipe, installed: dict, archives: Path, output: Path, builder
) -> dict:
    """Build one row with `builder`, a failed check once more, and keep the packages the image installs."""
    early = before_build(row, recipe, installed, archives)
    if early is not None:
        return arch_entry(row, *early)
    attempts = 1
    made = builder(row, 1)
    if not made.ok and made.failed_in == "check":
        attempts = 2
        made = builder(row, 2)
    if not made.ok:
        return arch_entry(
            row, "check" if made.failed_in == "check" else "build", made.detail, attempts
        )
    version = own.rebuilt_version(recipe.version)
    built = {}
    for path in made.files:
        name, found = own.package_identity(path)
        if name in installed and found != version:
            raise own.RebuiltError(f"{row.base}: {path.name} is {found}, not {version}")
        built[name] = path
    missing = sorted(set(installed) - set(built))
    if missing:
        return arch_entry(row, "contents", f"not made: {' '.join(missing)}", attempts)
    for name, package in sorted(installed.items()):
        problems = own.compare_shapes(
            own.shape(built[name]), own.shape(archives / package.filename)
        )
        if problems:
            return arch_entry(row, "contents", f"{name}: " + "; ".join(problems[:6]), attempts)
    files = {}
    (output / "packages").mkdir(parents=True, exist_ok=True)
    for name in sorted(installed):
        target = output / "packages" / built[name].name
        shutil.copyfile(built[name], target)
        files[name] = {
            "file": target.name,
            "sha256": lockfile.sha256_file(target),
            "version": version,
        }
    return entry_for(row, "built", attempts=attempts, files=files)


def result_key(
    row: own.Row, installed: dict, root_digest: str, flags: tuple[str, str], visible: list[str]
) -> str:
    parts = [
        str(RULES),
        *vars(row).values(),
        *(f"{n}={p.version}" for n, p in sorted(installed.items())),
        root_digest,
        *flags,
        *visible,
    ]
    return hashlib.sha256("\n".join(parts).encode()).hexdigest()


def usable(entry: dict, key: str, output: Path) -> bool:
    return entry.get("key") == key and all(
        (output / "packages" / record["file"]).is_file()
        and lockfile.sha256_file(output / "packages" / record["file"]) == record["sha256"]
        for record in entry["files"].values()
    )


def inputs_record(inputs: Path) -> dict:
    path = inputs / DIRECTORY / "inputs.json"
    if not path.is_file():
        raise own.RebuiltError(
            "the package inputs are not prepared: run prepare-inputs.py --packages"
        )
    return json.loads(path.read_text(encoding="utf-8"))


def build(
    inputs: Path, work: Path, output: Path, *, only: list[str], budget: int, timeout: int, jobs: int
) -> int:
    rows = own.read_table()
    record = inputs_record(inputs)
    if record["table_sha256"] != own.table_digest():
        raise own.RebuiltError("the package inputs are of another table: prepare them again")
    names, repository = own.image_packages(inputs)
    by_base = own.installed_by_base(names, repository.packages)
    own.require_in_image(rows, by_base)
    unknown = sorted(set(only) - {row.base for row in rows})
    if unknown:
        raise own.RebuiltError(f"the table has no row {', '.join(unknown)}")
    work.mkdir(parents=True, exist_ok=True)
    (output / "results").mkdir(parents=True, exist_ok=True)
    (output / "logs").mkdir(exist_ok=True)
    chroot = Chroot(inputs / DIRECTORY / "packages-root.tar.zst", record["root_sha256"], work)
    arch_c, arch_cxx = chroot.arch_flags()
    flags = {
        setting: (own.flags(arch_c, setting), own.flags(arch_cxx, setting))
        for setting in own.SETTINGS
    }
    builder = MakepkgBuilder(chroot, inputs, output, flags, jobs, timeout, record)
    started = time.monotonic()
    for row in rows:
        if only and row.base not in only:
            continue
        key = result_key(
            row,
            by_base[row.base],
            record["root_sha256"],
            flags[row.setting],
            record["visible"][row.base],
        )
        result = output / "results" / f"{row.base}.json"
        if result.is_file() and usable(json.loads(result.read_text()), key, output):
            continue
        if budget and time.monotonic() - started > budget:
            print(f"package stage: time budget reached before {row.base}", flush=True)
            break
        began = time.monotonic()
        recipe = check_recipe(row, inputs / DIRECTORY / "recipes" / row.base)
        if row.base in record["failed_sources"]:
            entry = arch_entry(row, "sources", record["failed_sources"][row.base])
        else:
            entry = build_row(
                row, recipe, by_base[row.base], inputs / "arch/packages", output, builder
            )
        entry.update(
            key=key,
            seconds=round(time.monotonic() - began),
            sources=record["sources"].get(row.base, {}),
            sums_only=record["sums_only"].get(row.base, []),
        )
        result.write_text(json.dumps(entry, indent=1) + "\n")
        print(
            f"package stage: {row.base} {entry['outcome']} {entry['fallback'] or ''} {entry['seconds']} s",
            flush=True,
        )
    return write_receipt(rows, by_base, record, flags, output)


def write_receipt(
    rows: list[own.Row], by_base: dict, record: dict, flags: dict, output: Path
) -> int:
    """`receipt.json` once every row has a result of this inputs' root; 0 then, 3 while rows are missing."""
    entries = []
    for row in rows:
        path = output / "results" / f"{row.base}.json"
        if not path.is_file():
            continue
        entry = json.loads(path.read_text())
        if entry.pop("key") == result_key(
            row,
            by_base[row.base],
            record["root_sha256"],
            flags[row.setting],
            record["visible"][row.base],
        ):
            entry.pop("seconds")
            entries.append(entry)
    (output / own.RECEIPT).unlink(missing_ok=True)
    built = sum(entry["outcome"] == "built" for entry in entries)
    print(
        f"package stage: {built} built, {len(entries) - built} of Arch's, {len(rows) - len(entries)} to do",
        flush=True,
    )
    if len(entries) != len(rows):
        return 3
    receipt = {
        "schema": own.RECEIPT_SCHEMA,
        "table_sha256": own.table_digest(),
        "arch_snapshot": record["arch_snapshot"],
        "root_sha256": record["root_sha256"],
        "build_tools": record["tools"],
        "flags": {setting: {"CFLAGS": c, "CXXFLAGS": cxx} for setting, (c, cxx) in flags.items()},
        "packages": entries,
    }
    errors = own.receipt_errors(receipt, rows, by_base, own.table_digest())
    if errors:
        raise own.RebuiltError("; ".join(errors[:6]))
    (output / own.RECEIPT).write_text(json.dumps(receipt, indent=1) + "\n")
    return 0


def fetch_recipe(row: own.Row, directory: Path, *, fetch: bool) -> own.Recipe:
    if not (directory / ".git").is_dir():
        if not fetch:
            raise own.RebuiltError(f"{row.base}: the recipe is not cached")
        shutil.rmtree(directory, ignore_errors=True)
        directory.parent.mkdir(parents=True, exist_ok=True)
        environment = {**os.environ, "GIT_TERMINAL_PROMPT": "0"}
        subprocess.run(["git", "init", "--quiet", str(directory)], check=True)
        for command in (
            ["fetch", "--quiet", "--depth=1", RECIPE_URL.format(row.base), row.commit],
            ["checkout", "--quiet", "--detach", row.commit],
        ):
            subprocess.run(
                ["git", "-C", str(directory), *command], check=True, env=environment, timeout=300
            )
    return check_recipe(row, directory)


def tool_names(
    recipes: list[own.Recipe], repository: arch_repo.Repository, listed: list[str]
) -> list[str]:
    """The packages the build-only root asks for: `listed` (the lists' names, which also choose among
    providers) and every dependency of every recipe."""
    chosen = set(listed)
    for recipe in recipes:
        for text in recipe.needs:
            dependency = arch_repo.parse_dependency(text)
            if any(arch_repo.satisfies(repository.packages[name], dependency) for name in chosen):
                continue
            if dependency.name in repository.packages:
                chosen.add(dependency.name)
                continue
            providers = [
                p.name
                for p in repository.providers.get(dependency.name, ())
                if arch_repo.satisfies(p, dependency)
            ]
            # A library named without its width is the 64-bit one: the 32-bit recipes name lib32 packages.
            wide = [name for name in providers if not name.startswith("lib32-")]
            if wide and not (dependency.version or "").endswith("-32"):
                providers = wide
            if len(providers) != 1:
                raise own.RebuiltError(
                    f"{recipe.base} needs {text}: name one provider in packages/packager.txt "
                    f"({', '.join(sorted(providers)) or 'none'})"
                )
            chosen.add(providers[0])
    return sorted(chosen)


def verify_sources(chroot: Chroot, row: own.Row, options: str, log: Path) -> tuple[int, str]:
    """makepkg fetches the row's sources and checks their sums and, unless told not to, their signatures."""
    return chroot.run(
        f"cd /build/recipes/{row.base} && if [ -d keys/pgp ]; then gpg -q --import keys/pgp/*.asc; fi && "
        f"makepkg --config /build/makepkg.conf --verifysource --nodeps{options}",
        network=True,
        log=log,
        timeout=1200,
    )


def fetch_wraps(chroot: Chroot, row: own.Row, log: Path) -> dict[str, dict[str, str]] | None:
    """Each wrap the row names, as a bare repository beside its sources that holds the one commit the recipe's
    sources name; None when one could not be fetched."""
    sudo("rm", "-rf", "--", str(chroot.path / "build/work"))
    chroot.directories("build/work")
    status, _ = chroot.run(
        f"cd /build/recipes/{row.base} && "
        "makepkg --config /build/makepkg.conf --nobuild --noprepare --nodeps --skippgpcheck",
        log=log,
        timeout=600,
    )
    if status != 0:
        return None
    wraps = {}
    for name in row.wraps:
        found = sorted(chroot.path.glob(f"build/work/{row.base}/src/*/subprojects/{name}.wrap"))
        if len(found) != 1:
            raise own.RebuiltError(f"{row.base}: its sources name no one wrap {name}")
        url, revision = read_wrap(found[0], row.base)
        mirror = f"/build/sources/current/wrap-{name}.git"
        status, output = chroot.run(
            f"git init -q --bare {mirror} && git -C {mirror} fetch -q --depth=1 {url} {revision} && "
            f"git -C {mirror} update-ref refs/heads/pinned FETCH_HEAD && git -C {mirror} rev-parse FETCH_HEAD",
            network=True,
            timeout=600,
        )
        if status != 0:
            return None
        if output.strip().splitlines()[-1] != revision:
            raise own.RebuiltError(
                f"{row.base}: the wrap {name} is not at the commit its sources name"
            )
        wraps[name] = {"url": url, "revision": revision}
    return wraps


def fetch_sources(
    rows: list[own.Row], chroot: Chroot, directory: Path, output: Path
) -> tuple[dict, dict, dict, dict]:
    """makepkg fetches and verifies each recipe's sources inside the root. By base: the digests, the failures,
    the sources taken on their checksum alone (own.held_by_sums) and the meson wraps."""
    sources, failed, held, wraps = {}, {}, {}, {}
    wrapped = 0
    chroot.write("build/makepkg.conf", makepkg_conf("", "", 1))
    for row in rows:
        target = directory / "sources" / row.base
        done = directory / "sources" / f"{row.base}.json"
        before = json.loads(done.read_text()) if done.is_file() else {}
        pinned = (before.get("commit"), before.get("declared"), before.get("offline", "-"))
        if pinned == (row.commit, row.sums_only, row.offline):
            sources[row.base] = before["files"]
            if before["sums_only"]:
                held[row.base] = before["sums_only"]
            if row.wraps:
                wraps[row.base] = before["wraps"]
                wrapped += sum(tree_size(target / f"wrap-{name}.git") for name in row.wraps)
            continue
        chroot.put(directory / "recipes" / row.base, f"build/recipes/{row.base}")
        sudo("rm", "-rf", "--", str(chroot.path / "build/sources/current"))
        if target.is_dir():
            chroot.put(target, "build/sources/current")
        else:
            chroot.directories("build/sources/current")
        status, text = verify_sources(chroot, row, "", output / f"source-{row.base}.log")
        # A signer's key that the recipe does not carry: the files the table names stand on their checksums.
        alone = own.held_by_sums(text, row.sums_only) if status != 0 else []
        if alone:
            status, text = verify_sources(
                chroot, row, " --skippgpcheck", output / f"source-{row.base}-sums.log"
            )
        found = {}
        if status == 0 and row.wraps:
            found = fetch_wraps(chroot, row, output / f"wraps-{row.base}.log")
        if status != 0 or found is None:
            failed[row.base] = (
                f"status {status}" if status != 0 else "a meson wrap could not be fetched"
            )
            print(f"package sources: {row.base} failed", flush=True)
            continue
        wrapped += sum(
            tree_size(chroot.path / f"build/sources/current/wrap-{name}.git") for name in found
        )
        if wrapped > WRAP_LIMIT:
            raise own.RebuiltError(f"the meson wraps hold {wrapped} bytes, more than {WRAP_LIMIT}")
        sudo("rm", "-rf", "--", str(target))
        sudo("cp", "-a", "--", str(chroot.path / "build/sources/current"), str(target))
        sudo("chown", "-R", f"{os.getuid()}:{os.getgid()}", str(target))
        files = {
            path.name: lockfile.sha256_file(path) if path.is_file() else "git"
            for path in sorted(target.iterdir())
        }
        files.update({f"wrap-{name}.git": wrap["revision"] for name, wrap in found.items()})
        record = {
            "commit": row.commit,
            "declared": row.sums_only,
            "offline": row.offline,
            "sums_only": alone,
            "files": files,
            **({"wraps": found} if found else {}),
        }
        done.write_text(json.dumps(record) + "\n")
        sources[row.base] = files
        if alone:
            held[row.base] = alone
        if found:
            wraps[row.base] = found
        print(f"package sources: {row.base} {len(files)}", flush=True)
    return sources, failed, held, wraps


def fetch(
    inputs: Path, lock: dict, root_policy: str, descriptor: int, *, fetch: bool = True
) -> None:
    """The network side of the stage; `prepare-inputs.py --packages` calls it on prepared inputs."""
    prepare = package_files._prepare()
    repository = prepare.fetch_lists(inputs, lock, fetch=False)
    rows = own.read_table()
    directory = inputs / DIRECTORY
    recipes = [fetch_recipe(row, directory / "recipes" / row.base, fetch=fetch) for row in rows]
    listed = lockfile.package_list("first") + lockfile.package_list("packager")
    selection = arch_repo.resolve(repository, tool_names(recipes, repository, listed))
    print(f"package inputs: {len(selection)} packages in the build root", flush=True)
    for item in selection:
        prepare.fetch_package(inputs, lock, item.package, fetch=fetch)
    files = [item.package.filename for item in selection]
    (directory / "packager.pkgs").write_text("".join(f"{name}\n" for name in files))
    first = arch_repo.closure(selection, lockfile.package_list("first"))
    (directory / "packager.first.pkgs").write_text(
        "".join(f"{item.package.filename}\n" for item in selection if item.package.name in first)
    )
    environment = {
        **os.environ,
        "ARCH_VERIFY_TIME": str(lockfile.arch_verify_time(lock)),
        "ARCH_MASTER_KEYS": " ".join(lock["arch_keyring"]["master_keys"]),
        "ARCH_NOT_UNPACKED": " ".join(lockfile.NOT_UNPACKED),
        "ARCH_PACKAGES_ROOT": "1",
    }
    digest = policy(root_policy, files)
    subprocess.run(
        ["bash", str(HERE / "prepare-base.sh"), str(inputs), digest, *prepare.host_arguments(lock)],
        check=True,
        pass_fds=(descriptor,),
        env=environment,
    )
    root_digest = (directory / ".sums").read_text().split()[0]
    work = directory / "work"
    work.mkdir(exist_ok=True)
    chroot = Chroot(directory / "packages-root.tar.zst", root_digest, work)
    logs = directory / "logs"
    logs.mkdir(exist_ok=True)
    (directory / "sources").mkdir(exist_ok=True)
    sources, failed, held, wraps = fetch_sources(rows, chroot, directory, logs)
    sudo("rm", "-rf", "--", str(work))
    ships = {item.package.name for item in prepare.resolve_closures(repository)[0]}
    by_base = own.installed_by_base(own.image_packages(inputs)[0], repository.packages)
    own.require_in_image(rows, by_base)
    built_with = {
        row.base: own.buildinfo_installed(
            inputs / "arch/packages" / next(iter(by_base[row.base].values())).filename
        )
        for row in rows
    }
    record = {
        "arch_snapshot": lock["arch_snapshot"],
        "table_sha256": own.table_digest(),
        "root_sha256": root_digest,
        "tools": {
            item.package.name: item.package.version
            for item in selection
            if item.package.name not in ships
        },
        "sources": sources,
        "failed_sources": failed,
        "sums_only": held,
        "wraps": wraps,
        "visible": {
            row.base: visible_names(recipe, selection, built_with[row.base])
            for row, recipe in zip(rows, recipes, strict=True)
        },
    }
    (directory / "inputs.json").write_text(json.dumps(record, indent=1) + "\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--inputs", required=True, type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument(
        "--only", action="append", default=[], metavar="BASE", help="build these rows alone"
    )
    parser.add_argument(
        "--budget", type=int, default=0, help="start no further row after this many seconds"
    )
    parser.add_argument(
        "--timeout", type=int, default=5400, help="stop a row's makepkg after this many seconds"
    )
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    options = parser.parse_args()
    try:
        return build(
            options.inputs.resolve(),
            options.work.resolve(),
            options.output.resolve(),
            only=options.only,
            budget=options.budget,
            timeout=options.timeout,
            jobs=options.jobs,
        )
    except (OSError, subprocess.SubprocessError, own.RebuiltError, ValueError) as error:
        print(f"package stage: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
