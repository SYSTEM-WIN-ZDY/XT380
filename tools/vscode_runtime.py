#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fetch and inspect the pinned, unchanged Microsoft Linux VS Code acceptance package.

This tool has no release-image staging hook. The upstream product license and
all bundled component licenses remain authoritative; the package is not relicensed.
"""
from __future__ import annotations

import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import posixpath
import tarfile
import tempfile
import urllib.request

try:
    from tools.build_guard import require_unlocked
    from tools.elf_runtime import Elf, GuestRoot, validate_closure
    from tools.terminal_runtime import make_directory, replace_file
except ModuleNotFoundError:
    from build_guard import require_unlocked
    from elf_runtime import Elf, GuestRoot, validate_closure
    from terminal_runtime import make_directory, replace_file

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "tools/vscode_runtime.lock.json"
HOME = "apps/vscode"
MANIFEST = "system/licenses/vscode-acceptance/MANIFEST.json"


def load_lock(path: Path = LOCK) -> dict:
    lock = json.loads(path.read_text())
    if (lock.get("schema") != 1 or lock.get("architecture") != "x86_64" or
            lock.get("product") != "Visual Studio Code" or lock.get("archive_root") != "VSCode-linux-x64" or
            lock.get("usage") != "local-compatibility-acceptance" or lock.get("release_image_inclusion") is not False):
        raise ValueError("unsupported VS Code acceptance lock")
    name = lock["archive"]
    if (not name or PurePosixPath(name).name != name or "\\" in name or
            len(lock["sha256"]) != 64 or len(lock["commit"]) != 40):
        raise ValueError("invalid VS Code package identity")
    int(lock["sha256"], 16)
    int(lock["commit"], 16)
    if not lock["url"].startswith("https://vscode.download.prss.microsoft.com/"):
        raise ValueError("VS Code acceptance package must come from the official download service")
    return lock


def digest(path: Path) -> str:
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def verified_archive(cache: Path, lock: dict) -> Path:
    path = cache / lock["archive"]
    if not path.is_file() or digest(path) != lock["sha256"]:
        raise ValueError("missing or damaged VS Code acceptance archive: " + str(path))
    return path


def fetch(cache: Path, lock: dict) -> Path:
    cache.mkdir(parents=True, exist_ok=True)
    target = cache / lock["archive"]
    if target.is_file() and digest(target) == lock["sha256"]:
        return target
    with tempfile.NamedTemporaryFile(dir=cache, delete=False) as stream:
        temporary = Path(stream.name)
        try:
            with urllib.request.urlopen(lock["url"], timeout=60) as response:
                for block in iter(lambda: response.read(1024 * 1024), b""):
                    stream.write(block)
            stream.flush()
            if digest(temporary) != lock["sha256"]:
                raise ValueError("VS Code acceptance archive checksum mismatch")
            os.replace(temporary, target)
        finally:
            temporary.unlink(missing_ok=True)
    return target


def members(archive: tarfile.TarFile, lock: dict):
    seen, total = set(), 0
    prefix = lock["archive_root"]
    for member in archive:
        parts = PurePosixPath(member.name).parts
        if (not parts or member.name.startswith("/") or ".." in parts or "\\" in member.name or
                parts[0] != prefix):
            raise ValueError("unsafe VS Code archive member: " + member.name)
        if len(parts) == 1:
            if not member.isdir():
                raise ValueError("invalid VS Code archive root")
            continue
        name = PurePosixPath(*parts[1:]).as_posix()
        if name in seen:
            raise ValueError("duplicate VS Code archive member: " + name)
        seen.add(name)
        total += member.size
        if member.size > 512 * 1024 * 1024 or total > 2 * 1024 * 1024 * 1024:
            raise ValueError("VS Code archive exceeds acceptance limits")
        if member.issym():
            resolved = posixpath.normpath(posixpath.join(posixpath.dirname(name), member.linkname))
            if member.linkname.startswith("/") or resolved in (".", "..") or resolved.startswith("../"):
                raise ValueError("escaping VS Code archive link: " + name)
        elif not (member.isdir() or member.isfile()):
            raise ValueError("unsupported VS Code archive member: " + name)
        yield name, member


@contextmanager
def open_archive(path: Path):
    # Gzip issues many small reads. Buffer them before the filesystem boundary
    # so a Windows-mounted cache does not need a host RPC for each gzip block.
    with path.open("rb", buffering=1024 * 1024) as stream:
        with tarfile.open(fileobj=stream, mode="r:gz") as archive:
            yield archive


def inspect(cache: Path, lock: dict) -> dict:
    archive_path = verified_archive(cache, lock)
    binaries, legal, identities = {}, {}, {}
    required = {"code", "bin/code", "resources/app/package.json", "resources/app/product.json"}
    found = set()
    with open_archive(archive_path) as archive:
        for name, member in members(archive, lock):
            if not member.isfile():
                continue
            found.add(name)
            stream = archive.extractfile(member)
            assert stream is not None
            data = stream.read()
            if data.startswith(b"\x7fELF"):
                binary = Elf(data)
                binaries[name] = {"sha256": hashlib.sha256(data).hexdigest(), "bytes": len(data),
                                  "interpreter": binary.interpreter, "needed": binary.needed,
                                  "requires": {key: sorted(value) for key, value in binary.requires.items()}}
            if any(term in PurePosixPath(name).name.lower() for term in ("license", "notice", "copying")):
                legal[name] = hashlib.sha256(data).hexdigest()
            if name in ("resources/app/package.json", "resources/app/product.json"):
                identities[name] = json.loads(data)
    if required - found:
        raise ValueError("VS Code acceptance package is incomplete: " + ", ".join(sorted(required - found)))
    package = identities["resources/app/package.json"]
    product = identities["resources/app/product.json"]
    if package.get("version") != lock["version"] or product.get("commit") != lock["commit"]:
        raise ValueError("VS Code embedded version/commit does not match the lock")
    if not legal:
        raise ValueError("VS Code package is missing its upstream legal files")
    return {"schema": 1, "runtime": lock, "archive_sha256": lock["sha256"], "elf": binaries,
            "license_files": legal, "external_sonames": sorted({name for value in binaries.values()
                                                                 for name in value["needed"]}),
            "acceptance_status": "package-inspected; guest-execution-unverified"}


def stage(root: Path, cache: Path, lock: dict) -> dict:
    """Install an unchanged archive into an explicitly requested local test root.

    This is deliberately absent from ordinary image staging. Setuid metadata is
    not enabled by this tool; sandbox behavior is a separate guest requirement.
    """
    report = inspect(cache, lock)
    files, links = {}, {}
    with open_archive(verified_archive(cache, lock)) as archive:
        for relative, member in members(archive, lock):
            name = HOME + "/" + relative
            if member.isdir():
                make_directory(root, name)
            elif member.isfile():
                stream = archive.extractfile(member)
                assert stream is not None
                data = stream.read()
                replace_file(root, name, data, member.mode)
                files["/" + name] = hashlib.sha256(data).hexdigest()
            else:
                links[name] = member.linkname
    for name, target in links.items():
        make_directory(root, str(PurePosixPath(name).parent))
        path = root / name
        if path.exists() and not path.is_symlink():
            raise ValueError("VS Code link would replace a staged file: " + name)
        path.unlink(missing_ok=True)
        path.symlink_to(target)
    guest = GuestRoot(root)
    for name in links:
        files["/" + name] = digest(guest.resolve(name)[1])
    manifest = {"schema": 1, "runtime": lock, "files": files, "elf": sorted(report["elf"]),
                "legal": report["license_files"], "release_image_inclusion": False,
                "scope": "local acceptance; unchanged Microsoft product; no execution claim"}
    replace_file(root, MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)
    return {"files": len(files), "elf": len(report["elf"]), "archive_sha256": lock["sha256"]}


def validate(root: Path, lock: dict, *, profile: str = "desktop") -> dict:
    guest = GuestRoot(root)
    manifest = json.loads(guest.resolve(MANIFEST)[1].read_text())
    if manifest.get("schema") != 1 or manifest.get("runtime") != lock:
        raise ValueError("staged VS Code does not match the acceptance lock")
    for name, checksum in manifest["files"].items():
        if digest(guest.resolve(name)[1]) != checksum:
            raise ValueError("staged VS Code file changed: " + name)
    if profile not in ("desktop", "full-package"):
        raise ValueError("unknown VS Code dependency profile")
    # These are the only omitted ELF roots. Their original bytes remain in the
    # package, and a full-package check must still fail if their closure is absent.
    optional = {
        "resources/app/extensions/microsoft-authentication/dist/msal-node-runtime.node",
        "resources/app/extensions/microsoft-authentication/dist/libmsalruntime.so",
    }
    programs = ["/" + HOME + "/" + name for name in manifest["elf"]
                if profile == "full-package" or name not in optional]
    closure = validate_closure(root, programs, ("/usr/lib64", "/usr/lib", "/" + HOME))
    return {"profile": profile, "elf_roots": len(programs), "objects": len(closure),
            "omitted_optional": sorted(optional) if profile == "desktop" else [],
            "guest_execution_verified": False}


def main() -> None:
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "inspect", "stage", "verify"))
    parser.add_argument("root", type=Path, nargs="?")
    parser.add_argument("--cache", type=Path, default=ROOT / "out/vscode/cache")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--profile", choices=("desktop", "full-package"), default="desktop")
    arguments = parser.parse_args()
    lock = load_lock()
    if arguments.command == "fetch":
        print(fetch(arguments.cache, lock))
    else:
        if arguments.command in ("stage", "verify") and arguments.root is None:
            parser.error("stage/verify require an explicit local test root")
        if arguments.command == "stage":
            report = stage(arguments.root, arguments.cache, lock)
        elif arguments.command == "verify":
            report = validate(arguments.root, lock, profile=arguments.profile)
        else:
            report = inspect(arguments.cache, lock)
        result = json.dumps(report, indent=2) + "\n"
        if arguments.output:
            arguments.output.parent.mkdir(parents=True, exist_ok=True)
            arguments.output.write_text(result)
            print(arguments.output)
        else:
            print(result, end="")


if __name__ == "__main__":
    main()
