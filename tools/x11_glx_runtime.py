#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage an independently pinned GLX overlay on the existing Xwayland runtime.

Only unchanged, dynamically replaceable Linux libraries enter the guest. The
Wayland Mesa lock and the SHM X11 lock remain independent of this optional overlay.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request

try:
    from tools import x11_runtime
    from tools.build_guard import require_unlocked
    from tools.elf_runtime import Elf, GuestRoot, validate_closure
    from tools.terminal_runtime import make_directory, package_command, replace_file
    from tools.vscode_graphics_runtime import reviewed_notices
except ModuleNotFoundError:
    import x11_runtime
    from build_guard import require_unlocked
    from elf_runtime import Elf, GuestRoot, validate_closure
    from terminal_runtime import make_directory, package_command, replace_file
    from vscode_graphics_runtime import reviewed_notices

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "tools/x11_glx_runtime.lock.json"
CACHE = Path(os.environ.get("BF_DIR", ROOT / "Bf")) / "x11-glx-cache"
MANIFEST = "system/licenses/x11-glx/MANIFEST.json"
LEGAL = "system/licenses/x11-glx/"
PROFILE = "rootless-xwayland-glx-virgl"
ALIASES = {"usr/lib/dri/swrast_dri.so": "../libdril_dri.so",
           "usr/lib/dri/virtio_gpu_dri.so": "../libdril_dri.so",
           "usr/lib/gbm/dri_gbm.so": "../dri_gbm.so"}
ROOTS = ["/usr/lib/libGL.so.1", "/usr/lib/libGLX_mesa.so.0", "/usr/lib/libEGL_mesa.so.0",
         "/usr/lib/dri/virtio_gpu_dri.so", "/usr/lib/dri/swrast_dri.so", "/usr/lib/gbm/dri_gbm.so",
         "/usr/lib/libXcursor.so.1", "/usr/lib/libXi.so.6", "/usr/lib/libXinerama.so.1",
         "/usr/lib/libXrandr.so.2", "/usr/lib/libXrender.so.1", "/usr/lib/libXfixes.so.3"]


def digest(path):
    # Keep host DrvFS I/O bounded under concurrent VM memory pressure.
    value = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(64 * 1024):
            value.update(block)
    return value.hexdigest()


def checksum(value):
    if not isinstance(value, str) or len(value) != 64 or any(c not in "0123456789abcdef" for c in value):
        raise ValueError("invalid X11 GLX SHA-256")


def validate_lock(lock):
    if (lock.get("schema") != 1 or lock.get("architecture") != "x86_64" or
            lock.get("profile") != PROFILE or lock.get("aliases") != ALIASES or lock.get("roots") != ROOTS):
        raise ValueError("unsupported X11 GLX runtime profile")
    checksum(lock.get("base_x11_lock_sha256"))
    packages = {p["name"]: p for p in lock["packages"]}
    if len(packages) != len(lock["packages"]):
        raise ValueError("duplicate X11 GLX package")
    for item in [*lock["packages"], *lock["source_reviews"], *lock["standalone_notices"]]:
        if x11_runtime.safe(item["archive"]) != PurePosixPath(item["archive"]).name:
            raise ValueError("invalid X11 GLX archive name")
        checksum(item["sha256"])
    for package in packages.values():
        choice = package.get("license_choice", "")
        if not choice or ("GPL" in choice and "LGPL" not in choice and "WITH GCC-exception-3.1" not in choice):
            raise ValueError("unreviewed X11 GLX license: " + package["name"])
        if not package.get("source_revision") or not package.get("url"):
            raise ValueError("missing X11 GLX provenance")
    for kind, prefix in (("files", "usr/"), ("sdk_files", "usr/include/"), ("package_notices", "")):
        for name, spec in lock[kind].items():
            if x11_runtime.safe(name) != name or not name.startswith(prefix) or spec["package"] not in packages:
                raise ValueError("invalid X11 GLX selected file")
            x11_runtime.safe(spec["member"])
            checksum(spec["sha256"])
            if not 0 < spec["size"] <= 256 * 1024 * 1024:
                raise ValueError("invalid X11 GLX selected size")
    # License records are required inputs, including for packages which do not
    # ship their own notice. Removing all legal records must not verify green.
    legal_records = {"upstream/" + notice["destination"] for review in lock["source_reviews"]
                     for notice in review["notices"]}
    legal_records.update("upstream/" + notice["destination"] for notice in lock["standalone_notices"])
    for spec in packages.values():
        requirements = spec.get("required_notices", [])
        if not requirements or not set(requirements) <= (set(lock["package_notices"]) | legal_records):
            raise ValueError("missing X11 GLX license record: " + spec["name"])
    if not set(lock.get("required_upstream_notices", [])) <= legal_records or not legal_records:
        raise ValueError("missing reviewed X11 GLX upstream notice")
    return lock


