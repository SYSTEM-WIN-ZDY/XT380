# SPDX-License-Identifier: Apache-2.0
"""Validate the Linux stat record with the production formatter call site."""
from pathlib import Path
import subprocess
import tempfile
import unittest


SOURCE = Path(__file__).resolve().parents[1] / "OpenXJ380/driver/fs/vfs/procfs.cpp"

FIXTURE = r"""
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

constexpr int PAGE_SIZE = 4096, ZOMBIE = 7, TASK_KERNEL_LEVEL = 1;
struct Process
{
    char name[32] = "worker (child)";
    struct { uint64_t vm_total = 1UL << 40, vm_used = 4096; } vma_manager;
    uint64_t brk_start = 1UL << 35, brk_current = 0;
    bool linux_abi = true;
    int status = 0, task_level = 2, exit_code = 0;
};
using pcb_t = Process *;
struct ProcfsPidFields { int pid, parent, group, session; };
struct ProcfsStatThreads
{
    uint64_t pending, blocked, ignored, caught, start_stack;
    uint32_t processor;
    size_t count;
};
static ProcfsPidFields procfs_pid_fields(pcb_t) { return {17, 1, 3, 3}; }
static ProcfsStatThreads procfs_stat_threads(pcb_t) { return {1UL << 48, 0, 0, 0, 1UL << 46, 3, 2}; }
static void proc_task_vma_bounds(pcb_t, uint64_t *, uint64_t *, uint64_t *, uint64_t *) {}
static void permissions_set_file_error(int) { std::abort(); }
static char proc_task_state(pcb_t) { return 'R'; }
"""

DRIVER = r"""
int main()
{
    Process process;
    size_t len = 0;
    char *stat = proc_gen_stat_file(&process, &len);
    std::fwrite(stat, 1, len, stdout);
    std::free(stat);
}
"""


class ProcStatWidthTests(unittest.TestCase):
    def test_proc_stat_is_a_52_field_linux_record(self):
        source = SOURCE.read_text()
        formatter = source[source.index("char *proc_gen_stat_file("):source.index("char *proc_gen_mounts(")]
        with tempfile.TemporaryDirectory(prefix="xj380-proc-stat-") as directory:
            path = Path(directory)
            harness = path / "proc_stat.cpp"
            harness.write_text(FIXTURE + formatter + DRIVER)
            executable = path / "proc_stat"
            # The kernel formatter has no compiler format attribute. In the
            # fixture libc's printf checks reject variadic argument mismatches.
            subprocess.run(["clang++", "-std=gnu++17", "-Werror=format", str(harness), "-o", str(executable)],
                           check=True, timeout=30)
            output = subprocess.check_output([executable], text=True, timeout=10)

        prefix = "17 (worker (child)) R "
        self.assertTrue(output.startswith(prefix) and output.endswith("\n"))
        fields = dict(enumerate(map(int, output[len(prefix):].split()), start=4))
        self.assertEqual(len(fields), 49)
        self.assertEqual([fields[i] for i in range(10, 18)], [0] * 8)
        self.assertEqual([fields[i] for i in (18, 20, 22, 23, 24, 28, 31, 39, 47)],
                         [6, 2, 0, 1 << 40, 1, 1 << 46, 1 << 48, 3, 1 << 35])


if __name__ == "__main__":
    unittest.main()
