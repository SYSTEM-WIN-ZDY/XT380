# SPDX-License-Identifier: Apache-2.0
"""Actual bundle encoder, ISO preflight and freestanding split/progress helpers."""
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

from test_block_access import function

ROOT = Path(__file__).resolve().parents[1]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


class InstallerDualPayloadTests(unittest.TestCase):
    def test_fat32_manifest_lookup_uses_unsigned_utf8_order(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ required")
        implementation = function(
            (ROOT / "OpenXJ380/driver/fs/fatfs/fatfs.cpp").read_text(),
            "static const xjpak2::Record *fatfs_root_find(")
        with tempfile.TemporaryDirectory(prefix="xj380-fat32-name-order-") as temporary:
            work = Path(temporary)
            source = work / "lookup.cpp"
            source.write_text(r'''
#include <cassert>
#include <cstring>
#include <installer/package.h>
struct EspContext { const xjpak2::Plan *root_plan; };
// Match the kernel's current memcmp ordering, rather than the hosted libc.
[[maybe_unused]] static int kernel_signed_compare(const void *a, const void *b, size_t bytes)
{
    const auto *x = static_cast<const signed char *>(a);
    const auto *y = static_cast<const signed char *>(b);
    for (size_t i = 0; i < bytes; ++i)
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}
#define memcmp kernel_signed_compare
''' + implementation + r'''
#undef memcmp
int main()
{
    const char *names[] = {"/system/resources/a", "/system/resources/b", "/system/resources/c",
                           "/system/resources/d", "/system/resources/z", "/system/resources/星星点灯.mp3"};
    xjpak2::Record records[6] = {};
    for (size_t i = 0; i < 6; ++i)
        records[i].path = {reinterpret_cast<const uint8_t *>(names[i]), std::strlen(names[i])};
    xjpak2::Plan plan = {};
    plan.records = records; plan.count = 6;
    EspContext context = {&plan};
    for (size_t i = 0; i < 6; ++i)
    {
        size_t index = 100;
        assert(fatfs_root_find(&context, names[i], &index) == &records[i] && index == i);
    }
    size_t index = 100;
    assert(!fatfs_root_find(&context, "/system/resources/missing", &index));
}
''')
            binary = work / "lookup"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-idirafter", str(ROOT / "include"), str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_fat32_uapi_case_aliases_keep_originals_and_both_type_definitions(self):
        adapter = module("fat32_uapi_adapter", ROOT / "tools/prepare_fat32_headers.py")
        with tempfile.TemporaryDirectory(prefix="xj380-fat32-uapi-") as temporary:
            root = Path(temporary)
            folder = root / "usr/include/linux/netfilter_ipv4"
            folder.mkdir(parents=True)
            notice = "/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */\n"
            match = (notice + "#ifndef _IPT_TTL_H\n#define _IPT_TTL_H\nstruct match_api { int value; };\n#endif\n").encode()
            target = (notice + "#ifndef _IPT_TTL_H\n#define _IPT_TTL_H\nstruct target_api { int value; };\n#endif\n").encode()
            (folder / "ipt_ttl.h").write_bytes(match)
            (folder / "ipt_TTL.h").write_bytes(target)
            self.assertEqual(adapter.prepare(root), 1)
            self.assertFalse((folder / "ipt_TTL.h").exists())
            archive = root / "usr/share/xj380/fat32-uapi-originals/netfilter_ipv4"
            self.assertEqual((archive / "ipt_ttl.match.h").read_bytes(), match)
            self.assertEqual((archive / "ipt_ttl.target.h").read_bytes(), target)
            self.assertEqual(adapter.prepare(root), 0)
            if shutil.which("clang"):
                source = root / "check.c"
                source.write_text('#include <linux/netfilter_ipv4/ipt_ttl.h>\n'
                                  'struct match_api match; struct target_api target;\n')
                subprocess.run(["clang", "-std=c11", "-Wall", "-Werror", "-fsyntax-only",
                                "-I", str(root / "usr/include"), str(source)], check=True)

    def test_streamed_profiles_exact_spans_and_preflight(self):
        bundler = module("dual_bundle_encoder", ROOT / "tools/bundle_installer_payloads.py")
        preflight = module("dual_bundle_preflight", ROOT / "tools/check_installer_payloads.py")
        with tempfile.TemporaryDirectory(prefix="xj380-dual-payload-") as temporary:
            work = Path(temporary)
            root, ext4, fat32, output = [work / name for name in ("root.pak", "ext4.pak", "fat32.pak", "dual.pak")]
            root.write_bytes(b"XJPAK10\0" + bytes(8))
            ext4_data = b"XJPAK20\0" + bytes(range(64)) * 5
            fat32_data = b"XJPAK10\0" + bytes(range(200))
            ext4.write_bytes(ext4_data)
            fat32.write_bytes(fat32_data)
            bundler.bundle(ext4, fat32, output)
            data = output.read_bytes()
            self.assertEqual(data[64:], ext4_data + fat32_data)
            self.assertEqual(preflight.check_payloads(root, output), (16, len(data)))
            for offset in (8, 16, 24, 32, 40, 48):
                corrupt = bytearray(data)
                corrupt[offset] ^= 0x80
                output.write_bytes(corrupt)
                with self.assertRaises(ValueError):
                    preflight.check_payloads(root, output)
            output.write_bytes(data)
            fat32.write_bytes(b"invalid")
            with self.assertRaises(ValueError):
                bundler.bundle(ext4, fat32, output)
            self.assertEqual(output.read_bytes(), data)
            self.assertEqual(ext4.read_bytes(), ext4_data)

    def test_actual_freestanding_parser_and_weighted_progress(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ required")
        with tempfile.TemporaryDirectory(prefix="xj380-dual-helpers-") as temporary:
            work = Path(temporary)
            source = work / "helpers.cpp"
            source.write_text(r'''
#include <cassert>
#include <cstring>
#include <cstdint>
#include "installer/payloads.h"
#include "installer/progress.h"
#include "efi/root_binding.h"
int main()
{
    unsigned char bytes[144] = {};
    std::memcpy(bytes, "XJDUAL01", 8);
    bytes[8] = 1; bytes[16] = 64; bytes[24] = 64; bytes[32] = 128; bytes[40] = 16;
    std::memcpy(bytes + 64, "XJPAK20", 8); std::memcpy(bytes + 128, "XJPAK10", 8);
    xj_installer_payloads view;
    assert(xj_installer_split_payloads(bytes, sizeof(bytes), &view));
    assert(view.ext4 == bytes + 64 && view.ext4_bytes == 64 && view.fat32 == bytes + 128 && view.fat32_bytes == 16);
    for (unsigned i = 0; i < 64; ++i)
    {
        bytes[i] ^= 0x80;
        assert(!xj_installer_split_payloads(bytes, sizeof(bytes), &view));
        assert(!view.ext4 && !view.fat32 && !view.ext4_bytes && !view.fat32_bytes);
        bytes[i] ^= 0x80;
    }
    for (unsigned length = 0; length < sizeof(bytes); ++length)
        assert(!xj_installer_split_payloads(bytes, length, &view));
    using namespace xjinstaller;
    uint32_t prior = 0;
    for (unsigned stage = 0; stage < unsigned(InstallStage::Complete); ++stage)
        for (uint64_t done = 0; done <= 100; ++done)
        {
            auto value = progress_permille({InstallStage(stage), done, 100});
            assert(value >= prior && value < 1000); prior = value;
        }
    assert(progress_permille({InstallStage::Activating, UINT64_MAX, UINT64_MAX}) == 999);
    assert(progress_permille({InstallStage::Complete, 1, 1}) == 1000);
    XJ_ROOT_BINDING binding = {};
    std::memcpy(binding.bytes, "XJROOT01", 8);
    binding.bytes[8] = XJ_ROOT_BINDING_FAT32_VERSION; binding.bytes[12] = 96;
    binding.bytes[64] = 17; binding.bytes[80] = 1;
    auto crc = xj_root_binding_crc32c(binding.bytes, 92);
    for (unsigned i = 0; i < 4; ++i) binding.bytes[92 + i] = uint8_t(crc >> (i * 8));
    assert(xj_root_binding_valid(&binding) && xj_root_binding_filesystem(&binding) == XJ_ROOT_FILESYSTEM_FAT32);
    assert(xj_root_binding_fat32_id(&binding) == 17);
    binding.bytes[68] = 1;
    crc = xj_root_binding_crc32c(binding.bytes, 92);
    for (unsigned i = 0; i < 4; ++i) binding.bytes[92 + i] = uint8_t(crc >> (i * 8));
    assert(!xj_root_binding_valid(&binding));
}
''')
            binary = work / "helpers"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-fsanitize=address,undefined", "-idirafter", str(ROOT / "include"),
                            str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    unittest.main()
