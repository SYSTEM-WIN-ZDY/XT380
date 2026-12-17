#!/usr/bin/env python3
"""Compile the Vega10 pixel program and verify its direct-dispatch ABI."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile

SOURCE = Path(__file__).resolve().parents[1]
WORK = SOURCE / "kmod/gpu/amd"
KERNEL = WORK / "vega10_pixels.cpp"


def code_image(path):
    obj = path.read_bytes()
    assert obj[:9] == b'\x7fELF\x02\x01\x01\x40\x02'
    obj_type, machine = struct.unpack_from("<HH", obj, 16)
    section_table, flags, header_size, _, _, entry_size, count, names = struct.unpack_from("<QI6H", obj, 40)
    assert (obj_type, machine, flags & 255, header_size, entry_size) == (1, 224, 0x2c, 64, 64)
    assert 0 < names < count and section_table + count * entry_size <= len(obj)

    def section(i):
        name, kind, _, _, offset, size, _, _, align, _ = struct.unpack_from(
            "<II4QII2Q", obj, section_table + i * entry_size
        )
        assert offset + size <= len(obj)
        return name, kind, align, obj[offset:offset + size]

    strings = section(names)[3]
    parts = {strings[name:strings.index(b"\0", name)]: (kind, align, data)
             for name, kind, align, data in map(section, range(1, count))}
    kind, align, code = parts[b".text"]
    assert kind == 1 and align >= 256 and code and len(code) % 4 == 0
    # A hardware compute queue programs PGM_LO/HI directly. Only the unused
    # HSA descriptor's code-entry offset needs a relocation.
    assert [name for name, (kind, _, _) in parts.items() if kind in (4, 9)] == [b".rela.rodata"]
    offset, encoding, addend = struct.unpack("<QQq", parts[b".rela.rodata"][2])
    assert offset == 16 and encoding & 0xffffffff == 5 and addend == 16
    descriptor = parts[b".rodata"][2][:64]
    assert len(descriptor) == 64 and struct.unpack_from("<III", descriptor, 0) == (0, 0, 8)
    rsrc3, rsrc1, rsrc2, properties = struct.unpack_from("<IIIH", descriptor, 44)
    assert rsrc3 == 0
    # Four unused private segment SGPRs, then the two kernel argument SGPRs.
    # No scratch or LDS. Enable X/Y workgroup and work-item IDs.
    assert properties == 9 and rsrc2 == (6 << 1 | 1 << 7 | 1 << 8 | 1 << 11)
    return rsrc1, rsrc2, code


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--clang", default="clang++-18")
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="xj380-vega-pixels-") as temp:
        obj = Path(temp) / "vega10.o"
        subprocess.run([
            args.clang, "--target=amdgcn-amd-amdhsa", "-mcpu=gfx900", "-mcode-object-version=4",
            "-nogpulib", "-nostdlib", "-ffreestanding", "-fno-exceptions", "-fno-rtti", "-O2",
            "-I", SOURCE, "-I", SOURCE / "include", "-I", SOURCE / "OpenXJ380/include",
            "-c", KERNEL, "-o", obj,
        ], check=True, timeout=30)
        rsrc1, rsrc2, code = code_image(obj)
    digest = hashlib.sha256(code).hexdigest()
    words = struct.unpack("<" + "I" * (len(code) // 4), code)
    lines = ["#pragma once", "", "#include <stdint.h>", "",
             f"// Clang 18, gfx900 wave64. Instruction SHA-256 {digest}.",
             "namespace gpu::amd {",
             f"inline constexpr uint32_t kVegaPixelRsrc1 = 0x{rsrc1:08x}U, kVegaPixelRsrc2 = 0x{rsrc2:08x}U;",
             "alignas(256) inline constexpr uint32_t kVegaPixelCode[] = {"]
    for i in range(0, len(words), 8):
        lines.append("    " + ", ".join(f"0x{value:08x}U" for value in words[i:i+8]) + ",")
    text = "\n".join([*lines, "};", "} // namespace gpu::amd", ""])
    output = WORK / "vega10_pixel_code.h"
    if args.check:
        assert output.read_text() == text, "compiled Vega10 pixel program differs"
    else:
        output.write_text(text)
    print(f"PASS gfx900 wave64 image {len(code)} bytes RSRC1=0x{rsrc1:x} RSRC2=0x{rsrc2:x} {digest}")


if __name__ == "__main__":
    main()
