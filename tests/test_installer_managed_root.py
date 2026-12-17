# SPDX-License-Identifier: Apache-2.0
"""Run production managed RAM callbacks and VFS publication/mutation under sanitizers."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def definition(source, marker):
    start = source.index(marker)
    brace = source.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def host_irqs(source):
    return source.replace('__asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");',
                          "host_irq_save(&flags);").replace(
        '__asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");',
        "host_irq_restore(flags);")


class InstallerManagedRootTests(unittest.TestCase):
    def test_deep_commit_runtime_mutations_concurrency_and_mount_handoff(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-installer-managed-root-") as directory:
            work = Path(directory)
            for name in ("fs/vfs", "task", "user", "installer"):
                (work / name).mkdir(parents=True)
            header = (ROOT / "OpenXJ380/include/fs/vfs/vfs.h").read_text()
            api = header[header.index("typedef struct vfs_node *vfs_node_t;"):header.index("struct fd {")]
            list_header = (ROOT / "OpenXJ380/include/fs/vfs/list.h").read_text()
            list_first = list_header[list_header.index("#define list_first(list,"):]
            list_first = list_first.split("\n\n", 1)[0]
            (work / "fs/vfs/vfs.h").write_text('''#pragma once
#include <cstddef>
#include <cstdint>
using errno_t = int;
struct list { void *data; list *prev, *next; };
using list_t = list *;
struct llist_header { llist_header *next, *prev; };
''' + api + "\n" + list_first + "\n")
            shutil.copyfile(ROOT / "OpenXJ380/include/fs/vfs/tmpfs.h", work / "fs/vfs/tmpfs.h")
            shutil.copyfile(ROOT / "OpenXJ380/include/installer/root_limits.h", work / "installer/root_limits.h")
            (work / "task/pcb.h").write_text('''#pragma once
struct thread_control_block { unsigned long long tid; };
using tcb_t = thread_control_block *;
tcb_t get_current_task();
''')
            (work / "user/permissions.h").write_text("#pragma once\nvoid permissions_set_file_error(int);\n")
            (work / "ioctl.h").write_text("#pragma once\nconstexpr unsigned IOBLKSYNC = 0x1283;\n")
            source = (ROOT / "OpenXJ380/driver/fs/vfs/vfs.cpp").read_text()
            markers = [
                "void vfs_set_managed_lifetime(", "bool vfs_uses_managed_lifetime(",
                "void vfs_set_unlinked_lifetime(", "bool vfs_uses_unlinked_lifetime(",
                "void vfs_set_finalize_node(", "void vfs_set_checked_unmount(",
                "void vfs_set_reject_overmount(", "bool vfs_node_retiring_locked(",
                "class ReadonlyTraversalGuard", "class PathTraversalGuard", "vfs_node_t vfs_node_alloc(",
                "bool boot_tree_valid(", "int vfs_publish_system_tree(", "int vfs_regist_checked(",
                "static inline char *pathtok(", "static inline void do_open(", "static inline void do_update(",
                "static vfs_node_t reserve_creation(", "static int finish_creation(", "static int create_child(",
                "static errno_t mkdir_with_metadata(", "errno_t vfs_mkdir(",
                "static errno_t mkfile_with_metadata(", "errno_t vfs_mkfile(",
                "static int finalize_backend_node(", "int vfs_close_cached_backend(",
                "static int finalize_deleted_node(", "static errno_t delete_impl(",
                "errno_t vfs_delete_owned(", "errno_t vfs_close(", "errno_t vfs_mount(",
                "size_t vfs_read(", "size_t vfs_write(", "errno_t vfs_resize_fast(",
                "static bool is_descriptor_endpoint(", "static bool legacy_cache_domain(",
                "static vfs_node_t vfs_child_find_for_open(", "struct VfsNodeReference", "static int retain_parent(",
                "struct LinkTargetStorage", "static bool link_expansion_fits(",
                "static vfs_node_t vfs_open_impl(", "vfs_node_t vfs_open("]
            (work / "managed_vfs.inc").write_text("\n".join(
                definition(source, marker) + (";" if marker.startswith(("class ", "struct ")) else "")
                for marker in markers))
            tmpfs = (ROOT / "OpenXJ380/driver/fs/vfs/tmpfs.cpp").read_text()
            (work / "managed_tmpfs.inc").write_text(host_irqs(
                tmpfs[tmpfs.index("// Original Apache-2.0 private bootstrap"):]))
            mode = (ROOT / "OpenXJ380/kernel/installer_mode.cpp").read_text()
            mode_header = (ROOT / "OpenXJ380/include/installer_mode.h").read_text()
            types = mode_header[mode_header.index("enum class RootStageState"):
                                mode_header.index("// Boot-thread staging only")]
            (work / "managed_mode.inc").write_text("namespace installer {\n" + types + '''
TmpfsPrivateTree private_root;
RootStageSnapshot root_snapshot;
const void *root_owner;
uint64_t root_owner_tid;
unsigned char root_lock;
''' + host_irqs(definition(mode, "class RootLock")) + ";\n" + "\n".join(
                definition(mode, marker) for marker in ("bool root_stage_snapshot(", "int root_publish_private(",
                                                       "int root_prepare_mountpoint(")) + "\n}\n" +
                definition(mode, "bool installer_root_is_tmpfs_ready("))
            binary = work / "managed-root"
            command = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-pthread",
                       "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                       str(ROOT / "tests/installer_managed_root_harness.cpp"), "-o", str(binary)]
            result = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60,
                                    env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                                             UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1"))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("actual managed-root publication and runtime passed", result.stdout)
            print(result.stdout.strip())
            # A disposable copy of the exact previous handoff reproduces the
            # production boot failure with the same real resolver, not a seam
            # that manufactures ENOENT on lookup failure.
            actual = (work / "managed_tmpfs.inc").read_text()
            fixed = '''    if (vfs_mkdir(path) < 0) return -vfs_last_error();
    vfs_node_t node = vfs_open(path);'''
            previous = '''    vfs_node_t node = vfs_open(path);
    if (!node && vfs_last_error() == ENOENT)
    {
        if (vfs_mkdir(path) < 0) return -vfs_last_error();
        node = vfs_open(path);
    }'''
            self.assertEqual(actual.count(fixed), 1)
            (work / "managed_tmpfs.inc").write_text(actual.replace(fixed, previous))
            result = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary), "previous-handoff"], capture_output=True, text=True, timeout=60,
                                    env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                                             UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1"))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("reproduces production -EIO before mkdir", result.stdout)
            print(result.stdout.strip())


if __name__ == "__main__":
    unittest.main()
