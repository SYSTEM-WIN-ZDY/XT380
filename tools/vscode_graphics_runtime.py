#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage the reviewed Linux DSOs for an explicitly requested VS Code test root.

No function in the normal image builder calls this module. Libraries retain
their upstream licenses and stay dynamically replaceable in Linux user space.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import subprocess
import tarfile
import tempfile
import urllib.request

try:
    from tools.build_guard import require_unlocked
    from tools.elf_runtime import Elf, GuestRoot, validate_closure
    from tools.terminal_runtime import digest, fetch, make_directory, replace_file, zstd_tool
except ModuleNotFoundError:
    from build_guard import require_unlocked
    from elf_runtime import Elf, GuestRoot, validate_closure
    from terminal_runtime import digest, fetch, make_directory, replace_file, zstd_tool

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "tools/vscode_graphics_runtime.lock.json"
MANIFEST = "system/licenses/vscode-acceptance/graphics-runtime.json"
LEGAL = "system/licenses/vscode-acceptance/runtime"
UDEV_BINARY = "resources/vscode-acceptance/libudev.so.1"
CONFIGURATIONS = {
    "etc/fonts/fonts.conf": "resources/linux-gui/fonts.conf",
    "usr/share/mime/magic": "resources/linux-gui/mime/magic",
    "usr/share/mime/globs2": "resources/linux-gui/mime/globs2",
    "usr/share/mime/types": "resources/linux-gui/mime/types",
}


def member_name(name: str) -> str:
    parts = PurePosixPath(name).parts
    if not parts or name.startswith("/") or ".." in parts or "\\" in name:
        raise ValueError("unsafe graphics runtime archive member: " + name)
    return PurePosixPath(*parts).as_posix()


def load_lock(path: Path = LOCK) -> dict:
    lock = json.loads(path.read_text())
    if (lock.get("schema") != 1 or lock.get("usage") != "local-compatibility-acceptance" or
            lock.get("release_image_inclusion") is not False):
        raise ValueError("unsupported VS Code graphics runtime lock")
    packages = {package["name"]: package for package in lock["packages"]}
    if len(packages) != len(lock["packages"]) or "eudev-libudev" in packages:
        raise ValueError("unreviewed or duplicate graphics runtime package")
    for item in [*packages.values(), lock["source_library"], *lock["source_reviews"],
                 *lock.get("standalone_notices", [])]:
        if PurePosixPath(item["archive"]).name != item["archive"] or len(item["sha256"]) != 64:
            raise ValueError("invalid graphics runtime archive identity")
        int(item["sha256"], 16)
    for soname, library in lock["libraries"].items():
        if (PurePosixPath(soname).name != soname or library["package"] not in packages or
                not member_name(library["member"]).startswith("usr/lib/") or len(library["sha256"]) != 64):
            raise ValueError("invalid selected graphics runtime library")
        package = packages[library["package"]]
        choice = package.get("license_choice", "")
        if not choice or ("GPL" in choice and "LGPL" not in choice and "WITH GCC-exception-3.1" not in choice):
            raise ValueError("unreviewed GPL implementation: " + library["package"])
    for destination, data in lock.get("data_files", {}).items():
        if (member_name(destination) != destination or not destination.startswith("usr/share/xkeyboard-config-2/") or
                data["package"] not in packages or not member_name(data["member"]).startswith("usr/share/xkeyboard-config-2/") or
                len(data["sha256"]) != 64):
            raise ValueError("invalid reviewed graphics runtime data")
        int(data["sha256"], 16)
        if packages[data["package"]].get("license_choice") != "MIT AND LicenseRef-Programmer-Dvorak":
            raise ValueError("unreviewed graphics data license")
    for data in lock.get("configuration_files", []):
        if (CONFIGURATIONS.get(data["destination"]) != data["source"] or len(data["sha256"]) != 64):
            raise ValueError("invalid Linux graphics configuration")
        int(data["sha256"], 16)
    for data in lock.get("standalone_notices", []):
        if member_name(data["destination"]) != data["destination"]:
            raise ValueError("invalid standalone license destination")
    for destination, notice in lock.get("package_notices", {}).items():
        if (member_name(destination) != destination or notice["package"] not in packages or
                not member_name(notice["member"]).startswith("usr/share/licenses/") or len(notice["sha256"]) != 64):
            raise ValueError("invalid package license notice")
        int(notice["sha256"], 16)
    return lock


