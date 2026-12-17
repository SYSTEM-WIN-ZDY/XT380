#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage a pinned rootless Xwayland runtime; never execute package scripts."""
from __future__ import annotations
import argparse
import hashlib
import json
import os
import posixpath
from pathlib import Path, PurePosixPath
import subprocess
import tarfile

try:
    from tools.build_guard import require_unlocked
    from tools.terminal_runtime import digest, fetch_package, package_command, replace_file, make_directory
    from tools.elf_runtime import validate_closure, GuestRoot
    from tools.vscode_graphics_runtime import reviewed_notices
except ModuleNotFoundError:
    from build_guard import require_unlocked
    from terminal_runtime import digest, fetch_package, package_command, replace_file, make_directory
    from elf_runtime import validate_closure, GuestRoot
    from vscode_graphics_runtime import reviewed_notices

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "tools/x11_runtime.lock.json"
CACHE = Path(os.environ.get("BF_DIR", ROOT / "Bf")) / "x11-cache"
MANIFEST = "system/licenses/x11/MANIFEST.json"


def safe(name):
    value = PurePosixPath(name)
    if not value.parts or value.is_absolute() or ".." in value.parts or "\\" in name:
        raise ValueError("unsafe X11 runtime path")
    return value.as_posix()


def validate_lock(lock):
    if lock.get("schema") != 1 or lock.get("profile") != "rootless-xwayland-shm":
        raise ValueError("unsupported X11 runtime profile")
    packages = {p["name"]: p for p in lock["packages"]}
    if len(packages) != len(lock["packages"]):
        raise ValueError("duplicate X11 package")
    for p in [*lock["packages"], *lock["source_reviews"], *lock["standalone_notices"]]:
        if safe(p["archive"]) != PurePosixPath(p["archive"]).name or len(p["sha256"]) != 64:
            raise ValueError("invalid X11 archive identity")
        int(p["sha256"], 16)
    for destination, spec in {**lock["files"], **lock["package_notices"]}.items():
        safe(destination); safe(spec["member"])
        if spec["package"] not in packages or len(spec["sha256"]) != 64:
            raise ValueError("invalid X11 member identity")
        int(spec["sha256"], 16)
    for name, target in lock["aliases"].items():
        safe(name)
        if not target or target.startswith("/") or "\\" in target:
            raise ValueError("invalid X11 alias")
        safe(posixpath.normpath(posixpath.join(posixpath.dirname(name), target)))
        if name in lock["files"]:
            raise ValueError("X11 alias overwrites a selected file")
    return lock


def load_lock():
    return validate_lock(json.loads(LOCK.read_text()))


def fetch(cache, lock):
    cache.mkdir(parents=True, exist_ok=True)
    for spec in [*lock["packages"], *lock["source_reviews"], *lock["standalone_notices"]]:
        fetch_package(cache, spec)


def payload(cache, lock):
    # Validate every archive and notice before changing the requested image.
    for p in lock["packages"]:
        if digest(cache / p["archive"]) != p["sha256"]:
            raise ValueError("X11 package checksum mismatch: " + p["archive"])
    legal = reviewed_notices(cache, lock)
    result = {}
    for package in lock["packages"]:
        selected = {}
        for destination, spec in lock["files"].items():
            if spec["package"] == package["name"]:
                selected.setdefault(safe(spec["member"]), []).append((destination, spec))
        for destination, spec in lock["package_notices"].items():
            if spec["package"] == package["name"]:
                selected.setdefault(safe(spec["member"]), []).append(("system/licenses/x11/" + destination, spec))
        found = set()
        with subprocess.Popen(package_command(package, cache / package["archive"]), stdout=subprocess.PIPE) as process:
            with tarfile.open(fileobj=process.stdout, mode="r|") as members:
                for member in members:
                    if member.isdir() and member.name in (".", "./"): continue
                    name = safe(member.name)
                    if name not in selected: continue
                    if not member.isfile() or member.size > 64 * 1024 * 1024 or name in found:
                        raise ValueError("invalid X11 archive member")
                    data = members.extractfile(member).read()
                    for destination, spec in selected[name]:
                        if hashlib.sha256(data).hexdigest() != spec["sha256"] or destination in result:
                            raise ValueError("X11 selected member mismatch")
                        result[destination] = data
                    found.add(name)
            if process.wait() or found != selected.keys():
                raise ValueError("incomplete X11 package")
    result.update({"system/licenses/x11/upstream/" + safe(name): data for name, data in legal.items()})
    return result


