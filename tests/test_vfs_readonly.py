"""Run production VFS read-only guards and teardown paths under host sanitizers."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class ReadonlyVfsTests(unittest.TestCase):
    def test_mutation_rejection_reference_lifetimes_and_concurrent_unmount(self):
        source = (ROOT / "OpenXJ380/driver/fs/vfs/vfs.cpp").read_text()
        header = (ROOT / "OpenXJ380/include/fs/vfs/vfs.h").read_text()

        def region(start, end):
            first = source.index(start)
            return source[first:source.index(end, first)]

        # Exercise the actual implementation. Only device/permission/platform
        # dependencies are replaced; the selected VFS bodies are unchanged.
        pieces = [
            region("// Optional filesystem properties", "tty_t *defualt_tty"),
            region("static void empty_func()", "struct vfs_callback   vfs_empty_callback;"),
            region("void vfs_child_lock()", "vfs_filesystem_t get_filesystem("),
            region("vfs_node_t vfs_child_append(", "errno_t vfs_register_alias("),
            region("static errno_t mkdir_with_metadata(", "int vfs_regist("),
            region("static constexpr unsigned VFS_MAX_LINK_DEPTH", "void vfs_update("),
            region("static fd_file_handle *fd_link_duplicate(", "vfs_node_t get_rootdir("),
            region("vfs_node_t vfs_node_alloc(", "bool is_virtual_fs("),
            region("// Checked cache retirement.", "void *general_map("),
            region("spin_t get_path_lock", "char *at_resolve_pathname("),
            region("char *normalize_path(const char *path)", "char *vfs_cwd_path_build("),
        ]
        api = header[header.index("typedef struct vfs_node *vfs_node_t;"):
                     header.index("struct fd {")]
        with tempfile.TemporaryDirectory(prefix="xj380-vfs-readonly-") as directory:
            work = Path(directory)
            (work / "vfs_readonly_api.inc").write_text(api)
            syscall_header = (ROOT / "OpenXJ380/include/syscall/syscall.h").read_text()
            fd_end = syscall_header.index("} fd_file_handle;") + len("} fd_file_handle;")
            fd_start = syscall_header.rfind("typedef struct {", 0, fd_end)
            (work / "vfs_fd_api.inc").write_text(syscall_header[fd_start:fd_end])
            syscalls = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
            unlink_first = syscalls.index("sys_(unlink)\n")
            unlink_last = syscalls.index("static uint64_t access_kernel_path", unlink_first)
            (work / "vfs_unlink_production.inc").write_text(syscalls[unlink_first:unlink_last])
            (work / "vfs_readonly_production.inc").write_text("\n".join(pieces))
            tmpfs = (ROOT / "OpenXJ380/driver/fs/vfs/tmpfs.cpp").read_text()
            (work / "tmpfs_socket.inc").write_text("\n".join((
                tmpfs[tmpfs.index("typedef struct tmpfs_entry"):tmpfs.index("static size_t tmpfs_read(")],
                tmpfs[tmpfs.index("static errno_t tmpfs_delete("):tmpfs.index("static errno_t tmpfs_rename(")],
                tmpfs[tmpfs.index("static void tmpfs_close("):tmpfs.index("static errno_t tmpfs_poll(")],
                region("int vfs_create_tmpfs_socket(", "static errno_t mkdir_with_metadata("),
            )))
            binary = work / "readonly-vfs"
            subprocess.run([
                "g++", "-std=gnu++17", "-O1", "-g", "-Wall", "-Wextra",
                "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-pthread",
                "-I", str(work), str(ROOT / "tests/vfs_readonly_harness.cpp"), "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
