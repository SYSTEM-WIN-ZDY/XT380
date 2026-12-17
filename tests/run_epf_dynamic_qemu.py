# SPDX-License-Identifier: Apache-2.0
"""Boot the production EPF dynamic runtime on a private FAT image clone."""
import argparse
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import threading

ROOT = Path(__file__).resolve().parents[1]
EXPECTED = ("EPF_DYNAMIC_QEMU PASS concurrent=2 dynamic_exec=1 missing=127 "
            "static_elf=1 static_epf=1 failed_exec=1\n")
CHILD = "EPF_DYNAMIC PASS binding=ok bss=ok private=ok relro=ok\nEPF_DYNAMIC FINI\n"
TLS_CHILD = "EPF_TLS PASS threads=8 gd=1 ie=1 le=1 init=1 zero=1 isolation=1\nEPF_TLS FINI\n"
CXX_CHILD = ("EPF_CXX_TLS PASS threads=8 lazy=1 dtors=1 reverse=1 reentrant=1 private=1\n"
             "EPF_CXX_TLS FINI\n")


def run(*arguments, **options):
    return subprocess.run([str(item) for item in arguments], check=True, **options)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--timeout", type=float, default=180)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--tls", action="store_true", help="exercise compiler TLS and eight joined threads per process")
    mode.add_argument("--cxx-tls", action="store_true", help="exercise C++ TLS initialization and destructor ordering")
    parser.add_argument("--trace-tls", action="store_true", help="use a diagnostic TLS demo only in the clone")
    parser.add_argument("--monitor-input", action="store_true", help="forward stdin to this test's QEMU monitor")
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    source_stat = image.stat()
    work = Path(tempfile.mkdtemp(prefix="xj380-epf-dynamic-qemu-"))
    print("EPF dynamic QEMU workspace:", work, flush=True)
    run("clang++", "-O2", "-std=c++17", "-ffreestanding", "-fno-builtin", "-fno-pie", "-fno-stack-protector",
        "-fno-exceptions", "-fno-rtti", "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-nostdinc",
        "-I", ROOT / "user/xapi/include", "-I", ROOT / "include", "-c",
        *(["-DEPF_DYNAMIC_CXX_TLS=1"] if args.cxx_tls else ["-DEPF_DYNAMIC_TLS=1"] if args.tls else []),
        ROOT / "tests/epf_dynamic_runtime_probe.cpp", "-o", work / "probe.o")
    run("ld", "-Ttext=0x400000", "-e", "_start", "--build-id=none", "-z", "noexecstack",
        work / "probe.o", "-o", work / "probe.elf")
    run(sys.executable, ROOT / "OpenXJ380/tools/elf_to_epf.py", work / "probe.elf", "--output", work / "probe.epf")
    selected_program = ("epf-cxx-tls-demo.epf" if args.cxx_tls else
                        "epf-tls-demo.epf" if args.tls else "epf-dynamic-demo.epf")
    selected_path = ROOT / "out" / selected_program
    if args.trace_tls:
        assert args.tls, "--trace-tls requires --tls"
        run("clang", "-O2", "-g", "-std=c11", "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
            "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-fPIC", "-DEPF_TLS_TRACE=1",
            "-I", ROOT / "OpenXJ380/include", "-c", ROOT / "OpenXJ380/user/epf_rtld/tls_demo.c",
            "-o", work / "tls-demo.o")
        run("ld", "--build-id=none", "--no-undefined", "--hash-style=both", "-z", "max-page-size=0x1000",
            "-z", "separate-code", "-z", "now", "-z", "relro", "-z", "noexecstack", "-pie", "-e", "_start",
            "--dynamic-linker", "/system/lib/ld-epf-x86_64.epf", work / "tls-demo.o", ROOT / "out/rtld/crt0.S.o",
            ROOT / "out/epf_rtld/tls-library.elf", ROOT / "out/epf_rtld/tls-ie.elf",
            ROOT / "out/epf_rtld/runtime.elf", "-o", work / "tls-demo.elf")
        selected_path = work / "tls-demo.epf"
        run(sys.executable, ROOT / "OpenXJ380/tools/elf_to_epf.py", work / "tls-demo.elf", "--output", selected_path,
            "--interpreter", "/system/lib/ld-epf-x86_64.epf")
    program = selected_path.read_bytes()
    needed = b"libepf-cxx-tls.eps\0" if args.cxx_tls else b"libepf-tls.eps\0" if args.tls else b"libepf-demo.eps\0"
    missing = b"libepf-cxx-bad.eps\0" if args.cxx_tls else b"libepf-bad.eps\0" if args.tls else b"libepf-gone.eps\0"
    assert needed in program
    (work / "missing.epf").write_bytes(program.replace(needed, missing))
    bad = bytearray(program)
    table, count = struct.unpack_from("<Q", bad, 56)[0], struct.unpack_from("<I", bad, 80)[0]
    for i in range(count):
        at = table + i * 64
        kind, flags = struct.unpack_from("<II", bad, at)
        if kind == 1 and flags & 4:
            struct.pack_into("<I", bad, at + 4, flags | 2)
            break
    else:
        raise AssertionError("missing executable LOAD")
    (work / "bad.epf").write_bytes(bad)
    disk = work / "system.img"
    run("cp", "--reflink=auto", "--sparse=always", "--", image, disk)
    volume = str(disk) + "@@1048576"
    for directory in ("::/system/lib", "::/system/lib/epf", "::/apps/epf-dynamic-demo"):
        subprocess.run(["mmd", "-i", volume, directory], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    files = [(ROOT / "out/kernel.krl", "::/system/kernel.krl"),
             (work / "probe.elf", "::/apps/system/login/login.elf"),
             (work / "probe.elf", "::/epf-dynamic-probe.elf"), (work / "probe.epf", "::/epf-dynamic-probe.epf"),
             (work / "missing.epf", "::/epf-dynamic-missing.epf"), (work / "bad.epf", "::/epf-dynamic-bad.epf"),
             (ROOT / "out/epf-dynamic-demo.epf", "::/apps/epf-dynamic-demo/epf-dynamic-demo.epf"),
             (ROOT / "out/libepf-demo.eps", "::/system/lib/epf/libepf-demo.eps"),
             (ROOT / "out/ld-epf-x86_64.epf", "::/system/lib/ld-epf-x86_64.epf"),
             (ROOT / "out/native-dynamic-demo.elf", "::/native-dynamic-demo.elf"),
             (ROOT / "out/libnative-demo.so.1", "::/system/lib/libnative-demo.so.1"),
             (ROOT / "out/ld-xj380-x86_64.so.1", "::/system/lib/ld-xj380-x86_64.so.1")]
    if args.tls or args.cxx_tls:
        files.append((selected_path, "::/apps/epf-dynamic-demo/" + selected_program))
        libraries = ("libepf-runtime.eps", "libepf-cxx-tls.eps") if args.cxx_tls else (
            "libepf-runtime.eps", "libepf-tls.eps", "libepf-tls-ie.eps")
        for name in libraries:
            files.append((ROOT / "out" / name, "::/system/lib/epf/" + name))
    files += [(module, "::/system/mod/" + module.name) for module in sorted((ROOT / "out").glob("*.sys"))]
    for source, destination in files:
        run("mcopy", "-o", "-i", volume, source, destination)
    for name in ("rtld-a.txt", "rtld-b.txt", "rtld-c.txt"):
        subprocess.run(["mdel", "-i", volume, "::/apps/epf-dynamic-demo/" + name],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["mdel", "-i", volume, "::/epf-dynamic-result.txt"],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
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
        if args.monitor_input:
            def forward_monitor():
                for line in sys.stdin:
                    if process.poll() is not None:
                        break
                    process.stdin.write(line)
                    process.stdin.flush()
            threading.Thread(target=forward_monitor, daemon=True).start()
        started, entered, last_file_check = time.monotonic(), False, 0.0
        try:
            while process.poll() is None and time.monotonic() - started < args.timeout:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                for failure in ("EPF_DYNAMIC_QEMU FAIL", "Page fault virtual address (cr2)", "Unknown syscall index:"):
                    assert failure not in content, content[-18000:]
                if not entered and time.monotonic() - started > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if "EPF_DYNAMIC_QEMU BEGIN" in content and "Process login exit with code 0." in content:
                    break
                if time.monotonic() - last_file_check >= 1:
                    last_file_check = time.monotonic()
                    try:
                        marker = subprocess.run(["mtype", "-i", volume, "::/epf-dynamic-result.txt"],
                                                capture_output=True, timeout=3)
                    except subprocess.TimeoutExpired:
                        marker = None
                    if marker and marker.returncode == 0 and marker.stdout.startswith(b"EPF_DYNAMIC_QEMU FAIL "):
                        raise AssertionError(marker.stdout.decode(errors="replace"))
                    if marker and marker.returncode == 0 and marker.stdout == EXPECTED.encode():
                        break
                time.sleep(0.15)
            else:
                raise AssertionError("EPF dynamic probe did not complete: " + str(serial))
            process.stdin.write("quit\n")
            process.stdin.flush()
            process.wait(timeout=10)
            assert process.returncode == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    # The durable marker may precede serial consumption. Check again after
    # QEMU closes the log so unsupported syscalls cannot be hidden by that race.
    content = serial.read_text(errors="replace")
    for failure in ("EPF_DYNAMIC_QEMU FAIL", "Page fault virtual address (cr2)", "Unknown syscall index:"):
        assert failure not in content, content[-18000:]
    child = CXX_CHILD if args.cxx_tls else TLS_CHILD if args.tls else CHILD
    for name, expected in [("epf-dynamic-result.txt", EXPECTED)] + [
            ("apps/epf-dynamic-demo/rtld-" + tag + ".txt", child) for tag in "abc"]:
        actual = run("mtype", "-i", volume, "::/" + name, capture_output=True).stdout.decode()
        assert actual == expected, (name, actual)
    assert image.stat().st_mtime_ns == source_stat.st_mtime_ns and image.stat().st_size == source_stat.st_size
    result = {"result": "PASS", "concurrent_processes": 2, "dynamic_epf_exec": True, "empty_argv": True,
              "missing_library_exit": 127, "static_elf": True, "static_epf": True, "native_dynamic_elf": True,
              "failed_exec_preserves_image": True, "constructors_and_finalizers": True,
              "relro_blocks_syscall_writes": not (args.tls or args.cxx_tls),
              "compiler_tls_and_thread_isolation": args.tls or args.cxx_tls,
              "cxx_tls_dynamic_initialization_and_destructors": args.cxx_tls,
              "threads_per_process": 8 if args.tls or args.cxx_tls else 0,
              "serial": str(serial), "source_image_unchanged": True}
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
