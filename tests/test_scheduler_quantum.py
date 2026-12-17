"""Run the real timer/selector at 250 Hz, 1000 Hz and 4000 Hz with a negative control."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
KERNEL = ROOT / "OpenXJ380/kernel"


def disassemble(path, symbol):
    listing = subprocess.check_output(["objdump", "-drC", str(path)], text=True, timeout=15)
    _, marker, body = listing.partition(f"<{symbol}>:")
    if not marker:
        raise AssertionError(f"missing compiled symbol {symbol} in {path}")
    return body.split("\n\n", 1)[0]


class SchedulerQuantumTests(unittest.TestCase):
    def test_yield_gate_and_stack_frame(self):
        idt = (KERNEL / "pctable/idt.cpp").read_text()
        gates = [tuple(field.strip() for field in args.split(",")[:4])
                 for args in re.findall(r"\binit_idt_desc\s*\(([^();]*)\)\s*;", idt)]
        self.assertEqual([gate for gate in gates if gate[0] == "SCHEDULER_YIELD_VECTOR"],
                         [("SCHEDULER_YIELD_VECTOR", "X86_64_INTR_GATE", "scheduler_yield_interrupt", "RING0")])
        # Assemble the real stubs without linking or executing privileged code.
        with tempfile.TemporaryDirectory(prefix="xj380-scheduler-entry-") as directory:
            obj = Path(directory) / "handler.o"
            subprocess.run([os.environ.get("CC", "cc"), "-c", str(KERNEL / "intr/handler.S"), "-o", str(obj)],
                           check=True, timeout=20)
            for name, vector in (("yield", 0xe2), ("reschedule", 0xe1)):
                entry = disassemble(obj, f"scheduler_{name}_interrupt")
                pushes = re.findall(r"\bpushq?\s+\$(0x[0-9a-f]+|[0-9]+)", entry)
                self.assertEqual([int(value, 0) for value in pushes], [0, vector], entry)
                self.assertRegex(entry, r"\bjmpq?\s+[^\n]*\n[^\n]*\bscheduler_irq_entry\b")

    def test_elapsed_slice_and_short_sleep_at_supported_timer_rates(self):
        source = (KERNEL / "task/scheduler.cpp").read_text()
        production = (source[source.index("struct SchedulerReferences"):
                             source.index("/*\n * Keep boot/fatal")] +
                      source[source.index("static inline bool is_task_schedulable"):
                             source.index("EXPORT_SYMBOL(scheduler_yield);")] +
                      source[source.index('extern "C" registers_t *scheduler_irq_handle_fpu('):
                             source.index('__attribute__((naked)) void save_registers()')] +
                      source[source.index("static uint64_t wakeup_base_vruntime_locked("):
                             source.index("EXPORT_SYMBOL(scheduler_wake_task);")])
        gate = "cpu->scheduler_ticks < TIME_SLICE && !slice_expired"
        self.assertEqual(production.count(gate), 1)
        control = production.replace(gate, "cpu->scheduler_ticks < TIME_SLICE")
        adapter = (ROOT / "tests/scheduler_fairness_harness.cpp").read_text()
        adapter = adapter[:adapter.index("int main()")]
        cases = (ROOT / "tests/scheduler_quantum_cases.inc").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-scheduler-quantum-") as directory:
            work = Path(directory)
            (work / "quantum.cpp").write_text("#include <initializer_list>\n" + adapter + cases)
            for label, code in (("production", production), ("four_tick_control", control)):
                with self.subTest(policy=label):
                    (work / "scheduler_fairness_production.inc").write_text(code)
                    binary = work / label
                    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O1", "-g", "-Wall",
                                    "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-variable",
                                    "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                                    "-I", str(ROOT / "tests"), str(work / "quantum.cpp"), "-o", str(binary)],
                                   check=True, timeout=45)
                    result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=20,
                                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                                 "UBSAN_OPTIONS": "halt_on_error=1"})
                    if label == "production":
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                        self.assertIn("tick_ns=4000000 sleeping=1 dispatch_ns=4000000", result.stdout)
                        # Keep the compiled INT in the host fixture, but never invoke it at CPL 3.
                        self.assertRegex(disassemble(binary, "scheduler_yield()"), r"\bint\s+\$0xe2\b")
                    else:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("elapsed == 4000000", result.stderr)


if __name__ == "__main__":
    unittest.main()
