# SPDX-License-Identifier: Apache-2.0
"""Six cold boots of a private FAT clone: save, restore, corrupt, disable, recover."""
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time
import zlib

from run_native_ext4_qemu import ROOT, ninja_command, run


def main():
    work = Path(tempfile.mkdtemp(prefix="xj380-xnet-config-qemu-"))
    print("XNet persistent config QEMU workspace:", work, flush=True)
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0)); listener.listen(8); listener.settimeout(0.2)
    stop = threading.Event()
    echoes, errors = [], []

    def echo():
        while not stop.is_set():
            try:
                connection, _ = listener.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            try:
                with connection:
                    connection.settimeout(20)
                    payload = b""
                    while len(payload) < 12:
                        part = connection.recv(4096)
                        if not part: break
                        payload += part
                    assert payload == b"config\0boot\0", payload
                    connection.sendall(payload)
                    echoes.append(len(payload))
            except Exception as error:
                errors.append(repr(error))
    threading.Thread(target=echo, daemon=True).start()
    disk = work / "system.img"
    run("cp", "--reflink=auto", "--sparse=always", "--", ROOT / "XJ380.img", disk)
    image = str(disk) + "@@1048576"
    for slot in (0, 1):
        subprocess.run(["mdel", "-i", image, f"::/config/network/settings.{slot}.conf"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    directory = subprocess.run(["mdir", "-i", image, "::/config/network"], capture_output=True)
    if directory.returncode: run("mmd", "-i", image, "::/config/network")
    for source, destination in ((ROOT / "out/kernel.krl", "::/system/kernel.krl"),
                                (ROOT / "out/netserver.sys", "::/system/mod/netserver.sys"),
                                (ROOT / "out/e1000.sys", "::/system/mod/e1000.sys")):
        run("mcopy", "-o", "-i", image, source, destination)
    counts = []

    def snapshot(slot, label, corrupt=False):
        output = work / f"{label}-slot{slot}.conf"
        guest = f"::/config/network/settings.{slot}.conf"
        run("mcopy", "-o", "-i", image, guest, output)
        data = output.read_bytes()
        if corrupt:
            modified = bytearray(data); modified[7:15] = b"00000000"
            output.write_bytes(modified)
            run("mcopy", "-o", "-i", image, output, guest)
        else:
            assert data.startswith(b"commit=XNETDONE\n")
            body, crc = data[16:].rsplit(b"crc32=", 1)
            assert zlib.crc32(body) == int(crc, 16)

    try:
        for phase in range(1, 7):
            if phase == 4: snapshot(1, "corrupt-latest", corrupt=True)
            if phase == 5: snapshot(1, "corrupt-disabled-latest", corrupt=True)
            if phase == 6:
                for slot in (0, 1): snapshot(slot, "corrupt-both", corrupt=True)
            command = ninja_command("out/login/login.o")
            command[command.index("-c") + 1] = str(ROOT / "tests/xnet_config_runtime_probe.cpp")
            command[command.index("-o") + 1] = str(work / f"probe-{phase}.o")
            command[command.index("-MF") + 1] = str(work / f"probe-{phase}.d")
            run(*command, f"-DCONFIG_PROBE_PHASE={phase}", f"-DCONFIG_PROBE_PORT={listener.getsockname()[1]}", cwd=ROOT)
            command = ninja_command("out/login.elf")
            command[command.index("-o") + 1] = str(work / f"probe-{phase}.elf")
            command[command.index("out/login/login.o")] = str(work / f"probe-{phase}.o")
            run(*command, cwd=ROOT)
            run("mcopy", "-o", "-i", image, work / f"probe-{phase}.elf", "::/apps/system/login/login.elf")
            serial = work / f"serial-{phase}.log"
            qemu = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
                    "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
                    "-serial", "file:" + str(serial), "-nic", "user,model=e1000",
                    "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback", "-device", "ahci,id=ahci",
                    "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
            (work / f"command-{phase}.json").write_text(json.dumps(qemu, indent=2) + "\n")
            with (work / f"qemu-{phase}.log").open("w") as output:
                process = subprocess.Popen(qemu, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                           cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})
                start, entered = time.monotonic(), False
                try:
                    while process.poll() is None and time.monotonic() - start < 180:
                        content = serial.read_text(errors="replace") if serial.exists() else ""
                        assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                        if not entered and time.monotonic() - start > 8:
                            process.stdin.write("sendkey ret\n"); process.stdin.flush(); entered = True
                        if "XNET_CONFIG_RUNTIME COMPLETE" in content:
                            assert f"XNET_CONFIG_RUNTIME COMPLETE phase={phase} failures=0" in content, content[-16000:]
                            assert "XNET_CONFIG_RUNTIME FAIL" not in content, content[-16000:]
                            break
                        time.sleep(0.15)
                    else:
                        raise AssertionError("config probe did not complete: " + str(serial))
                    time.sleep(2)
                    content = serial.read_text(errors="replace")
                    assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                    process.stdin.write("quit\n"); process.stdin.flush(); process.wait(timeout=10)
                    assert process.returncode == 0
                finally:
                    if process.poll() is None: process.kill(); process.wait(timeout=5)
            counts.append(content.count("XNET_CONFIG_RUNTIME PASS"))
            print(f"phase {phase}: PASS ({counts[-1]} checks)", flush=True)
            if phase == 1: snapshot(0, "static-saved")
            if phase == 3: snapshot(1, "dhcp-restored")
            if phase == 5: snapshot(0, "disabled-restored")
            assert not errors, errors
        assert len(echoes) == 6, echoes
        result = {"result": "PASS", "boots": 6, "passes": sum(counts), "per_boot": counts,
                  "tcp_echoes": len(echoes), "stopped_via_host_quit": True, "post_exit_observed": True,
                  "directory": str(work)}
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)
    finally:
        stop.set(); listener.close()


if __name__ == "__main__":
    main()
