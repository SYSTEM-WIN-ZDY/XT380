#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage locked Wine x86-64 packages for complete XJ380 systems and local tests."""
from __future__ import annotations

import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import struct
import subprocess
import sys
import tarfile
import tempfile

try:
    from tools import terminal_runtime as terminal, wine_x11, x11_runtime as x11
    from tools.elf_runtime import validate_closure
except ModuleNotFoundError:
    import terminal_runtime as terminal
    import wine_x11
    import x11_runtime as x11
    from elf_runtime import validate_closure

ROOT = Path(__file__).resolve().parents[1]
LOCK = Path(__file__).with_suffix(".lock.json")
CONSOLE = Path(__file__).with_name("wine_console.sh")
GUI = Path(__file__).with_name("wine_gui.sh")
CACHE = ROOT / "out/wine/cache"
LIB = "usr/lib/x86_64-linux-gnu"
UNIX = LIB + "/wine/x86_64-unix"
PE = LIB + "/wine/x86_64-windows"
NOTICES = "system/licenses/wine-acceptance"
PROBES = ("test_wine_abi.py", "wine_abi.c", "wine_hello.c", "fd_offsets.py")
LIBRARIES = {
    "libunwind8": ("libunwind.so.8.1.0", "libunwind.so.8"),
    "liblzma5": ("liblzma.so.5.8.1", "liblzma.so.5"),
    "libfontconfig1": ("libfontconfig.so.1.12.1", "libfontconfig.so.1"),
    "libxext6": ("libXext.so.6.4.0", "libXext.so.6"),
}
# Explicitly exclude Unix plugins with additional audio, device, codec and
# Wayland dependencies. Keep the corresponding packaged PE tree intact.
SKIP_UNIX = {"capi2032", "gphoto2", "opencl", "winealsa", "winebus", "winedmo", "winegstreamer",
             "winepulse", "wineusb", "winewayland", "winscard", "wpcap"}
WINE_PACKAGES = {"wine64", "libwine", "fonts-wine"}


def pe_layout(data: bytes):
    """Compare the loaded parts of the locked Wine PE32+ modules before and after strip."""
    if len(data) < 81:
        raise ValueError("truncated Wine PE header")
    pe, = struct.unpack_from("<I", data, 60)
    optional = pe + 24
    sections = optional + 240
    if (data[:2] != b"MZ" or data[64:81] != b"Wine builtin DLL\0" or
            data[pe:pe + 6] != b"PE\0\0\x64\x86" or data[pe + 20:pe + 22] != b"\xf0\0" or
            data[optional:optional + 2] != b"\x0b\x02" or len(data) < sections):
        raise ValueError("invalid Wine x64 module")
    count, = struct.unpack_from("<H", data, pe + 6)
    characteristics, = struct.unpack_from("<H", data, pe + 22)
    symbols, entries = struct.unpack_from("<II", data, pe + 12)
    strings = symbols + entries * 18
    if not 0 < count <= 96 or sections + 40 * count > len(data):
        raise ValueError("invalid PE section table")
    # The security directory is a file offset, not an RVA. Do not rewrite
    # signed modules. The Debian Wine builtins in the lock are unsigned.
    if any(data[optional + 144:optional + 152]):
        raise ValueError("unexpected signed Wine module")
    loaded, debug = [], False
    for index in range(count):
        at = sections + index * 40
        name, size, address, length, offset = struct.unpack_from("<8sIIII", data, at)
        name = name.rstrip(b"\0")
        if name.startswith(b"/"):
            start = strings + int(name[1:])
            name = data[start:data.index(b"\0", start)]
        if offset + length > len(data):
            raise ValueError("truncated Wine PE section")
        if name.startswith(b".debug_"):
            debug = True
            continue
        # Preserve executable code, exports/imports, resources, unwind data,
        # base relocations and the section protection flags byte for byte.
        loaded.append((name, size, address, data[at + 36:at + 40], memoryview(data)[offset:offset + length]))
    # GNU strip sets IMAGE_FILE_DEBUG_STRIPPED. Other COFF flags, including
    # the DLL and large-address-aware bits, must survive unchanged.
    return (data[:pe], data[pe + 8:pe + 12], characteristics & ~0x0200, data[optional + 16:optional + 56],
            data[optional + 68:sections], loaded), debug


