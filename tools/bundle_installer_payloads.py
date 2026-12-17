#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stream the two target-specific packages into one EFI-owned payload span."""
import argparse
import os
from pathlib import Path
import shutil
import struct
import tempfile


def bundle(ext4: Path, fat32: Path, output: Path) -> None:
    for path, magic in ((ext4, b"XJPAK20\0"), (fat32, b"XJPAK10\0")):
        if path.resolve() == output.resolve():
            raise ValueError("output must differ from both input packages")
        with path.open("rb") as stream:
            if stream.read(8) != magic:
                raise ValueError(f"unexpected target package format: {path}")
    ext4_bytes, fat32_bytes = ext4.stat().st_size, fat32.stat().st_size
    if not fat32_bytes or 64 + ext4_bytes + fat32_bytes > 0xffffffff:
        raise ValueError("dual payload exceeds the installer FAT32 boot-file limit")
    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=output.parent, prefix=output.name + ".", delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(struct.pack("<8sQQQQQ16x", b"XJDUAL01", 1, 64, ext4_bytes,
                                     64 + ext4_bytes, fat32_bytes))
            for path in (ext4, fat32):
                with path.open("rb") as source:
                    shutil.copyfileobj(source, stream, 1024 * 1024)
            if stream.tell() != 64 + ext4_bytes + fat32_bytes:
                raise ValueError("input package size changed while bundling")
            stream.flush()
            os.fsync(stream.fileno())
        temporary.replace(output)
        temporary = None
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ext4", type=Path)
    parser.add_argument("fat32", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    bundle(args.ext4, args.fat32, args.output)
