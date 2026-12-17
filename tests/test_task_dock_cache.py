"""Exercise the real dock cache with authorization and in-flight close races."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class TaskDockCacheTests(unittest.TestCase):
    def test_cache(self):
        with tempfile.TemporaryDirectory(prefix="xj380-dock-cache-") as temporary:
            root = Path(temporary)
            platform = r'''
#pragma once
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <mutex>
using TaskDockIcon = uint64_t;
struct SHEET_BUFFER { uint8_t r, g, b, a; };
struct TaskDockIconStats { uint64_t reads, hits, decodes, failures, evictions, longest_decode_ns; };
struct Node { uint64_t size; unsigned type; };
using vfs_node_t = Node *;
constexpr unsigned file_dir = 2, file_block = 4, file_stream = 8, file_fbdev = 32,
                   file_keyboard = 64, file_mouse = 128, file_pipe = 256, file_socket = 512,
                   file_epoll = 1024, file_ptmx = 2048, file_pts = 4096;
constexpr int IME_FILE_READ = 0;
struct spin_t { std::mutex lock; };
#define SPIN_INIT {}
inline thread_local unsigned spin_depth;
inline void spin_lock(spin_t *p) { p->lock.lock(); ++spin_depth; }
inline void spin_unlock(spin_t *p) { --spin_depth; p->lock.unlock(); }
inline void *checked_malloc(size_t n) { assert(!spin_depth); return std::malloc(n); }
inline void checked_free(void *p) { assert(!spin_depth); std::free(p); }
inline int checked_memcmp(const void *a, const void *b, size_t n)
{ assert(!spin_depth); return std::memcmp(a, b, n); }
vfs_node_t vfs_open(const char *);
bool vfs_check_access(vfs_node_t, const char *, int);
size_t vfs_read(vfs_node_t, void *, size_t, size_t);
void vfs_close(vfs_node_t);
uint64_t nanoTime();
TaskDockIcon prepare_task_dock_icon(const char *);
void retain_task_dock_icon(TaskDockIcon);
void release_task_dock_icon(TaskDockIcon);
const SHEET_BUFFER *task_dock_icon_pixels(TaskDockIcon);
bool process_task_dock_icon();
bool decode_task_dock_icon(const uint8_t *, size_t, SHEET_BUFFER *);
#define malloc checked_malloc
#define free checked_free
#define memcmp checked_memcmp
'''
            for name in ("graphics/task_dock.h", "cpu/lock.h", "fs/vfs/vfs.h", "input_method.h", "krlibc.h"):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('#pragma once\n#include "platform.h"\n')
            (root / "platform.h").write_text(platform)
            executable = root / "cache"
            command = [os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                       "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g", "-pthread",
                       "-fno-pie", "-no-pie",
                       "-I", str(root), str(ROOT / "tests/task_dock_cache_harness.cpp"), "-o", str(executable)]
            subprocess.run(command, check=True, cwd=ROOT)
            subprocess.run([str(executable)], check=True, cwd=ROOT,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    unittest.main()
