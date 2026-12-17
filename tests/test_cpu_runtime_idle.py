"""Check the actual runtime idle gate and emitted IRQ-safe halt sequence."""

import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "OpenXJ380/include/cpu/idle.h"


class CpuRuntimeIdleTests(unittest.TestCase):
    def test_gate_preserves_forbidden_irq_state(self):
        production = HEADER.read_text()
        pause = '__asm__ volatile("pause" ::: "memory");'
        halt = '__asm__ volatile("cli; sti; hlt" ::: "memory");'
        self.assertEqual(production.count(pause), 1)
        self.assertEqual(production.count(halt), 1)
        adapted = production.replace(pause, 'record("pause");').replace(halt, 'record("cli; sti; hlt");')
        with tempfile.TemporaryDirectory(prefix="xj380-idle-gate-") as directory:
            work = Path(directory)
            (work / "idle.h").write_text(adapted)
            source = work / "gate.cpp"
            source.write_text(r'''
#include <cassert>
#include <cstring>
static bool irq_enabled;
static unsigned pauses, halts;
static void record(const char *sequence)
{
    if (std::strcmp(sequence, "pause") == 0) { ++pauses; return; }
    assert(std::strcmp(sequence, "cli; sti; hlt") == 0);
    irq_enabled = false; // CLI makes the STI shadow effective for either entry IF.
    irq_enabled = true;
    ++halts;
}
#include "idle.h"
int main()
{
    irq_enabled = false;
    cpu_idle_once(true);
    assert(!irq_enabled && pauses == 1 && halts == 0);
    irq_enabled = true;
    cpu_idle_once(true);
    assert(irq_enabled && pauses == 2 && halts == 0);
    irq_enabled = false;
    cpu_idle_once(false);
    assert(irq_enabled && pauses == 2 && halts == 1);
    cpu_idle_once(false);
    assert(irq_enabled && pauses == 2 && halts == 2);
    // A subsequent boot/fatal gate does not execute another STI or HLT.
    irq_enabled = false;
    cpu_idle_once(true);
    assert(!irq_enabled && pauses == 3 && halts == 2);
}
''')
            binary = work / "gate"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
                            "-Werror", str(source), "-o", str(binary)], check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_real_machine_code_keeps_cli_sti_hlt_adjacent(self):
        with tempfile.TemporaryDirectory(prefix="xj380-idle-code-") as directory:
            work = Path(directory)
            source = work / "idle.cpp"
            source.write_text(r'''
#include <cpu/idle.h>
extern "C" __attribute__((noinline)) void idle_allowed() { cpu_idle_once(false); }
extern "C" __attribute__((noinline)) void idle_forbidden() { cpu_idle_once(true); }
extern "C" __attribute__((noinline)) void idle_dynamic(bool gate) { cpu_idle_once(gate); }
''')
            for include in (ROOT / "include", ROOT / "OpenXJ380/include"):
                obj = work / "idle.o"
                subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O2", "-ffreestanding",
                                "-fno-exceptions", "-fno-rtti", "-mno-red-zone", "-Wall", "-Wextra", "-Werror",
                                "-I", str(include), "-c", str(source), "-o", str(obj)], check=True, timeout=30)
                assembly = subprocess.check_output(["objdump", "-d", str(obj)], text=True, timeout=10)
                functions = {}
                for name, body in re.findall(r"^[0-9a-f]+ <([^>]+)>:\n(.*?)(?=^[0-9a-f]+ <|\Z)",
                                             assembly, flags=re.MULTILINE | re.DOTALL):
                    functions[name] = body
                for name in ("idle_allowed", "idle_dynamic"):
                    body = functions[name]
                    self.assertRegex(body, r"\bfa\s+cli\s*\n\s*[0-9a-f]+:\s+fb\s+sti\s*\n"
                                          r"\s*[0-9a-f]+:\s+f4\s+hlt\b")
                    self.assertNotRegex(body, r"\bcall[q]?\b")
                forbidden = functions["idle_forbidden"]
                self.assertRegex(forbidden, r"\bf3 90\s+pause\b")
                self.assertNotRegex(forbidden, r"\b(?:cli|sti|hlt|call[q]?)\b")
                # Follow the emitted dynamic gate branch without executing
                # privileged instructions on the host. This checks polarity,
                # in addition to the constant-path byte/adjacency checks.
                instructions = []
                for address, mnemonic, operands in re.findall(
                        r"^[ \t]*([0-9a-f]+):[ \t]+(?:[0-9a-f]{2}[ \t]+)+[ \t]*"
                        r"([a-z][a-z0-9]*)[ \t]*([^\n]*)",
                        functions["idle_dynamic"], flags=re.MULTILINE):
                    instructions.append((int(address, 16), mnemonic, operands.strip()))
                addresses = {address: index for index, (address, _, _) in enumerate(instructions)}
                for gate in (False, True):
                    for entry_irq in (False, True):
                        irq = entry_irq
                        index = pauses = halts = 0
                        zero = None
                        for _ in range(32):
                            _, instruction, operands = instructions[index]
                            if instruction == "test":
                                zero = not gate
                            elif instruction in ("je", "jz", "jne", "jnz", "jmp"):
                                self.assertIsNotNone(zero)
                                take = instruction == "jmp" or (zero if instruction in ("je", "jz") else not zero)
                                if take:
                                    index = addresses[int(operands.split()[0], 16)]
                                    continue
                            elif instruction == "cli":
                                irq = False
                            elif instruction == "sti":
                                irq = True
                            elif instruction == "hlt":
                                halts += 1
                            elif instruction == "pause":
                                pauses += 1
                            elif instruction in ("ret", "retq"):
                                break
                            elif instruction in ("endbr64", "nop", "nopl", "nopw"):
                                pass
                            else:
                                self.fail(f"Unexpected instruction in dynamic idle gate: {instruction} {operands}")
                            index += 1
                        else:
                            self.fail("Dynamic idle gate did not return")
                        self.assertEqual((irq, pauses, halts), (entry_irq, 1, 0) if gate else (True, 0, 1))

    def test_all_runtime_idle_loops_use_the_same_mirrored_helper(self):
        self.assertEqual(HEADER.read_bytes(), (ROOT / "include/cpu/idle.h").read_bytes())
        self.assertTrue(HEADER.read_text().startswith("#pragma once\n"))
        for relative in ("special/main.cpp", "OpenXJ380/kernel/main.cpp", "OpenXJ380/kernel/smp/smp.cpp"):
            source = (ROOT / relative).read_text()
            self.assertIn("#include <cpu/idle.h>", source)
            self.assertEqual(source.count("cpu_idle_once(no_interrupt);"), 1)
            self.assertRegex(source, r"while \(true\)\s*\{\s*cpu_idle_once\(no_interrupt\);\s*\}")
            if relative.endswith("main.cpp"):
                initialized = source.index("idle_thread->task_level   = TASK_IDLE_LEVEL;")
                self.assertLess(source.index("memset(idle_thread, 0, sizeof(struct thread_control_block))"), initialized)
                self.assertLess(initialized, source.index("idle_thread->group_index  = queue_enqueue("))
                self.assertLess(initialized, source.index("idle_thread->queue_index = queue_enqueue_ref("))
        ap = (ROOT / "OpenXJ380/kernel/smp/smp.cpp").read_text()
        self.assertRegex(ap, r"spin_unlock\(&apu_lock\);\s*enable_intr\(\);\s*boot_poll_idle\(\);\s*while \(true\)")
        self.assertIn("if (!smp_scheduler_lock) break;", ap)


if __name__ == "__main__":
    unittest.main()
