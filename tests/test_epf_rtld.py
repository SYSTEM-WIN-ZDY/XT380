# SPDX-License-Identifier: Apache-2.0
"""Run the production EPF interpreter on Linux with native EPF inputs.

The small host launcher substitutes only the kernel's initial mappings/stack;
all dependency parsing, binding, relocation, RELRO and lifecycle are production.
"""
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "OpenXJ380/user/epf_rtld"
SPEC = importlib.util.spec_from_file_location("epf_rtld_converter", ROOT / "OpenXJ380/tools/elf_to_epf.py")
CONVERTER = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = CONVERTER
SPEC.loader.exec_module(CONVERTER)
INTERP = "/system/lib/ld-epf-x86_64.epf"
PASS = b"EPF_DYNAMIC PASS binding=ok bss=ok private=ok relro=ok\nEPF_DYNAMIC FINI\n"


def segments(data):
    table = struct.unpack_from("<Q", data, 56)[0]
    return [struct.unpack_from("<IIQQQQQQQ", data, table + 64 * i)
            for i in range(struct.unpack_from("<I", data, 80)[0])]


def offset(data, rva):
    for segment in segments(data):
        if segment[0] == 1 and segment[3] <= rva < segment[3] + segment[4]:
            return segment[2] + rva - segment[3]
    raise AssertionError("uninitialized RVA")


def dynamic(data):
    segment = next(s for s in segments(data) if s[0] == 2)
    return {struct.unpack_from("<I", data, at)[0]: (at, struct.unpack_from("<Q", data, at + 8)[0])
            for at in range(segment[2], segment[2] + segment[4], 16)}


class EpfRtldTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix="xj380-epf-rtld-")
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.work = Path(cls.temporary.name)
        cls.libs = cls.work / "lib"
        cls.libs.mkdir()
        cls.flags = ["-O2", "-g", "-std=c11", "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
                     "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-fPIC", "-Wall", "-Wextra", "-Werror",
                     "-I", str(ROOT / "OpenXJ380/include")]
        cls.link_flags = ["--build-id=none", "--no-undefined", "--hash-style=both", "-z", "max-page-size=0x1000",
                          "-z", "separate-code", "-z", "now", "-z", "relro", "-z", "noexecstack"]
        for name, source in (("rtld", SOURCE / "rtld.c"), ("demo", SOURCE / "demo.c"),
                             ("library", SOURCE / "demo_library.c"), ("start", SOURCE.parent / "rtld/start.S"),
                             ("crt0", SOURCE.parent / "rtld/crt0.S"), ("tls", SOURCE / "tls.c"),
                             ("thread", SOURCE / "thread.S"), ("tls_library", SOURCE / "tls_library.c"),
                             ("tls_ie", SOURCE / "tls_ie.c"), ("tls_demo", SOURCE / "tls_demo.c"),
                             ("cxx_abi", SOURCE / "cxx_abi.c"), ("cxx_library", SOURCE / "cxx_tls_library.cpp"),
                             ("cxx_demo", SOURCE / "cxx_tls_demo.cpp")):
            extra = ["-fvisibility=hidden", f'-DEPF_TEST_LIBRARY_DIRECTORY="{cls.libs}/"'] if name == "rtld" else []
            if name == "tls": extra = ["-fvisibility=hidden"]
            if name == "tls_ie": extra = ["-ftls-model=initial-exec"]
            flags = cls.flags
            compiler = "clang"
            if source.suffix == ".cpp":
                compiler = "clang++"
                flags = [f for f in flags if f != "-std=c11"] + ["-std=c++17", "-fno-exceptions", "-fno-rtti"]
            subprocess.run([compiler, *flags, *extra, "-c", str(source), "-o", str(cls.work / (name + ".o"))],
                           check=True)
        cls.link(cls.work / "interpreter.elf", "-pie", "--no-dynamic-linker", "-Bsymbolic", "-e", "_start",
                 cls.work / "rtld.o", cls.work / "tls.o", cls.work / "thread.o", cls.work / "start.o")
        cls.interpreter = cls.work / "interpreter.epf"
        cls.interpreter.write_bytes(CONVERTER.convert((cls.work / "interpreter.elf").read_bytes(), abi_version=3))
        cls.launcher = cls.work / "launch"
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror", str(ROOT / "tests/epf_rtld_host.c"),
                        "-o", str(cls.launcher)], check=True)

    @classmethod
    def link(cls, destination, *arguments):
        subprocess.run(["ld", *cls.link_flags, *map(str, arguments), "-o", str(destination)], check=True)

    def setUp(self):
        for path in self.libs.iterdir():
            path.unlink()
        self.library = self.libs / "libepf-demo.eps"
        self.link(self.work / "library.elf", "-shared", "-soname", self.library.name, self.work / "library.o")
        self.link(self.work / "demo.elf", "-pie", "-e", "_start", "--dynamic-linker", INTERP,
                  self.work / "demo.o", self.work / "crt0.o", self.work / "library.elf")
        self.library.write_bytes(CONVERTER.convert((self.work / "library.elf").read_bytes(), shared=True))
        self.program = self.work / "demo.epf"
        self.program.write_bytes(CONVERTER.convert((self.work / "demo.elf").read_bytes(), interpreter=INTERP))

    def execute(self, expected=0, program=None):
        result = subprocess.run([str(self.launcher), str(program or self.program), str(self.interpreter)],
                                capture_output=True, timeout=5)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        if expected:
            self.assertIn(b"ld-epf: ", result.stderr)
        return result

    def test_production_converter_interpreter_binding_bss_weak_init_fini(self):
        self.assertEqual(self.execute().stdout, PASS)
        data = self.library.read_bytes()
        self.assertEqual(struct.unpack_from("<H", data, 8)[0], 3)
        self.assertEqual(struct.unpack_from("<QQ", data, 32), (0, (1 << 64) - 1))
        self.assertTrue(struct.unpack_from("<Q", data, 24)[0] & 8)
        self.assertEqual(struct.unpack_from("<I", data, 84)[0], 0)  # section-free runtime
        with tempfile.NamedTemporaryFile(dir=self.work) as stream:
            result = subprocess.run([str(self.launcher), str(self.program), str(self.interpreter), stream.name],
                                    capture_output=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(Path(stream.name).read_bytes(), PASS)

    def build_tls_program(self):
        runtime = self.work / "tls-runtime.elf"
        gd = self.work / "tls-library.elf"
        ie = self.work / "tls-ie.elf"
        self.link(runtime, "-shared", "-soname", "libepf-runtime.eps", self.work / "tls.o", self.work / "thread.o")
        self.link(gd, "-shared", "-soname", "libepf-tls.eps", self.work / "tls_library.o", runtime)
        self.link(ie, "-shared", "-soname", "libepf-tls-ie.eps", self.work / "tls_ie.o")
        self.link(self.work / "tls-demo.elf", "-pie", "-e", "_start", "--dynamic-linker", INTERP,
                  self.work / "tls_demo.o", self.work / "crt0.o", gd, ie, runtime)
        for source, name in ((runtime, "libepf-runtime.eps"), (gd, "libepf-tls.eps"), (ie, "libepf-tls-ie.eps")):
            (self.libs / name).write_bytes(CONVERTER.convert(source.read_bytes(), shared=True,
                                                           require_tls=source == runtime))
        self.program.write_bytes(CONVERTER.convert((self.work / "tls-demo.elf").read_bytes(), interpreter=INTERP))

    def test_tls_general_dynamic_initial_exec_local_exec_and_thread_isolation(self):
        self.build_tls_program()
        result = self.execute()
        expected = b"EPF_TLS PASS threads=8 gd=1 ie=1 le=1 init=1 zero=1 isolation=1\nEPF_TLS FINI\n"
        self.assertEqual(result.stdout, expected)
        for source, shared in (("tls-library.elf", True), ("tls-demo.elf", False)):
            data = (self.work / source).read_bytes()
            options = {"shared": True} if shared else {"interpreter": INTERP}
            self.assertEqual(struct.unpack_from("<H", CONVERTER.convert(data, **options), 14)[0], 2)
            with self.assertRaises(CONVERTER.EpfError):
                CONVERTER.convert(data, abi_version=1, **options)
        records = subprocess.check_output(["readelf", "-r", str(self.work / "tls-library.elf"),
                                           str(self.work / "tls-ie.elf")])
        for name in (b"R_X86_64_DTPMOD64", b"R_X86_64_DTPOFF64", b"R_X86_64_TPOFF64"):
            self.assertIn(name, records)

    def build_cxx_tls_program(self):
        runtime = self.work / "runtime-cxx.elf"
        library = self.work / "library-cxx.elf"
        program = self.work / "program-cxx.elf"
        self.link(runtime, "-shared", "-soname", "libepf-runtime.eps", self.work / "tls.o", self.work / "thread.o")
        self.link(library, "-shared", "-soname", "libepf-cxx-tls.eps", self.work / "cxx_library.o",
                  self.work / "cxx_abi.o", runtime)
        self.link(program, "-pie", "-e", "_start", "--dynamic-linker", INTERP, self.work / "cxx_demo.o",
                  self.work / "cxx_abi.o", self.work / "crt0.o", library, runtime)
        for source, name in ((runtime, "libepf-runtime.eps"), (library, "libepf-cxx-tls.eps")):
            (self.libs / name).write_bytes(CONVERTER.convert(source.read_bytes(), shared=True))
        self.program.write_bytes(CONVERTER.convert(program.read_bytes(), interpreter=INTERP))
        return program, library, runtime

    def test_cpp_thread_local_dynamic_initialization_and_destructors(self):
        program, library, runtime = self.build_cxx_tls_program()
        self.assertEqual(self.execute().stdout, b"EPF_CXX_TLS PASS threads=8 lazy=1 dtors=1 reverse=1 "
                         b"reentrant=1 private=1\nEPF_CXX_TLS FINI\n")
        for source in (program, library, runtime):
            options = {"interpreter": INTERP} if source == program else {"shared": True}
            data = CONVERTER.convert(source.read_bytes(), **options)
            self.assertEqual(struct.unpack_from("<H", data, 14)[0], 3)
            self.assertTrue(struct.unpack_from("<Q", data, 24)[0] & 4)
            for old_abi in (1, 2):
                with self.assertRaises(CONVERTER.EpfError):
                    CONVERTER.convert(source.read_bytes(), abi_version=old_abi, **options)

    def test_cpp_tls_unused_objects_stay_uninitialized_in_main_and_workers(self):
        _, _, runtime = self.build_cxx_tls_program()
        source = self.work / "unused-cxx.cpp"
        source.write_text('''#include <epf_runtime.h>
static int constructed, destroyed;
struct Object {
    int value;
    Object() : value(7) { __atomic_add_fetch(&constructed, 1, __ATOMIC_RELAXED); }
    ~Object() { __atomic_add_fetch(&destroyed, 1, __ATOMIC_RELAXED); }
};
static thread_local Object object;
int use_object(void) { return object.value; }
static int64_t unused(void *) { return 0; }
extern "C" int main(void) {
    EpfThread thread = {0}; int64_t value = -1;
    if (epf_thread_create(&thread, unused, nullptr) || epf_thread_join(&thread, &value) || value) return 1;
    return constructed || destroyed;
}
__attribute__((destructor)) static void check(void) {
    if (constructed || destroyed) __asm__ volatile("ud2");
}
''')
        flags = [f for f in self.flags if f != "-std=c11"]
        obj, elf = source.with_suffix(".o"), source.with_suffix(".elf")
        subprocess.run(["clang++", *flags, "-std=c++17", "-fno-exceptions", "-fno-rtti", "-c", source, "-o", obj],
                       check=True)
        self.link(elf, "-pie", "-e", "_start", "--dynamic-linker", INTERP, obj, self.work / "cxx_abi.o",
                  self.work / "crt0.o", runtime)
        data = CONVERTER.convert(elf.read_bytes(), interpreter=INTERP)
        self.assertTrue(any(s[0] == 4 for s in segments(data)))
        self.program.write_bytes(data)
        self.execute()

    def test_thread_callbacks_first_registered_by_module_fini_are_drained(self):
        _, _, runtime = self.build_cxx_tls_program()
        self.graph_main('''
extern int __cxa_thread_atexit_impl(void (*)(void *), void *, void *);
static void callback(void *object) {
    const char *message = object;
    __asm__ volatile("syscall" : : "a"(1L), "D"(1L), "S"(message), "d"(5L) : "rcx", "r11", "memory");
}
__attribute__((destructor)) static void fini(void) {
    if (__cxa_thread_atexit_impl(callback, "LATE\\n", 0)) __asm__ volatile("ud2");
}
int main(void) { return 0; }
''', [runtime])
        self.assertEqual(self.execute().stdout, b"LATE\n")

    def test_tls_template_and_relocation_validation(self):
        self.build_tls_program()
        library = self.libs / "libepf-tls.eps"
        original = library.read_bytes()
        tls = next(s for s in segments(original) if s[0] == 4)
        self.assertGreater(tls[5], tls[4])
        table = struct.unpack_from("<Q", original, 56)[0]
        descriptor = table + next(i for i, s in enumerate(segments(original)) if s[0] == 4) * 64
        for at, fmt, value in ((14, "H", 1), (descriptor + 4, "I", 0), (descriptor + 8, "Q", 0),
                               (descriptor + 32, "Q", 0), (descriptor + 32, "Q", (1 << 20) + 1),
                               (descriptor + 40, "Q", 3), (24, "Q", 3)):
            with self.subTest(offset=at, value=value):
                data = bytearray(original)
                struct.pack_into("<" + fmt, data, at, value)
                library.write_bytes(data)
                self.execute(127)
        library.write_bytes(original)
        tags = dynamic(original)
        relas = offset(original, tags[6][1])
        index = next(i for i in range(tags[7][1])
                     if struct.unpack_from("<I", original, relas + i * 32 + 20)[0] == 0x003e0001)
        for displacement, value in ((8, 1), (16, 0xffffffff), (20, 0x003e0004)):
            data = bytearray(original)
            struct.pack_into("<" + ("Q" if displacement == 8 else "I"), data,
                             relas + index * 32 + displacement, value)
            library.write_bytes(data)
            self.execute(127)

    def test_tls_local_dynamic_uses_its_own_module_without_a_symbol(self):
        self.build_tls_program()
        runtime = self.work / "tls-runtime.elf"
        library = self.graph_library("tls_local", '''
static __thread unsigned long local_value __attribute__((tls_model("local-dynamic"))) = 123;
unsigned long *local_tls_address(void) { return &local_value; }
''', [runtime])
        data = (self.libs / "tls_local.eps").read_bytes()
        tags = dynamic(data)
        relas = offset(data, tags[6][1])
        records = [struct.unpack_from("<QqIIQ", data, relas + i * 32) for i in range(tags[7][1])]
        self.assertTrue(any(record[2:4] == (0, 0x003e0001) for record in records))
        self.graph_main('''#include <epf_runtime.h>
extern unsigned long *local_tls_address(void);
static int64_t worker(void *argument) {
    (void)argument;
    if (*local_tls_address() != 123) return 1;
    *local_tls_address() = 222;
    return 0;
}
int main(void) {
    if (*local_tls_address() != 123) return 2;
    *local_tls_address() = 17;
    EpfThread thread = {0}; int64_t result = -1;
    if (epf_thread_create(&thread, worker, 0) || epf_thread_join(&thread, &result) || result) return 3;
    return *local_tls_address() == 17 ? 0 : 4;
}
''', [library, runtime])
        self.execute()

    def test_tls_bss_only_local_exec_without_shared_dependencies(self):
        obj = self.compile_c("tls-zero-only", '''
__thread unsigned char bytes[65537] __attribute__((aligned(8192)));
int main(void) {
    if ((unsigned long)bytes % 8192) return 1;
    for (unsigned i = 0; i < sizeof(bytes); ++i) if (bytes[i]) return 2;
    bytes[65536] = 7;
    return bytes[65536] == 7 ? 0 : 3;
}
''')
        source = self.work / "tls-zero-only.elf"
        self.link(source, "-pie", "--no-dynamic-linker", "-e", "_start", obj, self.work / "crt0.o")
        data = CONVERTER.convert(source.read_bytes(), interpreter=INTERP)
        template = next(s for s in segments(data) if s[0] == 4)
        self.assertEqual(template[2:5], (0, 0, 0))
        self.assertGreater(template[5], struct.unpack_from("<Q", data, 48)[0])
        self.program.write_bytes(data)
        self.execute()

    def test_threads_without_compiler_tls_still_receive_private_control_blocks(self):
        runtime = self.work / "runtime-only.elf"
        self.link(runtime, "-shared", "-soname", "libepf-runtime.eps", self.work / "tls.o", self.work / "thread.o")
        (self.libs / "libepf-runtime.eps").write_bytes(CONVERTER.convert(runtime.read_bytes(), shared=True,
                                                                       require_tls=True))
        self.graph_main('''#include <epf_runtime.h>
extern int __cxa_thread_atexit_impl(void (*)(void *), void *, void *);
static int wrongly_destroyed;
static void forbidden(void *argument) { (void)argument; wrongly_destroyed = 1; }
static int64_t worker(void *argument) { return (int64_t)(unsigned long)argument; }
static int64_t exits_early(void *argument) {
    (void)argument;
    if (__cxa_thread_atexit_impl(forbidden, 0, 0)) return 100;
    __asm__ volatile("syscall" : : "a"(60L), "D"(0L) : "rcx", "r11", "memory");
    return 99;
}
int main(void) {
    EpfThread first = {0}, second = {0};
    int64_t a = 0, b = 0;
    if (epf_thread_create(&first, worker, (void *)7) || epf_thread_create(&second, worker, (void *)9)) return 1;
    if (epf_thread_join(&first, &a) || epf_thread_join(&second, &b)) return 2;
    if (a != 7 || b != 9 || first.handle || second.handle) return 3;
    a = 123;
    if (epf_thread_create(&first, exits_early, 0)) return 4;
    return epf_thread_join(&first, &a) == -125 && a == 123 && !first.handle && !wrongly_destroyed ? 0 : 5;
}
''', [runtime])
        self.execute()

    def test_cpp_constant_initialized_thread_local_pod(self):
        self.build_tls_program()
        source = self.work / "tls-cpp.cpp"
        source.write_text('''#include <epf_runtime.h>
extern "C" { extern thread_local int epf_tls_data; }
struct alignas(64) Pod { uint64_t a, b; };
thread_local Pod pod = {123, 456};
static int64_t worker(void *) {
    if (pod.a != 123 || pod.b != 456 || epf_tls_data != 41 || (uint64_t)&pod % 64) return 1;
    pod.a = 999; epf_tls_data = 88;
    return 0;
}
extern "C" int main() {
    pod.a = 7;
    if (epf_tls_data != 43) return 2;
    EpfThread thread = {0}; int64_t result = -1;
    if (epf_thread_create(&thread, worker, nullptr) || epf_thread_join(&thread, &result) || result) return 3;
    return pod.a == 7 && pod.b == 456 && epf_tls_data == 43 ? 0 : 4;
}
''')
        obj = source.with_suffix(".o")
        flags = [flag for flag in self.flags if flag != "-std=c11"]
        subprocess.run(["clang++", *flags, "-std=c++17", "-fno-exceptions", "-fno-rtti", "-c", source, "-o", obj],
                       check=True)
        elf = source.with_suffix(".elf")
        self.link(elf, "-pie", "-e", "_start", "--dynamic-linker", INTERP, obj, self.work / "crt0.o",
                  self.work / "tls-library.elf", self.work / "tls-runtime.elf")
        self.program.write_bytes(CONVERTER.convert(elf.read_bytes(), interpreter=INTERP))
        self.execute()

    def test_library_mappings_are_private_across_concurrent_processes(self):
        processes = [subprocess.Popen([str(self.launcher), str(self.program), str(self.interpreter)],
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(4)]
        try:
            for process in processes:
                out, err = process.communicate(timeout=5)
                self.assertEqual((process.returncode, out, err), (0, PASS, b""))
        finally:
            for process in processes:
                if process.poll() is None:
                    process.kill()
                    process.wait()

    def test_missing_dependency_and_unresolved_strong_reference(self):
        original = self.library.read_bytes()
        self.library.unlink()
        self.assertIn(b"dependency not found", self.execute(127).stderr)
        self.library.write_bytes(original.replace(b"epf_demo_add\0", b"epf_demo_bad\0"))
        self.assertIn(b"unresolved strong symbol", self.execute(127).stderr)

    def test_header_capabilities_abi_and_unknown_required_segments(self):
        original = self.library.read_bytes()
        for at, fmt, value in ((4, "B", 2), (8, "H", 2), (12, "H", 0), (14, "H", 4), (16, "I", 1),
                               (24, "Q", 4), (32, "Q", 4096), (40, "Q", 0), (80, "I", 257),
                               (96, "Q", 3), (108, "B", 1), (128, "I", 99)):
            with self.subTest(offset=at):
                data = bytearray(original)
                struct.pack_into("<" + fmt, data, at, value)
                self.library.write_bytes(data)
                self.execute(127)

    def test_bad_dynamic_groups_symbols_tables_and_metadata_writes(self):
        original = self.library.read_bytes()
        tags = dynamic(original)
        sym = offset(original, tags[3][1])
        rela = offset(original, tags[6][1])
        directory = next(s for s in segments(original) if s[0] == 2)
        mutations = [(tags[5][0] + 8, "Q", 24), (tags[4][0] + 8, "Q", 65537),
                     (tags[1][0] + 8, "Q", tags[3][1]), (tags[8][0] + 8, "Q", 24),
                     (tags[6][0] + 8, "Q", (1 << 64) - 8), (directory[2], "I", 1000),
                     (tags[0][0] + 8, "Q", 1), (sym, "I", 1), (sym + 32 + 27, "B", 1),
                     (sym + 32 + 28, "I", 1), (rela + 24, "Q", 1), (rela + 20, "I", 99),
                     (rela + 16, "I", 65536), (rela, "Q", tags[6][1])]
        for at, fmt, value in mutations:
            with self.subTest(offset=at, value=value):
                data = bytearray(original)
                struct.pack_into("<" + fmt, data, at, value)
                self.library.write_bytes(data)
                self.execute(127)

    def compile_c(self, name, text):
        path = self.work / (name + ".c")
        path.write_text(text)
        obj = path.with_suffix(".o")
        subprocess.run(["clang", *self.flags, "-c", str(path), "-o", str(obj)], check=True)
        return obj

    def graph_library(self, name, text, dependencies=()):
        obj = self.compile_c(name, text)
        elf = self.work / (name + ".elf")
        self.link(elf, "-shared", "-soname", name + ".eps", obj, *dependencies)
        # The host linker follows SONAMEs while checking transitive undefined
        # references; these companion inputs remain ELF only in the test tree.
        (self.work / (name + ".eps")).write_bytes(elf.read_bytes())
        (self.libs / (name + ".eps")).write_bytes(CONVERTER.convert(elf.read_bytes(), shared=True))
        return elf

    def graph_main(self, text, libraries):
        obj = self.compile_c("graph-main", text)
        elf = self.work / "graph-main.elf"
        self.link(elf, "-pie", "-e", "_start", "--dynamic-linker", INTERP, "-rpath-link", self.work,
                  obj, self.work / "crt0.o", *libraries)
        self.program.write_bytes(CONVERTER.convert(elf.read_bytes(), interpreter=INTERP))

    def test_breadth_first_strong_over_weak_and_defined_symbols_bind_locally(self):
        leaf = self.graph_library("leaf", "int choice(void) { return 99; }\n")
        left = self.graph_library("left", "__attribute__((weak)) int choice(void) { return 7; }\n"
                                  "int local(void) { return choice(); }\n", [leaf])
        right = self.graph_library("right", "int choice(void) { return 41; }\n")
        self.graph_main("extern int choice(void), local(void);\n"
                        "int main(void) { return choice() == 41 && local() == 7 ? 0 : 5; }\n", [left, right])
        self.assertEqual(self.execute().stdout, b"")

    def test_cycles_are_rejected_before_any_constructor(self):
        a = self.graph_library("cycle_a", "int a(void) { return 1; }\n")
        b = self.graph_library("cycle_b", "int b(void) { return 2; }\n", [a])
        self.graph_library("cycle_a", '#include <stdint.h>\n#include "' + str(SOURCE.parent / "rtld/platform.h") +
                           '"\n__attribute__((constructor)) static void init(void) { rtld_write(1, "BAD"); }\n'
                           'int a(void) { return 1; }\n', [b])
        self.graph_main("extern int b(void); int main(void) { return b() == 2 ? 0 : 5; }\n", [b])
        result = self.execute(127)
        self.assertIn(b"dependency cycle", result.stderr)
        self.assertEqual(result.stdout, b"")

    def test_initialization_layers_and_reverse_finalization_order(self):
        def source(name, init, fini):
            return ('#include <stdint.h>\n#include "' + str(SOURCE.parent / "rtld/platform.h") + '"\n'
                    '__attribute__((constructor)) static void init(void) { rtld_write(1, "' + init + '"); }\n'
                    '__attribute__((destructor)) static void fini(void) { rtld_write(1, "' + fini + '"); }\n'
                    'int ' + name + '(void) { return 0; }\n')
        a = self.graph_library("leaf_a", source("a", "A", "a"))
        b = self.graph_library("leaf_b", source("b", "B", "b"))
        left = self.graph_library("left", source("left", "L", "l"), [a])
        right = self.graph_library("right", source("right", "R", "r"), [b])
        self.graph_main(source("main", "M", "m"), [left, right])
        self.assertEqual(self.execute().stdout, b"ABLRMmrlba")

    def test_distinct_library_paths_with_the_same_soname_remain_distinct(self):
        a = self.graph_library("first", "int first(void) { return 7; }\n")
        b = self.graph_library("other", "int other(void) { return 9; }\n")
        self.graph_main("extern int first(void), other(void);\n"
                        "int main(void) { return first() == 7 && other() == 9 ? 0 : 5; }\n", [a, b])
        path = self.libs / "other.eps"
        path.write_bytes(path.read_bytes().replace(b"other.eps\0", b"first.eps\0"))
        self.execute()

    def test_symbols_are_scoped_to_each_dependency_closure(self):
        provider = self.graph_library("provider", "int external(void) { return 1; }\n")
        obj = self.compile_c("isolated", "extern int external(void); int isolated(void) { return external(); }\n")
        isolated = self.work / "isolated.elf"
        self.link(isolated, "-shared", "-z", "undefs", "-soname", "isolated.eps", obj)
        (self.libs / "isolated.eps").write_bytes(CONVERTER.convert(isolated.read_bytes(), shared=True))
        self.graph_main("extern int isolated(void); int main(void) { return isolated(); }\n", [isolated, provider])
        self.assertIn(b"unresolved strong symbol", self.execute(127).stderr)

    def test_all_five_scalar_relocations_and_signed_overflow(self):
        self.graph_main('extern int epf_demo_data;\n'
                        'unsigned long volatile slot = (unsigned long)&epf_demo_data;\n'
                        'int main(void) { return slot == 7 ? 0 : 9; }\n', [self.work / "library.elf"])
        original = self.program.read_bytes()
        tags = dynamic(original)
        rela = offset(original, tags[6][1])
        self.assertEqual(tags[7][1], 1)
        target = struct.unpack_from("<Q", original, rela)[0]
        # The host launcher deliberately reserves this main at 0x50000000.
        base = 0x50000000
        for kind, addend in ((1, 7), (2, 7), (3, base + target + 7), (4, 7 - base), (5, 7 - base)):
            with self.subTest(relocation=kind):
                data = bytearray(original)
                struct.pack_into("<QqIIQ", data, rela, target, addend, 0, kind, 0)
                self.program.write_bytes(data)
                self.execute()
        for kind, addend in ((1, 1 << 32), (2, -1), (3, base + target + (1 << 31)),
                             (3, base + target - (1 << 31) - 1), (4, (1 << 32) - base), (5, -(1 << 63))):
            with self.subTest(relocation=kind, addend=addend):
                data = bytearray(original)
                struct.pack_into("<QqIIQ", data, rela, target, addend, 0, kind, 0)
                self.program.write_bytes(data)
                self.assertIn(b"relocation overflow", self.execute(127).stderr)

    def test_optional_metadata_and_overlapping_writes(self):
        original = self.library.read_bytes()
        tags = dynamic(original)
        data = bytearray(original)
        struct.pack_into("<II", data, tags[10][0], 1000, 0)  # optional unknown, replacing informational SONAME
        self.library.write_bytes(data)
        self.assertEqual(self.execute().stdout, PASS)
        struct.pack_into("<I", data, tags[10][0] + 4, 1)
        self.library.write_bytes(data)
        self.assertIn(b"unknown required dynamic tag", self.execute(127).stderr)
        data = bytearray(original)
        rela = offset(data, tags[6][1])
        self.assertGreater(tags[7][1], 1)
        struct.pack_into("<Q", data, rela + 32, struct.unpack_from("<Q", data, rela)[0])
        self.library.write_bytes(data)
        self.assertIn(b"overlapping relocation writes", self.execute(127).stderr)

    def test_producer_rejects_unsupported_source_binding_and_abi_modes(self):
        elf = (self.work / "library.elf").read_bytes()
        phoff = struct.unpack_from("<Q", elf, 32)[0]
        phnum = struct.unpack_from("<H", elf, 56)[0]
        programs = [struct.unpack_from("<IIQQQQQQ", elf, phoff + i * 56) for i in range(phnum)]
        directory = next(p for p in programs if p[0] == 2)
        tags = {struct.unpack_from("<Q", elf, at)[0]: (at, struct.unpack_from("<Q", elf, at + 8)[0])
                for at in range(directory[2], directory[2] + directory[5], 16)}

        def file_offset(address):
            load = next(p for p in programs if p[0] == 1 and p[3] <= address < p[3] + p[5])
            return load[2] + address - load[3]

        sym = file_offset(tags[6][1])
        rela = file_offset(tags[7][1])
        for at, fmt, value in ((sym, "I", 1), (sym + 24 + 4, "B", 0x16),  # TLS symbol
                               (sym + 24 + 5, "B", 3), (sym + 24 + 6, "H", 0xfff2),
                               (rela + 8, "Q", 5), (tags[11][0] + 8, "Q", 16),
                               (tags[9][0] + 8, "Q", 16), (tags[30][0] + 8, "Q", 4)):
            with self.subTest(offset=at, value=value):
                data = bytearray(elf)
                struct.pack_into("<" + fmt, data, at, value)
                with self.assertRaises(CONVERTER.EpfError):
                    CONVERTER.convert(data, shared=True)
        with self.assertRaises(CONVERTER.EpfError):
            CONVERTER.convert(elf, shared=True, interpreter=INTERP)
        program = (self.work / "demo.elf").read_bytes()
        with self.assertRaises(CONVERTER.EpfError):
            CONVERTER.convert(program.replace(INTERP.encode(), INTERP.encode().replace(b"ld-epf", b"ld-bad")),
                              interpreter=INTERP)

    def test_relro_protects_library_pointer_from_syscall_writes(self):
        # Reading a file into sealed RELRO must return EFAULT, preserving its
        # relocated pointer. Direct writes are also rejected by host hardware.
        text = r'''
#include <stdint.h>
#include "SOURCE/../rtld/platform.h"
extern int *const epf_demo_relro_pointer;
extern int epf_demo_data;
int main(void) {
    long fd = rtld_syscall(2, (long)"/dev/zero", 0, 0, 0, 0, 0);
    long result = rtld_syscall(0, fd, (long)&epf_demo_relro_pointer, 1, 0, 0, 0);
    return result == -14 && epf_demo_relro_pointer == &epf_demo_data ? 0 : 7;
}
'''.replace("SOURCE", str(SOURCE))
        self.graph_main(text, [self.work / "library.elf"])
        self.execute()


if __name__ == "__main__":
    unittest.main()
