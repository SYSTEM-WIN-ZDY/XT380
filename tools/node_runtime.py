#!/usr/bin/env python3
"""Stage an unchanged, pinned Linux Node.js and its independent userspace runtime."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path, PurePosixPath
import posixpath
import subprocess
import tarfile

try:
    from tools.build_guard import require_unlocked
    from tools.elf_runtime import GuestRoot, validate_closure
    from tools.jdk_runtime import fetch as fetch_archive, replace_file
    from tools.terminal_runtime import digest, fetch as fetch_packages, make_directory, zstd_tool
except ModuleNotFoundError:
    from build_guard import require_unlocked
    from elf_runtime import GuestRoot, validate_closure
    from jdk_runtime import fetch as fetch_archive, replace_file
    from terminal_runtime import digest, fetch as fetch_packages, make_directory, zstd_tool

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "tools/node_runtime.lock.json"
MANIFEST = "system/licenses/nodejs24/MANIFEST.json"


def load_lock(path: Path = LOCK) -> dict:
    lock = json.loads(path.read_text())
    if (lock.get("schema") != 1 or lock.get("architecture") != "x86_64" or
            lock.get("home") != "usr/lib/nodejs/node-24"):
        raise ValueError("unsupported Node.js runtime lock")
    for item in [lock, *lock["packages"]]:
        name = item["archive"]
        if PurePosixPath(name).name != name or len(item["sha256"]) != 64:
            raise ValueError("invalid Node.js archive identity")
        int(item["sha256"], 16)
    return lock


def cache_path() -> Path:
    return Path(os.environ.get("NODE_CACHEDIR", str(ROOT / "Bf/node-cache")))


def package_cache() -> Path:
    return Path(os.environ.get("XBPS_CACHEDIR", str(ROOT / "Bf/xbps-cache")))


def fetch(cache: Path, packages: Path, lock: dict) -> None:
    fetch_archive(cache, lock)
    fetch_packages(packages, lock)


def member_name(name: str) -> str:
    parts = PurePosixPath(name).parts
    if not parts or name.startswith("/") or ".." in parts:
        raise ValueError("unsafe Node.js runtime member: " + name)
    return "/".join(parts)


def stage(root: Path, cache: Path, packages: Path, lock: dict) -> None:
    # Check every input before replacing any installed file. Ordinary staging
    # never downloads, executes the host's node, or borrows its C++ libraries.
    for directory, item in [(cache, lock), *((packages, p) for p in lock["packages"])]:
        archive = directory / item["archive"]
        if not archive.is_file() or digest(archive) != item["sha256"]:
            raise ValueError("missing or damaged locked Node.js runtime: " + str(archive))
    files = {}
    links = {}

    def install(name, data, mode):
        if name in files or name in links:
            raise ValueError("duplicate Node.js runtime member: " + name)
        replace_file(root, name, data, mode)
        files[name] = digest(root / name)

    prefix = "node-v" + lock["version"] + "-linux-x64"
    with tarfile.open(cache / lock["archive"], "r:xz") as archive:
        members = []
        for member in archive:
            name = member_name(member.name)
            if name == prefix:
                continue
            if not name.startswith(prefix + "/"):
                raise ValueError("unexpected Node.js archive root")
            target = lock["home"] + name[len(prefix):]
            if not (member.isdir() or member.isfile() or member.issym()) or member.size > 512 * 1024 * 1024:
                raise ValueError("unsupported Node.js archive member: " + name)
            if member.issym():
                resolved = posixpath.normpath(posixpath.join(posixpath.dirname(target), member.linkname))
                if member.linkname.startswith("/") or not resolved.startswith(lock["home"] + "/"):
                    raise ValueError("escaping Node.js runtime link: " + name)
            members.append((member, target))
        for member, name in members:
            if member.isdir():
                make_directory(root, name)
            elif member.isfile():
                install(name, archive.extractfile(member).read(), member.mode)
            else:
                if name in files or name in links:
                    raise ValueError("duplicate Node.js runtime member: " + name)
                links[name] = member.linkname

    decompressor = zstd_tool()
    if not decompressor:
        raise FileNotFoundError("zstd is required to unpack the locked Node.js runtime libraries")
    for package in lock["packages"]:
        with subprocess.Popen([decompressor, "-dc", "--", str(packages / package["archive"])],
                              stdout=subprocess.PIPE) as process:
            with tarfile.open(fileobj=process.stdout, mode="r|") as archive:
                for member in archive:
                    name = member_name(member.name)
                    if name == "props.plist":
                        name = "system/licenses/nodejs24/" + package["name"] + ".plist"
                    elif not (name.startswith("usr/share/licenses/" + package["name"] + "/") or
                              (name.startswith("usr/lib/") and ".so." in name.rsplit("/", 1)[-1])):
                        continue
                    if member.isdir():
                        continue
                    if member.isfile() and member.size <= 64 * 1024 * 1024:
                        install(name, archive.extractfile(member).read(), member.mode)
                    elif member.issym() and "/" not in member.linkname and member.linkname not in (".", ".."):
                        links[name] = member.linkname
                    else:
                        raise ValueError("unsupported Node.js dependency member: " + name)
            if process.wait():
                raise ValueError("cannot decompress Node.js runtime library")
    for name in ("node", "node24"):
        links["usr/bin/" + name] = "../lib/nodejs/node-24/bin/node"
    for name in ("npm", "npx"):
        links["usr/bin/" + name] = "../lib/nodejs/node-24/bin/" + name
    for name, target in links.items():
        make_directory(root, str(PurePosixPath(name).parent))
        path = root / name
        path.unlink(missing_ok=True)
        path.symlink_to(target)
    guest = GuestRoot(root)
    for name in links:
        files[name] = digest(guest.resolve(name)[1])
    samples = ROOT / "resources/nodejs24"
    for source in sorted(samples.rglob("*")):
        if source.is_file() and not source.is_symlink():
            install("apps/nodejs24/" + source.relative_to(samples).as_posix(), source.read_bytes(), 0o644)
    manifest = {"schema": 1, "runtime": lock, "files": files}
    replace_file(root, MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)


def validate(root: Path, lock: dict) -> dict:
    guest = GuestRoot(root)
    manifest = json.loads(guest.resolve(MANIFEST)[1].read_text())
    if manifest.get("schema") != 1 or manifest.get("runtime") != lock:
        raise ValueError("Node.js manifest does not match the runtime lock")
    for name, expected in manifest["files"].items():
        if digest(guest.resolve(name)[1]) != expected:
            raise ValueError("Node.js content mismatch: " + name)
    for name in ("usr/bin/node", "usr/bin/npm", "usr/bin/npx", lock["home"] + "/bin/node",
                 lock["home"] + "/lib/node_modules/npm/bin/npm-cli.js", lock["home"] + "/LICENSE"):
        if name not in manifest["files"]:
            raise ValueError("missing required Node.js manifest member: " + name)
    return validate_closure(root, ["/usr/bin/node", "/usr/bin/node24", "/usr/bin/env", "/bin/sh"], ("/usr/lib64",))


def main() -> None:
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "stage", "verify"))
    parser.add_argument("root", type=Path, nargs="?")
    args = parser.parse_args()
    lock = load_lock()
    if args.command == "fetch":
        fetch(cache_path(), package_cache(), lock)
    else:
        if args.root is None:
            parser.error("stage/verify requires a guest staging root")
        if args.command == "stage":
            stage(args.root, cache_path(), package_cache(), lock)
        else:
            print(json.dumps(validate(args.root, lock), indent=2))


if __name__ == "__main__":
    main()
