import ctypes as c
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import math

ROOT = Path(__file__).resolve().parents[1]


def encode(path, rate, channels=1):
    lib = c.CDLL('libmp3lame.so.0')
    lib.lame_init.restype = c.c_void_p
    handle = lib.lame_init()
    for name, value in [('lame_set_in_samplerate', rate), ('lame_set_out_samplerate', rate),
                        ('lame_set_num_channels', channels), ('lame_set_brate', 32 if rate == 12000 else 128)]:
        function = getattr(lib, name)
        function.argtypes = [c.c_void_p, c.c_int]
        assert function(handle, value) == 0
    lib.lame_init_params.argtypes = [c.c_void_p]
    assert lib.lame_init_params(handle) == 0
    samples = (c.c_short * (rate // 4))(*(int(6000 * math.sin(i * .1)) for i in range(rate // 4)))
    buffer = (c.c_ubyte * 32768)()
    lib.lame_encode_buffer.argtypes = [c.c_void_p, c.POINTER(c.c_short), c.POINTER(c.c_short), c.c_int,
                                      c.POINTER(c.c_ubyte), c.c_int]
    size = lib.lame_encode_buffer(handle, samples, samples, len(samples), buffer, len(buffer))
    assert size >= 0
    output = bytes(buffer[:size])
    lib.lame_encode_flush.argtypes = [c.c_void_p, c.POINTER(c.c_ubyte), c.c_int]
    size = lib.lame_encode_flush(handle, buffer, len(buffer)); assert size >= 0
    path.write_bytes(output + bytes(buffer[:size]))
    lib.lame_close.argtypes = [c.c_void_p]; lib.lame_close(handle)


class Mp3Tests(unittest.TestCase):
    def test_source_and_licenses(self):
        vendor = ROOT / 'third_party/dr_mp3'
        self.assertIn(hashlib.sha256((vendor / 'dr_mp3.h').read_bytes()).hexdigest(),
                      (vendor / 'SOURCE.md').read_text())
        self.assertIn('MIT No Attribution', (vendor / 'LICENSE.MIT-0').read_text())
        self.assertIn('CC0 1.0 Universal', (vendor / 'LICENSE.CC0-1.0').read_text())

    def test_license_staging(self):
        import sys
        sys.path.insert(0, str(ROOT / 'tools'))
        import ninja_build
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for child in ('system/resources/font', 'system/resources/theme/skyglass',
                          'system/resources/foxland', 'system/resources/icon'):
                (root / child).mkdir(parents=True, exist_ok=True)
            ninja_build.copy_common_assets(root)
            for name in ('LICENSE.MIT-0', 'LICENSE.CC0-1.0', 'SOURCE.md'):
                self.assertEqual((root / 'system/licenses/dr_mp3' / name).read_bytes(),
                                 (ROOT / 'third_party/dr_mp3' / name).read_bytes())

    def test_public_c_abi(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'abi.c'
            source.write_text('#include <xmp3.h>\n_Static_assert(sizeof(XMp3Info) == 48, "ABI");\n')
            subprocess.run(['cc', '-std=c11', '-fsyntax-only', '-I', str(ROOT / 'user/xapi/include'),
                            str(source)], check=True)

    def test_independent_decode(self):
        try:
            c.CDLL('libmp3lame.so.0')
        except OSError:
            self.skipTest('Host libmp3lame is required to generate self-owned MP3 fixtures')
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            obj = temp / 'mp3.o'; binary = temp / 'test'
            subprocess.run(['g++', '-std=c++11', '-ffreestanding', '-fno-builtin', '-nostdinc',
                            '-I', str(ROOT / 'user/xapi/include'), '-fsanitize=address,undefined',
                            '-c', str(ROOT / 'user/xapi/xmp3.cpp'), '-o', str(obj)], check=True,
                           stderr=subprocess.PIPE)
            subprocess.run(['g++', '-std=c++17', '-fsanitize=address,undefined',
                            str(ROOT / 'tests/xmp3_harness.cpp'), str(obj), '-o', str(binary)], check=True)
            for rate, channels in ((44100, 1), (44100, 2), (12000, 1), (12000, 2)):
                fixture = temp / 'test.mp3'; encode(fixture, rate, channels)
                subprocess.run([str(binary), str(fixture)], check=True,
                               env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'UBSAN_OPTIONS': 'halt_on_error=1'})


if __name__ == '__main__':
    unittest.main()
