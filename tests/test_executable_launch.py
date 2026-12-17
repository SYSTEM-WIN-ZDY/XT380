"""Exercise desktop executable detection and dispatch with native, Linux and Windows fixtures."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def make_pe_fixtures(tmp):
    """One file-backed .text section, followed by malformed variants of the same PE32+."""
    pe = bytearray(1024)
    coff, optional, section = 0x80, 0x98, 0x188
    pe[:2] = b"MZ"
    struct.pack_into("<I", pe, 0x3c, coff)
    struct.pack_into("<4sHHIIIHH", pe, coff, b"PE\0\0", 0x8664, 1, 0, 0, 0, 240, 0x22)
    struct.pack_into("<H", pe, optional, 0x20b)
    struct.pack_into("<IIQII", pe, optional + 16, 0x1000, 0x1000, 0x140000000, 4096, 512)
    struct.pack_into("<IIIH", pe, optional + 56, 8192, 512, 0, 3)
    struct.pack_into("<I", pe, optional + 108, 16)
    struct.pack_into("<8sIIIIIIHHI", pe, section, b".text", 1, 4096, 512, 512, 0, 0, 0, 0, 0x60000020)
    pe[512] = 0xc3
    (tmp / "console.exe").write_bytes(pe)
    pe[optional + 68] = 2
    (tmp / "测试 $(literal) 'a b'.ExE").write_bytes(pe)
    (tmp / "program.exe.txt").write_bytes(pe)
    (tmp / "program.dll").write_bytes(pe)
    (tmp / "pe-interpreter").write_text("#!" + str(tmp / "console.exe") + "\n")
    (tmp / "invalid-mz.exe").write_bytes(b"MZ")
    (tmp / "invalid-headers.exe").write_bytes(pe[:section + 39])
    (tmp / "invalid-short.exe").write_bytes(pe[:-1])
    (tmp / "invalid-text.exe").write_text("ordinary document")
    os.mkfifo(tmp / "invalid-fifo.exe")
    shutil.copyfile(tmp / "linux", tmp / "invalid-elf.exe")
    # Two disjoint virtual sections cannot claim the same bytes on disk.
    overlap = pe.copy()
    struct.pack_into("<H", overlap, coff + 6, 2)
    struct.pack_into("<I", overlap, optional + 56, 12288)
    overlap[section + 40:section + 80] = pe[section:section + 40]
    struct.pack_into("<I", overlap, section + 40 + 12, 8192)
    (tmp / "invalid-overlap.exe").write_bytes(overlap)
    for name, offset, fmt, value in (
            ("offset", 0x3c, "I", 0xffffffff), ("signature", coff, "I", 0),
            ("arm64", coff + 4, "H", 0xaa64), ("x86", coff + 4, "H", 0x14c),
            ("sections", coff + 6, "H", 97), ("optional", coff + 20, "H", 96),
            ("dll", coff + 22, "H", 0x2022), ("system", coff + 22, "H", 0x1022),
            ("nonexec", coff + 22, "H", 0x20), ("pe32", optional, "H", 0x10b),
            ("entry", optional + 16, "I", 0), ("padding", optional + 16, "I", 4097),
            ("alignment", optional + 32, "I", 0), ("unaligned", optional + 36, "I", 513),
            ("image", optional + 56, "I", 4096), ("subsystem", optional + 68, "H", 1),
            ("directories", optional + 108, "I", 17), ("overflow", section + 8, "I", 0xffffffff),
            ("raw", section + 20, "I", 0xfffffe00), ("no-code", section + 36, "I", 0x40000040),
            ("zero-fill", section + 16, "I", 0), ("header-overlap", section + 20, "I", 0)):
        broken = pe.copy()
        struct.pack_into("<" + fmt, broken, offset, value)
        (tmp / f"invalid-{name}.exe").write_bytes(broken)
    return sorted(path.name for path in tmp.glob("invalid-*.exe"))


class ExecutableLaunchTests(unittest.TestCase):
    def test_content_detection_and_launch(self):
        with tempfile.TemporaryDirectory(prefix="xj380-launch-") as directory:
            tmp = Path(directory)
            for target, source in (("xlaunch_api.inc", "user/xapi/include/xlaunch.h"),
                                   ("executable.inc", "user/xapi/executable.cpp"),
                                   ("launch.inc", "user/xapi/launch.cpp")):
                text = (ROOT / source).read_text()
                (tmp / target).write_text(re.sub(r'^#(?:include|pragma).*$', '', text, flags=re.M))
            entry = tmp / "entry.c"
            entry.write_text("void xapi_start(void) {}\nvoid other_start(void) {}\n")
            common = ["cc", "-nostdlib", "-fno-pie", "-no-pie"]
            crt = str(ROOT / "user/xapi/arch/x86_64/crt0.S")
            for name, symbol, sources in (("native", "xapi_start", [str(entry), crt]),
                                          ("legacy", "xapi_start", [str(entry)]),
                                          ("jump", "_start", [str(entry), crt]),
                                          ("linux-static", "other_start", [str(entry)])):
                subprocess.run(common + ["-Wl,-e," + symbol, *sources, "-o", str(tmp / name)], check=True)
            subprocess.run(["objcopy", "--remove-section", ".note.xj380.environment", str(tmp / "jump")], check=True)
            subprocess.run(["strip", "--strip-all", "-o", str(tmp / "stripped"), str(tmp / "native")], check=True)
            shutil.copy2(tmp / "native", tmp / "native-renamed.bin")
            shutil.copy2("/bin/true", tmp / "linux")
            shutil.copy2("/bin/true", tmp / "linux.elf")
            (tmp / "script").write_text("#!" + str(tmp / "linux") + "\necho ignored\n")
            (tmp / "env-script").write_text("#!/usr/bin/env sh\necho ignored\n")
            (tmp / "loop").write_text("#!" + str(tmp / "loop") + "\n")
            (tmp / "bad-interpreter").write_text("#!relative\n")
            (tmp / "document").write_text("ordinary text")
            (tmp / "music.MP3").write_bytes(b"ID3" + bytes(9))
            shutil.copy2(tmp / "native", tmp / "sound.WAV")
            (tmp / "empty").touch()
            os.mkfifo(tmp / "fifo")
            (tmp / "truncated").write_bytes(b"\x7fELF")
            image = bytearray((tmp / "linux").read_bytes())
            image[24:32] = bytes(8)
            (tmp / "shared.so").write_bytes(image)
            image[18:20] = bytes(2)
            (tmp / "bad-arch").write_bytes(image)
            invalid_pe = make_pe_fixtures(tmp)
            binary = tmp / "test"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(tmp),
                            str(ROOT / "tests/executable_launch_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary), str(tmp), *invalid_pe], check=True, timeout=15,
                           env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
