# SPDX-License-Identifier: Apache-2.0
"""Run the native user ABI against local echo peers on a disposable FAT image.

Requires ninja all and a FAT32 fixture (use --image for a separate image). Only a clone is changed. The guest
is stopped through the host monitor after its user probe completes; this test
makes no clean guest-shutdown claim and never contacts an internet service.
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time

from run_native_ext4_qemu import ROOT, ninja_command, run


def stage_wifi_profile_probe(work, volume):
    directory = "::/config/network"
    if subprocess.run(["mdir", "-i", volume, directory], capture_output=True, check=False).returncode:
        run("mmd", "-i", volume, directory)
    profile = b"ssid=XJ380-test-fixture\npsk=fixture-not-a-real-password\n"
    path = directory + "/wifi.conf"
    (work / "wifi.conf").write_bytes(profile)
    run("mcopy", "-o", "-i", volume, work / "wifi.conf", path)
    record = directory + "/wifi.0.cfg"
    (work / "wifi.0.cfg").write_bytes(b"synthetic private record")
    run("mcopy", "-o", "-i", volume, work / "wifi.0.cfg", record)
    # /config/network is private as a whole. Use a public path to check that
    # ordinary file reads are working in the same guest process.
    control = work / "xnet-profile-guard.txt"
    control.write_bytes(b"access control fixture\n")
    run("mcopy", "-o", "-i", volume, control, "::/etc/" + control.name)
    alias = subprocess.check_output(["mshortname", "-i", volume, path], text=True).strip()
    assert alias.startswith("::/") and alias.casefold() != path.casefold(), (path, alias)
    assert subprocess.check_output(["mtype", "-i", volume, alias]) == profile, alias
    # Keep the actual guest parent spelling so lookup reaches the short leaf name.
    short_record = subprocess.check_output(["mshortname", "-i", volume, record], text=True).strip()
    assert short_record.startswith("::/") and short_record.casefold() != record.casefold()
    return profile, "/config/network/" + alias.rsplit("/", 1)[1], "/config/network/" + short_record.rsplit("/", 1)[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--artifacts", type=Path, default=ROOT / "out")
    parser.add_argument("--entry", choices=("login", "shell"), default="login")
    parser.add_argument("--nic", choices=("e1000", "rtl8139", "virtio-net-pci"), default="e1000")
    parser.add_argument("--builtin-xhci", choices=("0", "1"), default=os.environ.get("BUILTIN_XHCI", "1"))
    parser.add_argument("--usb", action="store_true", help="also exercise the shared xHCI controller and HID worker")
    parser.add_argument("--stress", action="store_true", help="also exchange 512 KiB TCP and 384 large UDP datagrams")
    parser.add_argument("--wifi-profile-guard", action="store_true", help="check application access to a dummy Wi-Fi profile")
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--virtio-rx-queue-size", type=int, help="test a particular legacy VirtIO RX queue size")
    args = parser.parse_args()
    if args.virtio_rx_queue_size is not None:
        size = args.virtio_rx_queue_size
        if args.nic != "virtio-net-pci" or not 0 < size <= 32768 or size & (size - 1):
            parser.error("--virtio-rx-queue-size requires virtio-net-pci and a power of two from 1 to 32768")
    image, artifacts = args.image.resolve(strict=True), args.artifacts.resolve(strict=True)
    with image.open("rb") as stream:
        stream.seek(1048576 + 82)
        assert stream.read(8) == b"FAT32   ", "use a disposable VDISK_FS=fat32 fixture with --image"
    spec = importlib.util.spec_from_file_location("kernel_modules", ROOT / "OpenXJ380/tools/kernel_modules.py")
    modules = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(modules)
    work = Path(tempfile.mkdtemp(prefix="xj380-xnet-qemu-"))
    print("XNet QEMU workspace:", work, flush=True)
    tcp = socket.socket()
    tcp.bind(("127.0.0.1", 0))
    tcp.listen()
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind(("127.0.0.1", 0))
    tcp_port, udp_port = tcp.getsockname()[1], udp.getsockname()[1]
    tcp.settimeout(args.timeout)
    udp.settimeout(args.timeout)
    errors = []
    counts = {"tcp_bytes": 0, "udp_empty": 0, "udp_truncated": 0, "tcp_stress_bytes": 0, "udp_stress_packets": 0}

    def tcp_peer():
        try:
            connection, _ = tcp.accept()
            with connection:
                connection.settimeout(30)
                expected = b"XNet\0binary\xff\0"
                payload = b""
                while len(payload) < len(expected):
                    part = connection.recv(4096)
                    if not part:
                        break
                    payload += part
                assert payload == expected, payload
                counts["tcp_bytes"] = len(payload)
                connection.sendall(payload)
                if args.stress:
                    for sequence in range(128):
                        block = bytearray()
                        while len(block) < 4096:
                            part = connection.recv(4096 - len(block))
                            assert part, "guest closed during bulk transfer"
                            block.extend(part)
                        assert block == bytes((i * 29 + sequence * 17) & 255 for i in range(4096))
                        connection.sendall(block)
                        counts["tcp_stress_bytes"] += len(block)
                connection.shutdown(socket.SHUT_WR)
        except Exception as error:
            errors.append(repr(error))

    def udp_peer():
        try:
            packet, peer = udp.recvfrom(2048)
            assert packet == b"", packet
            udp.sendto(b"", peer)
            counts["udp_empty"] += 1
            packet, peer = udp.recvfrom(2048)
            assert packet == b"truncate", packet
            udp.sendto(b"u" * 100, peer)
            counts["udp_truncated"] += 1
            if args.stress:
                for sequence in range(384):
                    packet, peer = udp.recvfrom(2048)
                    expected = sequence.to_bytes(4, "little") + bytes((i * 7 + sequence * 13) & 255 for i in range(4, 1200))
                    assert packet == expected, (sequence, len(packet))
                    udp.sendto(packet, peer)
                    counts["udp_stress_packets"] += 1
        except Exception as error:
            errors.append(repr(error))

    for target in (tcp_peer, udp_peer):
        threading.Thread(target=target, daemon=True).start()
    disk = work / "system.img"
    run("cp", "--reflink=auto", "--sparse=always", "--", image, disk)
    volume = str(disk) + "@@1048576"
    compile_command = ninja_command("out/login/login.o")
    compile_command[compile_command.index("-c") + 1] = str(ROOT / "tests/xnet_runtime_probe.cpp")
    compile_command[compile_command.index("-o") + 1] = str(work / "probe.o")
    compile_command[compile_command.index("-MF") + 1] = str(work / "probe.d")
    compile_command += [f"-DXNET_PROBE_TCP_PORT={tcp_port}", f"-DXNET_PROBE_UDP_PORT={udp_port}"]
    if args.stress:
        compile_command.append("-DXNET_PROBE_STRESS=1")
    if args.wifi_profile_guard:
        profile, alias, record_alias = stage_wifi_profile_probe(work, volume)
        compile_command += [f'-DXNET_PROBE_WIFI_ALIAS="{alias}"', f'-DXNET_PROBE_WIFI_RECORD_ALIAS="{record_alias}"']
    run(*compile_command, cwd=ROOT)
    link_command = ninja_command("out/login.elf")
    link_command[link_command.index("-o") + 1] = str(work / "probe.elf")
    link_command[link_command.index("out/login/login.o")] = str(work / "probe.o")
    run(*link_command, cwd=ROOT)
    for name in (*modules.MODULE_NAMES, "graphics"):
        for suffix in (".sys", ".km"):
            subprocess.run(["mdel", "-i", volume, "::/system/mod/" + name + suffix],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
    module_names = modules.module_artifacts(args.builtin_xhci == "1")
    if args.entry == "login":
        module_names.append("graphics.sys")
    replacements = [(artifacts / "kernel.krl", "::/system/kernel.krl"),
                    (work / "probe.elf", f"::/apps/system/{args.entry}/{args.entry}.elf")]
    replacements.extend((artifacts / name, "::/system/mod/" + name) for name in module_names)
    for source, destination in replacements:
        run("mcopy", "-o", "-i", volume, source, destination)
    serial = work / "serial.log"
    nic_args = ["-nic", "user,model=" + args.nic]
    if args.virtio_rx_queue_size:
        size = args.virtio_rx_queue_size
        nic_args = ["-netdev", "user,id=net0", "-device",
                    f"virtio-net-pci,netdev=net0,disable-modern=on,rx_queue_size={size},tx_queue_size=256"]
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
               "-serial", "file:" + str(serial)] + nic_args + [
               "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback",
               "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    if args.usb:
        command += ["-device", "qemu-xhci,id=xhci", "-device", "usb-mouse,bus=xhci.0"]
    (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    with (work / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                   cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})
        started = time.monotonic()
        entered = False
        try:
            while process.poll() is None and time.monotonic() - started < args.timeout:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                assert "Undefined symbol:" not in content, content[-12000:]
                assert "Failed to load kernel module: netserver" not in content, content[-12000:]
                if not entered and time.monotonic() - started > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if "XNET_RUNTIME COMPLETE" in content:
                    assert "XNET_RUNTIME COMPLETE failures=0" in content, content[-16000:]
                    assert "XNET_RUNTIME FAIL" not in content, content[-16000:]
                    assert not errors, errors
                    assert counts["udp_empty"] == counts["udp_truncated"] == 1, counts
                    if args.stress:
                        assert counts["tcp_stress_bytes"] == 512 * 1024 and counts["udp_stress_packets"] == 384, counts
                    if args.virtio_rx_queue_size:
                        assert f"legacy queues rx={size} tx=256 header=10" in content, content[-16000:]
                    if args.usb and args.builtin_xhci == "0":
                        assert "Loaded kernel module: xhci" in content, content[-16000:]
                    break
                time.sleep(0.15)
            else:
                raise AssertionError("native probe did not complete: " + str(serial))
            # Let the ordinary user exit/reaper and late stack callbacks run.
            time.sleep(2)
            content = serial.read_text(errors="replace")
            assert "Page fault virtual address (cr2)" not in content, content[-12000:]
            assert "XNET_RUNTIME FAIL" not in content, content[-12000:]
            process.stdin.write("quit\n")
            process.stdin.flush()
            process.wait(timeout=10)
            assert process.returncode == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            tcp.close()
            udp.close()
    if args.wifi_profile_guard:
        assert "Loaded kernel module: wifi" in content, content[-12000:]
        assert subprocess.check_output(["mtype", "-i", volume, "::/config/network/wifi.conf"]) == profile
        assert subprocess.check_output(["mtype", "-i", volume, "::/config/network/wifi.0.cfg"]) == b"synthetic private record"
    result = {"result": "PASS", "passes": content.count("XNET_RUNTIME PASS"), "failures": 0,
              "host_peers": counts, "serial": str(serial), "stopped_via_host_quit": True,
              "post_exit_observed": True, "nic": args.nic, "entry": args.entry,
              "builtin_xhci": args.builtin_xhci, "usb": args.usb, "stress": args.stress,
              "wifi_profile_guard": args.wifi_profile_guard,
              "virtio_rx_queue_size": args.virtio_rx_queue_size}
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
