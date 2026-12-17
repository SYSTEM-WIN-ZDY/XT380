#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fetch and stage an optional, unchanged Minecraft Java server."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import tempfile
import urllib.request

try:
    from tools import jdk_runtime
    from tools.build_guard import require_unlocked
except ModuleNotFoundError:
    import jdk_runtime
    from build_guard import require_unlocked

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "resources/minecraft17/runtime.lock.json"
MANIFEST = "usr/share/minecraft/XJ380-MANIFEST.json"


def load_lock(path=LOCK):
    lock = json.loads(Path(path).read_text())
    if (lock.get("schema") != 1 or lock.get("version") != "1.20.4" or lock.get("java_major") != 17
            or lock.get("home") != "usr/share/minecraft/1.20.4"
            or lock.get("archive") != "minecraft_server.1.20.4.jar"):
        raise ValueError("unsupported Minecraft runtime identity")
    for key, length in (("sha1", 40), ("sha256", 64)):
        value = lock.get(key)
        if not isinstance(value, str) or len(value) != length or any(c not in "0123456789abcdef" for c in value):
            raise ValueError("invalid Minecraft " + key)
    if type(lock.get("size")) is not int or not 0 < lock["size"] <= 128 * 1024 * 1024:
        raise ValueError("invalid Minecraft archive size")
    if lock.get("url") != "https://piston-data.mojang.com/v1/objects/" + lock["sha1"] + "/server.jar":
        raise ValueError("Minecraft archive must use the pinned official object URL")
    return lock


def cache_path():
    return Path(os.environ.get("MINECRAFT_CACHEDIR", str(ROOT / "Bf/minecraft-cache")))


def verify_archive(path, lock):
    if path.stat().st_size != lock["size"]:
        raise ValueError("Minecraft archive size mismatch")
    for algorithm in ("sha1", "sha256"):
        hasher = hashlib.new(algorithm)
        with path.open("rb") as stream:
            for block in iter(lambda: stream.read(1024 * 1024), b""):
                hasher.update(block)
        if hasher.hexdigest() != lock[algorithm]:
            raise ValueError("Minecraft archive checksum mismatch: " + algorithm)


def fetch(cache, lock):
    cache.mkdir(parents=True, exist_ok=True)
    archive = cache / lock["archive"]
    if archive.is_file():
        try:
            verify_archive(archive, lock)
            return archive
        except ValueError:
            pass
    with tempfile.NamedTemporaryFile(dir=cache, delete=False) as stream:
        temporary = Path(stream.name)
        try:
            with urllib.request.urlopen(lock["url"], timeout=120) as response:
                remaining = lock["size"] + 1
                while remaining:
                    block = response.read(min(remaining, 1024 * 1024))
                    if not block:
                        break
                    stream.write(block)
                    remaining -= len(block)
            stream.flush()
            verify_archive(temporary, lock)
            os.replace(temporary, archive)
        finally:
            temporary.unlink(missing_ok=True)
    return archive


def stage(root, cache, lock):
    archive = cache / lock["archive"]
    verify_archive(archive, lock)
    files = {}
    sources = ((archive, lock["home"] + "/server.jar", 0o644),
               (ROOT / "resources/minecraft17/minecraft17", "usr/bin/minecraft17", 0o755),
               (ROOT / "resources/minecraft17/SOURCE.md", "usr/share/minecraft/SOURCE.md", 0o644))
    for source, name, mode in sources:
        jdk_runtime.replace_file(root, name, source.read_bytes(), mode)
        files["/" + name] = jdk_runtime.digest(root / name)
    record = {"schema": 1, "version": lock["version"], "java_major": 17, "sha256": lock["sha256"],
              "unchanged_server": True, "files": files}
    jdk_runtime.replace_file(root, MANIFEST, (json.dumps(record, indent=2) + "\n").encode(), 0o644)
    return record


def validate(root, lock):
    record = json.loads((root / MANIFEST).read_text())
    if record.get("version") != lock["version"] or record.get("sha256") != lock["sha256"]:
        raise ValueError("Minecraft manifest identity mismatch")
    verify_archive(root / lock["home"] / "server.jar", lock)
    for name in ("/" + lock["home"] + "/server.jar", "/usr/bin/minecraft17", "/usr/share/minecraft/SOURCE.md"):
        if record.get("files", {}).get(name) != jdk_runtime.digest(root / name.lstrip("/")):
            raise ValueError("Minecraft installed file mismatch: " + name)
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "stage", "verify"))
    parser.add_argument("root", nargs="?", type=Path)
    args = parser.parse_args()
    require_unlocked(ROOT)
    lock = load_lock()
    if args.command == "fetch":
        print(fetch(cache_path(), lock))
    else:
        if args.root is None:
            parser.error("root is required for stage/verify")
        record = stage(args.root, cache_path(), lock) if args.command == "stage" else validate(args.root, lock)
        print(json.dumps(record, indent=2))


if __name__ == "__main__":
    main()