def fetch_inputs(cache: Path, reviews: Path, lock: dict) -> None:
    fetch(cache, lock)
    reviews.mkdir(parents=True, exist_ok=True)
    for source in [lock["source_library"], *lock["source_reviews"], *lock.get("standalone_notices", [])]:
        target = reviews / source["archive"]
        if target.is_file() and digest(target) == source["sha256"]:
            continue
        with tempfile.NamedTemporaryFile(dir=reviews, delete=False) as output:
            temporary = Path(output.name)
            try:
                with urllib.request.urlopen(source["url"], timeout=120) as response:
                    while block := response.read(1024 * 1024):
                        output.write(block)
                output.flush()
                if digest(temporary) != source["sha256"]:
                    raise ValueError("reviewed source checksum mismatch: " + source["archive"])
                os.replace(temporary, target)
            finally:
                temporary.unlink(missing_ok=True)


def reviewed_notices(reviews: Path, lock: dict) -> dict[str, bytes]:
    notices = {}
    for review in lock["source_reviews"]:
        path = reviews / review["archive"]
        if not path.is_file() or digest(path) != review["sha256"]:
            raise ValueError("missing or damaged reviewed upstream source: " + str(path))
        expected = {item["member"]: item for item in review["notices"]}
        found = set()
        with tarfile.open(path) as members:
            for member in members:
                if member.name not in expected:
                    continue
                specification = expected[member.name]
                member_name(member.name)
                destination = member_name(specification["destination"])
                if not member.isfile() or member.size > 1024 * 1024 or member.name in found:
                    raise ValueError("invalid upstream license member")
                data = members.extractfile(member).read()
                if hashlib.sha256(data).hexdigest() != specification["sha256"] or destination in notices:
                    raise ValueError("reviewed upstream license changed")
                notices[destination] = data
                found.add(member.name)
        if found != set(expected):
            raise ValueError("reviewed upstream source lacks its license files")
    for notice in lock.get("standalone_notices", []):
        path = reviews / notice["archive"]
        if not path.is_file() or digest(path) != notice["sha256"]:
            raise ValueError("missing or damaged standalone license notice")
        destination = member_name(notice["destination"])
        if destination in notices:
            raise ValueError("duplicate standalone license notice")
        notices[destination] = path.read_bytes()
    return notices


def build_udev(reviews: Path, source: dict, *, binary_file: Path | None = None) -> tuple[bytes, dict[str, bytes]]:
    archive = reviews / source["archive"]
    if not archive.is_file() or digest(archive) != source["sha256"]:
        raise ValueError("missing or damaged reviewed libudev-zero source")
    expected = {item["path"]: item["sha256"] for item in source["source_files"]}
    found, legal = set(), {}
    with tempfile.TemporaryDirectory(prefix="libudev-zero-", dir=reviews) as temporary:
        directory = Path(temporary)
        with tarfile.open(archive) as members:
            for member in members:
                safe = member_name(member.name)
                parts = PurePosixPath(safe).parts
                if len(parts) != 2:
                    continue
                name = parts[1]
                if name not in expected and name not in ("Makefile", "LICENSE"):
                    continue
                if not member.isfile() or member.size > 1024 * 1024:
                    raise ValueError("invalid reviewed libudev-zero source member")
                data = members.extractfile(member).read()
                if name in expected:
                    if hashlib.sha256(data).hexdigest() != expected[name] or name in found:
                        raise ValueError("reviewed libudev-zero source changed: " + name)
                    found.add(name)
                (directory / name).write_bytes(data)
                if name == "LICENSE":
                    legal["libudev-zero/LICENSE"] = data
        if found != set(expected) or not legal or not (directory / "Makefile").is_file():
            raise ValueError("incomplete reviewed libudev-zero source")
        if binary_file is not None:
            # Compiler, CRT and linker versions change a host-built DSO's bytes.
            # VS Code staging supplies the exact reviewed artifact, retaining
            # source verification and the original binary/runtime lock identity.
            if binary_file.is_symlink() or not binary_file.is_file():
                raise ValueError("missing reviewed libudev-zero runtime binary: " + str(binary_file))
            library = binary_file.read_bytes()
        else:
            # Other callers keep their own source-build profile and binary lock.
            build = source["build"]
            (directory / "xj380-abi.map").write_text(build["version_script"])
            subprocess.run(["make", "-C", str(directory), "CC=" + build["compiler"],
                            "CFLAGS=" + build["cflags"], "LDFLAGS=" + build["ldflags"], "libudev.so.1"], check=True)
            library = (directory / "libudev.so.1").read_bytes()
        actual = hashlib.sha256(library).hexdigest()
        if actual != source["binary_sha256"]:
            origin = "runtime binary" if binary_file is not None else "compiler output"
            raise ValueError(f"libudev-zero {origin} differs from the reviewed runtime lock "
                             f"(expected {source['binary_sha256']}, got {actual})")
        return library, legal


