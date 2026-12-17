# SPDX-License-Identifier: Apache-2.0
"""Check the real EFI ABI and power driver with privileged instructions replaced."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class PowerTests(unittest.TestCase):
    def test_runtime_table_layout_and_ms_abi_dispatch_in_all_headers(self):
        # Offsets are the x64 UEFI contract, independent of the C declarations.
        fields = (
            "GetTime", "SetTime", "GetWakeupTime", "SetWakeupTime",
            "SetVirtualAddressMap", "ConvertPointer", "GetVariable",
            "GetNextVariableName", "SetVariable", "GetNextHighMonotonicCount",
            "ResetSystem", "UpdateCapsule", "QueryCapsuleCapabilities", "QueryVariableInfo",
        )
        for header in ("include/efi/efi.h", "boot/include/efi.h",
                       "OpenXJ380/include/efi/efi.h", "OpenXJ380/boot/include/efi.h"):
            for language, compiler, standard in (("c", "clang", "c11"), ("c++", "clang++", "c++17")):
                with self.subTest(header=header, language=language):
                    if not shutil.which(compiler):
                        self.skipTest(f"{compiler} required")
                    checks = "\n".join(
                        f'ABI_ASSERT(__builtin_offsetof(struct EFI_RUNTIME_SERVICES, {name}) == '
                        f'{24 + index * 8}, "{name}");' for index, name in enumerate(fields)
                    )
                    source = f'#include "{ROOT / header}"\n' + r'''
#ifdef __cplusplus
#define ABI_ASSERT static_assert
#else
#define ABI_ASSERT _Static_assert
#endif
''' + checks + r'''
static unsigned resets, capsules, valid_arguments;
static void EFIAPI reset(EFI_RESET_TYPE type, EFI_STATUS status, UINTN bytes, VOID *data)
{
    ++resets;
    valid_arguments = type == EfiResetShutdown && status == EFI_SUCCESS && bytes == 0 && data == 0;
}
static EFI_STATUS EFIAPI capsule(struct EFI_CAPSULE_HEADER **headers, UINTN count,
                                  EFI_PHYSICAL_ADDRESS scatter)
{
    (void)headers; (void)count; (void)scatter;
    ++capsules;
    return EFI_UNSUPPORTED;
}
int main(void)
{
    struct EFI_RUNTIME_SERVICES runtime;
    __builtin_memset(&runtime, 0, sizeof(runtime));
    VOID (EFIAPI *reset_pointer)(EFI_RESET_TYPE, EFI_STATUS, UINTN, VOID *) = reset;
    EFI_STATUS (EFIAPI *capsule_pointer)(struct EFI_CAPSULE_HEADER **, UINTN, EFI_PHYSICAL_ADDRESS) = capsule;
    __builtin_memcpy((char *)&runtime + 0x68, &reset_pointer, sizeof(reset_pointer));
    __builtin_memcpy((char *)&runtime + 0x70, &capsule_pointer, sizeof(capsule_pointer));
    runtime.ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, 0);
    return resets == 1 && capsules == 0 && valid_arguments ? 0 : 1;
}
'''
                    with tempfile.TemporaryDirectory(prefix="xj380-power-abi-") as temporary:
                        binary = Path(temporary) / "abi"
                        subprocess.run([compiler, "-x", language, "-std=" + standard, "-Wall", "-Wextra",
                                        "-Werror", "-O1", "-I", str(ROOT / "OpenXJ380/include"),
                                        "-o", str(binary), "-"], input=source, text=True, check=True)
                        subprocess.run([str(binary)], check=True, timeout=10)

    def test_production_runtime_guards_and_virtual_port_policy(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ required")
        with tempfile.TemporaryDirectory(prefix="xj380-power-driver-") as temporary:
            work = Path(temporary)

            def write(name, text):
                path = work / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text)

            write("cpu/regio.h", """#pragma once
