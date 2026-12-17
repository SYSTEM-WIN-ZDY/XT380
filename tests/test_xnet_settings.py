# SPDX-License-Identifier: Apache-2.0
"""Run the production persistent store with torn-write and namespace faults."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[1]


def record(revision=1, enabled=1, address="192.0.2.10", **changes):
    fields = {"format": "xnet-1", "revision": revision, "enabled": enabled, "ipv4": "static",
              "address": address, "prefix": 24, "gateway": "192.0.2.1", "dns": "manual", "server": "223.5.5.5"}
    fields.update(changes)
    body = "".join(f"{key}={value}\n" for key, value in fields.items())
    return "commit=XNETDONE\n" + body + f"crc32={zlib.crc32(body.encode()):08x}\n"


def record_v6(**changes):
    fields = {"format": "xnet-2", "revision": 1, "enabled": 1, "ipv4": "static",
              "address": "192.0.2.10", "prefix": 24, "gateway": "192.0.2.1", "dns": "manual",
              "server_count": 2, "server": "fe80::53%1", "server2": "2001:db8::53"}
    fields.update(changes)
    body = "".join(f"{key}={value}\n" for key, value in fields.items())
    return "commit=XNETDONE\n" + body + f"crc32={zlib.crc32(body.encode()):08x}\n"


class XNetSettingsTests(unittest.TestCase):
    def test_snapshots_and_fault_recovery(self):
        with tempfile.TemporaryDirectory(prefix="xj380-xnet-settings-") as directory:
            work = Path(directory)

            def write(path, content):
                target = work / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(content)

            for name in ("xnet.h", "xnet_manager.h"):
                write(name, (ROOT / "include" / name).read_text())
            write("net/xnet_address.h", (ROOT / "include/net/xnet_address.h").read_text())
            write("errno.h", "#pragma once\n#include_next <errno.h>\n")
            write("krlibc.h", "#pragma once\n#include <cstdlib>\n#include <cstring>\n")
            write("fs/vfs/vfs.h", '''#pragma once
#include <cstdint>
#include <string>
struct Node { std::string path, data; uint64_t size = 0; uint16_t type = 1; Node *linkto = nullptr; };
using vfs_node_t = Node *;
enum { file_none = 1, file_dir = 2, file_block = 4, file_stream = 8, file_symlink = 16 };
struct FileSystem { char name[10]; };
using vfs_filesystem_t = FileSystem *;
vfs_node_t vfs_open_no_follow(const char *);
int vfs_mkdir(const char *);
int vfs_mkfile(const char *);
int vfs_close(vfs_node_t);
char *vfs_get_fullpath(vfs_node_t);
size_t vfs_read(vfs_node_t, void *, size_t, size_t);
size_t vfs_write(vfs_node_t, void *, size_t, size_t);
int vfs_resize(vfs_node_t, uint64_t);
int vfs_last_error();
vfs_filesystem_t get_filesystem_node(vfs_node_t);
''')
            write("fs/ext4/ext4.h", '''#pragma once
#include <fs/vfs/vfs.h>
bool ext4fs_owns_node(vfs_node_t);
int ext4fs_sync(vfs_node_t);
''')
            write("user/permissions.h", "#pragma once\nint permissions_file_error();\n")
            vectors = {"valid_v6": record_v6(), "valid_one": record(), "valid_two": record(2, address="192.0.2.20"),
                       "conflict": record(enabled=0), "last_revision": record((1 << 64) - 2)}
            invalid = [record(0), record((1 << 64) - 1), record(prefix=33), record(address="192.0.2.0"),
                       record(gateway="192.0.3.1"), record(dns="auto", server="0.0.0.0"),
                       record(address="192.000.2.10"), record(server="239.1.1.1"), record(unknown="ignored?")]
            invalid.extend([record_v6(server_count=3), record_v6(server="fe80::53%2"),
                            record_v6(server="ff02::53"), record_v6(server_count=1),
                            record_v6(server="2001:db8::53%1"), record_v6(server="FE80::53%1"),
                            record_v6(server="::ffff:192.0.2.53")])
            text = "".join(f"static const char {name}[] = {json.dumps(value)};\n" for name, value in vectors.items())
            text += "static const char *invalid_records[] = {\n" + ",\n".join(map(json.dumps, invalid)) + "};\n"
            write("vectors.inc", text)
            binary = work / "settings-test"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-I", str(work), str(ROOT / "OpenXJ380/kernel/net/xnet_settings.cpp"),
                            str(ROOT / "tests/xnet_settings_harness.cpp"), "-o", str(binary)], check=True, timeout=90)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
