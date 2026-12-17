#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Prepare a private Linux x86-64 SDK and the three replaceable reVC libraries.

Only fetch uses the network. Extraction never invokes package installation
scripts. The image needs runtime/lib and runtime/licenses, not the host SDK.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import subprocess
import tarfile
import tempfile

if __package__:
    from . import terminal_runtime
    from .build_guard import require_unlocked
    from .elf_runtime import Elf
else:
    import terminal_runtime
    from build_guard import require_unlocked
    from elf_runtime import Elf


ROOT = Path(__file__).resolve().parents[1]
LOCK = Path(__file__).with_suffix(".lock.json")
LIB = "usr/lib/x86_64-linux-gnu"
RUNTIME = {"libglfw.so.3", "libopenal.so.1", "libmpg123.so.0"}


def load_lock() -> dict:
    lock = json.loads(LOCK.read_text())
    if lock["schema"] != 1 or lock["architecture"] != "x86_64" or set(lock["runtime"]) != RUNTIME:
        raise ValueError("unexpected reVC dependency profile")
    for item in lock["packages"]:
        archive = item["archive"]
        if (Path(archive).name != archive or not archive.endswith("_amd64.deb")
                or not item["url"].startswith("https://") or not item["url"].endswith("/" + archive)
                or item["source"] not in lock["sources"]):
            raise ValueError(f"invalid dependency record: {archive}")
    return lock


def fetch(cache: Path) -> None:
    terminal_runtime.fetch(cache, load_lock())


def read_package(archive: Path, package: str, files: dict[str, bytes | str]) -> None:
    # These small, hash-pinned .debs contain more than the SDK. Select only
    # headers, shared objects, build metadata and the original license notices.
    data = subprocess.check_output(["dpkg-deb", "--fsys-tarfile", archive])
    with tarfile.open(fileobj=io.BytesIO(data)) as members:
        for member in members:
            path = PurePosixPath(member.name)
            if member.isdir():
                continue
            if path.is_absolute() or ".." in path.parts:
                raise ValueError(f"unsafe package path: {path}")
            name = path.as_posix()
            if package == "base-files":
                if name not in ("usr/share/common-licenses/LGPL-2", "usr/share/common-licenses/LGPL-2.1"):
                    continue
                name = "runtime/licenses/" + path.name
            elif not (name.startswith("usr/include/") or name == f"usr/share/doc/{package}/copyright"
                      or name.startswith((LIB + "/cmake/", LIB + "/pkgconfig/"))
                      or (str(path.parent) == LIB and ".so" in path.name)):
                continue
            if package == "libmpg123-dev" and path.name.startswith(
                    ("libout123.", "libsyn123.", "out123.", "syn123.")):
                continue
            if name in files:
                raise ValueError(f"duplicate package file: {name}")
            if member.isfile():
                files[name] = members.extractfile(member).read()
            elif (member.issym() and str(path.parent) == LIB and ".so" in member.linkname
                  and PurePosixPath(member.linkname).name == member.linkname):
                files[name] = member.linkname
            else:
                raise ValueError(f"unsupported package file: {name}")


def payload(cache: Path) -> dict[str, bytes | str]:
    lock = load_lock()
    files = {}
    for item in lock["packages"]:
        archive = cache / item["archive"]
        if not archive.is_file() or terminal_runtime.digest(archive) != item["sha256"]:
            raise ValueError(f"missing or damaged reVC dependency: {archive}")
        read_package(archive, item["name"], files)

    # Select ELF files by SONAME, leaving GLVND and the platform runtime to
    # the existing X11/GLX profile. Keep the staged copies dynamically replaceable.
    for name, spec in lock["runtime"].items():
        data = files[f"{LIB}/{name}"]
        if isinstance(data, str):
            data = files[f"{LIB}/{data}"]
        if not isinstance(data, bytes) or hashlib.sha256(data).hexdigest() != spec["sha256"]:
            raise ValueError(f"unexpected reVC runtime file: {name}")
        elf = Elf(data)
        if elf.soname != name or elf.needed != spec["needed"]:
            raise ValueError(f"unexpected ELF dependencies: {name}")
        files["runtime/lib/" + name] = data
        notice = files[f"usr/share/doc/{spec['package']}/copyright"]
        if hashlib.sha256(notice).hexdigest() != spec["copyright_sha256"]:
            raise ValueError(f"unexpected copyright notice: {name}")
        files[f"runtime/licenses/{spec['package']}.copyright"] = notice
    for name, expected in lock["common_licenses"].items():
        if hashlib.sha256(files["runtime/licenses/" + name]).hexdigest() != expected:
            raise ValueError(f"unexpected license text: {name}")
    files["runtime/licenses/" + LOCK.name] = LOCK.read_bytes()
    return files


def extract(cache: Path, root: Path) -> None:
    if root.is_symlink() or root.resolve() == Path("/"):
        raise ValueError("reVC SDK needs a private directory")
    files = payload(cache)
    if root.exists() and any(root.iterdir()):
        # Reusing an identical SDK is safe. Never merge an old or unrelated
        # tree into a new SDK, particularly an outdated CMake package file.
        actual = {p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_symlink() or not p.is_dir()}
        if actual != files.keys():
            raise ValueError(f"unexpected SDK contents, select a new directory: {root}")
        for name, data in files.items():
            path = root / name
            current = str(path.readlink()) if path.is_symlink() else path.read_bytes()
            if current != data:
                raise ValueError(f"modified SDK file: {path}")
        return

    root.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".gtavc-sdk-", dir=root.parent) as temporary:
        sdk = Path(temporary) / "sdk"
        for name, data in files.items():
            path = sdk / name
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(data, str):
                path.symlink_to(data)
            else:
                path.write_bytes(data)
        sdk.rename(root)


def main() -> None:
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("fetch").add_argument("--cache", type=Path, required=True)
    unpack = commands.add_parser("extract")
    unpack.add_argument("--cache", type=Path, required=True)
    unpack.add_argument("--root", type=Path, required=True)
    args = parser.parse_args()
    if args.command == "fetch":
        fetch(args.cache)
    else:
        extract(args.cache, args.root)


if __name__ == "__main__":
    main()
