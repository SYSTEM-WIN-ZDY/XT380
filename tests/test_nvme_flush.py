# SPDX-License-Identifier: Apache-2.0
"""Exercise production NVMe command/flush code against a deterministic controller."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

class NvmeFlushTests(unittest.TestCase):
    def test_real_command_and_error_dma_lifetimes(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ required")
        with tempfile.TemporaryDirectory(prefix="xj380-nvme-flush-") as name:
            work = Path(name)
            (work / "nvme").mkdir()
            (work / "efi").mkdir()
            (work / "pci").mkdir()
            for header in ("block_source.h", "block_access.h", "wsod_storage.h", "efi/installer_handoff.h"):
                (work / header).write_bytes((ROOT / "OpenXJ380/include" / header).read_bytes())
            (work / "pci/pci.h").write_text("""#pragma once
#include <cstdint>
#define PCI_DEVICE_MAX 256
struct pci_bar_base_address { uint64_t address, size; bool mmio; };
struct pci_device_t {
    uint32_t class_code; uint16_t segment; uint8_t bus, slot, func;
    pci_bar_base_address bars[6];
};
extern pci_device_t *pci_devices[PCI_DEVICE_MAX];
uint32_t get_pci_num();
""")
            (work / "nvme/nvme.h").write_bytes((ROOT / "OpenXJ380/include/nvme/nvme.h").read_bytes())
            (work / "proto.hpp").write_text("""#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#define PAGE_SIZE 4096
#define PTE_PRESENT 1
#define PTE_WRITEABLE 2
void write_serial_fmt(const char *, ...);
void write_serial_string(const char *);
void *get_current_task();
uint64_t alloc_frames(size_t);
void free_frames(uint64_t,size_t);
uint64_t phys_to_virt(uint64_t);
uint64_t driver_phys_to_virt(uint64_t);
uint64_t virt_to_phys(uint64_t);
uint64_t get_current_directory();
uint64_t translate_address(uint64_t,uint64_t);
void page_map_range(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t);
void cpu_relax();
uint64_t nanoTime();
char *LeadingWhitespace(char *, char *);
""")
            (work / "device.h").write_text("""#pragma once
#include <proto.hpp>
using readf=size_t(*)(int,void*,uint64_t,uint64_t);
using writef=readf;
using pollf=int(*)();
using mapf=void*(*)();
struct device_t {
size_t vdiskid, size, sector_size, max_size;
int type,flag;
readf read; writef write;
int(*ioctl)(device_t*,size_t,void*);
pollf poll; mapf map;
void *read_vbuf,*write_vbuf;
char drive_name[32];
};
#define DEVICE_BLOCK 1
int regist_durable_block_device(void *,device_t);
device_t *get_device(size_t);
static inline void empty() {}
""")
            (work / "ioctl.h").write_text("#pragma once\n#define IOBLKSYNC 100\n")
            (work / "mutex.h").write_text("#pragma once\n#include <mutex>\nstruct mutex_t {std::mutex lock;};\nvoid mutex_create(mutex_t*,bool);\nint mutex_lock(mutex_t*);\nint mutex_unlock(mutex_t*);\n")
            executable=work/"probe"
            subprocess.run(["clang++","-std=c++17","-pthread","-Wall","-Wextra","-Wno-unused-parameter",
                            "-O1","-g","-fsanitize=address,undefined",
                            "-fno-omit-frame-pointer","-ffunction-sections","-fdata-sections",
                            "-Wl,--gc-sections","-I"+str(work),
                            str(ROOT/"tests/nvme_flush_harness.cpp"),"-o",str(executable)],check=True)
            environment=dict(os.environ,ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                             UBSAN_OPTIONS="halt_on_error=1")
            subprocess.run([str(executable)],env=environment,check=True,timeout=15)

if __name__=="__main__": unittest.main()