def compact_builtin(data: bytes, work: Path) -> bytes:
    # wineboot copies the builtins into each user's prefix. Remove the large
    # DWARF/COFF payload once at staging time, keeping the original locked DEB.
    if data[64:81] != b"Wine builtin DLL\0":
        return data
    original, debug = pe_layout(data)
    if not debug:
        return data
    source = work / "builtin.pe"
    source.write_bytes(data)
    subprocess.run(["strip", "--preserve-dates", "--strip-unneeded", "-F", "pei-x86-64", str(source)],
                   check=True)
    result = source.read_bytes()
    current, debug = pe_layout(result)
    if current != original or debug or len(result) >= len(data):
        raise ValueError("strip changed Wine runtime data or did not remove debug sections")
    return result


def load_lock(path: Path = LOCK) -> dict:
    lock = terminal.load_lock(path)
    packages = lock["packages"]
    names = {p["name"] for p in packages}
    if (lock.get("release_image_inclusion") is not False or len(names) != len(packages)
            or names != WINE_PACKAGES | LIBRARIES.keys() | {"libz-mingw-w64"}):
        raise ValueError("unexpected Wine runtime profile")
    for pkg in packages:
        name, archive = pkg["name"], pkg["archive"]
        if (not re.fullmatch(r"[a-z0-9+.-]+_[a-zA-Z0-9~+.-]+_(amd64|all)\.deb", archive)
                or not archive.startswith(name + "_" + pkg["version"].split(":")[-1] + "_")
                or not re.fullmatch(r"https://deb\.debian\.org/debian/pool/main/[a-z0-9]+/[a-z0-9+-]+/"
                                    + re.escape(archive), pkg["url"])
                or not re.fullmatch("[a-f0-9]{64}", pkg["sha256"]) or pkg["format"] != "deb"
                or (name in WINE_PACKAGES and (pkg["source"], pkg["version"]) != ("wine", "10.0~repack-6"))):
            raise ValueError("invalid Wine archive identity: " + name)
    return lock


def fetch() -> None:
    terminal.fetch(CACHE, load_lock())
    terminal.fetch(terminal.cache_path(), terminal.load_lock())
    x11.fetch(x11.CACHE, x11.load_lock())
    wine_x11.fetch()


def destination(package: str, path: str) -> str | None:
    name = PurePosixPath(path)
    if name.is_absolute() or ".." in name.parts or "\\" in path:
        raise ValueError("unsafe Wine archive member: " + path)
    path = name.as_posix()
    if path == f"usr/share/doc/{package}/copyright":
        return f"{NOTICES}/{package}.copyright"
    if package in LIBRARIES:
        member, soname = LIBRARIES[package]
        if path == LIB + "/" + member:
            return LIB + "/" + soname
    if package == "libz-mingw-w64" and path == "usr/x86_64-w64-mingw32/lib/zlib1.dll":
        return PE + "/zlib1.dll"
    if package == "wine64" and path in ("usr/lib/wine/wine64", "usr/lib/wine/wineserver64"):
        return path
    if package in ("libwine", "fonts-wine") and path.startswith("usr/share/wine/"):
        return path
    if package == "libwine":
        if path == "usr/lib/wine/wineserver" or name.parent.as_posix() == PE:
            return path
        if name.parent.as_posix() == UNIX and name.stem not in SKIP_UNIX:
            return path
    return None


