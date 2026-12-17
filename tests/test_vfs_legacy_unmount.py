# SPDX-License-Identifier: Apache-2.0
"""Actual VFS legacy-unmount quiescence and checked teardown publication."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class LegacyUnmountTests(unittest.TestCase):
    def test_actual_legacy_retirement_barriers_and_error_publication(self):
        self.run_scenarios(("busy_refs", "active_pathwalk", "prepare_failure", "late_failure",
                            "retirement", "legacy_symlink_busy"))

    def test_legacy_cached_symlink_desired_successful_unmount(self):
        # Text cache references are evicted before the external busy scan.
        self.run_scenarios(("legacy_symlink",))

    def test_lazy_first_follow_requires_independent_cache_and_caller_references(self):
        self.run_scenarios(("lazy_reference",))

    def test_concurrent_lazy_publication_preserves_one_cache_owner_and_each_caller(self):
        self.run_scenarios(("lazy_concurrent",))

    def test_generic_subtree_free_must_not_invalidate_external_legacy_cache(self):
        self.run_scenarios(("cached_target_free",))

    def test_checked_prune_failures_overflow_and_complete_fat_scan(self):
        self.run_scenarios(("checked_prune", "prune_close_error", "cross_cache_error", "cache_overflow",
                            "fat_scan_retirement", "fat_scan_error", "detached_capacity"))

    def test_full_symlink_paths_reject_truncation_and_balance_failed_allocations(self):
        self.run_scenarios(("long_links",))

    def test_parent_capture_survives_concurrent_rename_and_last_parent_delete(self):
        self.run_scenarios(("parent_dotdot", "parent_relative"))

    def test_virtual_link_rename_preserves_identity_cache_and_exact_parent_pins(self):
        self.run_scenarios(("rename_relative", "rename_cache_error"))

    def test_name_publication_precedes_old_name_free(self):
        self.run_scenarios(("rename_name_publication",))

    def test_previous_parent_and_name_gaps_are_detected_by_actual_sanitized_oracles(self):
        evidence = Path(tempfile.mkdtemp(prefix="xj380-vfs-parent-rename-oracles-"))
        for regression, scenario in (("dotdot", "parent_dotdot"), ("relative", "parent_relative"),
                                     ("name", "rename_name_publication")):
            with self.subTest(regression=regression):
                self.run_scenarios((scenario,), regression, evidence)
        print("Historical gap ASan evidence:", evidence)

    def run_scenarios(self, scenarios, regression=None, evidence=None):
        source = (ROOT / "OpenXJ380/driver/fs/vfs/vfs.cpp").read_text()
        header = (ROOT / "OpenXJ380/include/fs/vfs/vfs.h").read_text()
        # Reintroduce only the previously reviewed ordering into an isolated
        # extracted host body, and require a real ASan use-after-free. This
        # proves the lock/free seams reach each former gap rather than merely
        # accepting a test-specific implementation with the same behavior.
        if regression == "dotdot":
            before = "            vfs_child_lock();\n            vfs_node_t parent = current->parent;"
            after = "            vfs_node_t parent = current->parent;\n            vfs_child_lock();"
            assert source.count(before) == 1
            source = source.replace(before, after, 1)
        elif regression == "relative":
            before = ("                    int parent_error = retain_parent(current, relative_parent);\n"
                      "                    if (parent_error) { permissions_set_file_error(-parent_error); goto err; }\n"
                      "                    char *parent_path = vfs_get_fullpath(relative_parent.node);")
            assert source.count(before) == 1
            source = source.replace(before,
                "                    char *parent_path = vfs_get_fullpath(current->parent);", 1)
        elif regression == "name":
            before = "                node->name = copy;\n                copy = NULL;"
            assert source.count(before) == 1
            source = source.replace(before, "", 1)
            before = "            free(old_name);\n            return error;"
            assert source.count(before) == 1
            source = source.replace(before,
                "            free(old_name);\n"
                "            if (!error) { node->name = copy; copy = NULL; }\n"
                "            return error;", 1)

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
        with tempfile.TemporaryDirectory(prefix="xj380-vfs-legacy-unmount-") as temporary:
            work = Path(temporary)
            (work / "vfs_readonly_api.inc").write_text(header[header.index("typedef struct vfs_node *vfs_node_t;"):
                                                                header.index("struct fd {")])
            syscall_header = (ROOT / "OpenXJ380/include/syscall/syscall.h").read_text()
            end = syscall_header.index("} fd_file_handle;") + len("} fd_file_handle;")
            begin = syscall_header.rfind("typedef struct {", 0, end)
            (work / "vfs_fd_api.inc").write_text(syscall_header[begin:end])
            syscalls = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
            begin = syscalls.index("sys_(unlink)\n")
            end = syscalls.index("static uint64_t access_kernel_path", begin)
            (work / "vfs_unlink_production.inc").write_text(syscalls[begin:end])
            fat = (ROOT / "OpenXJ380/driver/fs/fatfs/fatfs.cpp").read_text()
            begin = fat.index("static bool fatfs_should_prune_child(")
            prune = fat[begin:fat.index("static uint64_t fatfs_time_to_ns(", begin)]
            begin = fat.index("static int fatfs_publish_cached_child(")
            publish = fat[begin:fat.index("errno_t fatfs_mount(", begin)]
            begin = fat.index("int fatfs_stat(")
            stat = fat[begin:fat.index("int fatfs_delete(", begin)]
            (work / "fat_stat_production.inc").write_text(prune + publish + stat)
            (work / "vfs_readonly_production.inc").write_text("\n".join(pieces))
            # Reuse only the original platform/backend fixtures. Production
            # VFS comes from this run's extraction, not an old frozen copy.
            fixture = (ROOT / "tests/vfs_readonly_harness.cpp").read_text()
            fixture = fixture[:fixture.index("static unsigned endpoint_opens")]
            # Platform seams pause outside the real production lock; production
            # bodies remain unchanged, including parent capture/publication.
            fixture = fixture.replace("static void spin_lock(spin_t *lock)",
                "static void (*before_child_lock_seam)();\n"
                "static void (*allocation_seam)(size_t);\n"
                "static void (*after_free_seam)(uintptr_t);\n"
                "static void spin_lock(spin_t *lock)")
            fixture = fixture.replace("    lock->mutex.lock();",
                "    if (lock == &vfs_child_list_lock && before_child_lock_seam) before_child_lock_seam();\n"
                "    lock->mutex.lock();")
            fixture = fixture.replace("    int count = fail_allocation.load();",
                "    if (allocation_seam) allocation_seam(size);\n"
                "    int count = fail_allocation.load();")
            fixture = fixture.replace("    std::free(pointer);",
                "    uintptr_t released_address = reinterpret_cast<uintptr_t>(pointer);\n"
                "    std::free(pointer);\n"
                "    if (after_free_seam) after_free_seam(released_address);")
            (work / "vfs_fixture.inc").write_text(fixture)
            binary = work / "legacy-unmount"
            subprocess.run(["g++", "-std=gnu++17", "-Wall", "-Wextra", "-Wno-unused-function", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-pthread", "-I", str(work),
                            str(ROOT / "tests/vfs_legacy_unmount_harness.cpp"), "-o", str(binary)], check=True)
            for scenario in scenarios:
                with self.subTest(scenario=scenario):
                    result = subprocess.run([str(binary), scenario], check=not regression, timeout=20,
                                            capture_output=bool(regression),
                                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                                 "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
                    if regression:
                        output = result.stdout + result.stderr
                        (evidence / (regression + ".log")).write_bytes(output)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn(b"AddressSanitizer: heap-use-after-free", output)


if __name__ == "__main__":
    unittest.main()
