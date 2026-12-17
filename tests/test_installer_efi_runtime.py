# SPDX-License-Identifier: Apache-2.0
"""Actual variable adapter with only the privileged address-space seam replaced.

The fake kernel malloc deliberately returns eight-byte alignment, matching the
freestanding allocator that exposed the real QEMU FXSAVE fault. An explicit
aligned allocation must reach the firmware scope. Firmware callbacks use the
real ms_abi and exact RuntimeServices offsets, including first-error stops.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class EfiRuntimeTests(unittest.TestCase):
    def test_actual_adapter_alignment_boot_variables_and_each_callback_failure(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ required")
        with tempfile.TemporaryDirectory(prefix="xj380-efi-runtime-") as temporary:
            work = Path(temporary)

            def write(name, data):
                path = work / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(data)

            for name in ("efi_boot.h", "partition_install.h", "partition_table.h"):
                write("installer/" + name, (ROOT / "OpenXJ380/include/installer" / name).read_text())
            write("efi/efi.h", """#pragma once
#include <stdint.h>
#define EFIAPI __attribute__((ms_abi))
using CHAR16 = uint16_t; using UINTN = uint64_t; using EFI_STATUS = uint64_t;
struct EFI_GUID { uint32_t a; uint16_t b,c; uint8_t d[8]; };
struct EFI_TABLE_HEADER { uint64_t Signature; uint32_t Revision,HeaderSize,CRC32,Reserved; };
struct EFI_SYSTEM_TABLE { void *RuntimeServices; };
#define EFIERR(n) (0x8000000000000000ULL | (n))
#define EFI_ERROR(n) ((n) >> 63)
#define EFI_SUCCESS 0
#define EFI_UNSUPPORTED EFIERR(3)
#define EFI_BUFFER_TOO_SMALL EFIERR(5)
#define EFI_DEVICE_ERROR EFIERR(7)
#define EFI_WRITE_PROTECTED EFIERR(8)
#define EFI_OUT_OF_RESOURCES EFIERR(9)
#define EFI_NOT_FOUND EFIERR(14)
""")
            write("krlibc.h", """#pragma once
