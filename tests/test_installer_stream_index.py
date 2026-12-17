# SPDX-License-Identifier: Apache-2.0
"""Actual indexed encoder, FAT file extents and freestanding metadata reader."""
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    value = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(value)
    return value


class InstallerStreamIndexTests(unittest.TestCase):
    def test_large_fat_image_geometry_padding_and_truncated_volume(self):
        if not shutil.which('mkfs.vfat'):
            self.skipTest('mkfs.vfat required')
        index = module('stream_index_padded_geometry', ROOT / 'tools/make_installer_stream_index.py')
        with tempfile.TemporaryDirectory(prefix='xj380-stream-fat-padding-') as temporary:
            image = Path(temporary) / 'large.img'
            with image.open('xb') as stream:
                stream.truncate(3626 << 20)
            subprocess.run(['mkfs.vfat', '-F', '32', str(image)], check=True, capture_output=True)
            volume = index.FatVolume(image)
            try:
                self.assertLessEqual(volume.volume_bytes, image.stat().st_size)
                declared_bytes = volume.volume_bytes
            finally:
                volume.stream.close()
            # Explicit padding also covers hosts whose mkfs chooses an exact
            # sector count. A BPB claiming bytes beyond the file stays invalid.
            with image.open('r+b') as stream:
                stream.truncate(declared_bytes + 65536)
            volume = index.FatVolume(image)
            self.assertEqual(volume.volume_bytes, declared_bytes)
            volume.stream.close()
            with image.open('r+b') as stream:
                stream.truncate(declared_bytes - 512)
            with self.assertRaisesRegex(ValueError, 'geometry'):
                index.FatVolume(image)

    def test_ext4_only_extent_binding_and_bounded_indexed_reads(self):
        self.check_extent_binding_and_bounded_indexed_reads(dual=False)

    def test_legacy_dual_extent_binding_and_bounded_indexed_reads(self):
        self.check_extent_binding_and_bounded_indexed_reads(dual=True)

    def test_independent_boot_file_extent_binding_and_native_reads(self):
        self.check_extent_binding_and_bounded_indexed_reads(dual=False, boot=True)

    def check_extent_binding_and_bounded_indexed_reads(self, *, dual, boot=False):
        for name in ('clang++', 'mkfs.vfat', 'mmd', 'mcopy'):
            if not shutil.which(name):
                self.skipTest(name + ' required')
        index = module('stream_index_actual', ROOT / 'tools/make_installer_stream_index.py')
        bundle = module('stream_index_bundle', ROOT / 'tools/bundle_installer_payloads.py')
        encoder = index.encoder
        E, D, F = encoder.Entry, encoder.DIRECTORY, encoder.REGULAR
        with tempfile.TemporaryDirectory(prefix='xj380-stream-index-') as temporary:
            work = Path(temporary)
            crc = index.CRC()
            self.addCleanup(crc.close)
            self.assertEqual(crc.digest(b'123456789'), 0xe3069283)
            self.assertEqual(crc.update(crc.update(0xffffffff, b'1234'), b'56789') ^ 0xffffffff, 0xe3069283)
            data = bytes(range(256)) * 1200
            ext4 = [E(b'/', D), E(b'/config', D), E(b'/config/README.md', F, b'guide\n'),
                    E(b'/file', F, data, uid=123, gid=456, xattrs=((b'user.source', b'opaque'),)),
                    E(b'/hard', encoder.HARDLINK, mode=0, link=b'/file'),
                    E(b'/link', encoder.SYMLINK, b'file', mode=0o777)]
            fat = [E(b'/config', D), E(b'/config/README.md', F, b'guide\n'),
                   E('/config/中文文件.txt'.encode(), F, data), E(b'/empty', F, b'')]
            (work/'ext4.pak').write_bytes(encoder.encode(ext4))
            (work/'fat.pak').write_bytes(encoder.encode_legacy(fat))
            if dual:
                bundle.bundle(work/'ext4.pak', work/'fat.pak', work/'system.pak')
            else:
                shutil.copyfile(work/'ext4.pak', work/'system.pak')
            self.assertTrue(index.prepare(work/'system.pak', work/'metadata', crc))
            self.assertLess((work/'metadata').stat().st_size, 4096)
            image = work/'source.img'
            with image.open('xb') as stream:
                stream.truncate(64 << 20)
            for command in (['mkfs.vfat', '-F', '32', str(image)],
                            ['mmd', '-i', str(image), '::installer'],
                            ['mcopy', '-i', str(image), str(work/'system.pak'), '::installer/system-payload.pak']):
                subprocess.run(command, check=True, capture_output=True)
            if boot:
                boot_loader = work / 'BOOTX64.EFI'
                boot_kernel = work / 'kernel.krl'
                boot_loader.write_bytes(b'MZ' + bytes(126))
                boot_kernel.write_bytes(b'\x7fELF' + bytes(307074))
                subprocess.run(['mmd', '-i', str(image), '::installer/boot-files',
                                '::installer/boot-files/EFI', '::installer/boot-files/EFI/XJ380'],
                               check=True, capture_output=True)
                for source in (boot_loader, boot_kernel):
                    subprocess.run(['mcopy', '-i', str(image), str(source),
                                    '::installer/boot-files/EFI/XJ380/' + source.name],
                                   check=True, capture_output=True)
            index.bind(work/'metadata', image, work/'index', crc, boot_files=boot)
            catalog = (work/'index').read_bytes()
            if boot:
                self.assertEqual(struct.unpack_from('<I', catalog, 8)[0], 2)
                self.assertGreater(struct.unpack_from('<Q', catalog, 24)[0], (work/'system.pak').stat().st_size)
            else:
                self.assertEqual(struct.unpack_from('<Q', catalog, 24)[0], (work/'system.pak').stat().st_size)
            self.assertEqual(bool(struct.unpack_from('<Q', catalog, 64)[0]), dual or boot)
            # Corrupt the physical source map while repairing both CRCs: bounds
            # checking, rather than checksum failure alone, must refuse it.
            bad = bytearray(catalog)
            table = struct.unpack_from('<Q', bad, 72)[0]
            struct.pack_into('<Q', bad, table + 8, 64 << 20)
            struct.pack_into('<I', bad, 120, crc.digest(bad[128:]))
            struct.pack_into('<I', bad, 124, crc.digest(bad[:124]))
            (work/'bad-index').write_bytes(bad)
            source = work/'read.cpp'
            source.write_text(r'''
#include <installer/stream_index.h>
#include <cassert>
#include <cstring>
#include <fstream>
#include <vector>
using namespace xjinstaller;
using namespace xjpak2;
struct Source { StreamIndex map; std::ifstream file; unsigned calls = 0; bool failed = false; };
int read_source(void *opaque, uint64_t offset, void *output, Size bytes)
{
    auto &s = *static_cast<Source *>(opaque);
    assert(bytes <= 4096 && !s.failed);
    ++s.calls;
    Size done = 0;
    while (done < bytes)
    {
        uint64_t physical; Size count;
        int error = stream_index_location(s.map, offset + done, bytes - done, physical, count);
        if (error) return error;
        s.file.seekg(physical); s.file.read(static_cast<char *>(output) + done, count);
        if (!s.file) return -5;
        done += count;
    }
    return 0;
}
std::vector<uint8_t> load(const char *name)
{
    std::ifstream f(name, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
int main(int argc, char **argv)
{
    assert(argc == 5);
    auto bytes = load(argv[1]), bad = load(argv[3]);
    Source source; source.file.open(argv[2], std::ios::binary);
    assert(stream_index_validate(bytes.data(), bytes.size(), 64ULL << 20, source.map) == 0);
    assert(bool(source.map.fat32.data) == (argv[4][0] == '1'));
    assert(bool(source.map.fat32.size) == bool(source.map.fat32.data));
    StreamIndex refused;
    assert(stream_index_validate(bad.data(), bad.size(), 64ULL << 20, refused) < 0 && !refused.extents.data);
    for (unsigned i = 0; i < 128; ++i)
    {
        bytes[i] ^= 0x80;
        assert(stream_index_validate(bytes.data(), bytes.size(), 64ULL << 20, refused) < 0);
        bytes[i] ^= 0x80;
    }
    DataReader reader{read_source, &source, source.map.data_bytes};
    for (Span metadata : {source.map.ext4, source.map.fat32})
    {
        if (!metadata.size) continue;
        Record records[32]; Plan plan; Limits limits;
        unsigned before = source.calls;
        assert(validate_indexed(metadata.data, metadata.size, limits, {records, 32}, plan, reader) == 0);
        assert(source.calls == before && plan.data_bytes == 307206);
        uint8_t buffer[4096];
        for (Size i = 0; i < plan.count; ++i)
        {
            const auto &r = records[i];
            if (r.kind != Kind::Regular) continue;
            assert(r.payload_external && !r.payload.data);
            uint32_t crc = 0xffffffffU;
            for (Size at = 0; at < r.payload.size;)
            {
                Size count = r.payload.size - at;
                if (count > sizeof(buffer)) count = sizeof(buffer);
                assert(read_payload(plan, r, at, buffer, count) == 0);
                crc = crc32c_update(crc, buffer, count); at += count;
            }
            assert(~crc == r.payload_crc32c);
            unsigned calls = source.calls;
            assert(read_payload(plan, r, r.payload.size + 1, buffer, 1) < 0 && source.calls == calls);
        }
        limits.max_file_bytes = 100; Plan too_large;
        assert(validate_indexed(metadata.data, metadata.size, limits, {records, 32}, too_large, reader) == TooBig);
        assert(!too_large.validated);
    }
}
''')
            binary = work/'read'
            command = ['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                       '-fsanitize=address,undefined', '-idirafter', str(ROOT/'include'), str(source),
                       str(ROOT/'OpenXJ380/kernel/installer/package.cpp'),
                       str(ROOT/'OpenXJ380/kernel/installer/stream_index.cpp'), '-o', str(binary)]
            subprocess.run(command, check=True)
            subprocess.run([str(binary), str(work/'index'), str(image), str(work/'bad-index'), '1' if dual or boot else '0'], check=True,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})


if __name__ == '__main__':
    unittest.main()
