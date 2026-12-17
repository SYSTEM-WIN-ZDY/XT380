# SPDX-License-Identifier: Apache-2.0
"""Actual source retention, devfs capture and block registry with CPU/VFS seams."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_block_access import function, host_core


ROOT = Path(__file__).resolve().parents[1]


class InstallerSourceLifetimeTests(unittest.TestCase):
    def test_real_retention_and_registry_boundaries(self):
        with tempfile.TemporaryDirectory(prefix="xj380-source-lifetime-") as temporary:
            work = Path(temporary)
            for directory in ("fs/vfs", "installer", "efi", "task"):
                (work / directory).mkdir(parents=True)
            for path in ("block_access.h", "fs/vfs/devfs.h", "installer/source_lifetime.h",
                         "installer/source_reader.h", "installer/stream_index.h", "installer/package.h",
                         "efi/installer_handoff.h"):
                shutil.copyfile(ROOT / "OpenXJ380/include" / path, work / path)
            (work / "krlibc.h").write_text("""#pragma once
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <cstring>
""")
            (work / "device.h").write_text("""#pragma once
#include <cstdint>
#include <cstddef>
using errno_t = int;
enum { DEVICE_BLOCK, DEVICE_STREAM, DEVICE_FB };
struct device_t {
    int flag, type;
    uint64_t size, sector_size, vdiskid;
    size_t (*write)(int, uint8_t *, size_t, size_t);
    char drive_name[50];
};
struct list { void *data; list *next, *prev; };
using list_t = list *;
enum { file_none=1, file_dir=2, file_block=4, file_stream=8, file_fbdev=16,
       file_delete=32, file_unlinked=64 };
struct vfs_node {
    unsigned fsid, type, refcount;
    void *handle;
    uint64_t size, realsize, rdev;
    vfs_node *parent;
    list_t child;
};
using vfs_node_t = vfs_node *;
int vfs_close(vfs_node_t);
void empty();
""")
            (work / "llist.h").write_text("""#pragma once
struct llist_header { llist_header *next, *prev; };
void llist_append(llist_header *, llist_header *);
""")
            (work / "task/pcb.h").write_text("""#pragma once
#include <cstdint>
enum TaskStatus { RUNNING, DEATH, OUT };
enum { TASK_KERNEL_LEVEL = 0, TASK_IDLE_LEVEL = 1, TASK_USER_LEVEL = 3 };
struct Task { uint64_t tid; TaskStatus status; unsigned task_level = TASK_KERNEL_LEVEL, ime_storage_depth = 0; };
using tcb_t = Task *;
tcb_t get_current_task();
""")
            (work / "fs/vfs/vfs.h").write_text("#pragma once\n#include <device.h>\n"
                                               "size_t vfs_read(vfs_node_t, void *, uint64_t, size_t);\n")
            (work / "block_source.h").write_text("""#pragma once
#include <block_access.h>
#include <efi/installer_handoff.h>
int block_source_match(const XJ_INSTALLER_SOURCE &, BlockExtent *);
int block_source_require_usb_guard(const XJ_INSTALLER_SOURCE &, const BlockExtent &);
""")
            registry = (ROOT / "OpenXJ380/driver/block_access.cpp").read_text()
            (work / "registry.inc").write_text(host_core(registry))
            devfs = (ROOT / "OpenXJ380/driver/fs/vfs/dev.cpp").read_text()
            pieces = [function(devfs, "struct RegisteredDeviceHandle") + ";",
                      function(devfs, "static uint64_t handle_generation("),
                      function(devfs, "int block_access_resolve_node(")]
            start = devfs.index("// Original registration-based node capture")
            end = devfs.index("static errno_t devfs_register0(", start)
            pieces.append(devfs[start:end])
            pieces.append(function(devfs, "static errno_t devfs_register0("))
            (work / "devfs.inc").write_text("\n".join(pieces))
            binary = work / "source-lifetime"
            result = subprocess.run([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                str(ROOT / "OpenXJ380/kernel/installer/source_lifetime.cpp"),
                str(ROOT / "OpenXJ380/kernel/installer/source_reader.cpp"),
                str(ROOT / "OpenXJ380/kernel/installer/stream_index.cpp"),
                str(ROOT / "OpenXJ380/kernel/installer/package.cpp"),
                str(ROOT / "tests/installer_source_lifetime_harness.cpp"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            cases = ("normal", "optical", "reentrant", "unsupported", "missing_node", "duplicate_node",
                     "stale_node", "overflow_ref", "retiring_node", "deep_tree", "wide_tree", "other_owner",
                     "generation", "geometry", "metadata", "postmatch", "postmatch_close_error", "pin_cleanup_error",
                     "rollback", "rollback_close_error", "rollback_release_error", "published", "quarantine",
                     "owner_death", "owner_reuse", "foreign_token", "shared_lease", "scan_lease", "registration",
                     "management_busy", "existing_shared", "existing_exclusive", "no_current_task",
                     "registration_stream", "readonly_stream", "readonly_source_fault", "stream_writable",
                     "usb_stream", "usb_unguarded", "usb_disconnected", "usb_midread_disconnect",
                     "boot_owner_stream")
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            for case in cases:
                with self.subTest(case=case):
                    result = subprocess.run([str(binary), case], env=environment, capture_output=True,
                                            text=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            print(f"{len(cases)} actual source-lifetime scenarios passed", flush=True)


if __name__ == "__main__":
    unittest.main()
