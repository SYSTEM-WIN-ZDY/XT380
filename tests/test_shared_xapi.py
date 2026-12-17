# SPDX-License-Identifier: Apache-2.0
"""Run real PIC XAPI/libc through the native ELF interpreter on Linux.

Only the OS-specific file-permission query is adapted in the host executable.
Allocation, environment, POSIX errors, CRT and fini all use production code.
"""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
RTLD = ROOT / "OpenXJ380/user/rtld"
SPEC = importlib.util.spec_from_file_location("native_rtld_build", ROOT / "OpenXJ380/tools/native_rtld.py")
BUILD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BUILD)


class SharedXapiTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-shared-xapi-host-")
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.work = Path(cls.temporary.name)
        cls.cc = ["clang", "-std=c11"]
        cls.flags = ["-O2", "-g", "-ffreestanding", "-fno-builtin", "-fno-stack-protector", "-fPIC",
                     "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-fshort-wchar", "-nostdinc",
                     "-DXAPI_SHARED_RUNTIME=1", "-I", str(ROOT / "user/xapi/include"), "-I", str(RTLD)]
        cls.link_flags = ["--hash-style=both", "--build-id=none", "--no-undefined", "-z", "max-page-size=0x1000",
                          "-z", "separate-code", "-z", "now", "-z", "relro", "-z", "noexecstack"]
        cls.objects = {}
        for name in ("rtld.c", "tls.c", "thread.S", "abi_note.S", "start.S", "xapi_crt0.S", "xapi_runtime.c"):
            obj = cls.work / (name + ".o")
            if name in ("rtld.c", "tls.c"):
                command = cls.cc + ["-O2", "-ffreestanding", "-fno-builtin", "-fno-stack-protector", "-fPIC",
                                    "-fvisibility=hidden", "-mno-red-zone", "-I", str(ROOT / "OpenXJ380/include")]
            elif name.endswith(".S"):
                command = ["clang", "-fPIC"]
            else:
                command = cls.cc + cls.flags
            subprocess.run([*command, "-c", str(RTLD / name), "-o", str(obj)], check=True)
            cls.objects[name] = obj
        cls.interpreter = cls.work / "ld-xj380.so.1"
        subprocess.run(["ld", *cls.link_flags, "-shared", "-Bsymbolic", "-e", "_start",
                        *[str(cls.objects[name]) for name in ("rtld.c", "tls.c", "thread.S", "abi_note.S", "start.S")],
                        "-o", str(cls.interpreter)], check=True)
        sources = []
        for name in (*BUILD.PRODUCT_XAPI_SOURCES, "xtext"):
            obj = cls.work / (name + ".o")
            subprocess.run(["g++", "-std=gnu++17", "-fno-exceptions", "-fno-rtti", *cls.flags,
                            "-c", str(ROOT / "user/xapi" / (name + ".cpp")), "-o", str(obj)],
                           check=True, stderr=subprocess.PIPE)
            sources.append(obj)
        cls.library_template = cls.work / "libxapi-template.so.1"
        subprocess.run(["ld", *cls.link_flags, "-shared", "-soname", "libxapi.so.1",
                        *[str(obj) for obj in sources], str(cls.objects["xapi_runtime.c"]),
                        str(cls.objects["abi_note.S"]), "-o", str(cls.library_template)], check=True)
        for name in ("main.c", "library.c"):
            obj = cls.work / ("demo-" + name + ".o")
            subprocess.run([*cls.cc, *cls.flags, "-c", str(ROOT / "user/xapi_demo" / name), "-o", str(obj)],
                           check=True)
            cls.objects[name] = obj
        # The production permission engine is XJ380-specific. Interpose just
        # this query for Linux; no syscall implementation is replaced.
        shim = cls.work / "permissions.c"
        shim.write_text("long long xapi_QueryFileAccess(const char *path, unsigned long long access)\n"
                        "{ (void)path; (void)access; return 0; }\n")
        cls.shim = cls.work / "permissions.o"
        subprocess.run([*cls.cc, *cls.flags, "-c", str(shim), "-o", str(cls.shim)], check=True)

    def test_text_symbols_are_exported(self):
        symbols = subprocess.check_output(["nm", "-D", "--defined-only", str(self.library_template)], text=True)
        exported = {line.split()[-1] for line in symbols.splitlines()}
        for name in ("xapi_DrawText", "xapi_DrawTextl", "xapi_DrawSWText", "xapi_DrawTextEx",
                     "xapi_GetTextMetrics", "xapi_GetTextPosition", "xapi_DrawTextLight", "xapi_DrawTextBold",
                     "xapi_LoadTextSpecify", "xapi_DrawTextSpecify", "xapi_UninstallTextSpecify",
                     "xapi_GetTextMetricsSpecify", "xapi_CalcTextWidthSpecify"):
            self.assertIn(name, exported)

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(dir=self.work)
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.library = self.root / "libxapi.so.1"
        shutil.copyfile(self.library_template, self.library)
        self.companion = self.root / "libxapi-demo.so.1"
        subprocess.run(["ld", *self.link_flags, "-shared", "-soname", self.companion.name, "-rpath", "$ORIGIN",
                        str(self.objects["library.c"]), str(self.objects["abi_note.S"]), str(self.library),
                        "-o", str(self.companion)], check=True)
        self.program = self.root / "xapi-demo.elf"
        self.link()

    def link(self, extra=()):
        subprocess.run(["ld", *self.link_flags, "-pie", "-e", "_start", "--export-dynamic",
                        "--dynamic-linker", str(self.interpreter), "-rpath", "$ORIGIN",
                        *[str(self.objects[name]) for name in ("main.c", "xapi_crt0.S", "abi_note.S")],
                        str(self.shim), *map(str, extra), str(self.companion), str(self.library),
                        "-o", str(self.program)], check=True)

    def run_demo(self, mode=None, status=0, env=None):
        log = self.root / "result.log"
        result = subprocess.run([str(self.program), str(log), *([mode] if mode else [])],
                                capture_output=True, timeout=5, env=env)
        self.assertEqual(result.returncode, status, result.stdout + result.stderr)
        return result, log.read_text() if log.exists() else ""

    def check_report(self, report, finalized=True):
        for marker in ("[PASS] argv / envp / preinit / constructor\n",
                       "[PASS] shared errno / environ / POSIX errors\n",
                       "[PASS] cross-library malloc / realloc / free\n",
                       "[PASS] process-private runtime pid=", "XAPI_DEMO PASS\n"):
            self.assertIn(marker, report)
        self.assertNotIn("FAIL", report)
        if finalized:
            self.assertTrue(report.endswith("XAPI_DEMO MAIN_FINI\nXAPI_DEMO LIB_FINI\n"), report)
            self.assertEqual(report.count("XAPI_DEMO MAIN_FINI"), 1)
            self.assertEqual(report.count("XAPI_DEMO LIB_FINI"), 1)
        else:
            self.assertNotIn("FINI", report)

    def test_shared_libc_data_allocator_stdio_and_normal_return(self):
        result, report = self.run_demo(env={**os.environ, "XAPI_DEMO_TOKEN": "milestone2"})
        self.check_report(report)
        self.assertIn(b"XAPI_DEMO PASS", result.stdout)
        metadata = subprocess.check_output(["readelf", "-dWr", str(self.program), str(self.companion),
                                            str(self.library)], text=True)
        self.assertEqual(metadata.count("Shared library: [libxapi.so.1]"), 2)
        self.assertNotIn("R_X86_64_COPY", metadata)
        self.assertNotIn("TEXTREL", metadata)
        self.assertNotIn("NEEDED", subprocess.check_output(["readelf", "-dW", str(self.library)], text=True))
        symbols = subprocess.check_output(["readelf", "--dyn-syms", "-W", str(self.program)], text=True)
        for name in ("calloc", "realloc", "errno", "environ", "__xapi_start_main"):
            self.assertRegex(symbols, r"\bUND\s+" + name + r"\s")
        companion_symbols = subprocess.check_output(["readelf", "--dyn-syms", "-W", str(self.companion)], text=True)
        self.assertRegex(companion_symbols, r"\bUND\s+malloc\s")

    def test_explicit_exit_runs_finalizers_once_and_preserves_status(self):
        _, report = self.run_demo("exit", status=23)
        self.check_report(report)

    def test_raw_exit_bypasses_finalization(self):
        _, report = self.run_demo("raw", status=24)
        self.check_report(report, finalized=False)

    def test_empty_environment_and_constructor_setenv_survives_crt(self):
        _, report = self.run_demo(env={})
        self.check_report(report)

    def test_concurrent_processes_keep_one_private_runtime_each(self):
        logs = [self.root / name for name in ("first.log", "second.log")]
        children = [subprocess.Popen([str(self.program), str(log)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                    for log in logs]
        try:
            for child, log in zip(children, logs):
                out, err = child.communicate(timeout=5)
                self.assertEqual(child.returncode, 0, out + err)
                self.check_report(log.read_text())
            pids = [log.read_text().split("runtime pid=")[1].split()[0] for log in logs]
            self.assertNotEqual(*pids)
        finally:
            for child in children:
                if child.poll() is None:
                    child.kill()
                    child.wait()

    def test_exit_from_main_constructor_has_runtime_and_dependency_finalizer(self):
        source = self.root / "early.c"
        source.write_text('#include <stdlib.h>\n#include <unistd.h>\n'
                          '__attribute__((constructor)) static void early(void)\n'
                          '{ write(1, "EARLY_EXIT\\n", 11); exit(19); }\n')
        obj = self.root / "early.o"
        subprocess.run([*self.cc, *self.flags, "-c", str(source), "-o", str(obj)], check=True)
        self.link([obj])
        result, report = self.run_demo(status=19)
        self.assertEqual(result.stdout, b"EARLY_EXIT\nXAPI_DEMO LIB_FINI\n")
        self.assertEqual(report, "")

    def test_missing_runtime_and_wrong_bootstrap_fail_before_main(self):
        original = self.library.read_bytes()
        self.library.unlink()
        result, _ = self.run_demo(status=127)
        self.assertIn(b"cannot open library", result.stderr)
        self.library.write_bytes(original.replace(b"__xapi_rtld_init_v1\0", b"__xapi_rtld_init_v2\0"))
        result, _ = self.run_demo(status=127)
        self.assertIn(b"missing shared XAPI bootstrap v1", result.stderr)

    def test_crt_requires_interpreter_bootstrap(self):
        self.library.write_bytes(self.library.read_bytes().replace(b"libxapi.so.1\0", b"libzapi.so.1\0"))
        result, report = self.run_demo(status=127)
        self.assertIn(b"interpreter bootstrap v1 was not called", result.stderr)
        self.assertNotIn("XAPI_DEMO BEGIN", report)

    def test_public_profile_uses_existing_minimal_syscall_api(self):
        public = ROOT / "OpenXJ380/user/xapi"
        objects = []
        flags = [flag.replace(str(ROOT / "user/xapi/include"), str(public / "include")) for flag in self.flags]
        # libsys.cpp includes its own headers; runtime/CRT contain no product code.
        for name in BUILD.PUBLIC_XAPI_SOURCES:
            obj = self.root / (name + ".o")
            subprocess.run(["g++", "-std=gnu++17", "-fno-exceptions", "-fno-rtti", *flags,
                            "-c", str(public / (name + ".cpp")), "-o", str(obj)],
                           check=True, stderr=subprocess.PIPE)
            objects.append(obj)
        for name in ("xapi_runtime.c", "xapi_demo.c"):
            obj = self.root / (name + ".o")
            subprocess.run([*self.cc, *flags, "-DXAPI_MINIMAL_RUNTIME=1", "-c", str(RTLD / name), "-o", str(obj)],
                           check=True)
            objects.append(obj)
        subprocess.run(["ld", *self.link_flags, "-shared", "-soname", self.library.name,
                        *map(str, objects[:-1]), str(self.objects["abi_note.S"]), "-o", str(self.library)], check=True)
        subprocess.run(["ld", *self.link_flags, "-pie", "-e", "_start", "--dynamic-linker", str(self.interpreter),
                        "-rpath", "$ORIGIN", str(objects[-1]), str(self.objects["xapi_crt0.S"]),
                        str(self.objects["abi_note.S"]), str(self.library), "-o", str(self.program)], check=True)
        result = subprocess.run([str(self.program)], capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, b"XAPI_SHARED_DEMO PASS environment=ok imported_syscall=ok\n")


if __name__ == "__main__":
    unittest.main()
