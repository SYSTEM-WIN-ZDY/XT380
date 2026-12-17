"""Check GUI IRQ scope boundaries without executing privileged instructions."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class GraphicsSyscallScopeTests(unittest.TestCase):
    def test_nested_irq_state_boot_gate_and_early_return(self):
        with tempfile.TemporaryDirectory(prefix="xj380-gui-irq-") as directory:
            work = Path(directory)
            (work / "task").mkdir()
            (work / "krlibc.h").write_text("#pragma once\nbool are_interrupts_enabled();\n")
            (work / "proto.hpp").write_text("#pragma once\nvoid enable_intr();\nvoid disable_intr();\n")
            (work / "task/scheduler.h").write_text("#pragma once\nbool scheduler_is_enabled();\n")
            program = work / "scope.cpp"
            program.write_text(r'''
#include <cassert>
#include "special/graphics_syscall_scope.h"
bool no_interrupt;
static bool irq_enabled, boot_ready = true;
static unsigned depth;
bool are_interrupts_enabled() { return irq_enabled; }
void enable_intr() { irq_enabled = true; }
void disable_intr() { irq_enabled = false; }
bool scheduler_is_enabled() { return boot_ready && !depth; }
static int fail_from_gui()
{
    GraphicsSyscallScope scope;
    assert(irq_enabled);
    // An inner image/render call must not undo the outer body's IRQ state.
    { GraphicsSyscallScope nested; assert(irq_enabled); }
    assert(irq_enabled);
    return -1;
}
int main()
{
    assert(fail_from_gui() == -1 && !irq_enabled);
    irq_enabled = true;
    assert(fail_from_gui() == -1 && irq_enabled);
    irq_enabled = false;
    depth = 2;
    { GraphicsSyscallScope scope; assert(!irq_enabled && depth == 2); }
    assert(!irq_enabled && depth == 2);
    depth = 0; boot_ready = false;
    { GraphicsSyscallScope scope; assert(!irq_enabled); }
    assert(!irq_enabled);
    boot_ready = true; no_interrupt = true;
    { GraphicsSyscallScope scope; assert(!irq_enabled); }
    no_interrupt = false; irq_enabled = true;
    { GraphicsSyscallScope scope; no_interrupt = true; }
    assert(!irq_enabled);
}
''')
            binary = work / "scope"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(work),
                            "-I", str(ROOT), str(program), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_assembly_masks_irq_before_restoring_user_state(self):
        assembly = (ROOT / "OpenXJ380/kernel/intr/handler.S").read_text()
        returned = assembly.split("call c_syscall_handler", 1)[1]
        self.assertLess(returned.index("\n    cli\n"), returned.index("fxrstor64"))
        tail = returned.split("ENTRY(ret_from_syscall)", 1)[1]
        self.assertLess(tail.index("\n    cli\n"), tail.index("CPU_SYSCALL_USER_RSP"))

    def test_application_launches_run_with_irq_enabled(self):
        source = (ROOT / "special/syscall.cpp").read_text()
        start = source.index("    case XAPI_RUN:\n")
        dispatch = source[start:source.index("    case XAPI_QUERY_FILE_ACCESS:", start)]
        with tempfile.TemporaryDirectory(prefix="xj380-launch-irq-") as directory:
            work = Path(directory)
            (work / "task").mkdir()
            (work / "krlibc.h").write_text("#pragma once\nbool are_interrupts_enabled();\n")
            (work / "proto.hpp").write_text("#pragma once\nvoid enable_intr();\nvoid disable_intr();\n")
            (work / "task/scheduler.h").write_text("#pragma once\nbool scheduler_is_enabled();\n")
            program = work / "launch.cpp"
            program.write_text(r'''
#include <cassert>
#include <cstdint>
#include "special/graphics_syscall_scope.h"
bool no_interrupt;
static bool irq;
static int called;
bool are_interrupts_enabled() { return irq; }
void enable_intr() { irq = true; }
void disable_intr() { irq = false; }
bool scheduler_is_enabled() { return true; }
enum { XAPI_RUN, XAPI_RUN_ARGS, XAPI_RUN_ENV, XAPI_ENVIRONMENT, XAPI_SPAWN_INHERITED };
struct X64_REGS { uint64_t rax, rdi, rsi, rdx, r10; };
void do_xapi_Run(char *path) { assert(irq && path == (char *)11); called = 1; }
uint64_t do_xapi_RunArgs(char *path, char **args)
{ assert(irq && path == (char *)11 && args == (char **)22); called = 2; return 32; }
uint64_t do_xapi_RunEnv(char *path, char **args, char **environment, char *cwd)
{
    assert(irq && path == (char *)11 && args == (char **)22 && environment == (char **)23 && cwd == (char *)24);
    called = 4;
    return 34;
}
uint64_t do_xapi_Environment(uint64_t operation, uint64_t name, uint64_t value)
{ assert(irq && operation == 11 && name == 22 && value == 23); called = 5; return 35; }
uint64_t do_xapi_SpawnInherited(char *path, char **args)
{ assert(irq && path == (char *)11 && args == (char **)22); called = 3; return 33; }
static void launch(uint64_t syscall_number, X64_REGS *regs)
{
    switch (syscall_number) {
''' + dispatch + r'''
    }
}
int main()
{
    X64_REGS regs{31, 11, 22, 23, 24};
    launch(XAPI_RUN, &regs);
    assert(called == 1 && regs.rax == 31 && !irq);
    launch(XAPI_RUN_ARGS, &regs);
    assert(called == 2 && regs.rax == 32 && !irq);
    launch(XAPI_SPAWN_INHERITED, &regs);
    assert(called == 3 && regs.rax == 33 && !irq);
    launch(XAPI_RUN_ENV, &regs);
    assert(called == 4 && regs.rax == 34 && !irq);
    launch(XAPI_ENVIRONMENT, &regs);
    assert(called == 5 && regs.rax == 35 && !irq);
}
''')
            binary = work / "launch"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(work),
                            "-I", str(ROOT), str(program), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_power_action_uses_the_preemptible_graphics_scope(self):
        source = (ROOT / "special/syscall.cpp").read_text()
        start = source.index("    case XAPI_POWER_ACTION:\n")
        dispatch = source[start:source.index("    case XAPI_RUN:\n", start)]
        self.assertIn("dispatch_preemptible_graphics(syscall_number, regs)", dispatch)
        self.assertNotIn("OpenXJ380Socket_DispatchSyscall(syscall_number, regs)", dispatch)


if __name__ == "__main__":
    unittest.main()