def load_lock(path=LOCK):
    return validate_lock(json.loads(path.read_text()))


def inputs(lock):
    return [*lock["packages"], *lock["source_reviews"], *lock["standalone_notices"]]


def fetch(cache, lock):
    cache.mkdir(parents=True, exist_ok=True)
    for item in inputs(lock):
        target = cache / item["archive"]
        if target.is_file() and digest(target) == item["sha256"]:
            continue
        # Reuse only archives whose bytes match this independent lock. No host
        # library, installed package database or unpinned substitute is used.
        existing = next((d / item["archive"] for d in (CACHE.with_name("mesa-cache"), x11_runtime.CACHE)
                         if (d / item["archive"]).is_file() and digest(d / item["archive"]) == item["sha256"]), None)
        with tempfile.NamedTemporaryFile(dir=cache, delete=False) as output:
            temporary = Path(output.name)
            try:
                if existing:
                    with existing.open("rb") as source:
                        shutil.copyfileobj(source, output)
                else:
                    with urllib.request.urlopen(item["url"], timeout=60) as source:
                        shutil.copyfileobj(source, output)
                output.flush()
                if digest(temporary) != item["sha256"]:
                    raise ValueError("X11 GLX archive mismatch: " + item["archive"])
                temporary.replace(target)
            finally:
                temporary.unlink(missing_ok=True)


def payload(cache, lock, *, sdk=False):
    validate_lock(lock)
    for item in inputs(lock):
        archive = cache / item["archive"]
        if not archive.is_file() or digest(archive) != item["sha256"]:
            raise ValueError("missing or damaged X11 GLX input: " + item["archive"])
    notices = {} if sdk else reviewed_notices(cache, lock)
    selected = dict(lock["sdk_files"] if sdk else lock["files"])
    if not sdk:
        selected.update({LEGAL + name: spec for name, spec in lock["package_notices"].items()})
    result = {}
    for package in lock["packages"]:
        members = {x11_runtime.safe(spec["member"]): (name, spec) for name, spec in selected.items()
                   if spec["package"] == package["name"]}
        if not members:
            continue
        found = set()
        with subprocess.Popen(package_command(package, cache / package["archive"]), stdout=subprocess.PIPE) as proc:
            with tarfile.open(fileobj=proc.stdout, mode="r|") as stream:
                for member in stream:
                    if member.isdir() and member.name in (".", "./"):
                        continue
                    name = x11_runtime.safe(member.name)
                    if name not in members:
                        continue
                    destination, spec = members[name]
                    if not member.isfile() or member.size != spec["size"] or name in found:
                        raise ValueError("invalid X11 GLX package member: " + name)
                    data = stream.extractfile(member).read()
                    if hashlib.sha256(data).hexdigest() != spec["sha256"]:
                        raise ValueError("X11 GLX member mismatch: " + name)
                    if destination.startswith("usr/lib/"):
                        binary = Elf(data)
                        if binary.soname != spec["soname"] or binary.needed != spec["needed"]:
                            raise ValueError("X11 GLX ELF metadata mismatch: " + destination)
                    result[destination] = data
                    found.add(name)
            if proc.wait() or found != set(members):
                raise ValueError("incomplete X11 GLX package: " + package["name"])
    result.update({LEGAL + "upstream/" + name: data for name, data in notices.items()})
    if not sdk:
        result[LEGAL + "SOURCE.md"] = (ROOT / "resources/linux-gui/X11_GLX_SOURCE.md").read_bytes()
    return result


def check_base(root, lock):
    if root.is_symlink() or root.resolve() == Path("/"):
        raise ValueError("X11 GLX requires an owned staging root")
    if digest(x11_runtime.LOCK) != lock["base_x11_lock_sha256"]:
        raise ValueError("X11 GLX base lock changed; review overlay compatibility")
    # Verify the installed base, rather than silently replacing an unrelated
    # libc/Xwayland/GLVND during an overlay install.
    x11_runtime.verify(root, x11_runtime.CACHE, x11_runtime.load_lock())


