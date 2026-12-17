# SPDX-License-Identifier: Apache-2.0
"""Compiler TLS and C++ lifetimes through the real native ELF interpreter."""
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from test_native_rtld import ROOT, SOURCE, phdrs, dynamic_offset, file_offset

PROBES = SOURCE.parent / "epf_rtld"
TLS_PASS = b"NATIVE_TLS PASS threads=8 gd=1 ie=1 le=1 init=1 zero=1 isolation=1\nNATIVE_TLS FINI\n"
CXX_PASS = b"NATIVE_CXX_TLS PASS threads=8 lazy=1 dtors=1 reverse=1 reentrant=1 private=1\nNATIVE_CXX_TLS FINI\n"


class NativeTlsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-native-tls-")
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.work = Path(cls.temporary.name)
        cls.flags = ["-O2", "-g", "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
                     "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-fPIC", "-Wall", "-Wextra", "-Werror",
                     "-DXJ380_NATIVE_ELF=1", "-I", str(ROOT / "OpenXJ380/include"), "-I", str(SOURCE)]
        cls.link_flags = ["--hash-style=both", "--build-id=none", "--no-undefined", "-z", "max-page-size=0x1000",
                          "-z", "separate-code", "-z", "now", "-z", "relro", "-z", "noexecstack"]
        cls.objects = {}
        sources = [(SOURCE / name) for name in ("rtld.c", "tls.c", "thread.S", "start.S", "crt0.S", "cxx_abi.c",
                                               "xapi_runtime.c", "xapi_crt0.S")]
        sources += [(PROBES / name) for name in ("tls_library.c", "tls_ie.c", "tls_demo.c",
                                               "cxx_tls_library.cpp", "cxx_tls_demo.cpp")]
        for source in sources:
            extra = ["-fvisibility=hidden"] if source.name in ("rtld.c", "tls.c") else []
            if source.name == "tls_ie.c": extra += ["-ftls-model=initial-exec"]
            if source.name == "xapi_runtime.c": extra += ["-DXAPI_MINIMAL_RUNTIME=1"]
            cls.objects[source.name] = cls.compile(source, source.name, extra=extra)
        for version in (1, 2, 3):
            cls.objects[f"note{version}"] = cls.compile(SOURCE / "abi_note.S", f"note{version}",
                                                        extra=[f"-DXJ380_NATIVE_ABI={version}"])
        cls.interpreter = cls.work / "ld-xj380.so.1"
        cls.link(cls.interpreter, "-shared", "-Bsymbolic", "-e", "_start",
                 *[cls.objects[n] for n in ("rtld.c", "tls.c", "thread.S", "start.S", "note3")])

    @classmethod
    def compile(cls, source, name, extra=(), compiler=None):
        cpp = source.suffix == ".cpp"
        command = [compiler or ("g++" if cpp else "clang"), *cls.flags]
        if cpp: command += ["-std=c++17", "-fno-exceptions", "-fno-rtti"]
        obj = cls.work / (name + ".o")
        subprocess.run([*command, *extra, "-c", str(source), "-o", str(obj)], check=True)
        return obj

    @classmethod
    def link(cls, output, *inputs):
        subprocess.run(["ld", *cls.link_flags, *map(str, inputs), "-o", str(output)], check=True)

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(dir=self.work)
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.program = self.root / "main.elf"
        self.runtime = self.library("libnative-runtime.so.1", [self.objects["tls.c"], self.objects["thread.S"]], abi=3)

    def library(self, name, objects, dependencies=(), abi=2, symbolic=False):
        output = self.root / name
        self.link(output, "-shared", "-soname", name, "-rpath", "$ORIGIN", *(["-Bsymbolic"] if symbolic else []),
                  *objects, self.objects[f"note{abi}"], *dependencies)
        return output

    def main(self, objects, libraries=(), abi=2, crt="crt0.S"):
        self.link(self.program, "-pie", "-e", "_start", "--export-dynamic", "--dynamic-linker", self.interpreter,
                  "-rpath", "$ORIGIN", *objects, self.objects[crt], self.objects[f"note{abi}"], *libraries)

    def source(self, name, code, extra=(), compiler=None):
        source = self.root / name
        source.write_text(code)
        return self.compile(source, str(source), extra=extra, compiler=compiler)

    def run_program(self, expected=b"", status=0, args=()):
        result = subprocess.run([str(self.program), *map(str, args)], capture_output=True, timeout=15)
        self.assertEqual(result.returncode, status, result.stdout + result.stderr)
        if status == 0:
            self.assertEqual(result.stdout, expected)
            self.assertEqual(result.stderr, b"")
        else:
            self.assertIn(b"ld-xj380:", result.stderr)
        return result

    def build_tls(self, extra=()):
        gd = self.library("libnative-tls.so.1", [self.objects["tls_library.c"]], [self.runtime])
        ie = self.library("libnative-tls-ie.so.1", [self.objects["tls_ie.c"]])
        self.main([self.objects["tls_demo.c"]], [gd, ie, self.runtime, *extra])
        return gd, ie

    def test_gd_ie_le_initializers_relocated_templates_and_eight_workers(self):
        gd, ie = self.build_tls()
        self.run_program(TLS_PASS)
        metadata = subprocess.check_output(["readelf", "-rWd", str(gd), str(ie), str(self.program)])
        for kind in (b"R_X86_64_DTPMOD64", b"R_X86_64_DTPOFF64", b"R_X86_64_TPOFF64", b"STATIC_TLS"):
            self.assertIn(kind, metadata)

    def test_local_dynamic_symbol_zero_and_unresolved_weak_gd(self):
        lib = self.source("ld.c", '''
static __thread int local __attribute__((tls_model("local-dynamic"))) = 123;
extern __thread int absent __attribute__((weak));
int *address(void) { return &local; }
int *weak_address(void) { return &absent; }
''')
        library = self.library("libld.so.1", [lib], [self.runtime])
        main = self.source("ld-main.c", '''#include <native_runtime.h>
extern int *address(void), *weak_address(void);
static int64_t worker(void *unused) {
    (void)unused;
    if (*address() != 123 || weak_address()) return 1;
    *address() = 99;
    return 0;
}
int main(void) {
    if (*address() != 123 || weak_address()) return 2;
    *address() = 7;
    XjThread t = {0}; int64_t result = -1;
    if (xj_thread_create(&t, worker, 0) || xj_thread_join(&t, &result) || result) return 3;
    return *address() == 7 ? 0 : 4;
}
''')
        self.main([main], [library, self.runtime])
        self.run_program()
        relocations = subprocess.check_output(["readelf", "-rW", str(library)], text=True)
        self.assertRegex(relocations, r"R_X86_64_DTPMOD64\s+0\s*\n")

    def test_bss_only_overaligned_local_exec_without_runtime_dso(self):
        obj = self.source("bss.c", '''
__thread unsigned char bytes[65537] __attribute__((aligned(8192)));
int main(void) {
    if ((unsigned long)bytes % 8192) return 1;
    for (unsigned i = 0; i < sizeof(bytes); ++i) if (bytes[i]) return 2;
    bytes[65536] = 7;
    return bytes[65536] == 7 ? 0 : 3;
}
''')
        self.main([obj])
        self.run_program()
        data = self.program.read_bytes()
        tls = next(p for p in phdrs(data) if p[0] == 7)
        self.assertEqual(tls[5], 0)
        self.assertGreater(tls[6], 65536)

    def test_tls_definitions_follow_native_preemption_and_symbolic_rules(self):
        obj = self.source("scope.c", '''
__thread int choice = 41;
int *library_address(void) { return &choice; }
''')
        for symbolic in (False, True):
            with self.subTest(symbolic=symbolic):
                library = self.library("libscope.so.1", [obj], [self.runtime], symbolic=symbolic)
                main = self.source("scope-main.c", '''#include <native_runtime.h>
__thread int choice = 7;
extern int *library_address(void);
#define SYMBOLIC ''' + str(int(symbolic)) + '''
static int check(void) {
    return choice == 7 && *library_address() == (SYMBOLIC ? 41 : 7) &&
        ((library_address() == &choice) != SYMBOLIC);
}
static int64_t worker(void *p) { (void)p; return check() ? 0 : 1; }
int main(void) {
    if (!check()) return 2;
    choice = 99;
    XjThread t = {0}; int64_t result = -1;
    if (xj_thread_create(&t, worker, 0) || xj_thread_join(&t, &result) || result) return 3;
    return choice == 99 && *library_address() == (SYMBOLIC ? 41 : 99) ? 0 : 4;
}
''')
                self.main([main], [library, self.runtime])
                self.run_program()

    def test_cpp_nontrivial_tls_gcc_and_clang_and_concurrent_processes(self):
        for compiler in ("g++", "clang++"):
            with self.subTest(compiler=compiler):
                objects = [self.compile(PROBES / n, compiler + n, compiler=compiler)
                           for n in ("cxx_tls_library.cpp", "cxx_tls_demo.cpp")]
                library = self.library("libnative-cxx-tls.so.1", [objects[0], self.objects["cxx_abi.c"]],
                                       [self.runtime], abi=3)
                self.main([objects[1], self.objects["cxx_abi.c"]], [library, self.runtime], abi=3)
                self.run_program(CXX_PASS)
                logs = [self.root / n for n in ("a.log", "b.log")]
                children = [subprocess.Popen([str(self.program), str(log)], stdout=subprocess.PIPE,
                                             stderr=subprocess.PIPE) for log in logs]
                try:
                    for child, log in zip(children, logs):
                        out, err = child.communicate(timeout=15)
                        self.assertEqual((child.returncode, out, err), (0, b"", b""))
                        self.assertEqual(log.read_bytes(), CXX_PASS)
                finally:
                    for child in children:
                        if child.poll() is None:
                            child.kill()
                            child.wait()

    def test_threads_without_compiler_tls_forced_exit_discards_callbacks(self):
        obj = self.source("threads.c", '''#include <native_runtime.h>
#include "platform.h"
extern int __cxa_thread_atexit_impl(void (*)(void *), void *, void *);
static int forbidden;
static void destroy(void *p) { (void)p; forbidden = 1; }
static int64_t worker(void *p) { return (int64_t)(unsigned long)p; }
static int64_t early(void *p) {
    (void)p;
    if (__cxa_thread_atexit_impl(destroy, 0, 0)) return 100;
    rtld_syscall(60, 0, 0, 0, 0, 0, 0);
    return 99;
}
int main(void) {
    XjThread a = {0}, b = {0}; int64_t x = 0, y = 0;
    if (xj_thread_create(&a, worker, (void *)7) || xj_thread_create(&b, worker, (void *)9)) return 1;
    if (xj_thread_join(&a, &x) || xj_thread_join(&b, &y) || x != 7 || y != 9 || a.handle || b.handle) return 2;
    x = 123;
    if (xj_thread_create(&a, early, 0)) return 3;
    return xj_thread_join(&a, &x) == -125 && x == 123 && !a.handle && !forbidden ? 0 : 4;
}
''')
        self.main([obj], [self.runtime], abi=3)
        self.run_program()
        self.assertFalse(any(p[0] == 7 for p in phdrs(self.program.read_bytes())))

    def test_abi_requirements_and_tls_template_bounds_are_enforced(self):
        gd, _ = self.build_tls()
        original = gd.read_bytes()
        note = original.index(b"XJ380\0") + 8
        tls_index = next(i for i, p in enumerate(phdrs(original)) if p[0] == 7)
        segment = struct.unpack_from("<Q", original, 32)[0] + tls_index * 56
        mutations = [(note, "I", 1), (note, "I", 4), (segment + 32, "Q", 1 << 20),
                     (segment + 40, "Q", (1 << 20) + 1), (segment + 48, "Q", 3),
                     (segment + 8, "Q", 0), (segment + 16, "Q", 0)]
        for at, fmt, value in mutations:
            with self.subTest(offset=at, value=value):
                data = bytearray(original)
                struct.pack_into("<" + fmt, data, at, value)
                gd.write_bytes(data)
                self.run_program(status=127)
        gd.write_bytes(original)
        runtime = bytearray(self.runtime.read_bytes())
        struct.pack_into("<I", runtime, runtime.index(b"XJ380\0") + 8, 2)
        self.runtime.write_bytes(runtime)
        self.assertIn(b"understates required features", self.run_program(status=127).stderr)

    def test_shared_exit_return_constructor_exit_raw_exit_and_late_fini_tls(self):
        xapi = self.library("libxapi.so.1", [self.objects["xapi_runtime.c"]], abi=1)
        obj = self.source("lifecycle.cpp", '''#include "platform.h"
extern "C" void exit(int);
static __thread int value = 17;
static int touched, destroyed;
struct Object {
    Object() { if (value != 17) rtld_exit(90); value = 18; }
    ~Object() { if (value != 18 || destroyed++) rtld_exit(91); rtld_write(1, "DTOR\\n"); }
};
struct Late { ~Late() { rtld_write(1, "LATE\\n"); } };
static thread_local Object object;
static void touch() { (void)&object; touched = 1; }
__attribute__((constructor)) static void early(int argc, char **argv) {
    if (argc > 1 && argv[1][0] == 'e') { touch(); exit(19); }
}
extern "C" int main(int argc, char **argv) {
    if (argc > 1 && argv[1][0] == 'u') return 0;
    touch();
    if (argc > 1 && argv[1][0] == 'x') exit(23);
    if (argc > 1 && argv[1][0] == 'r') rtld_exit(24);
    return 0;
}
__attribute__((destructor)) static void fini() {
    if (destroyed != touched) rtld_exit(92);
    rtld_write(1, "FINI\\n");
    static thread_local Late late;
    (void)&late;
}
''')
        self.main([obj, self.objects["cxx_abi.c"]], [self.runtime, xapi], abi=3, crt="xapi_crt0.S")
        for args, status, expected in (([], 0, b"DTOR\nFINI\nLATE\n"), (["x"], 23, b"DTOR\nFINI\nLATE\n"),
                                       (["e"], 19, b"DTOR\n"), (["r"], 24, b""), (["u"], 0, b"FINI\nLATE\n")):
            with self.subTest(args=args):
                result = subprocess.run([str(self.program), *args], capture_output=True, timeout=5)
                self.assertEqual((result.returncode, result.stdout, result.stderr), (status, expected, b""))

    def test_tls_relocations_reject_non_tls_symbols_and_bad_offsets(self):
        gd, _ = self.build_tls()
        original = gd.read_bytes()
        _, rela = dynamic_offset(original, 7)
        _, size = dynamic_offset(original, 8)
        start = file_offset(original, rela)
        tls_records = [start + i for i in range(0, size, 24)
                       if struct.unpack_from("<Q", original, start + i + 8)[0] & 0xffffffff in (16, 17)]
        self.assertTrue(tls_records)
        for record in tls_records:
            for addend in (-(1 << 40), 1 << 40):
                data = bytearray(original)
                struct.pack_into("<q", data, record + 16, addend)
                gd.write_bytes(data)
                self.run_program(status=127)
        # A defined TLS symbol cannot be used as an ordinary address relocation.
        data = bytearray(original)
        record = tls_records[0]
        info = struct.unpack_from("<Q", data, record + 8)[0]
        struct.pack_into("<Q", data, record + 8, (info & ~0xffffffff) | 1)
        gd.write_bytes(data)
        self.assertIn(b"ordinary relocation references TLS", self.run_program(status=127).stderr)

    def test_interpreter_capability_cannot_silently_skip_tls_lifecycle(self):
        self.interpreter = self.root / "abi1-interpreter.so"
        self.link(self.interpreter, "-shared", "-Bsymbolic", "-e", "_start",
                  *[self.objects[n] for n in ("rtld.c", "tls.c", "thread.S", "start.S", "note1")])
        self.build_tls()
        result = self.run_program(status=127)
        self.assertIn(b"interpreter native ABI is too old", result.stderr)
        self.assertEqual(result.stdout, b"")

    def test_thread_api_without_compiler_tls_still_requires_abi2(self):
        obj = self.source("thread-abi.c", '''#include <native_runtime.h>
static int64_t worker(void *p) { (void)p; return 7; }
int main(void) {
    XjThread t = {0}; int64_t result = 0;
    return xj_thread_create(&t, worker, 0) || xj_thread_join(&t, &result) || result != 7;
}
''')
        self.main([obj], [self.runtime], abi=1)
        self.assertIn(b"understates required features", self.run_program(status=127).stderr)
        self.main([obj], [self.runtime], abi=2)
        self.run_program()

    def test_stripped_sections_keep_tls_working(self):
        gd, ie = self.build_tls()
        for path in (self.program, self.runtime, gd, ie):
            data = bytearray(path.read_bytes())
            struct.pack_into("<Q", data, 40, 0)
            struct.pack_into("<HHH", data, 58, 0, 0, 0)
            path.write_bytes(data)
        self.run_program(TLS_PASS)


if __name__ == "__main__":
    unittest.main()
