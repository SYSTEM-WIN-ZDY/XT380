"""Exercise production browser decoders with real vendored codecs and hostile inputs."""

import ast
import binascii
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
import zlib


ROOT = Path(__file__).resolve().parents[1]


def png_chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", binascii.crc32(kind + data) & 0xFFFFFFFF)


def png(width, height, compressed, color=6):
    return (b"\x89PNG\r\n\x1a\n" +
            png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, color, 0, 0, 0)) +
            png_chunk(b"IDAT", compressed) + png_chunk(b"IEND", b""))


class BrowserImagesTests(unittest.TestCase):
    def test_decoders_and_allocation_failures(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-images-") as directory:
            work = Path(directory)
            normal = work / "normal.png"
            normal.write_bytes(png(2, 2, zlib.compress((b"\0" + b"\xff\0\0\xff" * 2) * 2)))
            oversized = work / "oversized.png"
            compressor = zlib.compressobj(9)
            encoded = bytearray()
            for _ in range(3000):
                encoded.extend(compressor.compress(b"\0" * 6001))
            encoded.extend(compressor.flush())
            oversized.write_bytes(png(6000, 3000, bytes(encoded), color=0))

            # Valid 1x1 dimensions but an IDAT stream expanding far beyond its
            # expected pixels: only the runtime allocation budget catches it.
            compressor = zlib.compressobj(9)
            encoded = bytearray()
            for _ in range(160):
                encoded.extend(compressor.compress(b"\0" * (1024 * 1024)))
            encoded.extend(compressor.flush())
            expansion = work / "expansion.png"
            expansion.write_bytes(png(1, 1, bytes(encoded)))

            tree = ast.parse((ROOT / "tools/gen_ninja.py").read_text())
            webp_sources = next(ast.literal_eval(node.value) for node in ast.walk(tree)
                                if isinstance(node, ast.Assign) and any(
                                    isinstance(target, ast.Name) and target.id == "webp_sources"
                                    for target in node.targets))
            flags = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie",
                     "-fno-builtin", "-I", str(ROOT / "user/browser/third_party/libwebp")]

            def compile_webp(name):
                output = work / (name.replace("/", "-") + ".o")
                subprocess.run(["cc", "-std=c11", *flags, "-DNDEBUG", "-DHAVE_CONFIG_H", "-c",
                                str(ROOT / "user/browser/third_party/libwebp/src" / name), "-o", str(output)],
                               check=True, timeout=90)
                return output

            with ThreadPoolExecutor(max_workers=4) as workers:
                objects = list(workers.map(compile_webp, webp_sources))
            for source in [ROOT / "user/browser/browser_image_decode.cpp", ROOT / "tests/browser_images_harness.cpp"]:
                output = work / (source.stem + ".o")
                subprocess.run(["g++", "-std=c++17", *flags, "-I", str(ROOT / "user/browser"), "-c",
                                str(source), "-o", str(output)], check=True, timeout=90)
                objects.append(output)
            binary = work / "browser-images"
            subprocess.run(["g++", "-no-pie", "-fsanitize=address,undefined", *map(str, objects),
                            "-Wl,--wrap=malloc", "-Wl,--wrap=free", "-o", str(binary)], check=True, timeout=90)
            subprocess.run([str(binary), str(normal), str(oversized), str(expansion)], check=True, timeout=20,
                           # The harness tracks codec allocations itself. LSAN
                           # cannot inspect threads in the ptraced sandbox.
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
