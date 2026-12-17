#!/usr/bin/env python3
"""Assemble XJ380's original SIMD8 integer pixels for Haswell and Skylake.

IGA is a separately executed MIT Intel host tool, never a kernel dependency.
The generated binaries are not advertised by an adapter until native RCS
dispatch, coherency and device pixel acceptance have all been implemented.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MODES = ("source_over", "sheet", "coverage", "peek", "copy", "alpha_test", "rgb_zero_alpha", "fill",
         "sheet_mask", "peek_resolve", "copy_opaque")
PLATFORMS = (("haswell", "7p5"), ("skylake", "9"))


def program(mode):
    """BTI 0=immutable source, 1=immutable destination, 2=output BUFFER.

    One SIMD8 hardware thread per workgroup, group X covers eight pixels and
    group Y selects the row. R1 is one GRF of constant parameters, in DWords:
    source pitch/offset, destination pitch/offset, width, height, swap-RB, alpha
    threshold (packed destination-format color for fill, which reads no surface).
    Native dispatch must clip first, keep every allocation alive,
    and flush RCS writes before signaling the CPU or a following BLT.
    """
    if mode == "fill":
        return "\n".join([
            "// Original XJ380 integer pixel kernel; no upstream shader is copied.",
            "// Mode: fill. R1.7 is the packed destination-format color; no surface is read.",
            "// Packed V integers require 16-bit destination spacing (SKL PRM Vol. 7 p. 768).",
            "mov (8|M0) r9.0<1>:uw 0x76543210:v",
            "mov (8|M0) r2.0<1>:ud r9.0<8;8,1>:uw",
            "shl (1|M0) r3.0<1>:ud r0.1<0;1,0>:ud 3:ud",
            "add (8|M0) r2.0<1>:ud r2.0<8;8,1>:ud r3.0<0;1,0>:ud",
            "cmp (8|M0) (lt)f1.0 null<1>:ud r2.0<8;8,1>:ud r1.4<0;1,0>:ud",
            "shl (8|M0) r2.0<1>:ud r2.0<8;8,1>:ud 2:ud",
            "mul (1|M0) r8.1<1>:ud r0.6<0;1,0>:ud r1.2<0;1,0>:ud",
            "add (1|M0) r8.1<1>:ud r8.1<0;1,0>:ud r1.3<0;1,0>:ud",
            "add (8|M0) r6.0<1>:ud r2.0<8;8,1>:ud r8.1<0;1,0>:ud",
            "mov (8|M0) r7.0<1>:ud r1.7<0;1,0>:ud",
            "(f1.0) send (8|M0) null r6 0xc 0x04026e02",
            "mov (8|M0) r127.0<1>:ud r0.0<8;8,1>:ud",
            "send (8|M0) null r127 0x7 0x02000010 {EOT}",
        ]) + "\n"
    copy_only = mode in ("copy", "rgb_zero_alpha", "copy_opaque")
    lines = [
        "// Original XJ380 integer pixel kernel; no upstream shader is copied.",
        f"// Mode: {mode}. See tools/gen_intel_shaders.py for the dispatch contract.",
        "// Expand the legal packed-word ramp into separate DWord pixel indices.",
        "mov (8|M0) r9.0<1>:uw 0x76543210:v",
        "mov (8|M0) r2.0<1>:ud r9.0<8;8,1>:uw",
        "shl (1|M0) r3.0<1>:ud r0.1<0;1,0>:ud 3:ud",
        "add (8|M0) r2.0<1>:ud r2.0<8;8,1>:ud r3.0<0;1,0>:ud",
        "cmp (8|M0) (lt)f1.0 null<1>:ud r2.0<8;8,1>:ud r1.4<0;1,0>:ud",
        "mul (1|M0) r8.0<1>:ud r0.6<0;1,0>:ud r1.0<0;1,0>:ud",
        "add (1|M0) r8.0<1>:ud r8.0<0;1,0>:ud r1.1<0;1,0>:ud",
        "shl (8|M0) r2.0<1>:ud r2.0<8;8,1>:ud 2:ud",
        "add (8|M0) r3.0<1>:ud r2.0<8;8,1>:ud r8.0<0;1,0>:ud",
        "(f1.0) send (8|M0) r4 r3 0xc 0x02106e00",
        "mul (1|M0) r8.1<1>:ud r0.6<0;1,0>:ud r1.2<0;1,0>:ud",
        "add (1|M0) r8.1<1>:ud r8.1<0;1,0>:ud r1.3<0;1,0>:ud",
        "add (8|M0) r6.0<1>:ud r2.0<8;8,1>:ud r8.1<0;1,0>:ud",
        # Pure copies do not consume the old destination. Avoid its dataport read.
        *([] if copy_only else ["(f1.0) send (8|M0) r5 r6 0xc 0x02106e01"]),
        "// Convert source byte order to the destination byte order once.",
        "and (8|M0) r10.0<1>:ud r4.0<8;8,1>:ud 0xff:ud",
        "shl (8|M0) r10.0<1>:ud r10.0<8;8,1>:ud 16:ud",
        "shr (8|M0) r11.0<1>:ud r4.0<8;8,1>:ud 16:ud",
        "and (8|M0) r11.0<1>:ud r11.0<8;8,1>:ud 0xff:ud",
        "or (8|M0) r10.0<1>:ud r10.0<8;8,1>:ud r11.0<8;8,1>:ud",
        "and (8|M0) r11.0<1>:ud r4.0<8;8,1>:ud 0xff00ff00:ud",
        "or (8|M0) r10.0<1>:ud r10.0<8;8,1>:ud r11.0<8;8,1>:ud",
        "cmp (8|M0) (ne)f0.0 null<1>:ud r1.6<0;1,0>:ud 0:ud",
        "(f0.0) mov (8|M0) r4.0<1>:ud r10.0<8;8,1>:ud",
        *([] if copy_only else [
            "shr (8|M0) r10.0<1>:ud r4.0<8;8,1>:ud 24:ud",
            "shr (8|M0) r11.0<1>:ud r5.0<8;8,1>:ud 24:ud",
        ]),
    ]

    def emit(op, dst, first, second=None):
        srcs = first + (" " + second if second is not None else "")
        lines.append(f"{op} (8|M0) r{dst}.0<1>:ud {srcs}")

    def reg(index):
        return f"r{index}.0<8;8,1>:ud"

    def channel(dst, pixel, shift):
        emit("shr", dst, reg(pixel), f"{shift}:ud")
        emit("and", dst, reg(dst), "255:ud")

    def pack(value, shift):
        # Match the CPU's uint8_t cast before packing: integer normalization
        # with rounded output alpha can exceed 255, even for valid input bytes.
        # Saturation or letting the ninth bit spill changes existing pixels.
        emit("and", value, reg(value), "255:ud")
        if shift:
            emit("shl", value, reg(value), f"{shift}:ud")
        emit("or", 7, reg(7), reg(value))

    if mode in ("copy", "alpha_test", "rgb_zero_alpha", "copy_opaque"):
        if mode == "copy":
            emit("mov", 7, reg(4))
        elif mode == "rgb_zero_alpha":
            emit("and", 7, reg(4), "0x00ffffff:ud")
        elif mode == "copy_opaque":
            emit("or", 7, reg(4), "0xff000000:ud")
        else:
            emit("mov", 7, reg(5))
            lines.extend([
                "cmp (8|M0) (gt)f0.0 null<1>:ud r10.0<8;8,1>:ud r1.7<0;1,0>:ud",
                "(f0.0) mov (8|M0) r7.0<1>:ud r4.0<8;8,1>:ud",
            ])
    elif mode in ("sheet", "peek", "sheet_mask", "peek_resolve"):
        emit("add", 12, "-" + reg(10), "255:ud")
        emit("and", 7, reg(5), "0xff000000:ud")
        for shift in (0, 8, 16):
            channel(13, 4, shift)
            channel(14, 5, shift)
            emit("mul", 13, reg(13), reg(10))
            emit("mul", 14, reg(14), reg(12))
            emit("add", 15, reg(13), reg(14))
            emit("shr", 15, reg(15), "8:ud")
            pack(15, shift)
        if mode == "sheet_mask":
            # Encode the Peek bit in an otherwise binary canvas alpha.
            # Alpha zero and 255 of the source take the endpoints below.
            emit("and", 7, reg(7), "0x00ffffff:ud")
            emit("mov", 16, "0x01000000:ud")
            lines.extend([
                "cmp (8|M0) (gt)f0.0 null<1>:ud r11.0<8;8,1>:ud 127:ud",
                "(f0.0) mov (8|M0) r16.0<1>:ud 0xfe000000:ud",
            ])
            emit("or", 7, reg(7), reg(16))
        elif mode == "peek_resolve":
            # Only tagged pixels get the legacy Peek arithmetic. Endpoints
            # refer to the destination tag, never the overlay's source alpha.
            emit("mov", 16, reg(5))
            emit("and", 17, reg(7), "0x00ffffff:ud")
            emit("or", 18, reg(7), "0xff000000:ud")
            lines.extend([
                "cmp (8|M0) (eq)f0.0 null<1>:ud r11.0<8;8,1>:ud 1:ud",
                "(f0.0) mov (8|M0) r16.0<1>:ud r17.0<8;8,1>:ud",
                "cmp (8|M0) (eq)f0.0 null<1>:ud r11.0<8;8,1>:ud 254:ud",
                "(f0.0) mov (8|M0) r16.0<1>:ud r18.0<8;8,1>:ud",
            ])
            emit("mov", 7, reg(16))
    else:
        # Exact integer divisions match the CPU's truncation points. Floating
        # blend factors would alter legacy coverage and low-alpha pixels.
        emit("mov", 24, "255:ud")
        if mode == "coverage":
            emit("mul", 10, reg(10), reg(10))
            emit("add", 10, reg(10), "127:ud")
            emit("math.iqot", 10, reg(10), reg(24))
        emit("add", 12, "-" + reg(10), "255:ud")
        emit("mul", 13, reg(11), reg(12))
        emit("add", 13, reg(13), "127:ud")
        emit("math.iqot", 13, reg(13), reg(24))
        emit("add", 14, reg(10), reg(13))
        emit("shl", 7, reg(14), "24:ud")
        emit("shr", 18, reg(14), "1:ud")
        emit("mov", 19, reg(14))
        lines.extend([
            "cmp (8|M0) (eq)f0.0 null<1>:ud r19.0<8;8,1>:ud 0:ud",
            "(f0.0) mov (8|M0) r19.0<1>:ud 1:ud",
        ])
        for shift in (0, 8, 16):
            channel(15, 4, shift)
            channel(16, 5, shift)
            emit("mul", 15, reg(15), reg(10))
            emit("mul", 16, reg(16), reg(11))
            emit("mul", 16, reg(16), reg(12))
            emit("math.iqot", 16, reg(16), reg(24))
            emit("add", 17, reg(15), reg(16))
            emit("add", 17, reg(17), reg(18))
            emit("math.iqot", 17, reg(17), reg(19))
            pack(17, shift)
    if mode in ("source_over", "sheet", "coverage", "sheet_mask"):
        lines.extend([
            "cmp (8|M0) (eq)f0.0 null<1>:ud r10.0<8;8,1>:ud 0:ud",
            "(f0.0) mov (8|M0) r7.0<1>:ud r5.0<8;8,1>:ud",
            "cmp (8|M0) (eq)f0.0 null<1>:ud r10.0<8;8,1>:ud 255:ud",
            "(f0.0) mov (8|M0) r7.0<1>:ud r4.0<8;8,1>:ud",
        ])
    lines.extend([
        "// Address/data payload is the contiguous pair R6/R7; R1 width masks tails.",
        "(f1.0) send (8|M0) null r6 0xc 0x04026e02",
        "mov (8|M0) r127.0<1>:ud r0.0<8;8,1>:ud",
        "send (8|M0) null r127 0x7 0x02000010 {EOT}",
    ])
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iga", required=True, type=Path)
    parser.add_argument("--output-dir", type=Path, default=ROOT / "kmod/gpu/intel")
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    version = subprocess.check_output([str(args.iga), "--help"], text=True, stderr=subprocess.STDOUT).splitlines()[0]
    files = {}
    header = ["#pragma once", "", "// Generated by tools/gen_intel_shaders.py with Intel IGA.",
              "// Original XJ380 shaders. RCS dispatch and hardware acceptance remain required.",
              "#include <stdint.h>", "", "namespace gpu {"]
    manifest = {"assembler": version, "kernel_contract": 1, "programs": {}}
    with tempfile.TemporaryDirectory(prefix="xj380-intel-pixel-") as work:
        for mode in MODES:
            source = program(mode)
            files[f"intel_pixel_{mode}.asm"] = source
            asm = Path(work) / (mode + ".asm")
            asm.write_text(source)
            for generation, platform in PLATFORMS:
                binary = Path(work) / (generation + "-" + mode + ".bin")
                subprocess.run([str(args.iga), "-p=" + platform, "-a", "-Xforce-no-compact", str(asm),
                                "-o", str(binary)], check=True)
                blob = binary.read_bytes()
                name = generation + "_" + mode
                manifest["programs"][name] = {"source_sha256": hashlib.sha256(source.encode()).hexdigest(),
                                              "sha256": hashlib.sha256(blob).hexdigest(), "bytes": len(blob)}
                words = struct.unpack("<" + "I" * (len(blob) // 4), blob)
                header.append(f"inline constexpr uint32_t kIntelPixel_{name}[] = {{")
                header.extend("    " + ", ".join(f"0x{x:08x}U" for x in words[i:i + 4]) + ","
                              for i in range(0, len(words), 4))
                header.extend(["};", ""])
    header.append("} // namespace gpu")
    files["intel_pixel_programs.h"] = "\n".join(header) + "\n"
    files["intel_pixel_programs.json"] = json.dumps(manifest, indent=2) + "\n"
    for name, content in files.items():
        path = args.output_dir / name
        if args.check:
            if not path.is_file() or path.read_text() != content:
                raise SystemExit("Intel shader requires regeneration: " + str(path))
        else:
            path.write_text(content)
    print("Intel pixel programs:", len(manifest["programs"]), "assembled for Haswell/Skylake")


if __name__ == "__main__":
    main()