#include <cstdlib>
#include <cstring>
void *test_malloc(size_t); void *test_aligned_alloc(size_t,size_t); void test_free(void *);
#define malloc test_malloc
#define aligned_alloc test_aligned_alloc
#define free test_free
""")
            for name in ("cpu/regio.h", "proto.hpp", "task/scheduler.h"):
                write(name, "#pragma once\n")
            write("task/pcb.h", "#pragma once\ninline void *get_current_task() { return (void *)1; }\n")
            write("mm/page.h", "#pragma once\ninline void *phys_to_virt(uint64_t p) { return (void *)p; }\n")
            source = (ROOT / "OpenXJ380/kernel/installer/efi_boot_runtime.cpp").read_text()
            start = source.index("class FirmwareScope")
            end = source.index("\nvoid boot_name", start)
            source = source[:start] + """class FirmwareScope {
public:
    bool active = true;
    explicit FirmwareScope(Workspace &w) {
        if (uintptr_t(w.fpu) % 16) __builtin_trap();
    }
};
""" + source[end:]
            write("runtime.cpp", source)
            write("harness.cpp", r'''
#include <installer/partition_install.h>
#include <efi/efi.h>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <sys/mman.h>
EFI_SYSTEM_TABLE *EFI_ST;
int installer_register_boot_entry(const xjinstaller::PartitionInstall *);
static std::map<std::u16string,std::vector<uint8_t>> variables;
static unsigned requests, fail_at, writes, aligned, ordinary, releases;
void *test_malloc(size_t) { ++ordinary; std::abort(); }
void *test_aligned_alloc(size_t alignment, size_t bytes) {
    assert(alignment == 16 && !(bytes % 16)); ++aligned;
    void *p = nullptr; assert(!posix_memalign(&p, alignment, bytes)); return p;
}
void test_free(void *p) { assert(p); ++releases; std::free(p); }
static EFI_STATUS EFIAPI get(CHAR16 *name, EFI_GUID *, uint32_t *attrs, UINTN *bytes, void *data) {
    if (++requests == fail_at) return EFI_DEVICE_ERROR;
    auto found = variables.find(reinterpret_cast<char16_t *>(name));
    if (found == variables.end()) return EFI_NOT_FOUND;
    if (*bytes < found->second.size()) { *bytes = found->second.size(); return EFI_BUFFER_TOO_SMALL; }
    *attrs = 7; *bytes = found->second.size(); memcpy(data,found->second.data(),*bytes); return 0;
}
static EFI_STATUS EFIAPI set(CHAR16 *name, EFI_GUID *, uint32_t attrs, UINTN bytes, void *data) {
    if (++requests == fail_at) return EFI_DEVICE_ERROR;
    assert(attrs == 7); ++writes;
    variables[reinterpret_cast<char16_t *>(name)] = std::vector<uint8_t>((uint8_t *)data,(uint8_t *)data+bytes);
    return 0;
}
static void initial() {
    variables.clear(); requests = writes = 0;
    variables[u"BootOrder"] = {9,0,2,0,7,0};
    variables[u"Boot0009"] = {1,2,3,4,5};
    variables[u"Boot0002"] = {6,7,8,9};
    variables[u"Boot0007"] = {10,11,12};
}
int main() {
    void *mapping = mmap(nullptr,8192,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    assert(mapping != MAP_FAILED);
    EFI_ST = (EFI_SYSTEM_TABLE *)mapping;
    auto *runtime = (uint8_t *)mapping + 4096;
    EFI_ST->RuntimeServices = runtime;
    auto *header = (EFI_TABLE_HEADER *)runtime;
    header->Signature = 0x56524553544e5552ULL; header->HeaderSize = 136;
    auto getter = get; auto setter = set;
    memcpy(runtime+72,&getter,8); memcpy(runtime+88,&setter,8);
    static xjinstaller::PartitionInstall plan;
    uint8_t disk[16] = {1}, guid[16] = {2}; unsigned number = 0;
    assert(!xjinstaller::partition::initialize(512ULL*1048576,disk,plan.after));
    assert(!xjinstaller::partition::create(plan.after,2048,204800,guid,
        xjinstaller::partition::Filesystem::Fat32,true,number));
    plan.esp_number = number;
    initial();
    auto foreign = variables;
    assert(!installer_register_boot_entry(&plan));
    unsigned successful_requests = requests;
    assert(writes == 2 && variables[u"BootOrder"] == std::vector<uint8_t>({0,0,9,0,2,0,7,0}));
    for (auto &v : foreign) if (v.first != u"BootOrder") assert(variables[v.first] == v.second);
    auto option = variables[u"Boot0000"];
    assert(option.size() > 80 && option[6]=='X' && option[8]=='J');
    requests = writes = 0;
    assert(!installer_register_boot_entry(&plan) && writes == 1 && variables[u"Boot0000"] == option);
    for (unsigned cut = 1; cut <= successful_requests; ++cut) {
        initial(); fail_at = cut;
        assert(installer_register_boot_entry(&plan) < 0 && requests == cut);
        for (auto &v : foreign) if (v.first != u"BootOrder") assert(variables[v.first] == v.second);
    }
    fail_at = 0; initial(); variables[u"BootOrder"].resize(4096);
    assert(installer_register_boot_entry(&plan) == -E2BIG && requests == 1 && !writes);
    initial(); header->Signature = 0;
    assert(installer_register_boot_entry(&plan) == -EOPNOTSUPP && !requests && !writes);
    assert(!ordinary && aligned == releases && aligned > 8);
    munmap(mapping,8192);
}
''')
            binary = work / "adapter"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-I", str(work),
                str(work / "runtime.cpp"), str(work / "harness.cpp"),
                str(ROOT / "OpenXJ380/kernel/installer/partition_table.cpp"),
                str(ROOT / "OpenXJ380/kernel/installer/efi_boot_option.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, env=dict(os.environ,
                ASAN_OPTIONS="detect_leaks=1:abort_on_error=1", UBSAN_OPTIONS="halt_on_error=1"))


if __name__ == "__main__":
    unittest.main()
