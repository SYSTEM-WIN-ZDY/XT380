#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Preflight the Wine desktop from the same PAK2 records the installer will use."""
from pathlib import Path
import struct

try:
    from tools import make_installer_stream_index as index, wine_runtime, wine_x11
except ModuleNotFoundError:
    import make_installer_stream_index as index
    import wine_runtime
    import wine_x11

PE = f"/{wine_runtime.PE}/".encode()
COMMANDS = (
    b"/usr/bin/xj380-wine", b"/usr/bin/bash", b"/usr/bin/Xwayland", b"/apps/busybox/busybox",
    b"/usr/lib/wine/wine64", b"/usr/lib/wine/wineserver64", b"/usr/lib/wine/wineserver",
    b"/apps/system/linux-gui/linux-gui.elf",
    b"/apps/system/x11/x11.elf", b"/apps/system/wayland/wayland.elf",
)
FILES = (
    b"/apps/wine-tests/console.sh", b"/apps/Windows/Notepad.exe", b"/system/resources/shortcuts/Windows.jlo",
    b"/usr/share/wine/wine.inf", b"/usr/share/wine/nls/locale.nls", b"/etc/fonts/fonts.conf",
    f"/{wine_runtime.x11.MANIFEST}".encode(),
    f"/{wine_runtime.NOTICES}/MANIFEST.json".encode(), f"/{wine_x11.LEGAL}MANIFEST.json".encode(),
    *(f"/{wine_runtime.UNIX}/{name}".encode() for name in ("ntdll.so", "win32u.so", "winex11.so")),
    *(PE + name for name in (b"winex11.drv", b"zlib1.dll", b"ntdll.dll", b"kernel32.dll",
                             b"wineboot.exe", b"cmd.exe", b"notepad.exe")),
    *(f"/{wine_runtime.LIB}/{soname}".encode() for _, soname in wine_runtime.LIBRARIES.values()),
    *(f"/usr/lib/{name}".encode() for name in wine_x11.SONAMES),
)
LINKS = {b"/usr/bin/wine64": b"../lib/wine/wine64", b"/usr/bin/wineserver": b"../lib/wine/wineserver64"}


def validate_desktop(entries):
    """Check stream descriptors without a second scan of the large regular files."""
    pak = index.encoder
    records = {item.path: item for item in entries}
    for path in (b"/apps/wine-tests/hello.exe", b"/apps/wine-tests/wine-abi", b"/system/kernel.krl", b"/EFI"):
        if path in records:
            raise ValueError(f"unexpected Wine system entry: {path!r}")
    for path, target in LINKS.items():
        item = records.get(path)
        if not item or item.kind != pak.SYMLINK or item.payload != target:
            raise ValueError(f"invalid Wine command symlink: {path!r}")
    contents = {}
    for path in COMMANDS + FILES:
        item = records.get(path)
        if item and item.kind == pak.HARDLINK:
            item = records[item.link]
        if not item or item.kind != pak.REGULAR:
            raise ValueError(f"missing Wine desktop file: {path!r}")
        if path in COMMANDS and not item.mode & 0o111:
            raise ValueError(f"non-executable Wine desktop command: {path!r}")
        _, size, checksum, _ = struct.unpack("<QQII", item.payload)
        if not size:
            raise ValueError(f"empty Wine desktop file: {path!r}")
        contents[path] = (size, checksum)
    if contents[b"/apps/Windows/Notepad.exe"] != contents[PE + b"notepad.exe"]:
        raise ValueError("desktop Notepad does not match the packaged Wine application")


def prepare(source: Path, boot: Path, output: Path, stage: Path, metadata: Path, *, complete=False):
    normal = Path("XJ380-installer.iso")
    protected = Path("XJ380-installer-wine.iso") if complete else normal
    if complete and output.absolute() != normal.absolute():
        raise ValueError("complete installer output must be XJ380-installer.iso")
    if (output.is_symlink() or (output.exists() and not output.is_file()) or output.resolve() == protected.resolve()
            or (protected.exists() and output.exists() and protected.samefile(output))):
        raise ValueError("choose a separate Wine installer ISO output")
    staging = stage.resolve()
    index_path = metadata.resolve()
    for iso in (protected.resolve(), output.resolve()):
        if staging == iso or staging in iso.parents:
            raise ValueError("installer ISO output cannot be inside the ISO staging tree")
        if index_path == iso:
            raise ValueError("installer stream metadata cannot replace an ISO output")
    if staging in index_path.parents:
        raise ValueError("installer stream metadata cannot be inside the ISO staging tree")
    index.boot_inputs(boot, source.stat().st_size)
    crc = index.CRC()
    try:
        index.prepare(source, metadata, crc, validate_ext4=validate_desktop)
    finally:
        crc.close()
