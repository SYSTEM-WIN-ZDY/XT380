# SPDX-License-Identifier: Apache-2.0
"""Verify native x86_64 FPU preservation on a disposable FAT image clone.

Requires a completed ninja all, XJ380.img and the QEMU/mtools dependencies used
by the other native runners. Only the clone receives the probe as its login
application. The runner does not rebuild or modify canonical build outputs.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

from run_native_ext4_qemu import ROOT, ninja_command, run


def compile_probe(work):
    command = ninja_command("out/login/login.o")
    command[command.index("-c") + 1] = str(ROOT / "tests/fpu_context_runtime_probe.cpp")
    command[command.index("-o") + 1] = str(work / "probe.o")
    command[command.index("-MF") + 1] = str(work / "probe.d")
    run(*command, cwd=ROOT)
    command = ninja_command("out/login.elf")
    command[command.index("-o") + 1] = str(work / "probe.elf")
    command[command.index("out/login/login.o")] = str(work / "probe.o")
    run(*command, cwd=ROOT)


def check_log(content):
    for marker in ("Page fault virtual address (cr2)", "FPU_CONTEXT FAIL", "FAIL timeout",
                   "Unknown syscall index:"):
        assert marker not in content, content[-16000:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img",
                        help="normal FAT system image; the runner only modifies a fresh clone")
    parser.add_argument("--timeout", type=float, default=180,
                        help="maximum guest runtime in seconds (default: 180)")
    arguments = parser.parse_args()
    image = arguments.image.resolve(strict=True)
    assert arguments.timeout > 8, "timeout must allow the boot menu to start"
    work = Path(tempfile.mkdtemp(prefix="xj380-fpu-context-qemu-"))
    print("FPU context QEMU workspace:", work, flush=True)
    compile_probe(work)
    disk = work / "system.img"
    run("cp", "--reflink=auto", "--sparse=always", "--", image, disk)
    for source, destination in ((ROOT / "out/kernel.krl", "::/system/kernel.krl"),
                                (work / "probe.elf", "::/apps/system/login/login.elf")):
        run("mcopy", "-o", "-i", str(disk) + "@@1048576", source, destination)
    for module in sorted((ROOT / "out").glob("*.sys")):
        run("mcopy", "-o", "-i", str(disk) + "@@1048576", module, "::/system/mod/" + module.name)
    serial = work / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
               "-serial", "file:" + str(serial), "-nic", "user,model=e1000",
               "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback",
               "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    with (work / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                   cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})
        started = time.monotonic()
        entered = False
        try:
            while process.poll() is None and time.monotonic() - started < arguments.timeout:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                check_log(content)
                if not entered and time.monotonic() - started > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if "FPU_CONTEXT COMPLETE" in content:
                    assert ("FPU_CONTEXT COMPLETE failures=0 cold=16 warm=16 threads=3 "
                            "getpid=300 yield=300 sleep=300 timer=12") in content, content[-16000:]
                    assert content.count("cold_ok=1 warm_ok=1") == 16, content[-16000:]
                    assert content.count("done=1 getpid_failed=0 yield_failed=0 sleep_failed=0 timer_failed=0") == 3
                    break
                time.sleep(0.1)
            else:
                raise AssertionError("FPU context probe did not complete: " + str(serial))
            # Observe ordinary child/main exits and late reaper/stack callbacks.
            exit_deadline = time.monotonic() + 10
            while "task: Process login exit with code 0." not in content and time.monotonic() < exit_deadline:
                time.sleep(0.1)
                content = serial.read_text(errors="replace")
                check_log(content)
            assert "task: Process login exit with code 0." in content, content[-16000:]
            time.sleep(2)
            content = serial.read_text(errors="replace")
            check_log(content)
            process.stdin.write("quit\n")
            process.stdin.flush()
            process.wait(timeout=10)
            assert process.returncode == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    result = {"result": "PASS", "failures": 0, "cold_pages": 16, "warm_pages": 16,
              "threads": 3, "getpid": 300, "yield_via_sleep_zero": 300, "sleep": 300, "timer_loops": 12,
              "state": ["XMM0-15", "x87 ST0/control/status/tag", "MXCSR"], "serial": str(serial),
              "source_image": str(image), "stopped_via_host_quit": True,
              "post_exit_observed": True, "clean_guest_shutdown_claim": False}
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
