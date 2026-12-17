# SPDX-License-Identifier: Apache-2.0
"""Run actual private tmpfs and installer-root bodies under ASan/UBSan."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    brace = source.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
        end += 1
    return source[start:end]


class InstallerPrivateRootTests(unittest.TestCase):
    def test_actual_root_copy_rollback_seal_and_all_allocation_failures(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-installer-private-root-") as temporary:
            work = Path(temporary)
            for name in ("installer", "fs/vfs", "task", "user"):
                (work / name).mkdir(parents=True, exist_ok=True)
            for name in ("installer/package.h", "installer/context.h", "installer/root_limits.h",
                         "installer_protocol.h", "fs/vfs/tmpfs.h"):
                shutil.copyfile(ROOT / "OpenXJ380/include" / name, work / name)
            mode_header = (ROOT / "OpenXJ380/include/installer_mode.h").read_text()
            public_types = mode_header[mode_header.index("enum class RootStageState"):
                                       mode_header.index("// Boot-thread staging only")]
            (work / "installer_mode.h").write_text('''#pragma once
#include <cstdint>
#include <fs/vfs/vfs.h>
#include <installer_protocol.h>
struct BOOT_CONFIG { uint64_t boot_flags, installer_root_pak, installer_root_pak_size,
                             system_payload_pak, system_payload_pak_size; };
constexpr uint64_t BOOT_FLAG_INSTALLER = 1ULL << 7;
bool installer_root_is_tmpfs_ready();
int installer_prepare_root(const BOOT_CONFIG &);
int installer_launch_app_checked();
void installer_launch_app();
const BOOT_CONFIG *installer_current_boot_config();
vfs_node_t installer_base_root();
namespace installer {
''' + public_types + "}\n")
            vfs = (ROOT / "OpenXJ380/include/fs/vfs/vfs.h").read_text()
            vnode = function(vfs, "struct vfs_node {") + ";\n"
            types_start = vfs.rindex("enum {", 0, vfs.index("file_none"))
            file_types = vfs[types_start:vfs.index("};", types_start) + 2]
            (work / "fs/vfs/vfs.h").write_text('''#pragma once
#include <cstddef>
#include <cstdint>
struct list { void *data; list *prev, *next; };
using list_t = list *;
using errno_t = int;
using vfs_node_t = struct vfs_node *;
constexpr unsigned PAGE_SIZE = 4096;
''' + file_types + '\n' + vnode + '\nvfs_node_t vfs_node_alloc(vfs_node_t, const char *);\n')
            (work / "task/pcb.h").write_text('''#pragma once
#include <cstdint>
struct thread_control_block { uint64_t tid; };
using tcb_t = thread_control_block *;
tcb_t get_current_task();
''')
            (work / "krlibc.h").write_text('''#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
constexpr int EOK = 0;
''')
            (work / "proto.hpp").write_text('''#pragma once
#include <krlibc.h>
void write_serial_fmt(const char *, ...);
int create_user_process_from_file(char *, char **, char **);
''')
            (work / "user/user.h").write_text('''#pragma once
void *task_effective_user();
''')
            (work / "user/permissions.h").write_text('''#pragma once
constexpr int XUT_Admin = 2;
inline unsigned char user_type_permission_mask(int) { return 31; }
bool permissions_have(unsigned char);
''')
            source = (ROOT / "OpenXJ380/driver/fs/vfs/vfs.cpp").read_text()
            (work / "vnode_alloc.inc").write_text(function(source, "vfs_node_t vfs_node_alloc("))
            tmpfs = (ROOT / "OpenXJ380/driver/fs/vfs/tmpfs.cpp").read_text()
            private_start = tmpfs.index("// Original Apache-2.0 private bootstrap")
            private_end = tmpfs.index("// Original Apache-2.0 managed installer RAM backend")
            (work / "tmpfs_private.inc").write_text(tmpfs[private_start:private_end])
            mode = (ROOT / "OpenXJ380/kernel/installer_mode.cpp").read_text()
            old_save = '__asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");'
            old_restore = '__asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");'
            self.assertEqual(mode.count(old_save), 1)
            self.assertEqual(mode.count(old_restore), 1)
            mode = mode.replace(old_save, "host_irq_save(&flags);").replace(old_restore,
                                                                                 "host_irq_restore(flags);")
            (work / "installer_mode_actual.inc").write_text(mode)
            stage = work / "root"
            (stage / "apps/installer").mkdir(parents=True)
            executable = stage / "apps/installer/installer.elf"
            executable.write_bytes(b"fixture executable bytes\0\x80\xff")
            executable.chmod(0o755)
            (stage / "config").mkdir()
            (stage / "config/README.md").write_bytes(b"actual config guide fixture\n")
            (stage / "empty").write_bytes(b"")
            pak = work / "root.pak"
            subprocess.run(["python3", str(ROOT / "tools/make_pak.py"), str(stage), str(pak)],
                           check=True, capture_output=True)
            binary = work / "probe"
            result = subprocess.run([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                str(ROOT / "OpenXJ380/kernel/installer/package.cpp"),
                str(ROOT / "tests/installer_private_root_harness.cpp"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary), str(pak)], capture_output=True, text=True, timeout=60,
                                    env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                                             UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1"))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("actual private-root staging passed:", result.stdout)
            print(result.stdout.strip())
            result = subprocess.run([str(binary), str(pak), "quarantine"], capture_output=True, text=True,
                                    timeout=60, env=dict(os.environ,
                                    ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                                    UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1"))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("private-root quarantine retained", result.stdout)


if __name__ == "__main__":
    unittest.main()
