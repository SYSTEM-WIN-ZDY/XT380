"""Validate bounded HTTP gzip decoding with independently generated wire data."""
import binascii
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
import zlib


ROOT = Path(__file__).resolve().parents[1]


def gzip_member(body, level=6, strategy=zlib.Z_DEFAULT_STRATEGY, optional=False):
    compressor = zlib.compressobj(level, zlib.DEFLATED, -15, strategy=strategy)
    payload = compressor.compress(body) + compressor.flush()
    header = b"\x1f\x8b\x08" + bytes([31 if optional else 0]) + b"\0\0\0\0\0\xff"
    if optional:
        header += struct.pack("<H", 5) + b"\x01\0\xff\0\x02" + b"name.txt\0comment\0"
        header += struct.pack("<H", binascii.crc32(header) & 0xFFFF)
    return header + payload + struct.pack("<II", binascii.crc32(body) & 0xFFFFFFFF, len(body) & 0xFFFFFFFF)


class BrowserEncodingTests(unittest.TestCase):
    def test_gzip_integrity_limits_and_headers(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-encoding-") as directory:
            work = Path(directory)
            binary = work / "encoding-test"
            subprocess.run([
                "g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                str(ROOT / "user/browser/browser_content_encoding.cpp"),
                str(ROOT / "user/xarchive/deflate.cpp"), str(ROOT / "tests/browser_encoding_harness.cpp"),
                "-o", str(binary),
            ], check=True, timeout=90)
            body = ("网页中文\0 JavaScript and CSS content\n".encode() + bytes(range(256))) * 64
            normal = gzip_member(body)
            optional = gzip_member(body, optional=True)
            forged_size = bytearray(gzip_member(b"A" * (1024 * 1024)))
            forged_size[-4:] = struct.pack("<I", 1)
            corrupt_crc = bytearray(normal)
            corrupt_crc[-8] ^= 0x80
            # Change a filename byte without changing the optional-header CRC.
            corrupt_header_crc = bytearray(optional)
            corrupt_header_crc[17] ^= 1
            reserved = bytearray(normal)
            reserved[3] = 0x20
            wrong_method = bytearray(normal)
            wrong_method[2] = 7
            corrupt_payload = bytearray(normal)
            corrupt_payload[12] ^= 0x7F
            missing_name = b"\x1f\x8b\x08\x08" + bytes(6) + b"unterminated" + bytes(8)
            missing_comment = b"\x1f\x8b\x08\x10" + bytes(6) + b"unterminated" + bytes(8)
            cases = [
                ("dynamic", normal, "gzip", len(body), True, body),
                ("fixed", gzip_member(body, strategy=zlib.Z_FIXED), "gzip", len(body), True, body),
                ("stored", gzip_member(body, level=0), "gzip", len(body), True, body),
                ("optional", optional, "gzip", len(body), True, body),
                ("case-whitespace", normal, " \tGZiP\t ", len(body), True, body),
                ("legacy-alias", normal, "x-gzip", len(body), True, body),
                ("empty-member", gzip_member(b""), "gzip", 0, True, b""),
                ("identity", body, "identity", len(body), True, body),
                ("no-encoding", body, "", len(body), True, body),
                ("identity-budget", body, "identity", len(body) - 1, False, b""),
                ("unsupported", normal, "br", len(body), False, b""),
                ("coding-list", normal, "gzip, gzip", len(body), False, b""),
                ("reserved-flags", bytes(reserved), "gzip", len(body), False, b""),
                ("wrong-method", bytes(wrong_method), "gzip", len(body), False, b""),
                ("wrong-signature", b"ZZ" + normal[2:], "gzip", len(body), False, b""),
                ("crc", bytes(corrupt_crc), "gzip", len(body), False, b""),
                ("header-crc", bytes(corrupt_header_crc), "gzip", len(body), False, b""),
                ("payload", bytes(corrupt_payload), "gzip", len(body), False, b""),
                ("truncated", normal[:-1], "gzip", len(body), False, b""),
                ("short-header", normal[:9], "gzip", len(body), False, b""),
                ("missing-name", missing_name, "gzip", len(body), False, b""),
                ("missing-comment", missing_comment, "gzip", len(body), False, b""),
                ("extra-boundary", b"\x1f\x8b\x08\x04" + bytes(6) + b"\xff\xff" + bytes(8),
                 "gzip", len(body), False, b""),
                ("missing-header-crc", b"\x1f\x8b\x08\x02" + bytes(14), "gzip", len(body), False, b""),
                ("missing-payload", b"\x1f\x8b\x08\0" + bytes(14), "gzip", len(body), False, b""),
                ("trailing-garbage", normal + b"junk", "gzip", len(body), False, b""),
                ("multiple-members", normal + gzip_member(b"tail"), "gzip", len(body) + 4, False, b""),
                ("output-budget", normal, "gzip", len(body) - 1, False, b""),
                ("expansion", gzip_member(b"A" * (1024 * 1024)), "gzip", 16384, False, b""),
                ("forged-small-isize", bytes(forged_size), "gzip", 16384, False, b""),
            ]
            for name, encoded, encoding, limit, accepted, expected in cases:
                with self.subTest(name=name):
                    source, decoded = work / (name + ".wire"), work / (name + ".decoded")
                    source.write_bytes(encoded)
                    decoded.write_bytes(expected)
                    subprocess.run([str(binary), str(source), encoding, str(limit), "ok" if accepted else "error",
                                    str(decoded)], check=True, timeout=10, capture_output=True, env={
                                        **os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                        "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
                                    })


if __name__ == "__main__":
    unittest.main()
