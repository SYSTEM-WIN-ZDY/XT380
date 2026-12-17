"""Prepare kernel sources for the hosted syscall harnesses."""
from pathlib import Path
import re

PROVIDER = Path(__file__).resolve().parents[1] / "OpenXJ380"


def without_includes(path):
    return re.sub(r"^\s*#\s*(?:include|pragma once).*\n", "", path.read_text(), flags=re.M)


def write_pid_identity(work):
    # Signals, affinity and wait4 must agree on the PID visible to the caller.
    sources = ("include/task/linux_pid_namespace.h", "kernel/task/linux_pid_namespace.cpp",
               "include/task/linux_task_identity.h")
    (work / "pid_identity.inc").write_text("\n".join(without_includes(PROVIDER / path) for path in sources))
