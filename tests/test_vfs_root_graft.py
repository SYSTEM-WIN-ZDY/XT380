# SPDX-License-Identifier: Apache-2.0
"""Production root publication and adapter rollback with private tree faults."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VfsRootGraftTests(unittest.TestCase):
    def test_identity_rejection_private_oom_and_writer_cleanup(self):
        source = (ROOT / "OpenXJ380/driver/fs/vfs/vfs.cpp").read_text()
        adapter = (ROOT / "OpenXJ380/driver/fs/ext4/ext4.cpp").read_text()
        cache = (ROOT / "OpenXJ380/driver/fs/ext4/io_cache.h").read_text()
        header = (ROOT / "OpenXJ380/include/fs/vfs/vfs.h").read_text()

        def function(text, marker):
            start = text.index(marker)
            while text.find(";", start) < text.index("{", start):
                start = text.index(marker, start + len(marker))
            first = text.index("{", start)
            depth, end = 1, first + 1
            while depth:
                depth += (text[end] == "{") - (text[end] == "}")
                end += 1
            return text[start:end]

        vfs_markers = ["void vfs_child_lock(", "void vfs_child_unlock(",
                       "bool vfs_uses_managed_lifetime(", "bool vfs_node_retiring_locked(",
                       "static bool private_subtree_quiet(", "int vfs_publish_system_root(",
                       "static bool child_member_locked(", "static int detached_retention_slot(",
                       "static void retain_detached_tree(",
                       "vfs_node_t vfs_node_alloc(", "void vfs_free(", "void vfs_free_child("]
        adapter_markers = ["static const xjext4::Volume &view(", "static Node *&handle_bucket(",
                           "static void link_handle(", "static Node *attach(",
                           "static void release(", "static void mark_io_failed(",
                           "static void destroy(", "static vfs_node_t open_mount_device(",
                           "static int mount_volume("]
        with tempfile.TemporaryDirectory(prefix="xj380-root-graft-") as directory:
            work = Path(directory)
            api = header[header.index("typedef struct vfs_node *vfs_node_t;"):header.index("struct fd {")]
            (work / "root_graft_api.inc").write_text(api)
            (work / "root_graft_vfs.inc").write_text("\n".join(function(source, name) for name in vfs_markers))
            begin = adapter.index("struct Mount;")
            end = adapter.index("static mutex_t operation_lock;")
            (work / "root_graft_adapter_types.inc").write_text(
                "namespace xjext4 {\n" + function(cache, "struct MountReadCache") + ";\n}\n" + adapter[begin:end])
            (work / "root_graft_adapter.inc").write_text(
                "\n".join(function(adapter, name) for name in adapter_markers))
            binary = work / "root-graft"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                            "-iquote", str(ROOT / "OpenXJ380/include/efi"),
                            str(ROOT / "tests/vfs_root_graft_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
