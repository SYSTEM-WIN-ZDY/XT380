# SPDX-License-Identifier: Apache-2.0
"""Boot the real TLS/HTTP user SDK on a disposable clone of the FAT image."""
import argparse
import json
import os
import re
from pathlib import Path
import subprocess
import tempfile
import time

from run_native_ext4_qemu import ROOT, ninja_command, run
from xnet_local_peers import LocalPeers


def validate_result(work, host_requests, errors, stop_method="host monitor quit"):
    """Validate actual guest assertions after the owned VM has stopped."""
    content = (work / "serial.log").read_text(errors="replace")
    command = json.loads((work / "command.json").read_text())
    cpu = command[command.index("-cpu") + 1]
    virtio_rng = any("virtio-rng-pci" in argument for argument in command)
    image = str(work / "system.img") + "@@1048576"
    report = subprocess.check_output(["mtype", "-i", image, "::/xhttp-result.txt"], text=True)
    (work / "probe-report.txt").write_text(report)
    assert "Page fault virtual address (cr2)" not in content, content[-12000:]
    assert not errors, errors
    assert host_requests >= 10, host_requests
    assert "XHTTP_RUNTIME COMPLETE failures=0\n" in report, report
    assert "XHTTP_RUNTIME FAIL" not in report, report
    for name in ("shell", "calc", "netcfg"):
        assert "XHTTP_RUNTIME PASS /apps/" in report and f"/{name}.elf result=" in report, report
    # The guest queries the production task list until each killed GUI process
    # disappears. Serial reaper messages are lossy and remain diagnostic only.
    assert report.count("XHTTP_RUNTIME PASS representative-window-removed result=0\n") == 3, report
    if virtio_rng and "-rdseed" in cpu and "-rdrand" in cpu:
        assert "rng: secure source=virtio-rng" in content
    result = {"result": "PASS", "passes": report.count("XHTTP_RUNTIME PASS"), "failures": 0,
              "host_requests": host_requests, "serial": str(work / "serial.log"),
              "termination": {"method": stop_method, "guest_shutdown_claimed": False},
              "kernel_task_removal_observed": True, "cpu": cpu, "virtio_rng": virtio_rng,
              "serial_reaper_messages": {name: f"task: Freeing process {name} (PID:" in content
                                         for name in ("shell", "calc", "netcfg")}}
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--cpu", default="max")
    parser.add_argument("--virtio-rng", action="store_true")
    parser.add_argument("--memory-mib", type=int, default=1024)
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()
    work = Path(tempfile.mkdtemp(prefix="xj380-xhttp-qemu-"))
    print("HTTP/TLS QEMU workspace:", work, flush=True)
    # Software CPU models can spend seconds verifying the certificate chain.
    # Match the guest's existing 30-second operation deadline.
    peers = LocalPeers(work, connection_timeout=30)
    config = '#pragma once\nstatic const char probe_ca[] = R"CA(' + peers.ca.decode() + ')CA";\n'
    for name, port in peers.ports.items():
        config += f"#define PROBE_{name.upper()}_PORT {port}\n"
    (work / "xhttp_probe_config.h").write_text(config)
    try:
        compile_command = ninja_command("out/login/login.o")
        compile_command[compile_command.index("-c") + 1] = str(ROOT / "tests/xhttp_runtime_probe.cpp")
        compile_command[compile_command.index("-o") + 1] = str(work / "probe.o")
        compile_command[compile_command.index("-MF") + 1] = str(work / "probe.d")
        run(*compile_command, "-I", work, cwd=ROOT)
        link_command = ninja_command("out/login.elf")
        link_command[link_command.index("-o") + 1] = str(work / "probe.elf")
        link_command[link_command.index("out/login/login.o")] = str(work / "probe.o")
        end_group = link_command.index("--end-group")
        link_command[end_group:end_group] = ["out/httpget/https_client.o", "out/httpget/http_tls_compat.o"]
        run(*link_command, cwd=ROOT)
        disk = work / "system.img"
        run("cp", "--reflink=auto", "--sparse=always", "--", args.image.resolve(), disk)
        image = str(disk) + "@@1048576"
        subprocess.run(["mdel", "-i", image, "::/xhttp-result.txt"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        assert subprocess.run(["mtype", "-i", image, "::/xhttp-result.txt"], capture_output=True).returncode != 0
        run("mmd", "-i", image, "::/apps/xhttp-probe")
        for name in ("sigtest", "libctest", "posixdemo", "calc", "netcfg"):
            run("mcopy", "-o", "-i", image, ROOT / f"out/{name}.elf", f"::/apps/xhttp-probe/{name}.elf")
        run("mcopy", "-o", "-i", image, ROOT / "out/shell.elf", "::/apps/system/shell/shell.elf")
        # This trust bundle belongs only to the disposable guest.
        run("mcopy", "-o", "-i", image, work / "ca.pem", "::/etc/ssl/certs/ca-certificates.crt")
        for source, destination in ((ROOT / "out/kernel.krl", "::/system/kernel.krl"),
                                    (ROOT / "out/netserver.sys", "::/system/mod/netserver.sys"),
                                    (ROOT / "out/e1000.sys", "::/system/mod/e1000.sys"),
                                    (work / "probe.elf", "::/apps/system/login/login.elf")):
            run("mcopy", "-o", "-i", str(disk) + "@@1048576", source, destination)
        serial = work / "serial.log"
        command = ["qemu-system-x86_64", "-machine", "q35", "-accel", "tcg", "-cpu", args.cpu,
                   "-m", str(args.memory_mib), "-smp", "4",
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
            started = time.monotonic()
            entered = False
            next_report = 0
            try:
                while process.poll() is None and time.monotonic() - started < args.timeout:
                    content = serial.read_text(errors="replace") if serial.exists() else ""
                    assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                    if not entered and time.monotonic() - started > 8:
                        process.stdin.write("sendkey ret\n"); process.stdin.flush(); entered = True
                    completed = bool(re.search(r"XHTTP_RUNTIME COMPLETE failures=\d+\r?\n", content))
                    if not completed and time.monotonic() >= next_report:
                        next_report = time.monotonic() + 1
                        recorded = subprocess.run(["mtype", "-i", image, "::/xhttp-result.txt"],
                                                  capture_output=True, text=True)
                        completed = recorded.returncode == 0 and bool(
                            re.search(r"XHTTP_RUNTIME COMPLETE failures=\d+\n", recorded.stdout))
                    if completed:
                        assert not peers.errors, peers.errors
                        assert len(peers.requests) >= 10, peers.requests
                        break
                    time.sleep(0.15)
                else:
                    raise AssertionError("TLS/HTTP probe did not complete: " + str(serial))
                time.sleep(2)
                content = serial.read_text(errors="replace")
                assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                if args.virtio_rng and args.cpu.startswith("qemu64"):
                    assert "rng: secure source=virtio-rng" in content
                process.stdin.write("quit\n"); process.stdin.flush(); process.wait(timeout=10)
                assert process.returncode == 0
            finally:
                if process.poll() is None: process.kill(); process.wait(timeout=5)
        validate_result(work, len(peers.requests), peers.errors)
    finally:
        if (work / "system.img").exists():
            recorded = subprocess.run(["mtype", "-i", str(work / "system.img") + "@@1048576",
                                       "::/xhttp-result.txt"], capture_output=True, text=True)
            if recorded.returncode == 0: (work / "probe-report.txt").write_text(recorded.stdout)
        (work / "peer-requests.json").write_text(json.dumps(
            [{"kind": kind, "head": head.decode(errors="replace")} for kind, head, _ in peers.requests], indent=2) + "\n")
        (work / "peer-errors.json").write_text(json.dumps(peers.errors, indent=2) + "\n")
        (work / "peer-disconnects.json").write_text(json.dumps(peers.disconnects, indent=2) + "\n")
        peers.close()


if __name__ == "__main__":
    main()
