# SPDX-License-Identifier: Apache-2.0
"""Run production AML/EC integration and its host adapter with ASan/UBSan."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
ACPI = ROOT / 'OpenXJ380/driver/acpi'
VENDOR = ROOT / 'OpenXJ380/third_party/uacpi'


class AcpiTests(unittest.TestCase):
    def test_boot_config_tail_preserves_old_loader_prefix(self):
        with tempfile.TemporaryDirectory(prefix='xj380-acpi-boot-test-') as temporary:
            work = Path(temporary)
            for header in ['include/efi/boot.h', 'boot/include/boot.h',
                           'OpenXJ380/include/efi/boot.h', 'OpenXJ380/boot/include/boot.h']:
                path = ROOT / header
                source = f'#include "{path}"\n' + '''
static_assert(__builtin_offsetof(BOOT_CONFIG, is_qemu) == 2128, "legacy VM hint");
static_assert(__builtin_offsetof(BOOT_CONFIG, boot_flags) == 2136, "legacy flags");
static_assert(BOOT_CONFIG_LEGACY_BYTES == 2176, "legacy prefix");
static_assert(BOOT_CONFIG_INSTALLER_HANDOFF_OFFSET == 2272, "existing installer tail");
static_assert(sizeof(BOOT_CONFIG) == __builtin_offsetof(BOOT_CONFIG, acpi_rsdp) + 8, "RSDP tail");
'''
                with self.subTest(header=header):
                    subprocess.run(['clang++', '-x', 'c++', '-std=gnu++17', '-nostdinc',
                                    '-I', str(path.parent), '-I', str(ROOT / 'OpenXJ380/include'),
                                    '-I', str(ROOT / 'include'), '-c', '-o', str(work / 'layout.o'), '-'],
                                   input=source, text=True, check=True)
            for name in ['special/main.cpp', 'OpenXJ380/kernel/main.cpp']:
                text = (ROOT / name).read_text()
                start = text.index('memset(&g_kernel_boot_config,')
                finish = text.index('BOOT_CONFIG &BootConfig', start)
                # Execute the actual handoff-copy prologue against old buffers
                # ending precisely at each previous optional tail boundary.
                source = '#include <efi/boot.h>\n'
                if name == 'special/main.cpp':
                    source += '#include <efi/boot_gop_probe.h>\nstatic XJ_GOP_PROBE g_gop_probe;\n'
                source += '''
extern "C" void *memset(void *, int, __SIZE_TYPE__);
extern "C" void *memcpy(void *, const void *, __SIZE_TYPE__);
static BOOT_CONFIG g_kernel_boot_config;
static void copy(const void *BootConfigIn) {
''' + text[start:finish] + '''
}
int main() {
    BOOT_CONFIG full{};
    const __SIZE_TYPE__ sizes[] = {BOOT_CONFIG_LEGACY_BYTES,
        BOOT_CONFIG_INSTALLER_HANDOFF_OFFSET, __builtin_offsetof(BOOT_CONFIG, acpi_rsdp)};
    const uint64_t flags[] = {0, BOOT_FLAG_BOUND_ROOT, BOOT_FLAG_INSTALLER_HANDOFF};
    for (unsigned i = 0; i != 3; ++i) {
        full.boot_flags = flags[i];
        void *old = __builtin_malloc(sizes[i]);
        __builtin_memcpy(old, &full, sizes[i]);
        copy(old);
        __builtin_free(old);
        if (g_kernel_boot_config.acpi_rsdp) return 1;
    }
    full.boot_flags = BOOT_FLAG_ACPI_ROOT;
    full.acpi_rsdp = 0x1234000;
    copy(&full);
    return g_kernel_boot_config.acpi_rsdp == full.acpi_rsdp ? 0 : 2;
}
'''
                binary = work / 'copy'
                with self.subTest(entry=name):
                    subprocess.run(['clang++', '-x', 'c++', '-std=gnu++17', '-nostdinc',
                                    '-fsanitize=address,undefined', '-I', str(ROOT / 'OpenXJ380/include'),
                                    '-I', str(ROOT / 'include'), '-o', str(binary), '-'],
                                   input=source, text=True, check=True)
                    subprocess.run([str(binary)], check=True, timeout=10)

    def test_upstream_source_integrity(self):
        metadata = json.loads((VENDOR / 'SOURCE.json').read_text())
        self.assertEqual(metadata['license'], 'MIT')
        self.assertFalse(metadata['local_modifications'])
        for name, digest in metadata['files'].items():
            with self.subTest(name=name):
                self.assertEqual(hashlib.sha256((VENDOR / name).read_bytes()).hexdigest(), digest)
        fixtures = json.loads((ROOT / 'tests/fixtures/acpi_power_manifest.json').read_text())
        for name, hashes in fixtures['fixtures'].items():
            for extension, key in [('asl', 'source_sha256'), ('aml', 'aml_sha256')]:
                path = ROOT / f'tests/fixtures/acpi_power_{name}.{extension}'
                self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), hashes[key])
        battery = json.loads((ROOT / 'tests/fixtures/acpi_battery_manifest.json').read_text())
        for extension in ('asl', 'aml'):
            path = ROOT / f'tests/fixtures/acpi_battery_ssdt.{extension}'
            self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), battery[extension + '_sha256'])

    def test_ec_handshakes_and_bounded_timeouts(self):
        with tempfile.TemporaryDirectory(prefix='xj380-ec-test-') as temporary:
            binary = Path(temporary) / 'ec'
            subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', str(ROOT / 'tests/ec_protocol_harness.cpp'),
                            '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_real_aml_pts_ssdt_ec_and_global_lock(self):
        if not shutil.which('clang') or not shutil.which('clang++'):
            self.skipTest('clang required')
        with tempfile.TemporaryDirectory(prefix='xj380-aml-test-') as temporary:
            work = Path(temporary)

            def write(name, source):
                path = work / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(source)

            write('efi/boot.h', '''#pragma once
#include <stdint.h>
#define BOOT_FLAG_ACPI_ROOT (1ULL << 11)
struct BOOT_CONFIG { uint64_t FADT, MCFG, acpi_rsdp, boot_flags; };
''')
            write('cpu/regio.h', '''#pragma once
#include <stdint.h>
extern thread_local uint64_t test_flags;
inline uint64_t get_rflags() { return test_flags; }
void test_cli();
void test_restore_flags(uint64_t);
''')
            write('cpu/msr.h', '#pragma once\n#include <stdint.h>\ninline uint64_t rdmsr(uint32_t) { return 1u << 8; }\n')
            write('cpu/lock.h', '''#pragma once
#include <mutex>
struct spin_t { std::mutex lock; };
#define SPIN_INIT {}
inline void spin_lock(spin_t *spin) { spin->lock.lock(); }
inline void spin_unlock(spin_t *spin) { spin->lock.unlock(); }
''')
            write('mm/hhdm.h', '''#pragma once
#include <stdint.h>
inline void *phys_to_virt(uint64_t p) { return (void *)p; }
inline uint64_t page_virt_to_phys(uint64_t p) { return p; }
''')
            write('task/pcb.h', '''#pragma once
#include <stddef.h>
void *get_current_task();
size_t create_kernel_thread(void *, void *, char *, void *);
''')
            write('task/scheduler.h', '#pragma once\n#include <stdint.h>\nbool scheduler_is_enabled();\nvoid scheduler_sleep_ns(uint64_t);\n')
            write('krlibc.h', '#pragma once\n#include <cstdlib>\n#include <cstring>\n')
            write('proto.hpp', '''#pragma once
#include <stdint.h>
#include <cstdio>
uint64_t nanoTime();
void write_serial_string(const char *);
int write_serial_fmt(const char *, ...);
uint8_t inb(uint16_t);
uint16_t inw(uint16_t);
uint32_t inl(uint16_t);
void outb(uint16_t, uint8_t);
void outw(uint16_t, uint16_t);
void outl(uint16_t, uint32_t);
''')
            write('pci/mcfg.h', '''#pragma once
#include <stdint.h>
struct __attribute__((packed)) MCFG {
    struct { char Signature[4]; uint32_t Length; uint8_t rest[28]; } Header;
    uint64_t Reserved;
};
struct __attribute__((packed)) MCFG_ENTRY {
    uint64_t base_address;
    uint16_t pci_segment_group;
    uint8_t start_bus, end_bus;
    uint32_t reserved;
};
''')
            host = (ACPI / 'host.cpp').read_text()
            for original, replacement in (
                ('__asm__ volatile("cli" ::: "memory");', 'test_cli();'),
                ('__asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");',
                 'test_restore_flags(flags);'),
            ):
                self.assertIn(original, host)
                host = host.replace(original, replacement)
            write('host_under_test.cpp', host)
            flags = ['-O1', '-g', '-fsanitize=address,undefined', '-DUACPI_OVERRIDE_TYPES', '-include', 'stddef.h',
                     '-I', str(work), '-I', str(ACPI), '-I', str(VENDOR / 'include'),
                     '-idirafter', str(ROOT / 'OpenXJ380/include')]
            objects = []
            for source in [*sorted((VENDOR / 'source').glob('*.c')), ACPI / 'global_lock.c']:
                obj = work / (source.stem + '.o')
                subprocess.run(['clang', '-std=c11', *flags, '-c', str(source), '-o', str(obj)], check=True)
                objects.append(str(obj))
            binary = work / 'runtime'
            subprocess.run(['clang++', '-std=c++17', '-pthread', *flags,
                            str(ROOT / 'tests/acpi_runtime_harness.cpp'), str(work / 'host_under_test.cpp'),
                            str(ACPI / 'ec.cpp'), str(ACPI / 'runtime.cpp'), str(ACPI / 'battery.cpp'),
                            *objects, '-o', str(binary)], check=True)
            for scenario in ['normal', 'ecdt', 'query', 'pts-failure', 'ec-timeout', 'old-loader', 'battery']:
                with self.subTest(scenario=scenario):
                    command = [str(binary), str(ROOT / 'tests/fixtures/acpi_power_dsdt.aml'),
                               str(ROOT / 'tests/fixtures/acpi_power_ssdt.aml'), scenario]
                    if scenario == 'battery':
                        command.append(str(ROOT / 'tests/fixtures/acpi_battery_ssdt.aml'))
                    result = subprocess.run(command,
                                            text=True, capture_output=True, timeout=45,
                                            env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1:abort_on_error=1',
                                                 'UBSAN_OPTIONS': 'halt_on_error=1'})
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
