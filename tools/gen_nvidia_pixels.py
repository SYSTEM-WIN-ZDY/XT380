#!/usr/bin/env python3
"""Compile the XJ380 pixel kernel and extract its device code."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
NVIDIA = ROOT / "kmod/gpu/nvidia"
KERNEL = "xj380_pixels"
OUTPUT = {
    75: ("kTuringPixel", "compute_pixels_turing_binary.h"),
    86: ("kAmperePixel", "compute_pixels_ampere_binary.h"),
    89: ("kAdaPixel", "compute_pixels_ada_binary.h"),
    120: ("kPixel", "compute_pixels_binary.h"),
}


def attributes(data):
    offset = 0
    while offset < len(data):
        kind, key, value = struct.unpack_from("<BBH", data, offset)
        offset += 4
        if kind == 4:  # EIATTR_SVAL is followed by a byte array.
            if offset + value > len(data):
                raise ValueError("truncated CUDA ELF attribute")
            yield key, data[offset:offset + value]
            offset += value
        elif kind not in (1, 2, 3):
            raise ValueError(f"unknown CUDA ELF attribute format {kind}")


def extract_program(blob, sm):
    ident = blob[:16]
    os_abi = b"\x41\x08" if sm == 120 else b"\x33\x07"
    if ident[:9] != b"\x7fELF\x02\x01\x01" + os_abi:
        raise ValueError(f"unexpected CUDA ELF encoding for SM{sm}")
    (file_type, machine, _, _, programs, start, flags, _, program_stride,
     program_count, stride, count, names) = struct.unpack_from("<HHIQQQIHHHHHH", blob, 16)
    physical_sm = (flags >> 8 if sm == 120 else flags) & 255
    if file_type != 2 or machine != 190 or physical_sm != sm:
        raise ValueError(f"expected an SM{sm} CUDA executable")
    if stride != 64 or names >= count or start + stride * count > len(blob):
        raise ValueError("invalid section table")
    if program_stride != 56 or programs + program_stride * program_count > len(blob):
        raise ValueError("invalid program table")
    headers = [struct.unpack_from("<IIQQQQIIQQ", blob, start + stride * i) for i in range(count)]
    program_headers = [struct.unpack_from("<IIQQQQQQ", blob, programs + program_stride * i)
                       for i in range(program_count)]
    loaded = [(offset, offset + bytes_in_file) for kind, _, offset, _, _, bytes_in_file, _, _ in program_headers
              if kind == 1 and bytes_in_file]

    def content(header):
        offset, size = header[4:6]
        if offset + size > len(blob):
            raise ValueError("invalid CUDA ELF section extent")
        return blob[offset:offset + size]

    strings = content(headers[names])
    sections = {}
    for index, header in enumerate(headers):
        offset = header[0]
        name = strings[offset:strings.index(b"\0", offset)].decode("ascii")
        sections[name] = index, header

    text_name = f".text.{KERNEL}"
    bank0_name = f".nv.constant0.{KERNEL}"
    bank2_name = f".nv.constant2.{KERNEL}"
    expected = {sections[name][0] for name in (text_name, bank0_name, bank2_name)}
    for name, (index, header) in sections.items():
        section_type, section_flags, size, target = header[1], header[2], header[5], header[7]
        if size and (section_type in (4, 9) and target in expected):
            raise ValueError(f"relocation required by the device program in {name}")
        if size and section_flags & 2 and index not in expected:
            # Toolkit optimizer metadata may carry SHF_ALLOC while lying
            # outside every loadable segment of the emitted SASS image.
            offset = header[4]
            if name.startswith(".nv.merc.") and not any(offset < end and lo < offset + size for lo, end in loaded):
                continue
            if name != ".nv.shared.reserved.0" or section_type != 8 or size > 1024:
                raise ValueError(f"unhandled device allocation {name}")

    code_header = sections[text_name][1]
    code = content(code_header)
    bank0 = content(sections[bank0_name][1])
    bank2 = content(sections[bank2_name][1])
    if not code or len(code) % 16 or len(code) > 16384 or code_header[8] < 128:
        raise ValueError("invalid GPU instruction alignment or size")
    if any(bank0) or not bank2 or len(bank2) % 4 or len(bank2) > 256:
        raise ValueError("unexpected constant bank data")

    info = dict(attributes(content(sections[".nv.info"][1])))
    if any(struct.unpack("<II", info[key])[1] for key in (0x11, 0x12)):
        raise ValueError("pixel program requires a stack")
    symbol, registers = struct.unpack("<II", info[0x2f])
    symbol_size = sections[".symtab"][1][9]
    exported = content(sections[".symtab"][1])
    symbol_name, _, _, symbol_section, _, symbol_bytes = struct.unpack_from("<IBBHQQ", exported, symbol_size * symbol)
    symbols = content(sections[".strtab"][1])
    if (symbols[symbol_name:symbols.index(b"\0", symbol_name)].decode("ascii") != KERNEL or
            symbol_section != sections[text_name][0] or symbol_bytes != len(code) or not 0 < registers <= 64):
        raise ValueError("register metadata does not describe the expected kernel")

    entry = dict(attributes(content(sections[f".nv.info.{KERNEL}"][1])))
    bank, parameter_offset, parameter_bytes = struct.unpack("<IHH", entry[0x0a])
    expected_parameter_offset = 0x380 if sm == 120 else 0x160
    if bank == 0 or parameter_offset != expected_parameter_offset or parameter_bytes != 8 or len(bank0) != parameter_offset + 8:
        raise ValueError(f"unexpected SM{sm} constant-bank or argument ABI")
    return code, bank2, registers, parameter_offset, len(bank0)


def emit_words(name, data):
    words = [f"0x{value:08x}U" for (value,) in struct.iter_unpack("<I", data)]
    lines = ["    " + ", ".join(words[i:i + 6]) + "," for i in range(0, len(words), 6)]
    return "\n".join([f"inline constexpr uint32_t {name}[] = {{", *lines, "};"])


def generate(clang, ptxas, sm):
    with tempfile.TemporaryDirectory(prefix="xj380-nvidia-pixels-") as directory:
        ptx = Path(directory) / "pixels.ptx"
        cubin = Path(directory) / "pixels.cubin"
        # Clang 18 supports SM75/86/89 directly and uses SM90 PTX for SM120.
        clang_sm = 90 if sm == 120 else sm
        subprocess.run([clang, "-x", "cuda", "--cuda-device-only", f"--cuda-gpu-arch=sm_{clang_sm}",
                        "-nocudainc", "-nocudalib", "-ffreestanding", "-std=c++17", "-O3",
                        "-I", ROOT / "include", "-S", NVIDIA / "compute_pixels.cu", "-o", ptx],
                       check=True, timeout=60)
        subprocess.run([ptxas, f"-arch=sm_{sm}", "-v", ptx, "-o", cubin], check=True, timeout=60)
        code, bank2, registers, parameters, bank0_bytes = extract_program(cubin.read_bytes(), sm)
    prefix, _ = OUTPUT[sm]
    sources = hashlib.sha256((NVIDIA / "compute_pixels.cu").read_bytes() +
                             (NVIDIA / "compute_pixels.h").read_bytes()).hexdigest()
    return "\n".join([
        "// Generated by tools/gen_nvidia_pixels.py. Edit compute_pixels.cu or compute_pixels.h.",
        f'// Source SHA-256 {sources}',
        "#pragma once",
        "",
        "#include <stdint.h>",
        "",
        "namespace gpu::nvidia {",
        f"inline constexpr uint32_t {prefix}Registers = {registers};",
        f"inline constexpr uint32_t {prefix}ParameterOffset = 0x{parameters:x};",
        f"inline constexpr uint32_t {prefix}Bank0Bytes = 0x{bank0_bytes:x};",
        emit_words(prefix + "Text", code),
        emit_words(prefix + "Bank2", bank2),
        "} // namespace gpu::nvidia",
        "",
    ])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--clang", default="clang++")
    parser.add_argument("--ptxas", default="ptxas")
    parser.add_argument("--sm", type=int, choices=OUTPUT, default=120)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    result = generate(args.clang, args.ptxas, args.sm)
    output = NVIDIA / OUTPUT[args.sm][1]
    if args.check:
        if output.read_text() != result:
            raise SystemExit(f"out of date: {output}")
    else:
        output.write_text(result)


if __name__ == "__main__":
    main()
