#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Fetch and stage the unchanged Linux Minecraft client and its complete assets.

The SHA-256 pinned official version document supplies every artifact identity.
No account/session data is requested, stored or fabricated by this tool.
"""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import json
import os
from pathlib import Path, PurePosixPath
import re
import ssl
import sys
import tempfile
import time
import urllib.error
import urllib.request

try:
    from tools.build_guard import require_unlocked
    from tools.jdk_runtime import replace_file
except ModuleNotFoundError:
    from build_guard import require_unlocked
    from jdk_runtime import replace_file

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "resources/minecraft-client17/runtime.lock.json"
CACHE = Path(os.environ.get("MINECRAFT_CLIENT_CACHEDIR",
                            Path(os.environ.get("BF_DIR", ROOT / "Bf")) / "minecraft-cache/client"))
MANIFEST = "system/licenses/minecraft-client17/MANIFEST.json"
LAUNCHER_FILES = {
    "minecraft-client17": ("usr/bin/minecraft-client17", 0o755),
    "Xj380MinecraftClient.java": ("usr/share/minecraft-client/1.20.4/Xj380MinecraftClient.java", 0o644),
    "minecraft-client17.desktop": ("apps/minecraft-client17.desktop", 0o644),
    "minecraft-demo17.desktop": ("apps/minecraft-demo17.desktop", 0o644),
}


def safe_name(name):
    path = PurePosixPath(name)
    if (not path.parts or path.is_absolute() or ".." in path.parts or "\\" in name or ":" in name or
            str(path) != name or any(ord(c) < 32 for c in name)):
        raise ValueError("unsafe Minecraft client path")
    return name


def valid_hash(value, size):
    return isinstance(value, str) and re.fullmatch("[0-9a-f]{%d}" % size, value) is not None


def load_lock(path=LOCK):
    lock = json.loads(Path(path).read_text())
    if (lock.get("schema") != 1 or lock.get("version") != "1.20.4" or
            lock.get("architecture") != "x86_64" or lock.get("java_major") != 17 or
            lock.get("home") != "usr/share/minecraft-client/1.20.4"):
        raise ValueError("unsupported Minecraft client profile")
    identity = lock["metadata"]
    if (not valid_hash(identity.get("sha1"), 40) or not valid_hash(identity.get("sha256"), 64) or
            type(identity.get("size")) is not int or not 0 < identity["size"] <= 1024 * 1024 or
            identity.get("url") != "https://piston-meta.mojang.com/v1/packages/" + identity["sha1"] + "/1.20.4.json"):
        raise ValueError("invalid official Minecraft version identity")
    return lock


def verify_file(path, identity):
    if path.stat().st_size != identity["size"]:
        raise ValueError("Minecraft client size mismatch: " + str(path))
    hashes = {key: hashlib.new(key) for key in ("sha1", "sha256")}
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(64 * 1024), b""):
            for value in hashes.values():
                value.update(block)
    for key, value in hashes.items():
        if key in identity and value.hexdigest() != identity[key]:
            raise ValueError("Minecraft client checksum mismatch: " + str(path))
    return hashes["sha256"].hexdigest()


def mode_matches(root, path, expected):
    """Check launcher permissions, including metadata-less Windows mounts.

    DrvFs mounts with metadata disabled report every regular file as 0777 even
    after chmod.  Keep exact mode checks on normal filesystems and accept that
    representation only after a same-root probe proves mode bits are hidden.
    """
    actual = path.stat().st_mode & 0o777
    if actual == expected:
        return True
    if actual != 0o777:
        return False
    descriptor, probe_name = tempfile.mkstemp(prefix=".xj380-mode-probe-", dir=root)
    probe = Path(probe_name)
    try:
        os.close(descriptor)
        probe.chmod(0o640)
        return (probe.stat().st_mode & 0o777) == 0o777
    except OSError:
        return False
    finally:
        probe.unlink(missing_ok=True)


def fetch_once(cache, name, identity):
    target = cache / safe_name(name)
    if target.is_file():
        try:
            verify_file(target, identity)
            return target
        except ValueError:
            pass
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=target.parent, delete=False) as stream:
        temporary = Path(stream.name)
        try:
            with urllib.request.urlopen(identity["url"], timeout=120) as response:
                remaining = identity["size"] + 1
                while remaining:
                    block = response.read(min(remaining, 64 * 1024))
                    if not block:
                        break
                    stream.write(block)
                    remaining -= len(block)
            stream.flush()
            verify_file(temporary, identity)
            os.replace(temporary, target)
        finally:
            temporary.unlink(missing_ok=True)
    return target


def fetch_file(cache, name, identity):
    for attempt in range(4):
        try:
            return fetch_once(cache, name, identity)
        except (urllib.error.URLError, http.client.HTTPException, TimeoutError, ConnectionError, ssl.SSLError) as error:
            if isinstance(error, urllib.error.HTTPError) and error.code != 429 and not 500 <= error.code < 600:
                raise
            if attempt == 3:
                raise
            print("Retrying official Minecraft input after transport failure: " + name, file=sys.stderr)
            time.sleep(0.25 * (2 ** attempt))


def allowed_library(library):
    allowed = "rules" not in library
    for rule in library.get("rules", []):
        if set(rule) - {"action", "os"} or rule.get("action") not in ("allow", "disallow"):
            raise ValueError("unsupported Minecraft library rule")
        platform = rule.get("os", {})
        if set(platform) - {"name", "arch"}:
            raise ValueError("unsupported Minecraft library OS rule")
        if (platform.get("name", "linux") == "linux" and
                re.fullmatch(platform.get("arch", ".*"), "x86_64") is not None):
            allowed = rule["action"] == "allow"
    return allowed


def artifact(spec, expected_url):
    if (type(spec.get("size")) is not int or not 0 < spec["size"] <= 256 * 1024 * 1024 or
            not valid_hash(spec.get("sha1"), 40) or spec.get("url") != expected_url):
        raise ValueError("invalid official Minecraft artifact")
    return {key: spec[key] for key in ("url", "size", "sha1")}


def plan(cache, lock):
    metadata_path = cache / "version.json"
    verify_file(metadata_path, lock["metadata"])
    metadata = json.loads(metadata_path.read_text())
    if (metadata.get("id") != lock["version"] or metadata.get("javaVersion", {}).get("majorVersion") != 17 or
            metadata.get("mainClass") != "net.minecraft.client.main.Main"):
        raise ValueError("Minecraft client entry point changed")
    client = metadata["downloads"]["client"]
    files = {"client.jar": artifact(client, "https://piston-data.mojang.com/v1/objects/" + client["sha1"] + "/client.jar")}
    classpath = []
    for library in metadata["libraries"]:
        if not allowed_library(library):
            continue
        item = library["downloads"]["artifact"]
        name = "libraries/" + safe_name(item["path"])
        if name in files:
            raise ValueError("duplicate Minecraft library destination")
        files[name] = artifact(item, "https://libraries.minecraft.net/" + item["path"])
        classpath.append(name)
    index = metadata["assetIndex"]
    if index.get("id") != "12":
        raise ValueError("Minecraft asset index changed")
    files["assets/indexes/12.json"] = artifact(index, "https://piston-meta.mojang.com/v1/packages/" + index["sha1"] + "/12.json")
    return {"files": files, "classpath": [*classpath, "client.jar"], "main_class": metadata["mainClass"],
            "asset_index": "12", "asset_bytes": index["totalSize"], "library_count": len(classpath)}


def asset_files(cache, planned):
    index_name = "assets/indexes/12.json"
    index_path = cache / index_name
    verify_file(index_path, planned["files"][index_name])
    index = json.loads(index_path.read_text())
    if index.get("virtual") or index.get("map_to_resources"):
        raise ValueError("unsupported legacy Minecraft asset layout")
    objects = {}
    total = 0
    for name, spec in index["objects"].items():
        safe_name(name)
        checksum = spec.get("hash")
        if not valid_hash(checksum, 40):
            raise ValueError("invalid Minecraft asset object hash")
        total += spec["size"]
        relative = "assets/objects/" + checksum[:2] + "/" + checksum
        item = artifact({"url": "https://resources.download.minecraft.net/" + checksum[:2] + "/" + checksum,
                         "sha1": checksum, "size": spec["size"]},
                        "https://resources.download.minecraft.net/" + checksum[:2] + "/" + checksum)
        if relative in objects and objects[relative] != item:
            raise ValueError("conflicting Minecraft asset object")
        objects[relative] = item
    if total != planned["asset_bytes"]:
        raise ValueError("Minecraft asset total differs from version document")
    return objects


def fetch(cache, lock, *, bootstrap_only=False):
    fetch_file(cache, "version.json", lock["metadata"])
    planned = plan(cache, lock)
    for name, spec in planned["files"].items():
        fetch_file(cache, name, spec)
    assets = asset_files(cache, planned)
    if not bootstrap_only:
        # Asset hashes are deduplicated first, so concurrent downloads never
        # replace the same destination. Bound both connections and buffers.
        with ThreadPoolExecutor(max_workers=4) as workers:
            for count, _ in enumerate(workers.map(lambda item: fetch_file(cache, *item), assets.items()), 1):
                if count % 128 == 0 or count == len(assets):
                    print("Verified Minecraft assets: %d/%d" % (count, len(assets)), file=sys.stderr)
    return {"version": lock["version"], "library_count": planned["library_count"],
            "bootstrap_bytes": sum(spec["size"] for spec in planned["files"].values()),
            "asset_objects": len(assets), "asset_bytes": sum(spec["size"] for spec in assets.values()),
            "assets_fetched": not bootstrap_only}


def installed_files(cache, lock):
    planned = plan(cache, lock)
    files = {"version.json": lock["metadata"], **planned["files"], **asset_files(cache, planned)}
    return planned, files


def stage(root, cache, lock):
    planned, files = installed_files(cache, lock)
    # Validate the entire input closure before replacing any installed file.
    identities = {name: verify_file(cache / name, spec) for name, spec in files.items()}
    record = {"schema": 1, "version": lock["version"], "java_major": 17, "assets_complete": True,
              "unchanged_client": True, "library_count": planned["library_count"], "files": {}}
    for name in files:
        destination = lock["home"] + "/" + name
        replace_file(root, destination, (cache / name).read_bytes(), 0o644)
        record["files"]["/" + destination] = verify_file(root / destination, files[name])
        if record["files"]["/" + destination] != identities[name]:
            raise ValueError("Minecraft artifact changed during staging")
    classpath = ":".join("/" + lock["home"] + "/" + name for name in planned["classpath"]) + "\n"
    replace_file(root, lock["home"] + "/classpath.txt", classpath.encode(), 0o644)
    record["launcher_files"] = {}
    for source_name, (destination, mode) in LAUNCHER_FILES.items():
        data = (ROOT / "resources/minecraft-client17" / source_name).read_bytes()
        replace_file(root, destination, data, mode)
        record["launcher_files"]["/" + destination] = hashlib.sha256(data).hexdigest()
    source = ROOT / "resources/minecraft-client17/SOURCE.md"
    replace_file(root, "system/licenses/minecraft-client17/SOURCE.md", source.read_bytes(), 0o644)
    replace_file(root, MANIFEST, (json.dumps(record, indent=2) + "\n").encode(), 0o644)
    return record


def verify(root, cache, lock):
    planned, files = installed_files(cache, lock)
    record = json.loads((root / MANIFEST).read_text())
    expected = {"/" + lock["home"] + "/" + name: verify_file(root / lock["home"] / name, spec)
                for name, spec in files.items()}
    if (record.get("schema") != 1 or record.get("version") != lock["version"] or record.get("java_major") != 17 or
            record.get("assets_complete") is not True or record.get("unchanged_client") is not True or
            record.get("library_count") != planned["library_count"] or record.get("files") != expected):
        raise ValueError("Minecraft client installed manifest mismatch")
    classpath = ":".join("/" + lock["home"] + "/" + name for name in planned["classpath"]) + "\n"
    if (root / lock["home"] / "classpath.txt").read_text() != classpath:
        raise ValueError("Minecraft client classpath changed")
    launchers = {}
    for source_name, (destination, mode) in LAUNCHER_FILES.items():
        installed = root / destination
        source = ROOT / "resources/minecraft-client17" / source_name
        if installed.read_bytes() != source.read_bytes() or not mode_matches(root, installed, mode):
            raise ValueError("Minecraft client launcher changed: " + destination)
        launchers["/" + destination] = hashlib.sha256(source.read_bytes()).hexdigest()
    if record.get("launcher_files") != launchers:
        raise ValueError("Minecraft client launcher manifest mismatch")
    if ((root / "system/licenses/minecraft-client17/SOURCE.md").read_bytes() !=
            (ROOT / "resources/minecraft-client17/SOURCE.md").read_bytes()):
        raise ValueError("Minecraft client source notice changed")
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("plan", "fetch", "stage", "verify"))
    parser.add_argument("root", nargs="?", type=Path)
    parser.add_argument("--cache", type=Path, default=CACHE)
    parser.add_argument("--bootstrap-only", action="store_true", help="fetch JARs/index only; cannot stage an incomplete client")
    args = parser.parse_args()
    require_unlocked(ROOT)
    lock = load_lock()
    if args.bootstrap_only and args.command != "fetch":
        parser.error("--bootstrap-only applies only to fetch")
    if args.command == "fetch":
        result = fetch(args.cache, lock, bootstrap_only=args.bootstrap_only)
    elif args.command == "plan":
        result = plan(args.cache, lock)
    else:
        if args.root is None:
            parser.error("stage/verify requires an explicit guest root")
        result = (stage if args.command == "stage" else verify)(args.root, args.cache, lock)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