def stage(root: Path, cache: Path, reviews: Path, lock: dict) -> dict:
    # Verify inputs before touching the requested test root. In particular,
    # never unpack all DSOs from a package with optional GPL-only plugins.
    for package in lock["packages"]:
        path = cache / package["archive"]
        if not path.is_file() or digest(path) != package["sha256"]:
            raise ValueError("missing or damaged graphics runtime package: " + str(path))
    legal = reviewed_notices(reviews, lock)
    configurations = {}
    for specification in lock.get("configuration_files", []):
        data = (ROOT / specification["source"]).read_bytes()
        if hashlib.sha256(data).hexdigest() != specification["sha256"]:
            raise ValueError("Linux graphics configuration changed")
        configurations[specification["destination"]] = data
    udev, udev_legal = build_udev(reviews, lock["source_library"], binary_file=ROOT / UDEV_BINARY)
    legal.update(udev_legal)
    decompressor = zstd_tool()
    if not decompressor:
        raise FileNotFoundError("zstd is required to unpack graphics runtime packages")
    files = {}

    def install(name: str, data: bytes, mode: int = 0o644) -> None:
        if "/" + name in files:
            raise ValueError("duplicate graphics runtime destination: " + name)
        replace_file(root, name, data, mode)
        files["/" + name] = hashlib.sha256(data).hexdigest()

    for package in lock["packages"]:
        selected = {member_name(value["member"]): (soname, value)
                    for soname, value in lock["libraries"].items() if value["package"] == package["name"]}
        selected_data = {member_name(value["member"]): (destination, value)
                         for destination, value in lock.get("data_files", {}).items()
                         if value["package"] == package["name"]}
        selected_notices = {member_name(value["member"]): value for value in lock.get("package_notices", {}).values()
                            if value["package"] == package["name"]}
        found = set()
        found_notices = set()
        with subprocess.Popen([decompressor, "-dc", "--", str(cache / package["archive"])],
                              stdout=subprocess.PIPE) as process:
            with tarfile.open(fileobj=process.stdout, mode="r|") as members:
                for member in members:
                    name = member_name(member.name)
                    notice = name.startswith("usr/share/licenses/") and member.isfile()
                    if name not in selected and name not in selected_data and not notice and name != "props.plist":
                        continue
                    if not member.isfile() or member.size > 64 * 1024 * 1024:
                        raise ValueError("invalid selected graphics runtime member: " + name)
                    data = members.extractfile(member).read()
                    if name in selected:
                        soname, specification = selected[name]
                        if name in found or hashlib.sha256(data).hexdigest() != specification["sha256"]:
                            raise ValueError("selected graphics runtime library changed: " + name)
                        binary = Elf(data)
                        if binary.soname != soname or binary.needed != specification["needed"]:
                            raise ValueError("selected graphics runtime ELF identity changed: " + name)
                        install("usr/lib/" + soname, data, 0o755)
                        found.add(name)
                    elif name in selected_data:
                        destination, specification = selected_data[name]
                        if (name in found or hashlib.sha256(data).hexdigest() != specification["sha256"] or
                                data.startswith(b"\x7fELF")):
                            raise ValueError("selected graphics runtime data changed: " + name)
                        install(destination, data)
                        found.add(name)
                    else:
                        if name in selected_notices and hashlib.sha256(data).hexdigest() != selected_notices[name]["sha256"]:
                            raise ValueError("selected package license notice changed")
                        if name in selected_notices:
                            found_notices.add(name)
                        suffix = name.removeprefix("usr/share/licenses/") if notice else package["name"] + ".plist"
                        install(LEGAL + "/" + suffix, data)
            if process.wait():
                raise ValueError("cannot decompress graphics runtime package")
        if found != set(selected) | set(selected_data):
            raise ValueError("graphics runtime package omits selected files: " + package["name"])
        if found_notices != set(selected_notices):
            raise ValueError("graphics runtime package omits selected license notices")
    for name, data in configurations.items():
        install(name, data)
    install("usr/lib/libudev.so.1", udev, 0o755)
    for name, data in legal.items():
        install(LEGAL + "/" + name, data)
    install(LEGAL + "/RUNTIME.lock.json", (json.dumps(lock, indent=2) + "\n").encode())
    # Retain the complete lock alongside independently replaceable DSOs. The
    # standard LGPL texts are already part of the pinned terminal runtime.
    install(LEGAL + "/LGPL-2.1", (ROOT / "resources/licenses/terminal-runtime/LGPL-2.1").read_bytes())
    manifest = {"schema": 1, "lock_sha256": hashlib.sha256(json.dumps(lock, sort_keys=True).encode()).hexdigest(),
                "files": files, "native_os_linkage": False, "release_image_inclusion": False}
    replace_file(root, MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)
    return {"selected_libraries": len(lock["libraries"]) + 1, "data_files": len(lock.get("data_files", {})),
            "files": len(files), "local_acceptance_only": True}


