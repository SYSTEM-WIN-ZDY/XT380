# SPDX-License-Identifier: Apache-2.0
"""Pinned upstream applications for an isolated Win64 test, never the product image.

Run python3 tests/wine_productivity.py --fetch out/wine/m4/apps to populate the
local cache. stage() is offline and only runs the pinned Linux archive reader.
"""
import argparse
import hashlib
import io
import os
from pathlib import Path, PurePosixPath
import shutil
import stat
import struct
import subprocess
import tarfile
import tempfile
import urllib.request
import zipfile


# Digests published by ip7z/7zip release 26.06, PuTTY's 0.85/sha256sums
# (the standalone w64 build), and https://gottcode.org/focuswriter/.
SEVEN = "https://github.com/ip7z/7zip/releases/download/26.06/"
PACKAGES = {
    "7z2606-x64.exe": (SEVEN + "7z2606-x64.exe",
                       "9b697f65ecc2d9b0152f5ee96d72dde522a7827690349d9307935dacf40f42ec"),
    "7z2606-linux-x64.tar.xz": (SEVEN + "7z2606-linux-x64.tar.xz",
                                "2b539cf067b2ad48e1baa5093dbaa8818b73542d1222a0ffde9dc5f2922ea62e"),
    "putty-0.85.exe": ("https://the.earth.li/~sgtatham/putty/0.85/w64/putty.exe",
                       "d01fdb5aae8f112526040a39b0bfb9e27d813003178645e65f8d1cfdb2a26c87"),
    "FocusWriter_1.9.1.zip": ("https://gottcode.org/focuswriter/FocusWriter_1.9.1.zip",
                              "4c208dc7dc1e456521409ebc814b21eb80b91ea76379b0182eab498bed1913df"),
}
APPS = (("zip", "7zFM.exe"), ("putty", "putty.exe"), ("office", "FocusWriter.exe"))
ARCHIVE_TEXT = b"XJ380 archive test\r\n"
LETTER = b"{\\rtf1\\ansi\\deff0{\\fonttbl{\\f0 Arial;}}\\f0\\fs24 XJ380 office test\\par}\r\n"
MAX_PACKAGE = 96 << 20


def checked(path, digest):
    if path.is_symlink() or not path.is_file() or path.stat().st_size > MAX_PACKAGE:
        raise ValueError(f"invalid or missing Wine test input: {path}")
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"Wine test input checksum mismatch: {path}")
    return data


def fetch(cache: Path):
    if cache.is_symlink():
        raise ValueError("refusing a cache symlink")
    cache.mkdir(parents=True, exist_ok=True)
    for name, (url, digest) in PACKAGES.items():
        path = cache / name
        if os.path.lexists(path):
            checked(path, digest)
            continue
        with urllib.request.urlopen(url, timeout=180) as response:
            data = response.read(MAX_PACKAGE + 1)
        if len(data) > MAX_PACKAGE or hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"Wine test download checksum mismatch: {name}")
        with path.open("xb") as output:
            output.write(data)


