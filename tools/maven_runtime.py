#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage a pinned, unchanged Maven distribution and a source-only Java project."""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import tarfile
import tempfile
import urllib.request

try:
    from tools import jdk_runtime
except ModuleNotFoundError:
    import jdk_runtime

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "resources/maven17/runtime.lock.json"
MANIFEST = "usr/share/maven/XJ380-MANIFEST.json"


def load_lock():
    lock = json.loads(LOCK.read_text())
    if (lock.get("schema") != 1 or lock.get("version") != "3.10.1"
            or lock.get("home") != "usr/share/maven/apache-maven-3.10.1"
            or lock.get("archive") != "apache-maven-3.10.1-bin.tar.gz"
            or len(lock.get("sha256", "")) != 64 or len(lock.get("sha512", "")) != 128):
        raise ValueError("unsupported Maven runtime lock")
    return lock


def cache_path():
    return Path(os.environ.get("MAVEN_CACHEDIR", str(ROOT / "Bf/maven-cache")))


def checked_archive(cache, lock):
    archive = cache / lock["archive"]
    if not archive.is_file():
        raise ValueError("missing locked Maven archive; run python3 tools/maven_runtime.py fetch")
    data = archive.read_bytes()
    if (hashlib.sha256(data).hexdigest() != lock["sha256"]
            or hashlib.sha512(data).hexdigest() != lock["sha512"]):
        raise ValueError("Maven archive checksum mismatch")
    return archive


def fetch(cache, lock):
    cache.mkdir(parents=True, exist_ok=True)
    try:
        return checked_archive(cache, lock)
    except ValueError:
        pass
    with tempfile.TemporaryDirectory(prefix="maven-download-", dir=cache) as temporary:
        work = Path(temporary)
        archive = work / lock["archive"]
        with urllib.request.urlopen(lock["url"], timeout=120) as response, archive.open("wb") as stream:
            shutil.copyfileobj(response, stream)
        checked_archive(work, lock)
        os.replace(archive, cache / lock["archive"])
    return cache / lock["archive"]


def stage(root, cache, lock):
    archive = checked_archive(cache, lock)
    files = {}
    prefix = "apache-maven-" + lock["version"]
    # Validate every path and type before replacing any installed file.
    with tarfile.open(archive, "r:gz") as package:
        members = package.getmembers()
        seen = set()
        for member in members:
            parts = PurePosixPath(member.name).parts
            if (not parts or member.name.startswith("/") or ".." in parts or parts[0] != prefix
                    or not (member.isdir() or member.isfile()) or member.name in seen):
                raise ValueError("unsafe Maven archive member: " + member.name)
            seen.add(member.name)
        for member in members:
            relative = PurePosixPath(*PurePosixPath(member.name).parts[1:]).as_posix()
            name = lock["home"] + ("/" + relative if relative != "." else "")
            if member.isdir():
                jdk_runtime.make_directory(root, name)
            else:
                with package.extractfile(member) as stream:
                    jdk_runtime.replace_file(root, name, stream.read(), member.mode)
                files["/" + name] = jdk_runtime.digest(root / name)
    for source, destination, mode in (
            (ROOT / "resources/maven17/mvn17", "usr/bin/mvn17", 0o755),
            (ROOT / "resources/maven17/jdk17-maven-regression", "usr/bin/jdk17-maven-regression", 0o755),
            (ROOT / "resources/maven17/SOURCE.md", "usr/share/maven/XJ380-SOURCE.md", 0o644)):
        jdk_runtime.replace_file(root, destination, source.read_bytes(), mode)
        files["/" + destination] = jdk_runtime.digest(root / destination)
    project = ROOT / "resources/maven17/project"
    for source in sorted(project.rglob("*")):
        if source.is_file():
            destination = "apps/java/ledger-service/" + source.relative_to(project).as_posix()
            jdk_runtime.replace_file(root, destination, source.read_bytes(), 0o644)
            files["/" + destination] = jdk_runtime.digest(root / destination)
    manifest = {"schema": 1, "runtime": lock, "files": files}
    jdk_runtime.replace_file(root, MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)


def validate(root, lock):
    manifest = json.loads((root / MANIFEST).read_text())
    if manifest["runtime"] != lock:
        raise ValueError("Maven manifest does not match runtime lock")
    guest = jdk_runtime.GuestRoot(root)
    for name, expected in manifest["files"].items():
        if jdk_runtime.digest(guest.resolve(name)[1]) != expected:
            raise ValueError("Maven content mismatch: " + name)
    for name in ("bin/mvn", "LICENSE", "NOTICE", "lib/jakarta.annotation-api.license",
                 "lib/org.eclipse.sisu.inject.license", "lib/org.eclipse.sisu.plexus.license"):
        if "/" + lock["home"] + "/" + name not in manifest["files"]:
            raise ValueError("missing Maven program or license: " + name)
    jdk_runtime.validate(root, jdk_runtime.load_lock())
    return {"version": lock["version"], "files": len(manifest["files"]), "unchanged_distribution": True}


def main():
    jdk_runtime.require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "stage", "verify"))
    parser.add_argument("root", type=Path, nargs="?")
    args = parser.parse_args()
    lock = load_lock()
    if args.command == "fetch":
        print(fetch(cache_path(), lock))
    elif args.root is None:
        parser.error("stage/verify requires a staging root")
    elif args.command == "stage":
        stage(args.root, cache_path(), lock)
    else:
        print(json.dumps(validate(args.root, lock), indent=2))


if __name__ == "__main__":
    main()
