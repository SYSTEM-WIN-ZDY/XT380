# SPDX-License-Identifier: Apache-2.0
"""Compile production AHCI command paths against a scripted MMIO/device model."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "OpenXJ380/driver/ahci"


def function(source, signature):
    start = source.index(signature)
    body = source.index("{", start)
    depth = 1
    end = body + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


class AhciFlushTests(unittest.TestCase):
    def test_production_nondata_commands_and_fault_paths(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-ahci-flush-") as temporary:
            work = Path(temporary)
            includes = work / "includes"
            (includes / "ahci").mkdir(parents=True)
            (includes / "ahci/ahci.h").write_text(
                '#include "' + str(ROOT / "OpenXJ380/include/ahci/ahci.h") + '"\n')
            (includes / "krlibc.h").write_text('''#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include <initializer_list>
#define PAGE_SIZE 4096
void write_serial_fmt(const char *, ...);
bool try_write_serial_fmt(const char *, ...);
void write_serial_string(const char *);
void io_mfence();
void delay_us_hp(uint64_t);
void delay_ms_hp(uint64_t);
uint64_t nanoTime();
uint64_t page_virt_to_phys(uint64_t);
uint64_t driver_virt_to_phys(uint64_t);
void *phys_to_virt(uint64_t);
''')
            (includes / "vbuffer.h").write_text('''#pragma once
struct list_head { list_head *next, *prev; };
struct vecbuf { struct { void *buffer; unsigned long size; } buf; list_head components; };
''')
            (includes / "proto.hpp").write_text('#pragma once\n#include "krlibc.h"\n')
            source = (DRIVER / "ahci.cpp").read_text()
            names = ["static bool ahci_wait_port_cmd_clear(", "static bool ahci_stop_port_engine(",
                     "int ahci_fail_port(", "void ahci_parsestr(", "void ahci_parse_dev_info(",
                     "int __get_free_slot(", "int hba_prepare_cmd(", "int hba_bind_sbuf(",
                     "void sata_create_fis("]
            helpers = "static constexpr uint64_t AHCI_PORT_STOP_TIMEOUT_NS = 2000000000ULL;\n"
            helpers += "static uint32_t cdb_size[] = {12,16,0,0};\n"
            helpers += "\n".join(function(source, name) for name in names)
            # The real instruction stops this CPU and cannot execute in a host
            # process. Substitute only the terminal privileged instruction so
            # the test can assert that quarantine never returns a DMA buffer.
            helpers = helpers.replace('for (;;) asm volatile("cli; hlt");', 'throw DmaOwnershipHalt{};')
            (includes / "ahci_production_helpers.inc").write_text(helpers)
            harness = (ROOT / "tests/ahci_flush_harness.cpp").read_text()
            harness = harness.replace("AHCI_UTILS_SOURCE", str(DRIVER / "utils.cpp"))
            harness = harness.replace("AHCI_ATA_SOURCE", str(DRIVER / "ata.cpp"))
            harness = harness.replace("AHCI_DEADLINE_SOURCE", str(DRIVER / "deadline.h"))
            (work / "harness.cpp").write_text(harness)
            binary = work / "harness"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-variable", "-g", "-O1",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(includes),
                            str(work / "harness.cpp"), "-o", str(binary)], check=True)
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1")
            subprocess.run([str(binary)], check=True, env=environment, timeout=15)


if __name__ == "__main__":
    unittest.main()
