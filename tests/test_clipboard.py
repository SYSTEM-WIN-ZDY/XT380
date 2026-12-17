"""Run the product clipboard with fault-injecting host memory/user adapters."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ClipboardTests(unittest.TestCase):
    def test_service_and_abi(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-clipboard-") as directory:
            tmp = Path(directory)

            def stub(name, content):
                path = tmp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)

            for name in ("xclipboard.h", "clipboard.h", "ime_utf8.h"):
                stub(name, (ROOT / "include" / name).read_text())
            self.assertEqual((ROOT / "include/xclipboard.h").read_bytes(),
                             (ROOT / "user/xapi/include/xclipboard.h").read_bytes())
            stub("platform.h", r'''
#pragma once
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
struct UserInfo { unsigned uid; };
struct page_directory_t {};
struct Process { page_directory_t *pagedir; };
using pcb_t = Process *;
struct Task { pcb_t parent_group; UserInfo *user_info; };
using tcb_t = Task *;
extern thread_local unsigned spin_depth;
extern UserInfo *current_user;
tcb_t get_current_task();
uint64_t nanoTime();
void *test_allocate(size_t);
void test_free(void *);
bool test_copy(void *, const void *, size_t);
''')
            stub("task/pcb.h", '#pragma once\n#include <platform.h>\n')
            stub("cpu/lock.h", r'''
#pragma once
#include <platform.h>
struct spin_t { std::mutex mutex; };
#define SPIN_INIT {}
inline void spin_lock(spin_t *s) { assert(!spin_depth); s->mutex.lock(); ++spin_depth; }
inline void spin_unlock(spin_t *s) { assert(spin_depth == 1); --spin_depth; s->mutex.unlock(); }
''')
            stub("krlibc.h", '#pragma once\n#include <platform.h>\n#define malloc test_allocate\n#define free test_free\n')
            stub("proto.hpp", '#pragma once\n#include <krlibc.h>\n')
            stub("syscall/xapi_user.h", r'''
#pragma once
#include <platform.h>
inline page_directory_t *xapi_current_pagedir() { return get_current_task()->parent_group->pagedir; }
inline bool copy_from_user_pagedir(page_directory_t *, void *d, const void *s, size_t n) { return test_copy(d,s,n); }
inline bool copy_to_user_pagedir(page_directory_t *, void *d, const void *s, size_t n) { return test_copy(d,s,n); }
''')
            stub("user/user.h", r'''
#pragma once
#include <platform.h>
inline bool user_session_is_ready() { return true; }
inline UserInfo *task_effective_user() { return get_current_task()->user_info; }
inline unsigned user_uid(UserInfo *u) { return u->uid; }
''')
            binary = tmp / "clipboard-test"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-pthread", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-fno-pie", "-no-pie", "-I", str(tmp),
                            str(ROOT / "tests/clipboard_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=60,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