def stage(root: Path, cache: Path = CACHE) -> dict:
    lock = load_lock()
    if root.is_symlink() or root.resolve() == Path("/"):
        raise ValueError("Wine needs an isolated staging directory")
    for package in lock["packages"]:
        archive = cache / package["archive"]
        if archive.is_symlink() or not archive.is_file() or terminal.digest(archive) != package["sha256"]:
            raise ValueError(f"missing or corrupt {archive.name}, run ./ninja wine-fetch")

    files = {}
    total = 0
    removed = 0
    originals = {}
    for package in lock["packages"]:
        archive = cache / package["archive"]
        command = terminal.package_command(package, archive)
        with tempfile.TemporaryDirectory(prefix="wine-pe-") as scratch, \
                subprocess.Popen(command, stdout=subprocess.PIPE) as process:
            with tarfile.open(fileobj=process.stdout, mode="r|") as members:
                for item in members:
                    if item.isdir():
                        continue
                    path = destination(package["name"], item.name)
                    if not path:
                        continue
                    # Debian's zlib DLL link is supplied directly from the locked
                    # MinGW package. No archive link can redirect a staging write.
                    if item.issym() and path == PE + "/zlib1.dll":
                        continue
                    total += item.size
                    if (not item.isfile() or not 0 <= item.size <= 96 << 20 or total > 1 << 30
                            or path in files or len(files) >= 1500):
                        raise ValueError("invalid Wine payload: " + item.name)
                    data = members.extractfile(item).read()
                    if package["name"] == "libwine" and path.startswith(PE + "/"):
                        compact = compact_builtin(data, Path(scratch))
                        if len(compact) < len(data):
                            originals[path] = hashlib.sha256(data).hexdigest()
                            removed += len(data) - len(compact)
                            data = compact
                    terminal.replace_file(root, path, data, 0o755 if item.mode & 0o111 else 0o644)
                    files[path] = hashlib.sha256(data).hexdigest()
            if process.wait():
                raise ValueError("failed to unpack " + archive.name)
    required = {"usr/lib/wine/wine64", "usr/lib/wine/wineserver64", "usr/lib/wine/wineserver",
                "usr/share/wine/wine.inf", "usr/share/wine/nls/locale.nls",
                *(PE + "/" + name for name in ("kernel32.dll", "ntdll.dll", "wineboot.exe", "cmd.exe", "zlib1.dll",
                                               "notepad.exe")),
                *(UNIX + "/" + name for name in ("ntdll.so", "win32u.so", "winex11.so")),
                *(f"{NOTICES}/{p['name']}.copyright" for p in lock["packages"]),
                *(LIB + "/" + soname for _, soname in LIBRARIES.values())}
    missing = required - files.keys()
    if missing:
        raise ValueError(f"incomplete Wine profile: {sorted(missing)}")
    for name in ("wine64", "wineserver64", "wineserver"):
        if not (root / "usr/lib/wine" / name).stat().st_mode & 0o111:
            raise ValueError(f"Wine command is not executable: {name}")
    roots = ["/usr/lib/wine/wine64", "/usr/lib/wine/wineserver64"]
    roots.extend("/" + path for path in files if path.startswith(UNIX + "/") or path.startswith(LIB + "/lib"))
    closure = validate_closure(root, roots, ("/" + UNIX, *terminal.library_search(terminal.load_lock())))
    bin_dir = terminal.make_directory(root, "usr/bin")
    for name in ("wine64", "wineserver"):
        # Keep the upstream loader in its installed location for DLL discovery.
        target = "wineserver64" if name == "wineserver" else name
        (bin_dir / name).symlink_to("../lib/wine/" + target)
    terminal.replace_file(root, "etc/fonts/fonts.conf", (ROOT / "resources/linux-gui/fonts.conf").read_bytes(), 0o644)
    manifest = {"lock": lock, "files": files, "closure": closure, "omitted_unix_plugins": sorted(SKIP_UNIX),
                "strip": {"original_sha256": originals, "bytes_removed": removed}}
    terminal.replace_file(root, NOTICES + "/MANIFEST.json", (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)
    return {"files": len(files), "elf_objects": len(closure), "bytes": total - removed,
            "stripped_modules": len(originals), "bytes_removed": removed}


def stage_desktop(root: Path) -> dict:
    """Install the runtime on a staged ext4 root, without the acceptance fixtures."""
    x11.stage(root, x11.CACHE, x11.load_lock())
    report = stage(root)
    report["x11"] = wine_x11.stage(root)
    terminal.validate(root, terminal.load_lock())
    x11.verify(root, x11.CACHE, x11.load_lock())
    terminal.replace_file(root, "apps/wine-tests/console.sh", CONSOLE.read_bytes(), 0o644)
    terminal.replace_file(root, "usr/bin/xj380-wine", GUI.read_bytes(), 0o755)
    terminal.replace_file(root, "apps/Windows/Notepad.exe", (root / PE / "notepad.exe").read_bytes(), 0o644)
    shortcut = {"Path": "/apps/Windows", "Icon": "/system/resources/icon/folder.png"}
    terminal.replace_file(root, "system/resources/shortcuts/Windows.jlo",
                          (json.dumps(shortcut) + "\n").encode(), 0o644)
    return report


def stage_system(root: Path, stage_base) -> dict:
    stage_base(root, include_linux_compat=False, filesystem="ext4")
    report = stage_desktop(root)
    target = root / "apps/wine-tests"
    subprocess.run([sys.executable, str(ROOT / "tests/test_wine_abi.py"), "--build", str(target)], check=True)
    report["sha256"] = {name: terminal.digest(root / name) for name in
                        ("system/kernel.krl", "apps/wine-tests/hello.exe", "apps/wine-tests/wine-abi",
                         "apps/Windows/Notepad.exe", "usr/bin/xj380-wine")}
    return report


def build_disk(root: Path, image: Path, *, size_mib: int = 2370) -> None:
    try:
        from tools import ninja_build as build
    except ModuleNotFoundError:
        import ninja_build as build

    # wineboot populates a second PE tree. Reserve more than the normal 20% free space.
    subprocess.run([sys.executable, str(build.provider_path("tools/make_disk_image.py")), "--root", str(root),
                    "--image", str(image), "--fs", "ext4", "--size-mib", str(size_mib), "--esp-mib", "64"], check=True)


def ensure_image(image: Path, components: dict, stage_base) -> None:
    if image.is_symlink() or image.resolve() == (ROOT / "XJ380.img").resolve():
        raise ValueError("choose a separate local WINE_IMAGE")
    image = image.resolve()
    image.parent.mkdir(parents=True, exist_ok=True)
    stamp = image.with_name(image.name + ".wine.json")
    guard = image.with_name(image.name + ".package.lock")
    inputs = (LOCK, CONSOLE, GUI, Path(__file__), wine_x11.LOCK, Path(wine_x11.__file__),
              terminal.LOCK, x11.LOCK, ROOT / "resources/linux-gui/fonts.conf",
              ROOT / "resources/busyterm/bashrc", ROOT / "resources/apps/busybox",
              *(ROOT / "tests" / name for name in PROBES))
    identity = {"profile": "wine64-local", "components": components,
                "inputs": {path.name: terminal.digest(path) for path in inputs}}
    with guard.open("x"):
        try:
            if image.exists() or stamp.exists() or stamp.is_symlink():
                if (stamp.is_symlink() or not image.is_file() or not stamp.is_file()
                        or json.loads(stamp.read_text()) != identity):
                    raise ValueError("unmanaged or outdated Wine disk, select a fresh WINE_IMAGE path")
                print("Reusing Wine disk", image)
                return
            with tempfile.TemporaryDirectory(prefix="xj380-wine-") as tmp:
                root = Path(tmp) / "stage"
                print("Wine runtime", stage_system(root, stage_base), flush=True)
                build_disk(root, image)
            with stamp.open("x") as output:
                json.dump(identity, output, indent=2)
                output.write("\n")
        finally:
            guard.unlink()
