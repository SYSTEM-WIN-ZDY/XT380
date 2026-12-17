# SPDX-License-Identifier: Apache-2.0
"""Exercise the production EPF loader on a disposable FAT image clone.

Requires a completed ./ninja all and a FAT XJ380 image. This runner installs
a freestanding EPF fixture as login only in the clone; it never changes the
source image, default application configuration or canonical build outputs.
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
import time

ROOT = Path(__file__).resolve().parents[1]
PAGE = 4096


def run(*arguments, **options):
    return subprocess.run([str(item) for item in arguments], check=True, **options)


def add_relative32_fixture(path, elf):
    """ELF x86-64 emits 64-bit relatives; add a genuine EPF 32-bit BSS write."""
    symbols = {}
    for line in run("nm", "--defined-only", elf, capture_output=True, text=True).stdout.splitlines():
        parts = line.split()
        if len(parts) == 3:
            symbols[parts[2]] = int(parts[0], 16)
    data = bytearray(path.read_bytes())
    table = struct.unpack_from("<Q", data, 56)[0]
    count = struct.unpack_from("<I", data, 80)[0]
    segments = [(table + i * 64, struct.unpack_from("<IIQQQQQQQ", data, table + i * 64)) for i in range(count)]
    dynamic = next(segment for _, segment in segments if segment[0] == 2)
    meta_position, metadata = next((position, segment) for position, segment in segments
                                   if segment[0] == 1 and segment[3] == dynamic[3])
    assert metadata[2] + metadata[4] == len(data)
    assert struct.unpack_from("<I", data, dynamic[2] + 16)[0] == 7
    rela_count = struct.unpack_from("<Q", data, dynamic[2] + 24)[0]
    data.extend(struct.pack("<QqIIQ", symbols["relative32_slot"], symbols["initialized"], 0, 4, 0))
    struct.pack_into("<Q", data, dynamic[2] + 24, rela_count + 1)
    struct.pack_into("<QQ", data, meta_position + 24, metadata[4] + 32, metadata[5] + 32)
    struct.pack_into("<Q", data, 48, (metadata[3] + metadata[5] + 32 + PAGE - 1) & -PAGE)
    struct.pack_into("<Q", data, 72, len(data))
    path.write_bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--cpu", default="max")
    parser.add_argument("--virtio-rng", action="store_true")
    parser.add_argument("--timeout", type=float, default=180)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    source_stat = image.stat()
    work = Path(tempfile.mkdtemp(prefix="xj380-epf-qemu-"))
    print("EPF QEMU workspace:", work, flush=True)
    run("clang++", "-O2", "-std=c++17", "-ffreestanding", "-fno-builtin", "-fno-pie", "-fno-stack-protector",
        "-fno-exceptions", "-fno-rtti", "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-nostdinc",
        "-I", ROOT / "user/xapi/include", "-I", ROOT / "include", "-c", ROOT / "tests/epf_runtime_probe.cpp",
        "-o", work / "probe.o")
    run("ld", "-Ttext=0x400000", "-e", "_start", "--build-id=none", "-z", "noexecstack",
        work / "probe.o", "-o", work / "probe.elf")
    converter = ROOT / "OpenXJ380/tools/elf_to_epf.py"
    run(sys.executable, converter, work / "probe.elf", "--output", work / "probe.epf")
    run("clang++", "-O2", "-std=c++17", "-ffreestanding", "-fno-builtin", "-fPIE", "-DEPF_TEST_PIE=1",
        "-fno-stack-protector", "-fno-exceptions", "-fno-rtti", "-fno-asynchronous-unwind-tables", "-mno-red-zone",
        "-nostdinc", "-I", ROOT / "user/xapi/include", "-I", ROOT / "include", "-c",
        ROOT / "tests/epf_runtime_probe.cpp", "-o", work / "pie.o")
    run("ld", "-pie", "--no-dynamic-linker", "-z", "norelro", "-z", "noexecstack", "--build-id=none",
        "-e", "_start", work / "pie.o", "-o", work / "pie.elf")
    run(sys.executable, converter, work / "pie.elf", "--output", work / "pie.epf")
    add_relative32_fixture(work / "pie.epf", work / "pie.elf")
    epf = bytearray((work / "pie.epf").read_bytes())
    struct.pack_into("<Q", epf, 24, 4)  # TLS with obsolete ABI 1 is rejected.
    (work / "bad.epf").write_bytes(epf)
    disk = work / "system.img"
    run("cp", "--reflink=auto", "--sparse=always", "--", image, disk)
    volume = str(disk) + "@@1048576"
    for source, destination in ((ROOT / "out/kernel.krl", "::/system/kernel.krl"),
                                (work / "probe.epf", "::/apps/system/login/login.elf"),
                                (work / "probe.epf", "::/epf-probe.epf"),
                                (work / "pie.epf", "::/epf-pie.epf"),
                                (work / "probe.elf", "::/epf-probe.elf"),
                                (work / "bad.epf", "::/epf-bad.epf")):
        run("mcopy", "-o", "-i", volume, source, destination)
    for module in sorted((ROOT / "out").glob("*.sys")):
        run("mcopy", "-o", "-i", volume, module, "::/system/mod/" + module.name)
    subprocess.run(["mdel", "-i", volume, "::/epf-result.txt"], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL, check=False)

    serial = work / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-accel", "tcg", "-cpu", args.cpu, "-m", "1024", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
               "-serial", "file:" + str(serial), "-nic", "user,model=e1000",
               "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback",
               "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    if args.virtio_rng:
        command += ["-object", "rng-builtin,id=rng0", "-device", "virtio-rng-pci,rng=rng0"]
    (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    with (work / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                   cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})
        started, entered = time.monotonic(), False
        try:
            while process.poll() is None and time.monotonic() - started < args.timeout:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                for failure in ("EPF_QEMU FAIL", "Page fault virtual address (cr2)", "Unknown syscall index:"):
                    assert failure not in content, content[-16000:]
                if not entered and time.monotonic() - started > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                final_exec = content.find("cmdline=elf-exec replacement")
                if final_exec >= 0 and "Process epf-probe exit with code 0." in content[final_exec:]:
                    break
                time.sleep(0.15)
            else:
                raise AssertionError("EPF probe did not complete: " + str(serial))
            process.stdin.write("quit\n")
            process.stdin.flush()
            process.wait(timeout=10)
            assert process.returncode == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    # Persisted evidence is independent of bounded serial-record drops during
    # the unpaced launch burst. It is emitted only after every in-guest check.
    result_text = run("mtype", "-i", volume, "::/epf-result.txt", capture_output=True).stdout.decode()
    expected_result = "EPF_QEMU PASS launches=8 pie=4 rela32=1 rela64=1 failed_exec=1 exec=1 env=1 bss=1\n"
    assert result_text == expected_result, result_text
    assert image.stat().st_mtime_ns == source_stat.st_mtime_ns and image.stat().st_size == source_stat.st_size
    if args.virtio_rng and args.cpu.startswith("qemu64"):
        assert "rng: secure source=virtio-rng" in content
    pie_bases = re.findall(r"EPF loaded epf-pie base=(0x[0-9a-f]+)", content)
    result = {"result": "PASS", "child_launches": 8, "pie_child_launches": 4,
              "relative32_and_relative64": True, "failed_exec_preserves_image": True,
              "epf_pie_exec_and_elf_exec": True, "arguments_and_environment": True, "bss_and_data": True,
              "observed_pie_bases": sorted(set(pie_bases)), "production_converter": True,
              "serial": str(serial), "qemu_returncode": process.returncode}
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
