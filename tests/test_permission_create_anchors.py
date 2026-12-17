# SPDX-License-Identifier: Apache-2.0
"""Create/rename preflights execute real VFS, permission/IME policies and product rules."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class PermissionCreateAnchorTests(unittest.TestCase):
    def test_existing_anchor_parent_and_actual_missing_component_policies(self):
        permissions = (ROOT / "OpenXJ380/kernel/user/permissions.cpp").read_text()
        ime = (ROOT / "OpenXJ380/kernel/ime_config.cpp").read_text()
        platform = (ROOT / "graphics/ime/platform.cpp").read_text()

        def function(source, marker):
            start = source.index(marker)
            brace = source.index("{", start)
            depth, end = 1, brace + 1
            while depth:
                depth += (source[end] == "{") - (source[end] == "}")
                end += 1
            return source[start:end]

        # Reuse the existing platform/scheduler adapters, while replacing its
        # deliberately policy-free IME stub with the actual production policy.
        harness = (ROOT / "tests/permissions_harness.cpp").read_text()
        harness = harness.replace('#include "../include/', '#include "' + str(ROOT / "include") + '/')
        harness = harness.replace("Node *linkto = nullptr; };",
                                  "Node *linkto = nullptr; const char *name = nullptr; uint64_t ime_protection = 0; "
                                  "bool is_mount = false, readonly = false, native = true; Node *root = nullptr; "
                                  "unsigned references = 1, fsid = 1; uint64_t dev = 0; "
                                  "void *child = nullptr, *handle = nullptr; const char *linkname = nullptr; };")
        stub = function(harness, "static bool ime_vfs_requirements(")
        harness = harness.replace(stub,
                                  "static bool ime_vfs_requirements(Node *, const char *, int, uint8_t *);")
        opener = function(harness, "static Node *vfs_open(")
        harness = harness.replace(opener, opener.replace("    assert(!locked);", "    assert(!locked);\n"
                                                   "    active_task->file_access_error = 0;")
                                  .replace("    return nullptr;", "    active_task->file_access_error = ENOENT;\n"
                                           "    return nullptr;"))
        opener = function(harness, "static Node *vfs_open(")
        harness = harness.replace(opener, opener.replace("vfs_open(", "vfs_open_lookup(") + """
static Node *vfs_open(const char *path)
{
    Node *node = vfs_open_lookup(path);
    if (node) ++node->references;
    return node;
}
""")
        harness = harness.replace("static int vfs_close(Node *) { assert(!locked); ++closed_nodes; return 0; }",
                                  "static int vfs_close(Node *node) { assert(!locked && node && node->references > 1); "
                                  "--node->references; ++closed_nodes; return 0; }")
        harness = harness.replace("int main()", "void baseline_permissions_main()")
        ime_types = (ROOT / "OpenXJ380/include/input_method_platform.h").read_text()
        types = ime_types[ime_types.index("enum ImePathAccess"):ime_types.index("struct ImeProviderPolicy")]
        rules = platform[platform.index("static const ImePathRule protected_paths[]"):
                         platform.index("static int load_product_registry")]
        functions = ["static bool component_equal(", "static const char *component_end(",
                     "static uint64_t rule_access(", "static uint64_t path_policy(",
                     "static uint64_t name_policy(", "void ime_vfs_resolved_name(",
                     "static uint64_t node_policy(", "static bool ime_policy_access(",
                     "bool ime_vfs_access(", "bool ime_vfs_requirements("]
        prelude = types + rules + """
using ImeFileOperation = int;
struct ImePlatform { const ImePathRule *paths; uint32_t path_count; };
static ImePlatform actual_platform{protected_paths, sizeof(protected_paths) / sizeof(protected_paths[0])};
static const ImePlatform *ime_platform() { return &actual_platform; }
static const uint64_t PRIVATE_NODE = 1ULL << 60, READ_ONLY_NODE = 1ULL << 61, ANCHOR_NODE = 1ULL << 62;
"""
        with tempfile.TemporaryDirectory(prefix="xj380-create-anchor-") as directory:
            work = Path(directory)
            vfs = (ROOT / "OpenXJ380/driver/fs/vfs/vfs.cpp").read_text()
            (work / "permissions_normalize.inc").write_text(
                vfs[vfs.index("char *normalize_path(const char *path)"):vfs.index("char *vfs_cwd_path_build(")])
            for name, path in [("permissions_api.inc", "include/user/permissions.h"),
                               ("permissions_launch.inc", "include/user/process_launch.h")]:
                text = (ROOT / path).read_text()
                (work / name).write_text(re.sub(r"^#(?:include|pragma).*$", "", text, flags=re.M))
            (work / "permissions_production.inc").write_text(re.sub(r"^#include.*$", "", permissions, flags=re.M))
            (work / "permission_anchor_base.inc").write_text(harness)
            (work / "permission_anchor_ime.inc").write_text(
                prelude + "\n".join(function(ime, marker) for marker in functions))
            authorization = ["bool vfs_check_access(", "int vfs_last_error(",
                             "static bool check_child_creation(", "bool vfs_check_child_creation("]
            (work / "permission_anchor_vfs.inc").write_text(
                "\n".join(function(vfs, marker) for marker in authorization))
            native = (ROOT / "OpenXJ380/driver/fs/ext4/ext4.cpp").read_text()
            begin = native.index("static int rename_node(")
            end = native.index("    Guard guard;", begin)
            # Exercise the unchanged native authorization prelude. Stop before
            # WS/cache mutation; successful preparation releases its test pins.
            native_prelude = native[begin:end] + "    vfs_close(parent); free(copy); return 0;\n}\n"
            (work / "permission_anchor_native.inc").write_text(
                function(native, "static int failure(") +
                "\nnamespace NativeAdapter {\nstruct Node { vfs_node_t node; };\n" + native_prelude + "}\n")
            rename = function(vfs, "errno_t vfs_rename(")
            # These cases reach the native callback. The separate legacy
            # symlink transaction is outside this authorization fixture.
            legacy = function(rename, "    if ((node->type & file_symlink)")
            rename = rename.replace(legacy, legacy[:legacy.index("{")] +
                                    '{ assert(false && "legacy symlink branch"); return -ENOSYS; }')
            (work / "permission_anchor_vfs_rename.inc").write_text(rename)
            syscalls = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
            begin = syscalls.index("// Native ext4 owns replacement as one journal transaction.")
            end = syscalls.index("sys_(symlink,", begin)
            (work / "permission_anchor_sys_rename.inc").write_text(
                function(syscalls, "char *get_parent_path(") + "\n" + syscalls[begin:end])
            binary = work / "create-anchor"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-pthread",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(work),
                            str(ROOT / "tests/permission_create_anchor_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
