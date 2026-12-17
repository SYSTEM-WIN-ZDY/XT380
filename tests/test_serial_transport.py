"""Exercise the production UART transport and formatter with deterministic I/O.

Hardware, IRQ and task scheduling are adapted for the host. The serial driver,
number formatter and global scheduler gate query are compiled from production
source, so the checks cover the actual transport and formatting path.
"""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class SerialTransportTests(unittest.TestCase):
    def test_uart_queue_formatter_and_lifecycle(self):
        driver = (ROOT / "OpenXJ380/driver/serial/serial_port.cpp").read_text()
        transport = (ROOT / "OpenXJ380/driver/serial/serial_tx.h").read_text()
        self.assertIn("serial_runtime_start", transport)
        self.assertIn('#include "serial_tx.h"', driver)
        driver = driver.replace('#include "serial_tx.h"', transport)
        driver = re.sub(r"^\s*#include[^\n]*\n", "", driver, flags=re.MULTILINE)
        libc = (ROOT / "OpenXJ380/kernel/krlibc.cpp").read_text()
        header = (ROOT / "OpenXJ380/include/krlibc.h").read_text()
        start = header.index("typedef struct num_fmt_type")
        stop = header.index("} Writer;", start) + len("} Writer;")
        definitions = header[start:stop]
        numbers = function(libc, "int skip_atoi(") + "\n" + function(libc, "size_t wnumber(")
        scheduler = (ROOT / "OpenXJ380/kernel/task/scheduler.cpp").read_text()
        gates = "\n".join(function(scheduler, marker) for marker in
                          ("void scheduler_start()", "void scheduler_stop()", "bool scheduler_global_enabled()",
                           "bool scheduler_is_enabled()", "uint64_t scheduler_disable_depth()"))
        with tempfile.TemporaryDirectory(prefix="xj380-serial-transport-") as directory:
            work = Path(directory)
            (work / "serial_production.inc").write_text(definitions + "\n" + numbers + "\n" + driver)
            (work / "scheduler_gate_production.inc").write_text(gates)
            executable = work / "serial-transport"
            command = [os.environ.get("CXX", "g++"), "-std=gnu++17", "-O1", "-g", "-pthread",
                            "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-type-limits",
                            "-Wno-implicit-fallthrough", "-Wno-missing-field-initializers",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-I", str(work), str(ROOT / "tests/serial_transport_harness.cpp"),
                            "-DDEBUG_VERSION=0", "-o", str(executable)]
            subprocess.run([*command, "-DBUILD_EDITION=0"], check=True, timeout=60)
            environment = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1"}
            for scenario in ("boot", "runtime", "formatter", "prompt", "capacity", "irq", "abandoned",
                             "quiescent-hook", "concurrent", "fatal", "fatal-before-observation", "bootstrap-reentry",
                             "no-fifo", "nonblocking", "nonblocking-truncation", "nonblocking-boot",
                             "nonblocking-log", "batch", "batch-no-fifo", "batch-time-budget", "edition-xapi"):
                with self.subTest(scenario=scenario):
                    subprocess.run([str(executable), scenario], check=True, timeout=15,
                                   env=environment)
            subprocess.run([*command, "-DBUILD_EDITION=1"], check=True, timeout=60)
            subprocess.run([str(executable), "edition-xapi"], check=True, timeout=15, env=environment)


if __name__ == "__main__":
    unittest.main()
