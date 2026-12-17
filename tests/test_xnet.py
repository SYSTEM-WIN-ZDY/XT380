# SPDX-License-Identifier: Apache-2.0
"""Run the real native syscall service and SDK with deterministic stack/time."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class XNetTests(unittest.TestCase):
    def test_native_service_and_sdk(self):
        with tempfile.TemporaryDirectory(prefix="xj380-xnet-") as directory:
            work = Path(directory)

            def write(name, text):
                path = work / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text)

            for base in ("", "include/"):
                for name in ("xnet.h", "xnet_dns.h", "xnet_manager.h", "xnet_abi.h", "xnet_wifi.h"):
                    write(base + name, (ROOT / "include" / name).read_text())
            write("net/xnet_provider.h", (ROOT / "include/net/xnet_provider.h").read_text())
            write("net/xnet_wifi_provider.h", (ROOT / "OpenXJ380/include/net/xnet_wifi_provider.h").read_text())
            for base in ("", "include/"):
                write(base + "net/xnet_address.h", (ROOT / "include/net/xnet_address.h").read_text())
            write("xnet_sdk.cpp", (ROOT / "user/xapi/xnet.cpp").read_text())
            write("include/libsys.h", '''#pragma once
#include <stdint.h>
extern "C" uint64_t enter_syscall(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
''')
            write("include/errno.h", '#pragma once\n#include <cerrno>\n')
            write("include/time.h", '#pragma once\n#include <ctime>\n')
            write("platform.h", r'''
#pragma once
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
struct page_directory_t {};
struct Process { page_directory_t *pagedir; };
using pcb_t = Process *;
enum { RUNNING, DEATH, OUT };
struct Task { pcb_t parent_group; unsigned status = RUNNING; };
using tcb_t = Task *;
struct spin_t { std::mutex mutex; };
#define SPIN_INIT {}
#define PAGE_SIZE 4096ULL
#define PAGE_MASK (~4095ULL)
#define PTE_WRITEABLE 2ULL
#define XPERM_CS 16U
extern thread_local unsigned spin_depth;
extern bool allow_settings, pending_signal, fail_copy, writable, referenced;
extern void (*copy_hook)();
tcb_t get_current_task();
uint64_t nanoTime();
uint64_t bootNanoTime();
void scheduler_sleep_ns(uint64_t);
inline bool scheduler_is_enabled() { return true; }
inline void spin_lock(spin_t *lock) { lock->mutex.lock(); ++spin_depth; }
inline void spin_unlock(spin_t *lock) { --spin_depth; lock->mutex.unlock(); }
inline uint64_t create_kernel_thread(void *, void *, char *, void *) { assert(!spin_depth); return 1; }
inline bool permissions_have(unsigned) { return allow_settings; }
inline bool signals_pending_quick(tcb_t) { return pending_signal; }
inline bool scheduler_task_referenced(tcb_t) { return referenced; }
inline bool user_copy(void *d, const void *s, size_t bytes)
{
    assert(!spin_depth);
    if (fail_copy || (bytes && (!d || !s))) return false;
    if (copy_hook) { auto hook = copy_hook; copy_hook = nullptr; hook(); }
    if (bytes) std::memcpy(d, s, bytes);
    return true;
}
inline bool user_range_mapped(page_directory_t *, const void *p, size_t n)
{ assert(!spin_depth); return !n || (p && !fail_copy && uintptr_t(p) + n >= uintptr_t(p)); }
inline bool page_table_get_flags(page_directory_t *, uint64_t, uint64_t *flags)
{ *flags = writable ? PTE_WRITEABLE : 0; return true; }
inline bool copy_from_user_pagedir(page_directory_t *, void *d, const void *s, size_t n) { return user_copy(d,s,n); }
inline bool copy_to_user_pagedir(page_directory_t *, void *d, const void *s, size_t n) { return user_copy(d,s,n); }
''')
            for name in ("task/pcb.h", "task/scheduler.h", "syscall/xapi_user.h", "syscall/signal.h",
                         "user/permissions.h"):
                write(name, '#pragma once\n#include <platform.h>\n')
            write("user/permissions.h", '''#pragma once
#include <platform.h>
inline int permissions_file_error() { return 0; }
inline void permissions_clear_file_error() {}
''')
            write("fs/vfs/vfs.h", '''#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
using errno_t = int;
struct vfs_node { vfs_node *linkto = nullptr; uint16_t type = 0; uint64_t size = 0; };
using vfs_node_t = vfs_node *;
enum { file_none = 1, file_dir = 2, file_symlink = 16 };
struct vfs_filesystem { char name[10]; };
inline vfs_node_t vfs_open_no_follow(const char *) { return nullptr; }
inline vfs_filesystem *get_filesystem_node(vfs_node_t) { return nullptr; }
inline bool vfs_is_readonly(vfs_node_t) { return false; }
inline errno_t vfs_close(vfs_node_t) { return 0; }
inline char *vfs_get_fullpath(vfs_node_t) { return nullptr; }
inline errno_t vfs_mkdir_mode(const char *, uint16_t, uint32_t, uint32_t) { return -ENOSYS; }
inline errno_t vfs_mkfile_mode(const char *, uint16_t, uint32_t, uint32_t) { return -ENOSYS; }
inline errno_t vfs_resize(vfs_node_t, uint64_t) { return -ENOSYS; }
inline size_t vfs_read(vfs_node_t, void *, size_t, size_t) { return 0; }
inline size_t vfs_write(vfs_node_t, void *, size_t, size_t) { return 0; }
inline errno_t vfs_rename(vfs_node_t, const char *) { return -ENOSYS; }
inline errno_t vfs_delete_owned(vfs_node_t) { return -ENOSYS; }
''')
            write("fs/ext4/ext4.h", '''#pragma once
#include <fs/vfs/vfs.h>
inline bool ext4fs_owns_node(vfs_node_t) { return false; }
inline int ext4fs_sync(vfs_node_t) { return -ENOSYS; }
''')
            write("task/futex.h", '#pragma once\n#include <stdint.h>\n'
                  'int futex_wait_kernel(uint32_t *, uint32_t, uint64_t);\n'
                  'void futex_notify_kernel(uint32_t *);\n'
                  'void futex_notify_kernel_reschedule(uint32_t *);\n')
            write("dlinker.h", '#pragma once\n#define EXPORT_SYMBOL(name)\nint write_serial_fmt(const char *, ...);\n')
            executable = work / "xnet-test"
            subprocess.run(["g++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie", "-pthread",
                            "-I", str(work), str(ROOT / "tests/xnet_harness.cpp"), str(work / "xnet_sdk.cpp"),
                            "-Wl,--wrap=calloc", "-o", str(executable)], check=True, timeout=90)
            subprocess.run([str(executable)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_late_dns_callback(self):
        source = (ROOT / "OpenXJ380/kmod/netserver/xnet_native.inc").read_text()

        def function(marker):
            start = source.index(marker)
            opening = source.index("{", start)
            depth, end = 1, opening + 1
            while depth:
                depth += (source[end] == "{") - (source[end] == "}")
                end += 1
            return source[start:end]

        start = source.index("struct NativeDns")
        end = source.index("};", start) + 2
        functions = ("static int native_endpoint_ip(", "static XNetEndpoint native_endpoint(", "static void native_dns_release(",
                     "static void native_dns_found(", "static int native_dns_start(", "static int native_dns_poll(")
        with tempfile.TemporaryDirectory(prefix="xj380-xnet-dns-") as directory:
            work = Path(directory)
            (work / "xnet.h").write_text((ROOT / "include/xnet.h").read_text())
            (work / "net").mkdir()
            (work / "net/xnet_address.h").write_text((ROOT / "include/net/xnet_address.h").read_text())
            (work / "errno.h").write_text('#pragma once\n#include_next <errno.h>\n')
            (work / "arch").mkdir()
            (work / "arch/cc.h").write_text('#pragma once\n#define lwip_htons(x) __builtin_bswap16(x)\n'
                                               '#define lwip_htonl(x) __builtin_bswap32(x)\n')
            (work / "lwipopts.h").write_text('#pragma once\n#define NO_SYS 1\n#define LWIP_SOCKET 0\n'
                '#define LWIP_NETCONN 0\n#define LWIP_IPV4 1\n#define LWIP_IPV6 1\n#define LWIP_IPV6_SCOPES 1\n'
                '#define LWIP_DNS 1\n')
            (work / "xnet_dns_production.inc").write_text(source[start:end] + "\n" +
                "\n".join(function(marker) for marker in functions))
            executable = work / "dns-test"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(work),
                            "-idirafter", str(ROOT / "OpenXJ380/kmod/netserver/lwip/include"),
                            str(ROOT / "tests/xnet_dns_harness.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_tcp_receive_batch(self):
        from test_elf_loader import function
        source = (ROOT / "OpenXJ380/kmod/netserver/netserver.cpp").read_text()
        vfs = (ROOT / "OpenXJ380/driver/fs/vfs/socketfs.cpp").read_text()
        syscalls = (ROOT / "OpenXJ380/kernel/syscall/sys.cpp").read_text()
        header = (ROOT / "OpenXJ380/include/net/socket.h").read_text()
        receive = [(source, "static ssize_t xj380_socket_read_impl("),
                   (source, "static ssize_t xj380_socket_recvfrom_impl("),
                   (source, "static int xj380_provider_close("),
                   (source, "static ssize_t xj380_provider_recvfrom("),
                   (source, "static ssize_t xj380_provider_read("),
                   (source, "static int xj380_provider_poll("),
                   (vfs, "static uint64_t socketfs_message_flags("),
                   (vfs, "ssize_t socket_recvfrom("), (vfs, "ssize_t socket_sendto("),
                   (syscalls, "sys_(recvmsg,")]
        with tempfile.TemporaryDirectory(prefix="xj380-xnet-rx-") as directory:
            work = Path(directory)
            peek = next(line for line in header.splitlines() if line.startswith("#define MSG_PEEK "))
            (work / "tcp_receive_production.inc").write_text(
                "#undef MSG_PEEK\n" + peek + "\n" + "\n".join(function(text, marker) for text, marker in receive))
            executable = work / "receive-test"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(work),
                            str(ROOT / "tests/xnet_tcp_receive_harness.cpp"), "-o", str(executable)],
                           check=True, timeout=30)
            subprocess.run([str(executable)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_abi_and_mirrors(self):
        for name in ("xnet.h", "xnet_dns.h", "xnet_manager.h", "xnet_abi.h", "xnet_wifi.h", "net/xnet_address.h"):
            expected = (ROOT / "include" / name).read_bytes()
            for base in ("user/xapi/include", "OpenXJ380/include", "OpenXJ380/user/xapi/include"):
                self.assertEqual(expected, (ROOT / base / name).read_bytes())
        self.assertEqual((ROOT / "user/xapi/xnet.cpp").read_bytes(),
                         (ROOT / "OpenXJ380/user/xapi/xnet.cpp").read_bytes())
        self.assertEqual((ROOT / "include/net/xnet_provider.h").read_bytes(),
                         (ROOT / "OpenXJ380/include/net/xnet_provider.h").read_bytes())
        for base in ("include", "user/xapi/include", "OpenXJ380/include", "OpenXJ380/user/xapi/include"):
            with tempfile.TemporaryDirectory(prefix="xj380-xnet-abi-") as directory:
                source = Path(directory) / "abi.c"
                source.write_text('''#include "xnet.h"
#include "xnet_dns.h"
#include "xnet_manager.h"
#include "xnet_abi.h"
#include "xnet_wifi.h"
_Static_assert(sizeof(XNetAddress) == 24, "address");
_Static_assert(sizeof(XNetEndpoint) == 32, "endpoint");
_Static_assert(sizeof(XNetIoOptions) == 24, "io");
_Static_assert(sizeof(XNetOpenDesc) == 40, "open");
_Static_assert(sizeof(XNetWaitItem) == 32, "wait");
_Static_assert(sizeof(XNetCall) == 88, "call");
_Static_assert(sizeof(XNetSavedConfig) == 184, "saved config");
_Static_assert(sizeof(XNetConfigStatus) == 56, "config status");
_Static_assert(sizeof(XNetWifiStatus) == 2984, "Wi-Fi status");
_Static_assert(sizeof(XNetWifiConnectDesc) == 88, "Wi-Fi connection request");
''')
                subprocess.run(["cc", "-std=c11", "-ffreestanding", "-nostdinc", "-fsyntax-only",
                                "-I", str(ROOT / base), str(source)], check=True)

    def test_syscall_number(self):
        names = set()
        for base in ("include", "user/xapi/include", "OpenXJ380/include", "OpenXJ380/user/xapi/include"):
            for path in (ROOT / base).rglob("*.h"):
                names.update(re.findall(r"^#define\s+(XAPI_\w+)\s+7503\b", path.read_text(errors="replace"), re.M))
        self.assertEqual(names, {"XAPI_NET"})


if __name__ == "__main__":
    unittest.main()