def stage(root, cache, lock):
    check_base(root, lock)
    files = payload(cache, lock)
    guest = GuestRoot(root)
    for name, data in files.items():
        # This first-party integration guide follows the current staging tool;
        # the pinned binary and upstream notice inputs remain immutable.
        if name == LEGAL + "SOURCE.md":
            continue
        try:
            _, path = guest.resolve(name)
        except FileNotFoundError:
            continue
        if digest(path) != hashlib.sha256(data).hexdigest():
            raise ValueError("conflicting X11 GLX installed file: " + name)
    for name, target in ALIASES.items():
        path = root / name
        if (path.exists() or path.is_symlink()) and (not path.is_symlink() or path.readlink().as_posix() != target):
            raise ValueError("conflicting X11 GLX driver alias: " + name)
    for name, data in files.items():
        replace_file(root, name, data, 0o755 if data.startswith(b"\x7fELF") else 0o644)
    for name, target in ALIASES.items():
        path = root / name
        make_directory(root, str(PurePosixPath(name).parent))
        if not path.is_symlink():
            path.symlink_to(target)
    hashes = {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}
    del files
    closure = validate_closure(root, ROOTS, ("/usr/lib", "/lib", "/lib64"))
    manifest = {"schema": 1, "profile": PROFILE, "lock_sha256": digest(LOCK),
                "base_x11_lock_sha256": lock["base_x11_lock_sha256"], "aliases": ALIASES,
                "files": hashes, "closure": closure}
    replace_file(root, MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)
    return verify(root, cache, lock)


def verify(root, cache, lock):
    check_base(root, lock)
    expected = payload(cache, lock)
    hashes = {name: hashlib.sha256(data).hexdigest() for name, data in expected.items()}
    guest = GuestRoot(root)
    for name, data in expected.items():
        _, path = guest.resolve(name)
        if digest(path) != hashes[name]:
            raise ValueError("X11 GLX installed file changed: " + name)
        if data.startswith(b"\x7fELF") and not path.stat().st_mode & 0o111:
            raise ValueError("X11 GLX executable permission missing: " + name)
    del expected
    for name, target in ALIASES.items():
        path = root / name
        if not path.is_symlink() or path.readlink().as_posix() != target:
            raise ValueError("X11 GLX driver alias changed: " + name)
    manifest = json.loads(guest.resolve(MANIFEST)[1].read_text())
    closure = validate_closure(root, ROOTS, ("/usr/lib", "/lib", "/lib64"))
    if (manifest.get("schema") != 1 or manifest.get("profile") != PROFILE or manifest.get("aliases") != ALIASES or
            manifest.get("lock_sha256") != digest(LOCK) or manifest.get("closure") != closure or
            manifest.get("base_x11_lock_sha256") != lock["base_x11_lock_sha256"] or
            manifest.get("files") != hashes):
        raise ValueError("X11 GLX manifest changed")
    return {"profile": PROFILE, "tracked_files": len(hashes), "elf_objects": len(closure)}


def build_probe(root, output, cache, lock):
    """Compile using pinned Xlib/GL headers and staged GLVND libraries."""
    verify(root, cache, lock)
    sdk = output.parent / "glx-sdk"
    files = payload(cache, lock, sdk=True)
    for name in lock["sdk_files"]:
        replace_file(sdk, name, files[name], 0o644)
    output.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["clang", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", str(sdk / "usr/include"), str(ROOT / "tests/linux_x11_glx.c"),
                    "-L", str(root / "usr/lib"), "-Wl,--allow-shlib-undefined", "-l:libX11.so.6",
                    "-l:libGL.so.1", "-Wl,--build-id=none", "-o", str(output)], check=True)
    return {"binary_sha256": digest(output), "source_sha256": digest(ROOT / "tests/linux_x11_glx.c"),
            "lock_sha256": digest(LOCK), "compiler": subprocess.check_output(["clang", "--version"], text=True).splitlines()[0]}


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "stage", "verify", "build-probe"))
    parser.add_argument("--root", type=Path)
    parser.add_argument("--cache", type=Path, default=CACHE)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    lock = load_lock()
    if args.command == "fetch":
        fetch(args.cache, lock)
        return
    if args.root is None:
        parser.error("stage, verify and build-probe require --root")
    if args.command == "build-probe":
        if args.output is None:
            parser.error("build-probe requires --output")
        result = build_probe(args.root, args.output, args.cache, lock)
    else:
        result = (stage if args.command == "stage" else verify)(args.root, args.cache, lock)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
