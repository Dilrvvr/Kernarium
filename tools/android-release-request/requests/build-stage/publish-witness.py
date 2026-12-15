# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the frozen publisher and record target-file digests, or stop before key use."""

import hashlib
import os
import runpy
import stat
import sys
from importlib import import_module
from pathlib import Path

publisher = Path(sys.argv.pop(1)).resolve(strict=True)
preflight = len(sys.argv) > 1 and sys.argv[1] == "--key-independent"
if preflight:
    sys.argv.pop(1)
sys.path.insert(0, str(publisher.parent))
sign_release = import_module("sign_release")

sign = sign_release.sign_target_files


def require_keys(path):
    if path != Path(os.environ["R38_RUNTIME_DIR"]) / ("keys-" + os.environ["R38_INVOCATION"]):
        raise SystemExit("unexpected key directory")


def witness(**inputs):
    if preflight:
        tool = inputs["host_bin"] / "sign_target_files_apks"
        if not tool.is_file() or not (inputs["jdk_bin"] / "java").is_file():
            raise SystemExit("missing signing tools or JDK")
        key_link = inputs["aosp_source"] / sign_release.KEYS_DIRECTORY
        if key_link.exists() or key_link.is_symlink():
            raise SystemExit("source tree would shadow the key link")
        print("PASS frozen publisher reached signing boundary without accessing keys", flush=True)
        raise SystemExit(0)
    with Path(inputs["target_files"]).open("rb") as stream:
        print(
            f"target-files unsigned sha256 {hashlib.file_digest(stream, 'sha256').hexdigest()}",
            flush=True,
        )
    keys = Path(inputs["keys"])
    require_keys(keys)
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
    parent = os.open("/", flags)
    try:
        for component in keys.parent.parts[1:]:
            here = os.open(component, flags, dir_fd=parent)
            os.close(parent)
            parent = here
        directory = os.open(keys.name, flags, dir_fd=parent)
        try:
            info = os.fstat(directory)
            if (
                info.st_uid != os.getuid()
                or stat.S_IMODE(info.st_mode) != 0o700
                or info.st_dev != os.fstat(parent).st_dev
            ):
                raise SystemExit("unsafe signing key directory")
            names = {
                name: os.stat(name, dir_fd=directory, follow_symlinks=False).st_mode
                for name in os.listdir(directory)
            }
            if len(names) != 136:
                raise SystemExit("key count differs")
            try:
                result = sign(**inputs)
            finally:
                for name, mode in names.items():
                    observed = os.stat(name, dir_fd=directory, follow_symlinks=False)
                    if stat.S_IFMT(mode) != stat.S_IFMT(observed.st_mode):
                        raise SystemExit("key member type changed")
                    os.unlink(name, dir_fd=directory)
                if os.listdir(directory):
                    raise SystemExit("key cleanup left entries")
                observed = os.stat(keys.name, dir_fd=parent, follow_symlinks=False)
                if (observed.st_ino, observed.st_dev) != (info.st_ino, info.st_dev):
                    raise SystemExit("key directory changed")
                os.rmdir(keys.name, dir_fd=parent)
                print("keys deleted after signing", flush=True)
        finally:
            os.close(directory)
    finally:
        os.close(parent)
    with Path(inputs["signed_output"]).open("rb") as stream:
        print(
            f"target-files signed sha256 {hashlib.file_digest(stream, 'sha256').hexdigest()}",
            flush=True,
        )
    return result


sign_release.sign_target_files = witness
runpy.run_path(str(publisher), run_name="__main__")
