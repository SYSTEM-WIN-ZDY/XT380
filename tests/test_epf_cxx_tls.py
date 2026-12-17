# SPDX-License-Identifier: Apache-2.0
"""Fault-inject the production TLS destructor runtime without a host libc TLS."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'OpenXJ380/user/rtld'


class EpfCxxTlsTests(unittest.TestCase):
    def test_destructor_pages_oom_limit_reentrancy_and_forced_exit_cleanup(self):
        platform = (SOURCE / 'platform.h').read_text().replace('rtld_syscall(', 'epf_raw_syscall(')
        platform += r'''
static unsigned deny_mapping;
static long live_mappings;
static inline long rtld_syscall(long n, long a, long b, long c, long d, long e, long f)
{
    if (n == 9 && deny_mapping) { --deny_mapping; return -12; }
    long result = epf_raw_syscall(n, a, b, c, d, e, f);
    if (!rtld_failed(result))
    {
        if (n == 9) ++live_mappings;
        if (n == 11) --live_mappings;
    }
    return result;
}
'''
        source = (SOURCE / 'tls.c').read_text().replace('#include "platform.h"',
                                                       '#include "test_platform.h"')
        cases = r'''
#define CHECK(value) do { if (!(value)) { rtld_write(2, "FAILED: " #value "\n"); rtld_exit(1); } } while (0)
static uint64_t expected, callbacks;
static unsigned phase, require_phase, forbidden;
static XjTlsContext context = { .magic = XJ_TLS_CONTEXT_MAGIC, .version = 1,
                                 .module_count = 1, .alignment = 16 };

static void record(void *value)
{
    CHECK(!require_phase || phase == 3);
    CHECK((uint64_t)value == expected);
    --expected;
    ++callbacks;
}

static void late(void *value)
{
    CHECK((unsigned)(uint64_t)value == phase);
    ++phase;
}

static void spawn(void *value)
{
    CHECK((uint64_t)value == 42);
    phase = 1;
    CHECK(!__cxa_thread_atexit_impl(late, (void *)2, 0));
    CHECK(!__cxa_thread_atexit(late, (void *)1, 0));
}

static void must_not_run(void *value)
{
    (void)value;
    ++forbidden;
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void)
{
    uint64_t pointer = xj_tls_allocate(&context);
    CHECK(pointer && !xj_tls_install(pointer) && live_mappings == 1);
    XjTlsControl *tcb = control();
    CHECK(__cxa_thread_atexit_impl(0, 0, 0) == -1 && !tcb->destructors);
    deny_mapping = 1;
    CHECK(__cxa_thread_atexit_impl(record, (void *)1, 0) == -1);
    CHECK(!tcb->destructors && live_mappings == 1);
    for (uint64_t i = 1; i <= DESTRUCTORS_PER_PAGE; ++i)
        CHECK(!__cxa_thread_atexit_impl(record, (void *)i, 0));
    deny_mapping = 1;
    CHECK(__cxa_thread_atexit_impl(record, (void *)999, 0) == -1);
    expected = DESTRUCTORS_PER_PAGE;
    xj_tls_run_destructors();
    CHECK(!expected && callbacks == DESTRUCTORS_PER_PAGE && live_mappings == 1);
    xj_tls_run_destructors();
    CHECK(callbacks == DESTRUCTORS_PER_PAGE && !tcb->destructors);

    // The first callback is alone on the second page. Its registrations reuse
    // that page, and must run before every callback on the older full page.
    for (uint64_t i = 1; i <= DESTRUCTORS_PER_PAGE; ++i)
        CHECK(!__cxa_thread_atexit(record, (void *)i, 0));
    CHECK(!__cxa_thread_atexit_impl(spawn, (void *)42, 0));
    require_phase = 1;
    expected = DESTRUCTORS_PER_PAGE;
    xj_tls_run_destructors();
    CHECK(!expected && phase == 3 && !tcb->destructors && live_mappings == 1);
    require_phase = 0;

    callbacks = 0;
    expected = MAX_DESTRUCTOR_PAGES * DESTRUCTORS_PER_PAGE;
    for (uint64_t i = 1; i <= expected; ++i)
        CHECK(!__cxa_thread_atexit_impl(record, (void *)i, 0));
    CHECK(__cxa_thread_atexit_impl(record, (void *)999, 0) == -1);
    xj_tls_run_destructors();
    CHECK(!expected && callbacks == MAX_DESTRUCTOR_PAGES * DESTRUCTORS_PER_PAGE && live_mappings == 1);

    uint64_t other = xj_tls_allocate(&context);
    CHECK(other && !xj_tls_install(other));
    CHECK(!__cxa_thread_atexit_impl(must_not_run, 0, 0));
    CHECK(!xj_tls_install(pointer));
    xj_tls_release(other);
    CHECK(!forbidden && live_mappings == 1 && control() == tcb);
    xj_tls_release(pointer);
    CHECK(!xj_tls_install(0) && !live_mappings);
    rtld_write(1, "EPF TLS destructor runtime: LIFO, reentrancy, OOM, limit and discard passed\n");
    rtld_exit(0);
}
'''
        with tempfile.TemporaryDirectory(prefix='epf-cxx-runtime-') as directory:
            work = Path(directory)
            (work / 'test_platform.h').write_text(platform)
            (work / 'test.c').write_text(source + cases)
            subprocess.run(['clang', '-O2', '-std=c11', '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
                            '-fno-pie', '-fno-asynchronous-unwind-tables', '-mno-red-zone', '-Wall', '-Wextra',
                            '-Werror', '-nostdlib', '-static', '-I', str(ROOT / 'OpenXJ380/include'),
                            '-I', str(SOURCE), str(work / 'test.c'), str(SOURCE / 'thread.S'),
                            '-o', str(work / 'test')], check=True)
            subprocess.run([str(work / 'test')], check=True, timeout=15)