def stage(root, cache, lock):
    validate_lock(lock)
    if root.is_symlink(): raise ValueError("X11 staging root must not be a symlink")
    files = payload(cache, lock)
    for destination, data in files.items():
        replace_file(root, destination, data, 0o755 if data.startswith(b"\x7fELF") else 0o644)
    for name, target in lock["aliases"].items():
        safe(name)
        path = root / name
        if path.is_symlink() and path.readlink().as_posix() == target: continue
        if path.exists() or path.is_symlink():
            # Existing base images may use real lib/lib64 directories; install
            # the loader there without discarding their existing contents.
            if name in ("lib", "lib64", "usr/lib64") and path.is_dir() and not path.is_symlink():
                for file, data in files.items():
                    if file.startswith("usr/lib/") and "/" not in file[len("usr/lib/"):]:
                        replace_file(root, name + "/" + PurePosixPath(file).name, data, 0o755)
                continue
            raise ValueError("conflicting X11 runtime alias: " + name)
        make_directory(root, str(PurePosixPath(name).parent))
        path.symlink_to(target)
    closure = validate_closure(root, ["/usr/bin/Xwayland", "/usr/bin/xkbcomp", "/bin/sh"],
                               defaults=("/usr/lib", "/lib", "/lib64"))
    manifest = {"schema": 1, "lock_sha256": digest(LOCK), "profile": lock["profile"], "aliases": lock["aliases"],
                "files": {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}, "closure": closure}
    replace_file(root, MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)
    return manifest


def verify(root, cache, lock):
    validate_lock(lock)
    expected = payload(cache, lock)
    guest = GuestRoot(root)
    hashes = {}
    for name, data in expected.items():
        _, path = guest.resolve(name)
        if path.read_bytes() != data: raise ValueError("X11 runtime changed: " + name)
        if data.startswith(b"\x7fELF") and not path.stat().st_mode & 0o111:
            raise ValueError("X11 executable permission missing: " + name)
        hashes[name] = hashlib.sha256(data).hexdigest()
    for name, target in lock["aliases"].items():
        path = root / name
        if path.is_symlink() and path.readlink().as_posix() == target: continue
        if name in ("lib", "lib64", "usr/lib64") and path.is_dir() and not path.is_symlink():
            for source, data in expected.items():
                if source.startswith("usr/lib/") and "/" not in source[len("usr/lib/"):]:
                    _, copy = guest.resolve(name + "/" + PurePosixPath(source).name)
                    if copy.read_bytes() != data: raise ValueError("X11 library alias changed: " + name)
            continue
        raise ValueError("X11 runtime alias changed: " + name)
    _, record = guest.resolve(MANIFEST)
    manifest = json.loads(record.read_text())
    if (manifest.get("lock_sha256") != digest(LOCK) or manifest.get("files") != hashes or
        manifest.get("aliases") != lock["aliases"] or manifest.get("profile") != lock["profile"]):
        raise ValueError("X11 runtime manifest changed")
    return validate_closure(root, ["/usr/bin/Xwayland", "/usr/bin/xkbcomp", "/bin/sh"],
                            defaults=("/usr/lib", "/lib", "/lib64"))


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "stage", "verify"))
    parser.add_argument("--cache", type=Path, default=CACHE)
    parser.add_argument("--root", type=Path)
    args = parser.parse_args(); lock = load_lock()
    if args.command == "fetch": fetch(args.cache, lock)
    elif args.command == "stage":
        if not args.root: parser.error("stage requires --root")
        result = stage(args.root, args.cache, lock); print("X11 runtime staged:", len(result["files"]), "files")
    else:
        if not args.root: parser.error("verify requires --root")
        verify(args.root, args.cache, lock)
        print("X11 runtime verified")


if __name__ == "__main__": main()
