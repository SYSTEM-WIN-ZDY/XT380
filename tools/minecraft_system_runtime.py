#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage the reviewed dlopen dependency used by Minecraft's OSHI/JNA queries."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import tarfile
import tempfile
import urllib.request

try:
    from tools.build_guard import require_unlocked
    from tools.elf_runtime import Elf, GuestRoot, validate_closure
    from tools.terminal_runtime import digest, replace_file
    from tools.vscode_graphics_runtime import build_udev
except ModuleNotFoundError:
    from build_guard import require_unlocked
    from elf_runtime import Elf, GuestRoot, validate_closure
    from terminal_runtime import digest, replace_file
    from vscode_graphics_runtime import build_udev

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "resources/minecraft-client17/system-runtime.lock.json"
LIBUDEV_ARTIFACT = LOCK.with_name("libudev.so.1")
CACHE = Path(os.environ.get("BF_DIR", ROOT / "Bf")) / "minecraft-system-cache"
PROFILE = "minecraft-client-system-runtime"
LEGAL = "system/licenses/minecraft-client17/system-runtime/"
MANIFEST = LEGAL + "MANIFEST.json"
LIBRARIES = ("usr/lib/libudev.so.1", "usr/lib/libudev.so")
LIBRARY_PATH = ("/usr/lib", "/lib", "/lib64")


def load_lock(path=LOCK):
    lock = json.loads(Path(path).read_text())
    if (lock.get("schema") != 1 or lock.get("profile") != PROFILE or
            lock.get("architecture") != "x86_64"):
        raise ValueError("unsupported Minecraft system runtime profile")
    source = lock["source_library"]
    commit = source.get("commit", "")
    if (source.get("name") != "libudev-zero" or source.get("license") != "ISC" or
            not re.fullmatch("[0-9a-f]{40}", commit) or
            source.get("archive") != "libudev-zero-" + commit + ".tar.gz" or
            source.get("url") != "https://codeload.github.com/illiliti/libudev-zero/tar.gz/" + commit):
        raise ValueError("unreviewed Minecraft system runtime source")
    for value in (source.get("sha256"), source.get("binary_sha256"), lock.get("license_sha256")):
        if not isinstance(value, str) or not re.fullmatch("[0-9a-f]{64}", value):
            raise ValueError("invalid Minecraft system runtime hash")
    names = set()
    for entry in source["source_files"]:
        name = entry["path"]
        if (Path(name).name != name or name in names or entry.get("license") != "ISC" or
                not re.fullmatch("[0-9a-f]{64}", entry.get("sha256", ""))):
            raise ValueError("invalid reviewed libudev-zero source file")
        names.add(name)
    if names != {"udev.c", "udev.h", "udev_device.c", "udev_enumerate.c",
                 "udev_list.c", "udev_list.h", "udev_monitor.c"}:
        raise ValueError("unexpected libudev-zero compilation closure")
    if lock.get("library") != {"soname": "libudev.so.1", "needed": ["libc.so.6"],
                               "version_definition": "LIBUDEV_183"}:
        raise ValueError("unexpected libudev-zero ELF closure")
    return lock


def fetch(cache, lock):
    source = lock["source_library"]
    cache.mkdir(parents=True, exist_ok=True)
    target = cache / source["archive"]
    if target.is_file() and digest(target) == source["sha256"]:
        return
    with tempfile.NamedTemporaryFile(dir=cache, delete=False) as output:
        temporary = Path(output.name)
        try:
            with urllib.request.urlopen(source["url"], timeout=120) as response:
                data = response.read(4 * 1024 * 1024 + 1)
            if len(data) > 4 * 1024 * 1024 or hashlib.sha256(data).hexdigest() != source["sha256"]:
                raise ValueError("Minecraft system source checksum mismatch")
            output.write(data)
            output.flush()
            os.replace(temporary, target)
        finally:
            temporary.unlink(missing_ok=True)


def legal_files(cache, lock):
    source = lock["source_library"]
    archive = cache / source["archive"]
    if not archive.is_file() or digest(archive) != source["sha256"]:
        raise ValueError("missing or damaged reviewed libudev-zero source")
    expected = "libudev-zero-" + source["commit"] + "/LICENSE"
    with tarfile.open(archive) as members:
        licenses = [m for m in members if m.name == expected]
        if len(licenses) != 1 or not licenses[0].isfile() or licenses[0].size > 65536:
            raise ValueError("invalid libudev-zero license member")
        notice = members.extractfile(licenses[0]).read()
    if hashlib.sha256(notice).hexdigest() != lock["license_sha256"]:
        raise ValueError("libudev-zero license changed")
    return {LEGAL + "libudev-zero/LICENSE": notice,
            LEGAL + "SOURCE.md": (ROOT / "resources/minecraft-client17/SYSTEM_SOURCE.md").read_bytes()}


