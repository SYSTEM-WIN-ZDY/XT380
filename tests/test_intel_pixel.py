"""Decode original native EU kernel bytes with official IGA and check CPU exactness.

Set INTEL_IGA to an Intel IGA executable. It is an external host tool, never
linked into XJ380. A missing assembler is an explicit skip, not GPU acceptance.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
GPU = ROOT / "kmod/gpu/intel"
MODES = ("source_over", "sheet", "coverage", "peek", "copy", "alpha_test", "rgb_zero_alpha", "fill",
         "sheet_mask", "peek_resolve", "copy_opaque")


def element_bytes(kind):
    return {"ud": 4, "uw": 2}[kind]


def validate_vector_destination(item):
    if not any(src.get("kind") == "IM" and src.get("type") == "v" for src in item["srcs"]):
        return
    # PRM Vol. 7 p. 768: packed integer vectors require word spacing and
    # 128-bit alignment, irrespective of the assembler accepting the encoding.
    destination = item["dst"]
    width = element_bytes(destination["type"])
    byte_offset = destination["reg"].get("r", 0) * 32 + destination["reg"].get("sr", 0) * width
    if width * destination["rgn"]["h"] != 2 or byte_offset % 16:
        raise ValueError("packed integer immediate destination requires 16-bit spacing and 128-bit alignment")


def operand(item):
    if item is None:
        return "{0,0,0,0,1,0,1,0,0,4}"
    if item["kind"] == "IM":
        assert item.get("type", "ud") in ("ud", "v")
        return f"{{{int(item['value'], 0)}U,0,0,0,1,0,1,{int(item.get('type') == 'v')},0,4}}"
    reg, region = item["reg"], item["rgn"]
    assert item["kind"] == "RD" and reg["rn"] == "r" and item["type"] in ("ud", "uw")
    assert item.get("mods", "") in ("", "n")
    return "{" + ",".join(map(str, (0, reg.get("r", 0), reg.get("sr", 0), region["v"], region["w"],
                                     region["h"], 0, 0, int(item.get("mods") == "n"), element_bytes(item["type"])))) + "}"


def instruction(item):
    validate_vector_destination(item)
    op = item["op"]
    flag = item.get("freg", {}).get("r", 0)
    assert not item.get("freg", {}).get("sr", 0)
    assert flag <= 1 and item["es"] in (1, 8)
    dest = item["dst"]["reg"]
    condition = "Eq"
    if op == "send":
        address, extended, desc = item["srcs"]
        extended, desc = int(extended["value"], 0), int(desc["value"], 0)
        if item["subop"] == "ts":
            assert extended == 0x27 and desc == 0x02000010 and item["opts"] == ["EOT"]
            opcode = "End"
        else:
            assert extended == 12 and item["subop"] == "dc1" and item["es"] == 8
            assert desc in (0x02106e00, 0x02106e01, 0x04026e02)
            assert address["kind"] == "AD" and address["areg"]["rn"] == "r"
            opcode = "Write" if desc == 0x04026e02 else "Read"
        first = "{0," + str(address["areg"].get("r", 0)) + ",0,0,1,1,0,0,0,4}"
        second = "{" + str(desc & 255) + ",0,0,0,1,0,1,0,0,4}"
    else:
        opcode = {"mov": "Mov", "add": "Add", "mul": "Mul", "shr": "Shr", "shl": "Shl",
                  "and": "And", "or": "Or", "cmp": "Cmp", "math": "Quot"}[op]
        if op == "math":
            assert item["subop"] == "iqot"
        if op == "cmp":
            condition = {"eq": "Eq", "ne": "Ne", "lt": "Lt", "gt": "Gt"}[item["fm"]["cond"]]
        first = operand(item["srcs"][0])
        second = operand(item["srcs"][1] if len(item["srcs"]) > 1 else None)
    return "{" + ",".join((opcode, str(item["es"]), str(dest.get("r", 0)), str(dest.get("sr", 0)),
                             str(item["dst"].get("rgn", {}).get("h", 1)), str(int("pred" in item)), str(flag),
                             condition, first, second, str(element_bytes(item["dst"].get("type", "ud"))))) + "},"


class IntelPixelTests(unittest.TestCase):
    def test_packed_vector_destination_rejects_old_dword_stride(self):
        packed = {"srcs": [{"kind": "IM", "type": "v"}],
                  "dst": {"type": "ud", "reg": {"r": 2, "sr": 0}, "rgn": {"h": 1}}}
        with self.assertRaisesRegex(ValueError, "16-bit spacing"):
            validate_vector_destination(packed)
        packed["dst"]["type"] = "uw"
        validate_vector_destination(packed)
        packed["dst"]["reg"]["sr"] = 1
        with self.assertRaisesRegex(ValueError, "128-bit alignment"):
            validate_vector_destination(packed)

    def test_native_haswell_skylake_programs_against_cpu(self):
        iga = os.environ.get("INTEL_IGA") or shutil.which("iga64")
        compiler = shutil.which("g++")
        if not iga or not compiler:
            self.skipTest("Intel IGA and a host C++ compiler are required for native EU decoding")
        manifest = json.loads((GPU / "intel_pixel_programs.json").read_text())
        self.assertEqual(set(manifest["programs"]),
                         {f"{generation}_{mode}" for generation in ("haswell", "skylake") for mode in MODES})
        header = (GPU / "intel_pixel_programs.h").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-intel-native-pixels-") as work:
            work = Path(work)
            subprocess.run(["python3", str(ROOT / "tools/gen_intel_shaders.py"), "--iga", iga, "--check"],
                           check=True)
            decoded, table = [], []
            for generation, platform in (("haswell", "7p5"), ("skylake", "9")):
                for mode, label in enumerate(MODES):
                    name = generation + "_" + label
                    body = re.search(r"kIntelPixel_" + name + r"\[\] = \{(.*?)\};", header, re.S)[1]
                    words = [int(v, 16) for v in re.findall(r"0x([0-9a-f]+)U", body)]
                    blob = struct.pack("<" + "I" * len(words), *words)
                    assert hashlib.sha256(blob).hexdigest() == manifest["programs"][name]["sha256"]
                    binary = work / (name + ".bin")
                    binary.write_bytes(blob)
                    result = subprocess.check_output([iga, "-p=" + platform, "-d", "-Xprint-json", str(binary)],
                                                     text=True)
                    native = [row for row in json.loads(result)["elems"] if row["kind"] == "I"]
                    decoded.append("static const Instruction " + name + "[] = {\n" +
                                   "\n".join(instruction(row) for row in native) + "\n};\n")
                    table.append(f'{{"{name}",{mode},{name},sizeof({name})/sizeof({name}[0])}},')
            decoded.append("static const Program programs[] = {\n" + "\n".join(table) + "\n};\n")
            (work / "intel_pixel_decoded.inc").write_text("\n".join(decoded))
            binary = work / "pixels"
            subprocess.run([compiler, "-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-builtin",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-I", str(work), "-idirafter", str(ROOT / "include"),
                            str(ROOT / "tests/intel_pixel_harness.cpp"),
                            str(ROOT / "kernel/graphics2d/surface.cpp"), str(ROOT / "kernel/graphics2d/cpu.cpp"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=120,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
