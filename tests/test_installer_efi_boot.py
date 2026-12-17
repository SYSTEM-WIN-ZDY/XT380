# SPDX-License-Identifier: Apache-2.0
from pathlib import Path
import os
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class EfiBootTests(unittest.TestCase):
    def test_device_path_and_foreign_boot_order_preservation(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ required")
        with tempfile.TemporaryDirectory(prefix="xj380-efi-option-") as temporary:
            work = Path(temporary)
            source = work / "option.cpp"
            source.write_text(r'''
#include <installer/efi_boot.h>
#include <cassert>
#include <cstdio>
#include <cstring>
int main(int argc, char **argv)
{
    assert(argc == 2);
    uint8_t output[256], guid[16];
    for (unsigned i = 0; i < 16; ++i) guid[i] = uint8_t(i + 1);
    size_t bytes = 0;
    assert(xjinstaller::efi_boot_option(3, 2048, 204800, guid, output, 5, bytes) < 0 && !bytes);
    assert(!xjinstaller::efi_boot_option(3, 2048, 204800, guid, output, sizeof(output), bytes));
    FILE *file = fopen(argv[1], "wb");
    assert(file && fwrite(output, 1, bytes, file) == bytes); fclose(file);
    uint8_t before[] = {9,0,2,0,7,0,2,0,11,0}, after[16];
    assert(!xjinstaller::efi_boot_order(before, sizeof(before), 2, after, sizeof(after), bytes));
    const uint8_t expected[] = {2,0,9,0,7,0,11,0};
    assert(bytes == sizeof(expected) && !memcmp(after, expected, bytes));
    assert(!xjinstaller::efi_boot_order(before, sizeof(before), 23, after, sizeof(after), bytes));
    assert(bytes == 12 && after[0] == 23 && !memcmp(after + 2, before, sizeof(before)));
    assert(xjinstaller::efi_boot_order(before, 3, 23, after, sizeof(after), bytes) < 0);
}
''')
            binary, output = work / "option", work / "option.bin"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                            "-fsanitize=address,undefined", "-idirafter", str(ROOT / "OpenXJ380/include"),
                            str(ROOT / "OpenXJ380/kernel/installer/efi_boot_option.cpp"), str(source),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary), str(output)], check=True, env=dict(os.environ,
                ASAN_OPTIONS="detect_leaks=1:abort_on_error=1", UBSAN_OPTIONS="halt_on_error=1"))
            data = output.read_bytes()
            self.assertEqual(struct.unpack_from("<I", data)[0], 1)
            self.assertEqual(data[6:18].decode("utf-16-le"), "XJ380\0")
            path = data[18:]
            self.assertEqual(len(path), struct.unpack_from("<H", data, 4)[0])
            self.assertEqual(struct.unpack_from("<BBHIQQ", path), (4, 1, 42, 3, 2048, 204800))
            self.assertEqual(path[24:40], bytes(range(1, 17)))
            self.assertEqual(path[40:42], b"\2\2")
            self.assertEqual(path[46:-4].decode("utf-16-le"), "\\EFI\\XJ380\\BOOTX64.EFI\0")
            self.assertEqual(path[-4:], b"\x7f\xff\x04\0")


if __name__ == "__main__":
    unittest.main()
