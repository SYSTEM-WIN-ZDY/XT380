# SPDX-License-Identifier: Apache-2.0
"""Actual native user boundary + jobs + registry; controlled CPU/driver/factory adapters."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from test_block_access import host_core, function

ROOT = Path(__file__).resolve().parents[1]


class InstallerNativeServiceTests(unittest.TestCase):
    def test_user_abi_dispatch_lifetimes_and_permissions(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-native-service-") as temporary:
            work = Path(temporary)
            for name in ("installer/jobs.h", "installer/factory.h", "installer/package.h", "installer/progress.h", "installer/payloads.h", "installer/disk_layout.h", "block_access.h",
                         "efi/installer_handoff.h", "installer_protocol.h", "user/permission_types.h",
                         "fs/vfs/devfs.h", "installer/native_protocol.h", "installer/service.h", "rng.h"):
                target = work / name
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / "OpenXJ380/include" / name, target)
            (work / "fs/vfs/vfs.h").write_text('''#pragma once
#include <stdint.h>
#include <stddef.h>
struct vfs_node { uint32_t refcount; uint32_t device; uint64_t generation; uint64_t size; bool retiring; };
using vfs_node_t = vfs_node *;
void vfs_child_lock();
void vfs_child_unlock();
bool vfs_node_retiring_locked(vfs_node_t);
int vfs_close(vfs_node_t);
''')
            (work / "krlibc.h").write_text('#pragma once\n#include <stddef.h>\n#include <stdint.h>\n#include <cstring>\n')
            (work / "device.h").write_text('#pragma once\n#include <fs/vfs/vfs.h>\nenum { DEVICE_BLOCK = 1 }; struct device_t { int flag, type; uint64_t size, sector_size; char drive_name[50]; }; device_t *get_device(size_t);\n')
            (work / "llist.h").write_text('#pragma once\nstruct llist_header { void *next, *prev; };\n')
            (work / "task").mkdir()
            (work / "task/pcb.h").write_text('''#pragma once
#include <stdint.h>
#include <stddef.h>
#define TASK_KERNEL_LEVEL 0
#define TASK_IDLE_LEVEL 1
#define TASK_APPLICATION_LEVEL 2
enum TaskStatus { RUNNING, WAIT, DEATH, OUT };
struct page_directory; using page_directory_t = page_directory;
struct process_control_block { uint64_t pid; page_directory_t *pagedir = nullptr; };
using pcb_t = process_control_block *;
struct thread_control_block { uint64_t tid; TaskStatus status; int task_level; pcb_t parent_group; bool admin; };
using tcb_t = thread_control_block *;
tcb_t get_current_task();
bool scheduler_task_referenced(tcb_t);
extern pcb_t kernel_group;
''')
            (work / "task/scheduler.h").write_text('#pragma once\n#include <task/pcb.h>\n')
            (work / "user/permissions.h").write_text('''#pragma once
#include <user/permission_types.h>
bool permissions_have(uint8_t);
''')
            (work / "cpu").mkdir()
            (work / "cpu/lock.h").write_text('''#pragma once
#include <mutex>
struct spin_t { std::mutex value; };
#define SPIN_INIT {}
extern thread_local unsigned host_lock_depth;
static inline void spin_lock(spin_t *lock) { lock->value.lock(); ++host_lock_depth; }
static inline void spin_unlock(spin_t *lock) { --host_lock_depth; lock->value.unlock(); }
''')
            registry = (ROOT / "OpenXJ380/driver/block_access.cpp").read_text()
            (work / "block_access_host.inc").write_text(host_core(registry))
            (work / "jobs_production.inc").write_text(
                '#include "' + str(ROOT / "OpenXJ380/kernel/installer/jobs.cpp") + '"\n')

            (work / "mm").mkdir()
            (work / "mm/uaccess.h").write_text('''#pragma once
#include <cstdint>
#include <cstddef>
#define PTE_PRESENT 1ULL
#define PTE_WRITEABLE 2ULL
#define PTE_USER 4ULL
#define PTE_HUGE 128ULL
#define PTE_ADDR_MASK 0x000ffffffffff000ULL
struct page_table_entry { uint64_t value; };
struct page_table { page_table_entry entries[512]; };
using page_table_t = page_table;
struct page_directory { page_table_t *table; };
using page_directory_t = page_directory;
void *phys_to_virt(uint64_t);
bool fault_in_user_page(page_directory_t *, uint64_t);
bool copy_from_user_pagedir(page_directory_t *,void *,const void *,size_t);
bool copy_to_user_pagedir(page_directory_t *,void *,const void *,size_t);
''')
            (work / "rtc.h").write_text('#pragma once\n#include <stdint.h>\nuint64_t realtime_ns();\n')
            (work / "proto.hpp").write_text('#pragma once\nint write_serial_fmt(const char *, ...);\n')
            shutil.copyfile(ROOT / "include/task/kernel_worker.h", work / "task/kernel_worker.h")
            base = (ROOT / "tests/installer_jobs_harness.cpp").read_text()
            marker = '    std::puts("actual installer job scenario passed");\n}'
            assert marker in base
            (work / "base_jobs.inc").write_text(base.replace(marker,marker[:-1]+'    return 0;\n}',1))
            flags = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-pthread", "-I", str(work)]
            binary = work / "service"
            result = subprocess.run([*flags, str(ROOT / "OpenXJ380/kernel/installer/service.cpp"),
                                     str(ROOT / "tests/installer_native_service_harness.cpp"), "-o", str(binary)],
                                    capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            environment = dict(os.environ,ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            cases = ("normal","normal-tid-zero","deferred-worker","unknown-op","sizes","bad-version",
                     "reserved","read-copy-fault","write-copy-fault","kernel-pointer","upper-user",
                     "upper-write","leaf-write","not-installer","not-ready","fat-profile","no-admin",
                     "enum-copy-fault","enum-cleanup-quarantine","enum-repeat","release-reserved","release-owner",
                     "release-sibling","job-owner","job-sibling",
                     "submit-reserved","submit-options", "submit-fat32",
                     "submit-epoch","rng-unavailable","rng-failure","rng-repeat","rng-collapsed","submit-copy-fault",
                     "worker-create-failure","mutated-user-request","query-copy-fault","cleanup-epoch",
                     "revoked-cleanup","cancel-before-worker","factory-quarantine")
            for case in cases:
                with self.subTest(case=case):
                    result = subprocess.run([str(binary),case],capture_output=True,text=True,
                                            env=environment,timeout=30)
                    self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            print(f"{len(cases)} actual native service cases passed",flush=True)

    def test_checked_hardware_rng_failure_wipes_full_output(self):
        source=(ROOT / "OpenXJ380/kernel/rng.cpp").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-native-rng-") as temporary:
            work=Path(temporary)
            (work/"checked.inc").write_text(function(source,"static void secure_zero(")+"\n"+
                                            function(source,"bool get_hardware_random_bytes("))
            (work/"probe.cpp").write_text('''#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
static bool seed_ok, rand_ok;
static unsigned calls;
static bool cpu_random(void *out, size_t bytes, bool seed)
{ ++calls; memset(out, seed ? 0xaa : 0xbb, bytes); return seed ? seed_ok : rand_ok; }
#include "checked.inc"
int main(){
 unsigned char b[17];memset(b,0xcc,17);calls=0;seed_ok=rand_ok=false;
 assert(!get_hardware_random_bytes(b,17)&&calls==2);for(auto v:b)assert(v==0);
 rand_ok=true;calls=0;assert(get_hardware_random_bytes(b,17)&&calls==2);
 for(auto v:b)assert(v==0xbb);
 seed_ok=true;calls=0;assert(get_hardware_random_bytes(b,17)&&calls==1);
 for(auto v:b)assert(v==0xaa);
 assert(!get_hardware_random_bytes(nullptr,17));assert(!get_hardware_random_bytes(b,0));
 puts("checked CPU entropy failure/partial wipe and fallback passed");}
''')
            binary=work/"rng"
            subprocess.run(["clang++","-std=c++17","-Wall","-Wextra","-Werror","-O1","-g",
                            "-fsanitize=address,undefined","-I",str(work),str(work/"probe.cpp"),"-o",str(binary)],check=True)
            subprocess.run([str(binary)],check=True,env=dict(os.environ,ASAN_OPTIONS="detect_leaks=0",
                                                             UBSAN_OPTIONS="halt_on_error=1"))


if __name__ == "__main__":
    unittest.main()
