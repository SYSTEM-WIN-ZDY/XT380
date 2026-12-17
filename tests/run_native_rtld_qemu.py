# SPDX-License-Identifier: Apache-2.0
"""Run the native ELF dynamic-link milestone on a disposable FAT image clone.

Build ./ninja all first. The canonical image and build configuration are never
modified; the clone receives a static coordinator as its login application.
"""
import argparse
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
EXPECTED = "RTLD_QEMU PASS concurrent=2 native_exec=1 missing=127 static_elf=1 epf=1 failed_exec=1\n"
CHILD = "RTLD_DEMO PASS initial=41 relocations=ok bss=ok private=ok\nRTLD_DEMO FINI\n"
SHARED_EXPECTED = "XAPI_QEMU PASS concurrent=2 exec=1 exit=23 raw_exit=24 missing=127 failed_exec=1\n"


def run(*arguments, **options):
    return subprocess.run([str(item) for item in arguments], check=True, **options)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--timeout", type=float, default=180)
    example = parser.add_mutually_exclusive_group()
    example.add_argument("--user-demo", action="store_true",
                         help="verify the product /user demo and its $ORIGIN library")
    example.add_argument("--shared-xapi", action="store_true", help="verify shared XAPI/libc and exit lifecycle")
    example.add_argument("--tls", action="store_true", help="verify native ELF GD/IE/LE TLS and eight workers")
    example.add_argument("--cxx-tls", action="store_true", help="verify native C++ thread_local construction/destruction")
    parser.add_argument("--no-epf", action="store_true", help="run the ELF milestone without the optional EPF regression")
    parser.add_argument("--trace-loader", action="store_true",
                        help="compile a diagnostic interpreter only in the clone")
    parser.add_argument("--monitor-input", action="store_true", help="forward stdin to this test's QEMU monitor")
    arguments = parser.parse_args()
    converter = ROOT / "OpenXJ380/tools/elf_to_epf.py"
    verify_epf = converter.is_file() and not arguments.no_epf and not arguments.shared_xapi
    expected_report = SHARED_EXPECTED if arguments.shared_xapi else EXPECTED.replace("epf=1", "epf=" + str(int(verify_epf)))
    marker_prefix = "XAPI_QEMU" if arguments.shared_xapi else "RTLD_QEMU"
    image = arguments.image.resolve(strict=True)
    source_stat = image.stat()
    work = Path(tempfile.mkdtemp(prefix="xj380-native-rtld-qemu-"))
    print("Native rtld QEMU workspace:", work, flush=True)
    interpreter = ROOT / "out/ld-xj380-x86_64.so.1"
    child_report = ("NATIVE_CXX_TLS PASS threads=8 lazy=1 dtors=1 reverse=1 reentrant=1 private=1\n"
                    "NATIVE_CXX_TLS FINI\n" if arguments.cxx_tls else
                    "NATIVE_TLS PASS threads=8 gd=1 ie=1 le=1 init=1 zero=1 isolation=1\nNATIVE_TLS FINI\n"
                    if arguments.tls else CHILD)
    program = ROOT / "out" / ("native-cxx-tls-demo.elf" if arguments.cxx_tls else
                               "native-tls-demo.elf" if arguments.tls else "xapi-demo.elf" if arguments.shared_xapi else
                               "rtld-demo.elf" if arguments.user_demo else "native-dynamic-demo.elf")
    library = ROOT / "out" / ("libnative-cxx-tls.so.1" if arguments.cxx_tls else
                               "libnative-tls.so.1" if arguments.tls else "libxapi-demo.so.1" if arguments.shared_xapi else
                               "librtld-demo.so.1" if arguments.user_demo else "libnative-demo.so.1")
    guest_directory = "user" if arguments.user_demo or arguments.shared_xapi else "apps/native-dynamic-demo"
    guest_program = f"::/{guest_directory}/{program.name}"
    guest_library = f"::/user/{library.name}" if guest_directory == "user" else f"::/system/lib/{library.name}"
    if arguments.trace_loader:
        objects = []
        for name in ("rtld.c", "tls.c", "thread.S", "start.S", "abi_note.S"):
            obj = work / (name + ".o")
            run("clang", "-O2", "-g", "-ffreestanding", "-fno-builtin", "-fno-stack-protector",
                "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-fPIC", "-fvisibility=hidden",
                "-DXJ380_RTLD_TRACE", "-DXJ380_NATIVE_ABI=3", "-I", ROOT / "OpenXJ380/include", "-c", ROOT / "OpenXJ380/user/rtld" / name,
                "-o", obj)
            objects.append(obj)
        interpreter = work / "ld-xj380-x86_64.so.1"
        run("ld", "--hash-style=both", "--no-undefined", "-shared", "-Bsymbolic", "-e", "_start",
            "-z", "now", "-z", "relro", "-z", "noexecstack", *objects, "-o", interpreter)
    run("clang++", "-O2", "-std=c++17", "-ffreestanding", "-fno-builtin", "-fno-pie", "-fno-stack-protector",
        "-fno-exceptions", "-fno-rtti", "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-nostdinc",
        "-I", ROOT / "user/xapi/include", "-I", ROOT / "include", "-c",
        *(["-DRTLD_USER_DEMO=1"] if arguments.user_demo else []),
        *(["-DRTLD_TLS=1"] if arguments.tls else []),
        *(["-DRTLD_CXX_TLS=1"] if arguments.cxx_tls else []),
        *(["-DRTLD_VERIFY_EPF=1"] if verify_epf else []),
        ROOT / "tests" / ("shared_xapi_runtime_probe.cpp" if arguments.shared_xapi else "native_rtld_runtime_probe.cpp"),
        "-o", work / "probe.o")
    run("ld", "-Ttext=0x400000", "-e", "_start", "--build-id=none", "-z", "noexecstack",
        work / "probe.o", "-o", work / "probe.elf")
    if verify_epf:
        run("python3", converter, work / "probe.elf", "--output", work / "probe.epf")
    elf = program.read_bytes()
    needed = b"libxapi.so.1\0" if arguments.shared_xapi else library.name.encode() + b"\0"
    assert needed in elf
    missing = b"libgone.so.1\0" if arguments.shared_xapi else b"!" * (len(needed) - 1) + b"\0"
    (work / "missing.elf").write_bytes(elf.replace(needed, missing))
    bad = bytearray(elf)
    table = struct.unpack_from("<Q", bad, 32)[0]
    stride, count = struct.unpack_from("<HH", bad, 54)
    for index in range(count):
        offset = table + index * stride
        kind, flags = struct.unpack_from("<II", bad, offset)
        if kind == 1 and flags & 1:
            struct.pack_into("<I", bad, offset + 4, flags | 2)  # Native W+X is rejected before exec commits.
            break
    else:
        raise AssertionError("missing executable LOAD")
    (work / "bad.elf").write_bytes(bad)
    disk = work / "system.img"
    run("cp", "--reflink=auto", "--sparse=always", "--", image, disk)
    volume = str(disk) + "@@1048576"
    for directory in ("::/system/lib", "::/" + guest_directory):
        subprocess.run(["mmd", "-i", volume, directory], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    files = [(ROOT / "out/kernel.krl", "::/system/kernel.krl"),
             (work / "probe.elf", "::/apps/system/login/login.elf"),
             (work / "probe.elf", "::/rtld-probe.elf"),
             (work / "missing.elf", "::/rtld-missing.elf"), (work / "bad.elf", "::/rtld-bad.elf"),
             (program, guest_program), (library, guest_library),
             (interpreter, "::/system/lib/ld-xj380-x86_64.so.1")]
    if verify_epf:
        files.append((work / "probe.epf", "::/rtld-probe.epf"))
    if arguments.shared_xapi:
        files.append((ROOT / "out/libxapi.so.1", "::/system/lib/libxapi.so.1"))
    if arguments.tls or arguments.cxx_tls:
        files.append((ROOT / "out/libnative-runtime.so.1", "::/system/lib/libnative-runtime.so.1"))
        if arguments.tls:
            files.append((ROOT / "out/libnative-tls-ie.so.1", "::/system/lib/libnative-tls-ie.so.1"))
    files += [(module, "::/system/mod/" + module.name) for module in sorted((ROOT / "out").glob("*.sys"))]
    for source, destination in files:
        run("mcopy", "-o", "-i", volume, source, destination)
    names = ["rtld-a.txt", "rtld-b.txt", "rtld-c.txt", "rtld-result.txt"]
    if arguments.shared_xapi:
        names += ["xapi-" + tag + ".txt" for tag in "abcde"]
    for name in names:
        directory = "::/" if name == "rtld-result.txt" else f"::/{guest_directory}/"
        subprocess.run(["mdel", "-i", volume, directory + name], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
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
        if arguments.monitor_input:
            def forward_monitor():
                for line in sys.stdin:
                    if process.poll() is not None:
                        break
                    process.stdin.write(line)
                    process.stdin.flush()
            threading.Thread(target=forward_monitor, daemon=True).start()
        started, entered, registers_dumped = time.monotonic(), False, False
        last_file_check = 0.0
        try:
            while process.poll() is None and time.monotonic() - started < arguments.timeout:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                for failure in ("RTLD_QEMU FAIL", "XAPI_QEMU FAIL", "XAPI_DEMO FAIL",
                                "Page fault virtual address (cr2)", "Unknown syscall index:"):
                    assert failure not in content, content[-18000:]
                if not entered and time.monotonic() - started > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if arguments.trace_loader and not registers_dumped and time.monotonic() - started > 30:
                    process.stdin.write("info registers -a\n")
                    process.stdin.flush()
                    registers_dumped = True
                # Serial records can be dropped during the launch burst. A
                # successful coordinator exit plus the four durable files
                # below proves completion independently of its final marker.
                if marker_prefix + " BEGIN" in content and "Process login exit with code 0." in content:
                    break
                # Read-only polling tolerates bounded serial drops. The marker
                # is fsynced only after all child waits and data checks succeed;
                # a partial/inconsistent FAT read cannot match this payload.
                if time.monotonic() - last_file_check >= 1:
                    last_file_check = time.monotonic()
                    try:
                        marker = subprocess.run(["mtype", "-i", volume, "::/rtld-result.txt"],
                                                capture_output=True, timeout=3)
                    except subprocess.TimeoutExpired:
                        marker = None
                    if marker and marker.returncode == 0 and marker.stdout == expected_report.encode():
                        break
                    if marker:
                        assert b"RTLD_QEMU FAIL" not in marker.stdout, marker.stdout.decode(errors="replace")
                    if arguments.shared_xapi:
                        for tag in "abcde":
                            report = subprocess.run(["mtype", "-i", volume, "::/user/xapi-" + tag + ".txt"],
                                                    capture_output=True, timeout=3)
                            assert b"XAPI_DEMO FAIL" not in report.stdout, report.stdout.decode(errors="replace")
                time.sleep(0.15)
            else:
                raise AssertionError("Native rtld probe did not complete: " + str(serial))
            process.stdin.write("quit\n")
            process.stdin.flush()
            process.wait(timeout=10)
            assert process.returncode == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    reports = [("rtld-result.txt", expected_report)] + [
        (guest_directory + "/rtld-" + tag + ".txt", child_report) for tag in "abc"]
    if arguments.shared_xapi:
        reports = [("rtld-result.txt", expected_report)] + [("user/xapi-" + tag + ".txt", "") for tag in "abcde"]
    private_pids = []
    for name, expected in reports:
        actual = run("mtype", "-i", volume, "::/" + name, capture_output=True).stdout.decode()
        if arguments.shared_xapi and name != "rtld-result.txt":
            for marker in ("[PASS] argv / envp / preinit / constructor\n",
                           "[PASS] shared errno / environ / POSIX errors\n",
                           "[PASS] cross-library malloc / realloc / free\n",
                           "[PASS] process-private runtime pid=", "XAPI_DEMO PASS\n"):
                assert marker in actual, (name, actual)
            assert "FAIL" not in actual
            if name.endswith("xapi-e.txt"):
                assert "FINI" not in actual, actual
            else:
                assert actual.endswith("XAPI_DEMO MAIN_FINI\nXAPI_DEMO LIB_FINI\n"), actual
                assert actual.count("XAPI_DEMO MAIN_FINI") == actual.count("XAPI_DEMO LIB_FINI") == 1
            private_pids.append(actual.split("runtime pid=")[1].split()[0])
        elif arguments.user_demo and name != "rtld-result.txt":
            for marker in ("[PASS] constructor and BSS\n", "[PASS] RELATIVE / GLOB_DAT / 64 relocations\n",
                           "[PASS] JUMP_SLOT: demo_add(1) = 56\n", "[PASS] process-private data across scheduling\n",
                           "RTLD_USER_DEMO PASS\nRTLD_USER_DEMO FINI\n"):
                assert marker in actual, (name, actual)
            assert "FAIL" not in actual
        else:
            assert actual == expected, (name, actual)
    assert image.stat().st_mtime_ns == source_stat.st_mtime_ns and image.stat().st_size == source_stat.st_size
    result = {"result": "PASS", "concurrent_processes": 2, "native_exec": True, "empty_argv": True,
              "missing_library_exit": 127,
              "static_elf": True, "epf": verify_epf, "failed_exec_preserves_image": True,
              "constructors_and_finalizers": True, "serial": str(serial), "source_image_unchanged": True}
    result.update({"program": guest_program[2:], "origin_library": guest_directory == "user"})
    if not arguments.shared_xapi:
        inspected = [program, library, interpreter]
        if arguments.tls or arguments.cxx_tls:
            inspected.append(ROOT / "out/libnative-runtime.so.1")
        if arguments.tls:
            inspected.append(ROOT / "out/libnative-tls-ie.so.1")
        metadata = subprocess.check_output(["readelf", "-rW", *map(str, inspected)], text=True)
        result["relocations"] = sorted(set(re.findall(r"\bR_X86_64_([A-Z0-9_]+)\b", metadata)))
        if arguments.tls:
            assert {"DTPMOD64", "DTPOFF64", "TPOFF64"} <= set(result["relocations"]), metadata
    if arguments.tls or arguments.cxx_tls:
        result.update({"tls": True, "worker_threads_per_process": 8, "cxx_thread_local": arguments.cxx_tls})
    if arguments.shared_xapi:
        assert len(set(private_pids)) == 5, private_pids
        result.update({"shared_xapi": True, "runtime": "/system/lib/libxapi.so.1", "file_roundtrip": True,
                       "shared_heap_errno_environ": True, "preinit_environment": True,
                       "explicit_exit": 23, "raw_exit": 24})
        # This coordinator tests static-to-dynamic exec directly; the optional
        # EPF/static-ELF launch regressions belong to the original probe mode.
        result.pop("static_elf")
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
