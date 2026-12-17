#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Provision the unmodified Linux QQ client for a private XJ380 desktop image."""
from __future__ import annotations

import argparse
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request

try:
    from tools import linux_desktop_runtime as desktop, terminal_runtime as terminal
    from tools.build_guard import require_unlocked
    from tools.elf_runtime import Elf, validate_closure
except ModuleNotFoundError:
    import linux_desktop_runtime as desktop
    import terminal_runtime as terminal
    from build_guard import require_unlocked
    from elf_runtime import Elf, validate_closure

ROOT = Path(__file__).resolve().parents[1]
LOCK = Path(__file__).with_suffix(".lock.json")
CACHE = ROOT / "out/qq/cache"
RESOURCES = ROOT / "integration/qq"
FILES = {"QQ.desktop": "apps/QQ.desktop", "QQ.jlo": "system/resources/shortcuts/QQ.jlo"}
NOTICES = "system/licenses/qq-acceptance"
ICON = "usr/share/icons/hicolor/512x512/apps/qq.png"
DEB_FILES = {ICON, "usr/share/applications/qq.desktop", "usr/share/doc/linuxqq/changelog.gz"}
REQUIRED_ELF = {"opt/QQ/qq", "opt/QQ/resources/app/wrapper.node", "opt/QQ/resources/app/major.node"}
# These two optional calling/broadcast modules require a separate PulseAudio and
# OpenGL runtime. Keep their bytes intact and identify the exclusion in the manifest.
OPTIONAL_ELF = {"opt/QQ/resources/app/avsdk/libAVSDKPlugin.so", "opt/QQ/resources/app/avsdk/broadcast-core.so"}
LIBRARIES = {
    "libuuid1": ("libuuid.so.1", "BSD-3-Clause"),
    "libgcrypt20": ("libgcrypt.so.20", "LGPL-2.1-or-later"),
    "libgpg-error0": ("libgpg-error.so.0", "LGPL-2.1-or-later"),
}


def load_lock(path: Path = LOCK) -> dict:
    lock = terminal.load_lock(path)
    version = lock["version"].split("-")[0]
    url = (r"https://qqdl\.gtimg\.cn/qqfile/QQNTV2/[0-9.]+/release/[0-9a-f]+/QQ_"
           + re.escape(version) + r"_\d{6}_amd64_\d+\.deb")
    packages = lock["packages"]
    if (lock["product"] != "QQ" or not re.fullmatch(r"\d+\.\d+\.\d+-\d+", lock["version"])
            or lock["archive"] != "linuxqq.deb" or not re.fullmatch(url, lock["url"])
            or not re.fullmatch("[0-9a-f]{64}", lock["sha256"]) or lock["release_image_inclusion"] is not False
            or lock["usage"] != "local-compatibility-acceptance" or len(packages) != len(LIBRARIES)
            or {p["name"] for p in packages} != LIBRARIES.keys()):
        raise ValueError("invalid local QQ runtime lock")
    for package in packages:
        name, archive = package["name"], package["archive"]
        soname, license_id = LIBRARIES[name]
        if (archive != f"{name}_{package['version']}_amd64.deb"
                or not re.fullmatch(r"[a-zA-Z0-9~+.-]+", package["version"])
                or not re.fullmatch(r"https://deb\.debian\.org/debian/pool/main/[a-z0-9]+/[a-z0-9+-]+/"
                                    + re.escape(archive), package["url"])
                or not re.fullmatch("[0-9a-f]{64}", package["sha256"]) or package["license"] != license_id
                or set(package["libraries"]) != {soname}
                or not re.fullmatch("usr/lib/x86_64-linux-gnu/" + re.escape(soname) + r"(\.\d+)*",
                                    package["libraries"][soname])):
            raise ValueError("invalid QQ library lock: " + name)
    return lock


def download_url(url: str) -> str:
    # Tencent's public download page exchanges the permanent URL for a short-lived one.
    request = urllib.request.Request(
        "https://im.qq.com/http2rpc/gotrpc/noauth/trpc.qqntv2.urlsign.UrlSign/GetSign",
        data=json.dumps({"url": url}).encode(),
        headers={"Content-Type": "application/json", "Origin": "https://im.qq.com",
                 "Referer": "https://im.qq.com/linuxqq/index.shtml",
                 "x-oidb": '{"uint32_command":"0x9b8e","uint32_service_type":1}'})
    with urllib.request.urlopen(request, timeout=30) as response:
        reply = json.load(response)
    data = reply.get("data") if isinstance(reply, dict) else None
    signed = data.get("url") if isinstance(data, dict) else None
    if not isinstance(signed, str) or not signed.startswith(url + "?"):
        raise ValueError("unexpected QQ download response")
    return signed


def fetch() -> None:
    lock = load_lock()
    archive = CACHE / lock["archive"]
    if archive.is_symlink():
        raise ValueError("refusing a symbolic link for the QQ download")
    if not archive.is_file() or terminal.digest(archive) != lock["sha256"]:
        location = download_url(lock["url"])
        try:
            terminal.fetch(CACHE, {"packages": [{**lock, "url": location}]})
        except OSError:
            # Avoid writing a transient download URL into a build log.
            raise OSError(f"failed to download {lock['url']}") from None
    terminal.fetch(CACHE, lock)
    desktop.fetch()


def destination(name: str, package: dict | None) -> str | None:
    path = PurePosixPath(name)
    if path.is_absolute() or ".." in path.parts or "\\" in name:
        raise ValueError("unsafe QQ package path: " + name)
    name = path.as_posix()
    if package is None:
        if name.startswith("opt/QQ/") or name in DEB_FILES:
            return name
        raise ValueError("unexpected QQ package file: " + name)
    # Extract just the reviewed DSOs and upstream notices. The rest of each
    # Debian source package (including separately licensed tools) stays out.
    if name == f"usr/share/doc/{package['name']}/copyright":
        return f"{NOTICES}/{package['name']}/copyright"
    for soname, source in package["libraries"].items():
        if name == source:
            return "usr/lib/" + soname
    return None