def unpack_seven(destination, installer, linux):
    # Use a fresh copy of the hash-checked static Linux tool, never the PE
    # installer. Stream a fixed list of members to files we name ourselves.
    with tarfile.open(fileobj=io.BytesIO(linux), mode="r:xz") as bundle:
        member = bundle.getmember("7zzs")
        if not member.isfile() or member.size > 8 << 20:
            raise ValueError("invalid Linux archive reader")
        tool = bundle.extractfile(member).read()
    if not tool.startswith(b"\x7fELF\x02\x01") or tool[18:20] != b"\x3e\x00":
        raise ValueError("expected a Linux x86-64 archive reader")
    with tempfile.TemporaryDirectory(prefix="wine-7zip-") as work:
        reader = Path(work) / "7zzs"
        reader.write_bytes(tool)
        reader.chmod(0o700)
        source = Path(work) / "archive.7z"
        source.write_bytes(installer)
        for name in ("7zFM.exe", "7zG.exe", "7z.dll", "7z.exe", "7-zip.chm", "License.txt", "readme.txt"):
            data = subprocess.check_output([reader, "x", "-so", source, name], cwd=work, timeout=30,
                                           env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"})
            if not data:
                raise ValueError(f"missing 7-Zip member: {name}")
            (destination / name).write_bytes(data)


def unpack_writer(destination, data):
    with zipfile.ZipFile(io.BytesIO(data)) as bundle:
        if len(bundle.filelist) > 1024 or sum(item.file_size for item in bundle.filelist) > 320 << 20:
            raise ValueError("oversized FocusWriter archive")
        seen = set()
        for item in bundle.filelist:
            name = item.filename
            path = PurePosixPath(name)
            kind = stat.S_IFMT(item.external_attr >> 16)
            if (not path.parts or path.is_absolute() or ".." in path.parts or "\\" in name or ":" in name or
                    item.orig_filename != name or path.as_posix() != name.removesuffix("/") or
                    kind not in (0, stat.S_IFDIR if item.is_dir() else stat.S_IFREG) or name.casefold() in seen):
                raise ValueError(f"unsafe FocusWriter archive member: {name}")
            seen.add(name.casefold())
            # Keep the portable Data directory, Qt plugins, documentation and
            # one dictionary. Other language dictionaries add around 185 MiB.
            if name.startswith("dictionaries/") and name not in ("dictionaries/en_US.dic", "dictionaries/en_US.aff"):
                continue
            target = destination / path
            if item.is_dir():
                target.mkdir(parents=True, exist_ok=True)
            else:
                target.parent.mkdir(parents=True, exist_ok=True)
                with bundle.open(item) as source, target.open("xb") as output:
                    shutil.copyfileobj(source, output)


def check_gui(path):
    with path.open("rb") as stream:
        dos = stream.read(64)
        if len(dos) != 64 or dos[:2] != b"MZ":
            raise ValueError(f"invalid Windows executable: {path}")
        stream.seek(struct.unpack_from("<I", dos, 60)[0])
        header = stream.read(94)
    if (len(header) != 94 or header[:6] != b"PE\0\0\x64\x86" or header[24:26] != b"\x0b\x02" or
            header[92:94] != b"\x02\x00" or struct.unpack_from("<H", header, 22)[0] & 0x2002 != 2):
        raise ValueError(f"expected an AMD64 PE32+ GUI application: {path}")


def stage(home: Path, cache: Path) -> list[dict[str, str]]:
    if home.is_symlink() or not home.is_dir() or cache.is_symlink() or not cache.is_dir():
        raise ValueError("expected existing home and cache directories")
    for name in [*(label for label, _ in APPS), "sample.zip", "letter.rtf"]:
        if os.path.lexists(home / name):
            raise ValueError(f"refusing to replace an existing user file: {name}")
    packages = {name: checked(cache / name, digest) for name, (_, digest) in PACKAGES.items()}
    with tempfile.TemporaryDirectory(prefix=".wine-apps-", dir=home) as temporary:
        root = Path(temporary)
        for label, _ in APPS:
            (root / label).mkdir()
        unpack_seven(root / "zip", packages["7z2606-x64.exe"], packages["7z2606-linux-x64.tar.xz"])
        (root / "putty/putty.exe").write_bytes(packages["putty-0.85.exe"])
        unpack_writer(root / "office", packages["FocusWriter_1.9.1.zip"])
        for label, executable in APPS:
            check_gui(root / label / executable)
        with zipfile.ZipFile(root / "sample.zip", "x") as archive:
            archive.writestr(zipfile.ZipInfo("hello.txt"), ARCHIVE_TEXT, compress_type=zipfile.ZIP_DEFLATED)
        (root / "letter.rtf").write_bytes(LETTER)
        for path in root.iterdir():
            path.rename(home / path.name)
    return [{"label": label, "path": f"{label}/{name}"} for label, name in APPS]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fetch", required=True, type=Path, metavar="CACHE")
    fetch(parser.parse_args().fetch)
