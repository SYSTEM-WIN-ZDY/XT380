"""Exercise the real audio syscall/mixer with a deterministic DMA clock."""
import os
import pathlib
import re
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


class AudioTests(unittest.TestCase):
    def test_core(self):
        with tempfile.TemporaryDirectory(prefix="xj380-audio-") as directory:
            root = pathlib.Path(directory)

            def stub(name, content):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)

            for name in ("audio.h", "xaudio.h"):
                stub(name, (ROOT / "include" / name).read_text())
            stub("platform.h", r'''
#pragma once
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <mutex>
struct page_directory_t {};
struct Process { page_directory_t *pagedir; };
using pcb_t = Process *;
struct thread_control_block { pcb_t parent_group; uint64_t tid = 77, cpu_id = 2; };
using Task = thread_control_block;
using tcb_t = Task *;
struct PROCESSOR_INFO { uint64_t processor_id = 2; };
struct spin_t { std::mutex mutex; };
#define SPIN_INIT {}
extern thread_local unsigned spin_depth;
inline void spin_lock(spin_t *p) { p->mutex.lock(); ++spin_depth; }
inline void spin_unlock(spin_t *p) { --spin_depth; p->mutex.unlock(); }
inline void write_serial_string(const char *) {}
void write_serial_fmt(const char *, ...);
tcb_t get_current_task();
PROCESSOR_INFO *get_current_cpu();
uint64_t nanoTime();
void scheduler_sleep_ns(uint64_t);
bool signals_pending_quick(tcb_t);
inline uint64_t create_kernel_thread(void *, void *, char *, void *) { return 1; }
extern bool bad_copy;
extern void (*copy_hook)();
inline bool user_copy(void *d, const void *s, size_t n)
{
    assert(!spin_depth);
    if (bad_copy || (n && (!d || !s))) return false;
    if (copy_hook) { auto hook = copy_hook; copy_hook = nullptr; hook(); }
    std::memcpy(d, s, n);
    return true;
}
inline bool copy_from_user_pagedir(page_directory_t *, void *d, const void *s, size_t n) { return user_copy(d,s,n); }
inline bool copy_to_user_pagedir(page_directory_t *, void *d, const void *s, size_t n) { return user_copy(d,s,n); }
inline page_directory_t *xapi_current_pagedir() { return get_current_task()->parent_group->pagedir; }
''')
            for name in ("task/pcb.h", "syscall/xapi_user.h", "syscall/signal.h"):
                stub(name, '#pragma once\n#include <platform.h>\n')
            stub("user/user.h", """#pragma once
#include <platform.h>
enum { XUT_Root, XUT_System, XUT_Admin, XUT_Visitor, XUT_Custom };
struct UserInfo { unsigned user_type; struct { bool ChangeSettings; } user_prms; };
extern UserInfo test_user;
inline UserInfo *task_effective_user() { return &test_user; }
""")
            stub("hda/hda.h", '''#pragma once
#include <platform.h>
#define HDA_AUDIO_PERIODS 8U
bool hda_audio_available();
int hda_audio_start();
void hda_audio_stop();
int hda_audio_progress(uint64_t *);
int hda_audio_refill(uint64_t, const int16_t *);
void hda_audio_abort();
inline void hda_audio_set_worker(tcb_t) {}
inline uint64_t hda_audio_interrupt_count() { return 0; }
''')
            stub("audio_backend.h", (ROOT / "include/audio_backend.h").read_text() + r'''
#include <hda/hda.h>
inline const AudioBackend *audio_backend()
{
    static const AudioBackend b = {"Test HDA", 48000, hda_audio_start, hda_audio_stop,
        hda_audio_progress, hda_audio_refill, hda_audio_abort, hda_audio_set_worker,
        hda_audio_interrupt_count};
    return &b;
}
''')
            executable = root / "audio-test"
            subprocess.run(["g++", "-std=c++17", "-pthread", "-g", "-fsanitize=address,undefined",
                            "-I", str(root), str(ROOT / "tests/audio_harness.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_syscall_number_is_available(self):
        definitions = []
        for tree in (ROOT / "include", ROOT / "user/xapi/include"):
            for header in tree.rglob("*.h"):
                for name, value in re.findall(r"^#define\s+(XAPI_\w+)\s+(7495)\b", header.read_text(errors="replace"), re.M):
                    definitions.append(name)
        self.assertEqual(set(definitions), {"XAPI_AUDIO"})

    def test_public_c_abi_and_mirrors(self):
        self.assertEqual((ROOT / "include/audio_backend.h").read_bytes(),
                         (ROOT / "OpenXJ380/include/audio_backend.h").read_bytes())
        self.assertEqual((ROOT / "include/xaudio.h").read_bytes(),
                         (ROOT / "user/xapi/include/xaudio.h").read_bytes())
        with tempfile.TemporaryDirectory(prefix="xj380-audio-abi-") as directory:
            source = pathlib.Path(directory) / "abi.c"
            source.write_text('#include "xaudio.h"\n_Static_assert(sizeof(XAudioDesc) == 56, "desc");\n'
                              '_Static_assert(sizeof(XAudioStatus) == 128, "status");\n')
            subprocess.run(["cc", "-std=c11", "-fsyntax-only", "-I", str(ROOT / "include"), str(source)], check=True)


if __name__ == "__main__":
    unittest.main()