def unpack(root: Path, archive: Path, package: dict | None = None) -> dict[str, str]:
    """Read payloads only. No maintainer scripts, ownership, links or privileged modes."""
    files, total = {}, 0
    command = terminal.package_command({"format": "deb"}, archive)
    with subprocess.Popen(command, stdout=subprocess.PIPE) as process:
        with tarfile.open(fileobj=process.stdout, mode="r|") as members:
            for entry in members:
                if entry.isdir():
                    continue
                name = destination(entry.name, package)
                if name is None:
                    continue
                total += entry.size
                if (not entry.isfile() or name in files or len(files) >= 4096
                        or entry.size < 0 or total > 1024**3):
                    raise ValueError("unsafe QQ package member: " + name)
                path = terminal.make_directory(root, str(PurePosixPath(name).parent)) / PurePosixPath(name).name
                with members.extractfile(entry) as data, path.open("xb") as output:
                    shutil.copyfileobj(data, output, 1024 * 1024)
                path.chmod(0o755 if entry.mode & 0o111 else 0o644)
                files[name] = terminal.digest(path)
        if process.wait():
            raise ValueError("failed to unpack " + archive.name)
    if package is not None:
        required = {f"{NOTICES}/{package['name']}/copyright", *("usr/lib/" + n for n in package["libraries"])}
        if set(files) != required:
            raise ValueError("missing QQ library or copyright: " + package["name"])
        for soname in package["libraries"]:
            elf = Elf.read(root / "usr/lib" / soname)
            if not elf or elf.soname != soname:
                raise ValueError("unexpected QQ dependency identity: " + soname)
    return files


def prepare(root: Path, cache: Path, lock: dict) -> tuple[dict[str, str], list[str]]:
    if root.is_symlink() or root.resolve() == Path("/"):
        raise ValueError("QQ needs an isolated staging directory")
    for item in [lock, *lock["packages"]]:
        path = cache / item["archive"]
        if path.is_symlink() or not path.is_file() or terminal.digest(path) != item["sha256"]:
            raise ValueError(f"missing or corrupt {path.name}, run ./ninja qq-fetch")
    files = unpack(root, cache / lock["archive"])
    required = {"opt/QQ/LICENSE.electron.txt", "opt/QQ/LICENSES.chromium.html", "opt/QQ/resources/app/package.json",
                "opt/QQ/resources/app/application.asar", "opt/QQ/locales/zh-CN.pak", ICON, *REQUIRED_ELF}
    if not required.issubset(files) or not (root / "opt/QQ/qq").stat().st_mode & 0o111:
        raise ValueError("incomplete Linux QQ application bundle")
    info = json.loads((root / "opt/QQ/resources/app/package.json").read_text())
    if info.get("productName") != "QQ" or info.get("version") != lock["version"]:
        raise ValueError("QQ application identity differs from lock")
    # Include dynamically loaded Node plug-ins as roots. The vendor also ships
    # non-Linux files with .node extensions, so identify ELFs by their headers.
    programs = sorted(name for name in files if name not in OPTIONAL_ELF and Elf.read(root / name))
    if not REQUIRED_ELF.issubset(programs):
        raise ValueError("missing QQ x86_64 ELF entry point or native module")
    for package in lock["packages"]:
        files.update(unpack(root, cache / package["archive"], package))
    return files, programs


def stage(root: Path, cache: Path = CACHE) -> dict:
    lock = load_lock()
    files, programs = prepare(root, cache, lock)
    defaults = terminal.library_search(terminal.load_lock())
    closure = validate_closure(root, ["/" + name for name in programs], defaults)
    for source, dest in FILES.items():
        terminal.replace_file(root, dest, (RESOURCES / source).read_bytes(), 0o644)
    manifest = {"lock": lock, "files": files, "closure": closure, "optional_unchecked_elf": sorted(OPTIONAL_ELF)}
    terminal.replace_file(root, NOTICES + "/MANIFEST.json", (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)
    return {"version": lock["version"], "files": len(files), "elf_roots": len(programs), "elf_objects": len(closure)}


def stage_desktop(root: Path) -> dict:
    return desktop.stage(root, stage)


def ensure_image(image: Path, components: dict[str, str], stage_system, build_disk) -> None:
    inputs = (LOCK, *(RESOURCES / name for name in FILES))
    desktop.ensure_image("QQ", image, components, stage_system, build_disk, stage_desktop, inputs)


def main() -> None:
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fetch", "inspect", "stage"))
    parser.add_argument("root", type=Path, nargs="?")
    args = parser.parse_args()
    try:
        if args.command == "fetch":
            fetch()
        elif args.command == "inspect":
            lock = load_lock()
            with tempfile.TemporaryDirectory(prefix="xj380-qq-inspect-") as folder:
                files, programs = prepare(Path(folder), CACHE, lock)
                print(json.dumps({"version": lock["version"], "files": len(files), "elf_roots": programs,
                                  "optional_unchecked_elf": sorted(OPTIONAL_ELF)}, indent=2))
        elif args.root is None:
            parser.error("stage requires an isolated XJ380 root")
        else:
            print(json.dumps(stage_desktop(args.root), indent=2))
    except (OSError, ValueError, tarfile.TarError) as error:
        parser.exit(1, f"QQ: {error}\n")


if __name__ == "__main__":
    main()