def payload(cache, lock):
    files = legal_files(cache, lock)
    # Keep the shared cache read-only. Verify the audited source closure and
    # stage its exact previously qualified binary, independent of host tools.
    source = lock["source_library"]
    with tempfile.TemporaryDirectory(prefix="minecraft-udev-") as temporary:
        review = Path(temporary)
        shutil.copyfile(cache / source["archive"], review / source["archive"])
        binary, notices = build_udev(review, source, binary_file=LIBUDEV_ARTIFACT)
    elf = Elf(binary)
    if (hashlib.sha256(binary).hexdigest() != lock["source_library"]["binary_sha256"] or
            elf.soname != lock["library"]["soname"] or elf.needed != lock["library"]["needed"] or
            lock["library"]["version_definition"] not in elf.provides or
            notices.get("libudev-zero/LICENSE") != files[LEGAL + "libudev-zero/LICENSE"]):
        raise ValueError("reviewed libudev-zero output or license differs")
    # JNA dlopens the unversioned name. Byte-identical files also work on FAT32
    # and avoid depending on a guest ldconfig cache or symlink support.
    files.update({name: binary for name in LIBRARIES})
    return files


def check_root(root):
    if root.is_symlink() or root.resolve() == Path("/"):
        raise ValueError("Minecraft system runtime requires an owned guest staging root")
    for name in ("usr", "usr/lib", "system", "system/licenses", "system/licenses/minecraft-client17"):
        if (root / name).is_symlink():
            raise ValueError("symlink parent in Minecraft system runtime destination")


def expected_record(root, cache, lock):
    files = {name: hashlib.sha256(data).hexdigest() for name, data in legal_files(cache, lock).items()}
    files.update({name: lock["source_library"]["binary_sha256"] for name in LIBRARIES})
    closure = validate_closure(root, ["/" + name for name in LIBRARIES], LIBRARY_PATH)
    return {"schema": 1, "profile": PROFILE,
            "lock_sha256": hashlib.sha256(json.dumps(lock, sort_keys=True).encode()).hexdigest(),
            "files": files, "closure": closure, "guest_execution_verified": False}


def stage(root, cache, lock):
    check_root(root)
    files = payload(cache, lock)
    guest = GuestRoot(root)
    # Validate the installed libc before changing anything. libudev-zero's
    # reviewed DSO has exactly this one DT_NEEDED dependency.
    validate_closure(root, ["/usr/lib/libc.so.6"], LIBRARY_PATH)
    libc = Elf(guest.resolve("/usr/lib/libc.so.6")[1].read_bytes())
    required = Elf(files[LIBRARIES[0]]).requires.get("libc.so.6", set())
    if not required <= libc.provides:
        raise ValueError("guest libc lacks required libudev-zero symbol versions")
    for name, data in files.items():
        try:
            installed = guest.resolve(name)[1]
        except FileNotFoundError:
            continue
        if digest(installed) != hashlib.sha256(data).hexdigest():
            raise ValueError("conflicting installed Minecraft system runtime file: " + name)
    for name, data in files.items():
        replace_file(root, name, data, 0o755 if name in LIBRARIES else 0o644)
    record = expected_record(root, cache, lock)
    replace_file(root, MANIFEST, (json.dumps(record, indent=2) + "\n").encode(), 0o644)
    return verify(root, cache, lock)


def verify(root, cache, lock):
    check_root(root)
    record = expected_record(root, cache, lock)
    guest = GuestRoot(root)
    for name, expected in record["files"].items():
        path = guest.resolve(name)[1]
        if digest(path) != expected:
            raise ValueError("Minecraft system runtime installed file changed: " + name)
        if name in LIBRARIES and not path.stat().st_mode & 0o111:
            raise ValueError("Minecraft system runtime executable permission missing")
    if json.loads(guest.resolve(MANIFEST)[1].read_text()) != record:
        raise ValueError("Minecraft system runtime installed manifest mismatch")
    return record


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "stage", "verify"))
    parser.add_argument("--root", type=Path)
    parser.add_argument("--cache", type=Path, default=CACHE)
    args = parser.parse_args()
    lock = load_lock()
    if args.command == "fetch":
        fetch(args.cache, lock)
        return
    if args.root is None:
        parser.error("stage and verify require --root")
    print(json.dumps((stage if args.command == "stage" else verify)(args.root, args.cache, lock), indent=2))


if __name__ == "__main__":
    main()
