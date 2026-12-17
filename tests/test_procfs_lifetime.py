# SPDX-License-Identifier: Apache-2.0
"""Actual procfs context/FD/cache bodies against actual VFS retirement code.

Platform IRQ/scheduler primitives and unrelated process-info formatters are
seams. This verifies PCB collection lifetime, not live exec/VMA snapshots.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    first = source.index("{", start)
    depth, end = 1, first + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class ProcfsLifetimeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-procfs-lifetime-")
        work = cls.work = Path(cls.temporary.name)
        source = (ROOT / "OpenXJ380/driver/fs/vfs/vfs.cpp").read_text()
        header = (ROOT / "OpenXJ380/include/fs/vfs/vfs.h").read_text()

        def region(start, end):
            first = source.index(start)
            return source[first:source.index(end, first)]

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
        (work / "vfs_readonly_api.inc").write_text(header[header.index("typedef struct vfs_node *vfs_node_t;"):
                                                          header.index("struct fd {")])
        syscalls = (ROOT / "OpenXJ380/include/syscall/syscall.h").read_text()
        end = syscalls.index("} fd_file_handle;") + len("} fd_file_handle;")
        begin = syscalls.rfind("typedef struct {", 0, end)
        (work / "vfs_fd_api.inc").write_text(syscalls[begin:end])
        kernel_syscalls = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
        begin = kernel_syscalls.index("sys_(unlink)\n")
        end = kernel_syscalls.index("static uint64_t access_kernel_path", begin)
        (work / "vfs_unlink_production.inc").write_text(kernel_syscalls[begin:end])
        (work / "vfs_readonly_production.inc").write_text("\n".join(pieces))
        fixture = (ROOT / "tests/vfs_readonly_harness.cpp").read_text()
        fixture = fixture[:fixture.index("static unsigned endpoint_opens")]
        fixture = fixture.replace("    uint64_t tid = 1;\n",
                                  "    uint64_t tid = 1;\n    bool kernel_exit_pending = false;\n"
                                  "    LinuxPidIdentity *linux_tid_identity = nullptr;\n"
                                  "    LinuxCredential *linux_credential = nullptr;\n")
        fixture = fixture.replace("    assert(!held_locks);\n    if (observe_dup_lock", "    if (observe_dup_lock")
        fixture = fixture.replace("assert(held_locks == 1); --held_locks", "assert(held_locks > 0); --held_locks")
        fixture = fixture.replace("static void *checked_malloc(size_t size)\n{",
                                  "static void procfs_test_allocation_hook();\n"
                                  "static void *checked_malloc(size_t size)\n{\n"
                                  "    procfs_test_allocation_hook();")
        (work / "vfs_fixture.inc").write_text(fixture)
        strip = lambda text: "\n".join(line for line in text.splitlines() if not line.startswith("#include"))
        for path in ("include/task/linux_pid_namespace.h", "include/task/linux_task_identity.h",
                     "kernel/task/linux_pid_namespace.cpp", "include/user/linux_user_namespace.h"):
            (work / Path(path).name).write_text(strip((ROOT / "OpenXJ380" / path).read_text()))
        (work / "fd_api.inc").write_text(strip((ROOT / "OpenXJ380/include/syscall/fd_lifetime.h").read_text()))
        (work / "fd_production.inc").write_text(strip((ROOT / "OpenXJ380/kernel/syscall/fd_lifetime.cpp").read_text()))
        (work / "proc_api.inc").write_text(strip((ROOT / "OpenXJ380/include/procfs.h").read_text()))
        proc = (ROOT / "OpenXJ380/driver/fs/vfs/procfs.cpp").read_text()
        begin = proc.index("// A process file can outlive")
        end = proc.index("const char filesystems_content", begin)
        context = proc[begin:end].replace('__asm__ volatile("cli" ::: "memory");', "test_irq_disable();")
        context = context.replace('__asm__ volatile("sti" ::: "memory");', "test_irq_enable();")
        (work / "proc_context.inc").write_text(context)
        markers = ["static const char *procfs_kernel_cmdline(", "static const char *procfs_kernel_version(",
                   "static const char *procfs_kernel_ostype(", "static const char *procfs_kernel_osrelease(",
                   "static const char *procfs_kernel_hostname(", "static size_t procfs_copy_task_cmdline(",
                   "static size_t procfs_task_cmdline_len(", "void procfs_open(", "void procfs_close(",
                   "static int procfs_acquire_map_leader(", "static size_t procfs_read_fdinfo(",
                   "size_t procfs_readlink(", "size_t procfs_write(", "size_t procfs_read(",
                   "errno_t procfs_stat(", "void procfs_self_open(", "void procfs_self_close(",
                   "size_t procfs_self_read(", "size_t procfs_self_write(", "size_t procfs_self_readlink(",
                   "errno_t procfs_self_stat("]
        (work / "proc_callbacks.inc").write_text("\n".join(function(proc, marker) for marker in markers))
        begin = proc.index("static void procfs_discard_private(vfs_node_t node);")
        (work / "proc_mount.inc").write_text(proc[begin:proc.index("void procfs_open(", begin)])
        copy = function(proc, "static size_t procfs_copy_content(void *addr, size_t offset, size_t size, "
                              "const char *content, size_t content_len)\n{")
        (work / "proc_copy.inc").write_text(copy.replace("procfs_copy_content(", "procfs_copy_content_impl(", 1))
        begin = proc.index("// All process-cache publication")
        (work / "proc_tail.inc").write_text(proc[begin:])
        cls.binary = work / "procfs"
        result = subprocess.run(["clang++", "-std=gnu++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                 "-Wno-unused-variable", "-O1", "-g", "-pthread", "-fsanitize=address,undefined",
                                 "-fno-omit-frame-pointer", "-I", str(work),
                                 str(ROOT / "tests/procfs_lifetime_harness.cpp"), "-o", str(cls.binary)],
                                capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def scenario(self, name):
        result = subprocess.run([str(self.binary), name], capture_output=True, text=True, timeout=30,
                                env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                                         UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1"))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS actual procfs", result.stdout)

    def test_held_nodes_survive_collection_then_return_enoent_and_reap(self):
        self.scenario("retired")

    def test_live_operation_blocks_collection_only_until_completion(self):
        self.scenario("live")

    def test_dead_callback_tickets_obey_cpu_refs_and_fd_first_cleanup(self):
        self.scenario("dead")

    def test_numeric_fd_replacement_and_refresh_preserve_open_nodes(self):
        self.scenario("fd")

    def test_creation_defers_critical_work_and_self_is_dynamic(self):
        self.scenario("self")

    def test_concurrent_private_publication_and_allocation_failures(self):
        self.scenario("publication")

    def test_bootstrap_mount_handoff_authentication_and_old_backend_errors(self):
        self.scenario("mount")


if __name__ == "__main__":
    unittest.main()
