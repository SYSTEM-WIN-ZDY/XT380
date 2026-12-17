# SPDX-License-Identifier: Apache-2.0
"""Run the real session staging with controlled firmware/CPU/address adapters."""
import os
import importlib.util
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
PROVIDER = ROOT / "OpenXJ380"


class InstallerSessionRuntimeTests(unittest.TestCase):
    def test_actual_runtime_parser_proof_policy_and_boot_copy(self):
        if not shutil.which("clang++") or not shutil.which("nm"):
            self.skipTest("clang++ and nm are required")
        with tempfile.TemporaryDirectory(prefix="xj380-session-runtime-") as temporary:
            work = Path(temporary)

            def header(relative, contents=None):
                output = work / relative
                output.parent.mkdir(parents=True, exist_ok=True)
                output.write_text(contents if contents is not None else
                                  (PROVIDER / "include" / relative).read_text())

            for relative in ("installer/package.h", "installer/session.h", "installer/context.h", "installer/root_limits.h",
                             "installer/source_lifetime.h", "installer/jobs.h", "installer/factory.h", "installer/progress.h", "installer/payloads.h",
                             "installer/source_reader.h", "installer/stream_index.h",
                             "installer/disk_layout.h", "installer_protocol.h", "mm/boot_memory.h",
                             "efi/installer_handoff.h", "efi/root_binding.h", "efi/boot.h", "block_access.h"):
                header(relative)
            proof = (PROVIDER / "include/installer/boot_proof.h").read_text()
            self.assertIn("direct_map_base = 0xffff800000000000ULL", proof)
            # A host cannot map kernel-half addresses. Only this constant is
            # adapted; all production PTE and ownership algorithms run as-is.
            header("installer/boot_proof.h", proof.replace("direct_map_base = 0xffff800000000000ULL",
                                                            "direct_map_base = 0x30000000ULL"))
            header("efi/efi.h", "#pragma once\n#include <stdint.h>\n")
            memory = (PROVIDER / "include/mm/memory.h").read_text()
            memory_struct = re.search(r"typedef struct __packed\s*\{.*?\} MEMORY_MAP;", memory, re.S).group(0)
            header("mm/memory.h", "#pragma once\n#include <stdint.h>\n#define __packed __attribute__((packed))\n" +
                   memory_struct)
            smp = (PROVIDER / "include/smp/smp.h").read_text()
            maximum_cpus = re.search(r"#define CONFIG_MAX_CPU_NUM (\d+)", smp).group(1)
            header("smp/smp.h", "#pragma once\n#define MAX_CPU_NUM " + maximum_cpus + "\n")
            header("installer_mode.h", """#pragma once
#include <efi/boot.h>
namespace installer {
int session_boot_prepare(const BOOT_CONFIG &, const void *);
int session_packages_prepare();
int session_source_prepare();
}
bool installer_root_is_tmpfs_ready();
""")
            # Task identity, scheduler gate and root publication are controlled
            # boundaries. The complete production activation/CAS code runs.
            header("task/pcb.h", """#pragma once
struct process_control_block {};
using pcb_t = process_control_block *;
struct thread_control_block { pcb_t parent_group; };
using tcb_t = thread_control_block *;
extern pcb_t kernel_group;
tcb_t get_current_task();
""")
            header("task/scheduler.h", "#pragma once\n#include <stdint.h>\nbool scheduler_is_enabled();\n"
                                       "void scheduler_sleep_ns(uint64_t);\n")
            header("block_source.h", "#pragma once\n#include <efi/installer_handoff.h>\n#include <block_access.h>\n"
                                     "int block_source_match(const XJ_INSTALLER_SOURCE &, BlockExtent *);\n")
            header("cpu/regio.h", "#pragma once\n#include <stdint.h>\nuint64_t get_cr3();\nuint64_t get_rsp();\n")
            header("cpu/msr.h", "#pragma once\n#include <stdint.h>\nuint64_t rdmsr(uint32_t);\n")
            header("proto.hpp", "#pragma once\n#include <stdint.h>\nvoid asm_cpuid(uint32_t,uint32_t,uint32_t *,"
                   "uint32_t *,uint32_t *,uint32_t *);\nvoid write_serial_fmt_heapless(const char *, ...);\n")
            header("krlibc.h", "#pragma once\n#include <cstdlib>\n#include <cstring>\nvoid *runtime_malloc(size_t);\n"
                   "void runtime_free(void *);\n#define malloc runtime_malloc\n#define free runtime_free\n")
            devfs = (PROVIDER / "include/fs/vfs/devfs.h").read_text()
            reference = re.search(r"struct DevfsBlockReference\s*\{.*?\};", devfs, re.S).group(0)
            header("fs/vfs/devfs.h", "#pragma once\n#include <block_access.h>\n"
                   "using vfs_node_t = struct vfs_node *;\n" + reference + "\n")
            for label, path in (("product", ROOT / "special/main.cpp"), ("provider", PROVIDER / "kernel/main.cpp")):
                main = path.read_text()
                start = main.index('extern "C" void KernelMain(')
                first = main.index("memset(&g_kernel_boot_config", start)
                last = main.index("BOOT_CONFIG &BootConfig =", first)
                (work / (label + "_copy.inc")).write_text(main[first:last])
            binary = work / "runtime"
            runtime_object = work / "runtime.o"
            compile_flags = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g", "-O1", "-fno-pie",
                             "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-pthread", "-I", str(work)]
            result = subprocess.run(compile_flags + ["-c", str(PROVIDER / "kernel/installer/session_runtime.cpp"),
                                                     "-o", str(runtime_object)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            symbols = subprocess.run(["nm", "-u", "-C", str(runtime_object)], check=True,
                                     capture_output=True, text=True).stdout
            # The actual object may call bootstrap, pure validation and source
            # retention adapters. Source lifetime has separate real registry/
            # devfs tests. Direct target/VFS/backend I/O remains forbidden here.
            allowed = ("__asan_", "__ubsan_", "__start_asan_globals", "__stop_asan_globals",
                       "_kernel_start", "__ksymtab_end", "memcpy", "memset",
                       "asm_cpuid(", "get_cr3(", "get_rsp(", "rdmsr(", "runtime_malloc(", "runtime_free(",
                       "write_serial_fmt_heapless(",
                       "get_current_task(", "kernel_group", "scheduler_is_enabled(", "scheduler_sleep_ns(",
                       "block_source_match(",
                       "installer_root_is_tmpfs_ready(",
                       "installer::retain_source(", "installer::publish_source(",
                       "installer::read_stream_source(", "xjinstaller::stream_index_validate(",
                       "installer::prepare_stream_source(",
                       "installer::quarantine_source(", "installer::validate_source(", "installer::source_node(",
                       "boot_memory::descriptor_at(", "boot_memory::validate_map(",
                       "installer::resolve_mapping(", "installer::packages_overlap(",
                       "installer::prove_boot_packages(", "installer::verify_table_closure(",
                       "xjpak2::inspect_header(", "xjpak2::validate(", "xjpak2::validate_indexed(")
            for line in symbols.splitlines():
                imported = line.strip().split(" ", 1)[1]
                self.assertTrue(imported.startswith(allowed), "unexpected runtime dependency: " + imported)
            result = subprocess.run([
                *compile_flags, "-no-pie",
                str(ROOT / "tests/installer_session_runtime_harness.cpp"),
                str(runtime_object),
                str(PROVIDER / "kernel/installer/session_policy.cpp"),
                str(PROVIDER / "kernel/installer/boot_proof.cpp"),
                str(PROVIDER / "kernel/installer/package.cpp"),
                str(PROVIDER / "kernel/installer/stream_index.cpp"),
                str(PROVIDER / "kernel/memory/boot_memory.cpp"),
                "-Wl,--defsym,_kernel_start=0x20000000", "-Wl,--defsym,__ksymtab_end=0x20008000",
                "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

            root, system = work / "gui", work / "system"
            root.mkdir()
            (root / "file").write_bytes(b"gui-fixture")
            system.mkdir()
            (system / "file").write_bytes(b"system-fixture")
            os.link(system / "file", system / "hardlink")
            (system / "symlink").symlink_to("file")
            (system / "dangling").symlink_to("missing")
            (system / "directory").mkdir()
            for folder, output, format in ((root, work / "gui.pak", "pak1"),
                                           (system, work / "system.pak", "pak2"),
                                           (system, work / "legacy.pak", "pak1")):
                subprocess.run([sys.executable, str(PROVIDER / "tools/make_pak.py"), str(folder), str(output),
                                "--format", format], check=True, capture_output=True)
            spec = importlib.util.spec_from_file_location('session_stream_index', ROOT/'tools/make_installer_stream_index.py')
            index_tool = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(index_tool)
            crc = index_tool.CRC()
            try:
                with (work/'system.pak').open('rb') as stream:
                    rich = index_tool.metadata(stream, 0, (work/'system.pak').stat().st_size, False, crc)
                length = (work/'system.pak').stat().st_size
                (work/'system.pak.index').write_bytes(index_tool.encode_catalog(rich, b'', length,
                                                                               [(0, 4096, length)], crc))
            finally:
                crc.close()
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            scenarios = ("normal", "legacy", "bad-profile", "package-alias", "legacy-span-mismatch", "bad-map",
                         "loader-alias", "kernel-alias", "config-alias", "stack-alias", "mtrr-alias",
                         "mtrr-outside-map", "table-alias", "hidden-table-alias", "shared-table-branch",
                         "missing-page", "table-efi-type", "map-dump-limit",
                         "fallback-low", "fallback-wide-leaf", "cpuid36-wide", "cpuid40-wide",
                         "fallback-package-high", "fallback-kernel-high", "fallback-config-high",
                         "fallback-bsp-stack-high", "fallback-ap-stack-high", "fallback-mtrr-high",
                         "fallback-high-table", "fallback-hidden-table-alias", "fallback-table-efi-type",
                         "root-pak2", "ext4-pak1", "fat32-pak2", "root-malformed", "late-crc",
                         "oom-root", "oom-system", "arena-budget", "root-view-budget", "root-budget-above64",
                         "root-budget-cap", "source-unsupported", "source-stale",
                         "source-missing", "source-publish-failure", "retained-source-invalidated",
                         "dual-ready", "dual-header", "dual-fat32-corrupt", "unique-source", "fat32-valid", "activation-ready", "activation-null-task",
                         "stream-ready", "stream-header", "stream-metadata",
                         "stream-files-ready", "stream-files-failure",
                         "activation-user-task", "activation-null-group", "activation-scheduler-disabled",
                         "activation-root-notready", "activation-source-invalid", "activation-root-lost",
                         "activation-source-lost", "activation-revoke-active", "activation-revoke-before",
                         "activation-fat32", "activation-concurrent", "activation-revoke-race")
            for scenario in scenarios:
                with self.subTest(scenario=scenario):
                    result = subprocess.run([str(binary), scenario, str(work / "gui.pak"), str(work / "system.pak"),
                                             str(work / "legacy.pak")], env=environment, capture_output=True,
                                            text=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("runtime " + scenario + " passed", result.stdout)

    def test_installer_intent_has_checked_publication_and_no_system_root_fallback(self):
        def block(source, condition, start=0):
            opening = source.index("{", source.index(condition, start))
            depth, closing = 1, opening + 1
            while depth:
                depth += (source[closing] == "{") - (source[closing] == "}")
                closing += 1
            return source[opening:closing], closing

        for path in (ROOT / "special/main.cpp", PROVIDER / "kernel/main.cpp"):
            source = path.read_text()
            entry = source.index('extern "C" void KernelMain(')
            early = source.index("installer::session_boot_prepare(", entry)
            self.assertLess(early, source.index("init_frame(", entry))
            route = source.index("bool installer_mode = false;", early)
            installer, closing = block(source, "if ((BootConfig.boot_flags & BOOT_FLAG_INSTALLER) != 0)", route)
            operations = ("installer::session_packages_prepare()", "installer::session_source_prepare()",
                          "installer::root_prepare_private()", "installer::root_publish_private()",
                          "installer_boot_require(installer_boot_status, installer_failure_phase)",
                          "installer_mode = true;")
            indices = [installer.index(operation) for operation in operations]
            self.assertEqual(indices, sorted(indices))
            publication, _ = block(installer, "if (installer_boot_status == 0)",
                                   installer.index("installer::root_prepare_private()"))
            self.assertIn("installer::root_publish_private()", publication)
            self.assertNotIn("mount_root();", installer)
            self.assertLess(closing, source.index("mount_root();", route))
            normal, _ = block(source, "if (!installer_mode)", closing)
            self.assertIn("mount_root();", normal)
            self.assertEqual(source[entry:].count("mount_root();"), 1)
            require, _ = block(source, "static void installer_boot_require(")
            self.assertIn("if (result >= 0) return;", require)
            self.assertIn('for (;;) __asm__ volatile("cli; hlt"', require)
            self.assertNotIn("installer_prepare_root(", source[entry:])

        product = (ROOT / "special/main.cpp").read_text()
        launch, _ = block(product, "static int launch_native_installer()")
        self.assertLess(launch.index("installer::session_activate_native()"),
                        launch.index("installer_launch_app_checked()"))
        self.assertIn("if (result >= 0) result = installer_launch_app_checked();", launch)
        self.assertIn("if (result < 0) installer::session_revoke_native();", launch)
        graphic, _ = block(product, "static int start_installer_graphics()")
        self.assertIn('"xj380_graphics_start_installer"', graphic)
        self.assertIn("start(launch_native_installer)", graphic)
        product_route = product.index("if (installer_mode)", product.index("audio_init();"))
        native_graphic, close = block(product, "if (installer_mode)", product_route)
        self.assertIn('installer_boot_require(start_installer_graphics(), "graphics start")', native_graphic)
        self.assertNotIn("user_session_use_login()", native_graphic)
        login, _ = block(product, "else", close)
        self.assertIn("user_session_use_login();", login)
        provider = (PROVIDER / "kernel/main.cpp").read_text()
        login = provider.index("user_session_use_login();")
        unavailable = provider.rindex("if (installer_mode)", 0, login)
        unavailable_block, closing = block(provider, "if (installer_mode)", unavailable)
        self.assertIn("installer_boot_require(-EOPNOTSUPP,", unavailable_block)
        self.assertLess(closing, login)
        self.assertNotIn("session_activate_native()", provider)


if __name__ == "__main__":
    unittest.main()
