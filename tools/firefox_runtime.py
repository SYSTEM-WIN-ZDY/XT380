#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Provision the unmodified Linux Firefox ESR bundle for a local desktop image."""
from __future__ import annotations

import configparser
import json
from pathlib import Path, PurePosixPath
import re
import shutil
import tarfile

try:
    from tools import linux_desktop_runtime as desktop, terminal_runtime as terminal
    from tools.elf_runtime import Elf, validate_closure
except ModuleNotFoundError:
    import terminal_runtime as terminal
    import linux_desktop_runtime as desktop
    from elf_runtime import Elf, validate_closure

ROOT = Path(__file__).resolve().parents[1]
LOCK = Path(__file__).with_suffix(".lock.json")
CACHE = ROOT / "out/firefox/cache"
GRAPHICS_CACHE = desktop.GRAPHICS_CACHE
graphics_lock = desktop.graphics_lock
RESOURCES = ROOT / "integration/firefox"
FILES = {"Firefox.desktop": "apps/Firefox.desktop", "Firefox.jlo": "system/resources/shortcuts/Firefox.jlo",
         "index.html": "apps/firefox-tests/index.html"}
MANIFEST = "system/licenses/firefox-acceptance/MANIFEST.json"
FONTS = ("XJ380B.ttf", "XJ380C.ttf", "XJ380F.ttf", "XJ380L.ttf")


def load_lock(path: Path = LOCK) -> dict:
    lock = json.loads(path.read_text())
    version = lock["version"]
    archive = f"firefox-{version}.tar.xz"
    url = f"https://download-installer.cdn.mozilla.net/pub/firefox/releases/{version}/linux-x86_64/zh-CN/{archive}"
    if (lock["schema"] != 1 or lock["product"] != "Firefox" or lock["architecture"] != "x86_64"
            or lock["locale"] != "zh-CN" or not re.fullmatch(r"\d+(?:\.\d+){1,2}esr", version)
            or lock["archive"] != archive or lock["url"] != url or not re.fullmatch(r"[0-9a-f]{64}", lock["sha256"])
            or lock["usage"] != "local-compatibility-acceptance" or lock["release_image_inclusion"] is not False):
        raise ValueError("invalid local Firefox runtime lock")
    return lock


def fetch() -> None:
    terminal.fetch(CACHE, {"packages": [load_lock()]})
    desktop.fetch()


def unpack(root: Path, archive: Path, lock: dict) -> dict[str, str]:
    if archive.is_symlink() or not archive.is_file() or terminal.digest(archive) != lock["sha256"]:
        raise ValueError("missing or corrupt Firefox ESR archive, run ./ninja firefox-fetch")
    bundle = terminal.make_directory(root, "apps") / "firefox"
    bundle.mkdir()
    hashes = {}
    total = 0
    # Never honor links, ownership, device nodes, or permissions from the host tar.
    with tarfile.open(archive, "r|xz") as package:
        for entry in package:
            name = PurePosixPath(entry.name)
            if (not name.parts or name.parts[0] != "firefox" or ".." in name.parts or "\\" in entry.name
                    or not (entry.isdir() or entry.isfile())):
                raise ValueError(f"unsafe Firefox archive member: {entry.name}")
            relative = name.relative_to("firefox")
            path = bundle / relative
            if entry.isdir():
                path.mkdir(parents=True, exist_ok=True)
                continue
            total += entry.size
            if entry.size < 0 or total > 1024**3 or len(hashes) >= 4096:
                raise ValueError("unexpected Firefox archive size")
            path.parent.mkdir(parents=True, exist_ok=True)
            with package.extractfile(entry) as data, path.open("xb") as output:
                shutil.copyfileobj(data, output, 1024 * 1024)
            path.chmod(0o755 if entry.mode & 0o111 else 0o644)
            hashes[str(relative)] = terminal.digest(path)
    return hashes


def stage(root: Path, cache: Path = CACHE) -> dict:
    lock = load_lock()
    files = unpack(root, cache / lock["archive"], lock)
    bundle = root / "apps/firefox"
    ini = configparser.ConfigParser(interpolation=None)
    ini.read(bundle / "application.ini")
    expected = {"Name": "Firefox", "Vendor": "Mozilla", "Version": lock["version"].removesuffix("esr"),
                "BuildID": lock["build_id"], "SourceStamp": lock["source_url"].split("/")[-1]}
    if any(ini.get("App", name, fallback="") != value for name, value in expected.items()):
        raise ValueError("Firefox application identity differs from lock")
    required = {"firefox", "firefox-bin", "libxul.so", "omni.ja", "browser/omni.ja",
                "browser/chrome/icons/default/default64.png", "dependentlibs.list"}
    if not required.issubset(files) or any(not (bundle / f).stat().st_mode & 0o111 for f in ("firefox", "firefox-bin")):
        raise ValueError("incomplete Firefox application bundle")

    # Gecko loads the dependentlibs.list DSOs itself. Include helpers and plugins
    # as independent roots too. The optional ML runtime has a non-absolute RUNPATH.
    programs = [name for name in files if name != "libonnxruntime.so" and Elf.read(bundle / name)]
    dependent = (bundle / "dependentlibs.list").read_text().splitlines()
    if "libxul.so" not in dependent or not set(dependent + ["firefox", "firefox-bin"]).issubset(programs):
        raise ValueError("missing Firefox ELF entry point or dynamically loaded library")
    defaults = ("/apps/firefox", *terminal.library_search(terminal.load_lock()))
    closure = validate_closure(root, ["/apps/firefox/" + name for name in programs], defaults)
    for source, dest in FILES.items():
        terminal.replace_file(root, dest, (RESOURCES / source).read_bytes(), 0o644)
    manifest = {"lock": lock, "files": files, "closure": closure, "optional_unchecked_elf": ["libonnxruntime.so"]}
    terminal.replace_file(root, MANIFEST, (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)
    return {"files": len(files), "elf_roots": len(programs), "elf_objects": len(closure)}


def stage_fonts(root: Path) -> None:
    # Firefox's web-content broker can read /usr/share. Provide the same
    # font inodes there without extending its access to native resources.
    source = terminal.make_directory(root, "system/resources/font")
    dest = terminal.make_directory(root, "usr/share/fonts/xj380")
    for name in FONTS:
        font = source / name
        if not font.is_file() or font.is_symlink():
            raise ValueError(f"missing native font: {name}")
        (dest / name).hardlink_to(font)
    config = (root / "etc/fonts/fonts.conf").read_bytes()
    native_dir = b"<dir>/system/resources/font</dir>"
    if config.count(native_dir) != 1:
        raise ValueError("unexpected native Fontconfig directory")
    config = config.replace(native_dir, b"<dir>/usr/share/fonts/xj380</dir>")
    terminal.replace_file(root, "etc/fonts/firefox.conf", config, 0o644)


def stage_desktop(root: Path) -> dict:
    result = desktop.stage(root, stage)
    stage_fonts(root)
    return result


def ensure_image(image: Path, components: dict[str, str], stage_system, build_disk) -> None:
    inputs = (LOCK, *(RESOURCES / name for name in FILES), *(ROOT / "font/ttf" / name for name in FONTS))
    desktop.ensure_image("Firefox", image, components, stage_system, build_disk, stage_desktop, inputs)