#include <stdint.h>
extern uint64_t test_cr3, test_flags;
inline uint64_t get_cr3() { return test_cr3; }
inline uint64_t get_rflags() { return test_flags; }
void test_reload_cr3(uint64_t);
void test_cli();
void test_sti();
void test_restore_flags(uint64_t);
void test_cache_flush();
[[noreturn]] void test_halt();
""")
            write("cpu/msr.h", """#pragma once
#include <stdint.h>
extern bool test_bsp;
inline uint64_t rdmsr(uint32_t) { return test_bsp ? (1u << 8) : 0; }
""")
            write("efi/boot.h", """#pragma once
#include <stdint.h>
struct BOOT_CONFIG { uint64_t FADT; int is_qemu; };
""")
            write("mm/page.h", """#pragma once
#include <stdint.h>
#define PTE_PRESENT 1
struct page_table_entry_t { uint64_t value; };
struct page_table_t { page_table_entry_t entries[512]; };
inline void *phys_to_virt(uint64_t physical) { return (void *)physical; }
""")
            write("mm/hhdm.h", """#pragma once
#include <stdint.h>
extern uint64_t unmapped_page;
inline uint64_t page_virt_to_phys(uint64_t address) { return address == unmapped_page ? 0 : address; }
""")
            write("krlibc.h", "#pragma once\n#include <cstring>\n")
            write("proto.hpp", """#pragma once
#include <stdint.h>
void asm_cpuid(uint32_t, uint32_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *);
void outb(uint16_t, uint8_t);
void outw(uint16_t, uint16_t);
void outl(uint16_t, uint32_t);
uint8_t inb(uint16_t);
uint16_t inw(uint16_t);
uint32_t inl(uint16_t);
void delay_ms_hp(uint64_t);
void write_serial_string(const char *);
int write_serial_fmt(const char *, ...);
""")
            write("fs/ext4/ext4.h", "#pragma once\nint ext4fs_finish_all();\n")
            write("task/scheduler.h", """#pragma once
inline bool scheduler_is_enabled() { return true; }
inline void *get_current_task() { return (void *)1; }
""")
            write("pci/pci.h", """#pragma once
#include <stdint.h>
#define PCI_DEVICE_MAX 256
struct pci_device_op_t {
    uint32_t (*read)(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
    void (*write)(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
};
struct pci_device_t {
    uint32_t class_code, capability_point;
    uint16_t segment;
    uint8_t bus, slot, func;
    pci_device_op_t *op;
};
extern pci_device_t *pci_devices[PCI_DEVICE_MAX];
uint32_t get_pci_num();
uint32_t pci_read(uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
""")
            source = (ROOT / "OpenXJ380/driver/power.cpp").read_text()
            # Replace only the privileged CPU seam. All dispatch, validation,
            # page-table edits, ACPI parsing, port writes and FPU saves are real.
            replacements = (
                ('__asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");', 'test_reload_cr3(cr3);'),
                ('__asm__ volatile("cli" ::: "memory");', 'test_cli();'),
                ('__asm__ volatile("sti" ::: "memory");', 'test_sti();'),
                ('__asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");',
                 'test_restore_flags(flags);'),
                ('__asm__ volatile("hlt");', 'test_halt();'),
                ('__asm__ volatile("wbinvd" ::: "memory");', 'test_cache_flush();'),
            )
            for original, replacement in replacements:
                self.assertIn(original, source)
                source = source.replace(original, replacement)
            write("power_under_test.cpp", source)
            write("power_acpi.h", (ROOT / "OpenXJ380/driver/power_acpi.h").read_text())
            write("power_pci.h", (ROOT / "OpenXJ380/driver/power_pci.h").read_text())
            binary = work / "power"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fno-pie", "-no-pie", "-fsanitize=address,undefined", "-I", str(work),
                            "-idirafter", str(ROOT / "OpenXJ380/include"), str(ROOT / "tests/power_harness.cpp"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