def validate(root: Path, lock: dict) -> dict:
    guest = GuestRoot(root)
    manifest = json.loads(guest.resolve(MANIFEST)[1].read_text())
    expected = hashlib.sha256(json.dumps(lock, sort_keys=True).encode()).hexdigest()
    if (manifest.get("schema") != 1 or manifest.get("lock_sha256") != expected or
            manifest.get("native_os_linkage") is not False or manifest.get("release_image_inclusion") is not False):
        raise ValueError("graphics runtime manifest does not match its lock")
    required = {"/usr/lib/" + name: specification["sha256"] for name, specification in lock["libraries"].items()}
    required["/usr/lib/libudev.so.1"] = lock["source_library"]["binary_sha256"]
    required.update({"/" + name: specification["sha256"] for name, specification in lock.get("data_files", {}).items()})
    required.update({"/" + item["destination"]: item["sha256"] for item in lock.get("configuration_files", [])})
    required.update({"/" + LEGAL + "/" + item["destination"]: item["sha256"]
                     for item in lock.get("standalone_notices", [])})
    required.update({"/" + LEGAL + "/" + name: item["sha256"]
                     for name, item in lock.get("package_notices", {}).items()})
    required.update({"/" + LEGAL + "/" + item["destination"]: item["sha256"]
                     for review in lock["source_reviews"] for item in review["notices"]})
    for name, checksum in required.items():
        if manifest["files"].get(name) != checksum or digest(guest.resolve(name)[1]) != checksum:
            raise ValueError("required locked graphics runtime file changed: " + name)
    for name, checksum in manifest["files"].items():
        if digest(guest.resolve(name)[1]) != checksum:
            raise ValueError("staged graphics runtime changed: " + name)
    programs = ["/usr/lib/" + name for name in lock["libraries"]] + ["/usr/lib/libudev.so.1"]
    closure = validate_closure(root, programs, ("/usr/lib64", "/usr/lib"))
    return {"selected_libraries": len(programs), "objects": len(closure),
            "data_files": len(lock.get("data_files", {})), "guest_execution_verified": False}


def main() -> None:
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "stage", "verify"))
    parser.add_argument("root", type=Path, nargs="?")
    parser.add_argument("--cache", type=Path, default=ROOT / "out/vscode/cache/runtime")
    parser.add_argument("--reviews", type=Path, default=ROOT / "out/vscode/cache/review")
    arguments = parser.parse_args()
    lock = load_lock()
    if arguments.command == "fetch":
        fetch_inputs(arguments.cache, arguments.reviews, lock)
    elif arguments.root is None:
        parser.error("stage/verify require an explicit local test root")
    elif arguments.command == "stage":
        print(json.dumps(stage(arguments.root, arguments.cache, arguments.reviews, lock), indent=2))
    else:
        print(json.dumps(validate(arguments.root, lock), indent=2))


if __name__ == "__main__":
    main()
