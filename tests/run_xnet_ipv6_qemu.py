# SPDX-License-Identifier: Apache-2.0
"""Exercise the production IPv6 stack on dual-stack and IPv6-only user networks."""
import json
import os
from pathlib import Path
import socket
import struct
import sys
import subprocess
import tempfile
import threading
import time

from run_native_ext4_qemu import ROOT, ninja_command, run
from xnet_local_peers import LocalPeers


def main():
    work = Path(tempfile.mkdtemp(prefix="xj380-ipv6-qemu-"))
    print("IPv6 QEMU workspace:", work, flush=True)
    # libslirp only advertises RDNSS if its host resolver has an IPv6 server.
    # This bind exists solely in our private mount namespace; the host's
    # resolver file and mounts are never edited or propagated.
    (work / "resolv.conf").write_text("nameserver ::1\n")
    run("mount", "--bind", work / "resolv.conf", "/etc/resolv.conf")
    tcp = socket.socket(socket.AF_INET6); tcp.bind(("::1", 0)); tcp.listen(8); tcp.settimeout(360)
    udp = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM); udp.bind(("::1", 0)); udp.settimeout(360)
    peers = LocalPeers(work, ipv6=True)
    dns = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
    dns.bind(("::1", 53)); dns.settimeout(0.2)
    stopped = threading.Event()
    errors, replies, questions = [], [], []
    config = '#pragma once\nstatic const char probe_ca[] = R"CA(' + peers.ca.decode() + ')CA";\n'
    for name, port in peers.ports.items(): config += f"#define PROBE_{name.upper()}_PORT {port}\n"
    (work / "ipv6_probe_config.h").write_text(config)

    def dns_peer():
        while not stopped.is_set():
            try: packet, peer = dns.recvfrom(4096)
            except socket.timeout: continue
            except OSError: return
            try:
                offset, labels = 12, []
                while packet[offset]:
                    length = packet[offset]; offset += 1
                    labels.append(packet[offset:offset + length].decode("ascii")); offset += length
                offset += 1
                qtype, qclass = struct.unpack("!HH", packet[offset:offset + 4]); offset += 4
                name = ".".join(labels).lower(); questions.append((name, qtype))
                answer = b""
                if qclass == 1 and name in ("v6.test", "fallback.test"):
                    if qtype == 28: answer = socket.inet_pton(socket.AF_INET6, "fd58:4a38::2")
                    elif qtype == 1 and name == "fallback.test": answer = socket.inet_pton(socket.AF_INET, "10.0.2.99")
                header = struct.pack("!HHHHHH", struct.unpack("!H", packet[:2])[0], 0x8180, 1, bool(answer), 0, 0)
                response = header + packet[12:offset]
                if answer: response += b"\xc0\x0c" + struct.pack("!HHIH", qtype, 1, 1, len(answer)) + answer
                dns.sendto(response, peer)
            except Exception as error: errors.append(repr(error))
    threading.Thread(target=dns_peer, daemon=True).start()

    def tcp_peer():
        try:
            for _ in range(3):
                connection, _ = tcp.accept()
                with connection:
                    connection.settimeout(20)
                    data = b""
                    while len(data) < 13:
                        part = connection.recv(4096)
                        if not part: break
                        data += part
                    assert data == b"ipv6\0binary\xff\0", data
                    connection.sendall(data); replies.append("tcp6")
        except Exception as error: errors.append(repr(error))

    def udp_peer():
        try:
            for _ in range(3):
                for expected, reply in ((b"ipv6\0binary\xff\0", b"ipv6\0binary\xff\0"),
                                        (b"", b""), (b"truncate", b"x" * 100)):
                    data, peer = udp.recvfrom(4096)
                    assert data == expected, data
                    udp.sendto(reply, peer); replies.append("udp6")
        except Exception as error: errors.append(repr(error))
    for target in (tcp_peer, udp_peer): threading.Thread(target=target, daemon=True).start()
    cases = []
    try:
        previous_disk = None
        for name, ipv4, reuse in (("dual", True, False), ("ipv6-only", False, False),
                                 ("ipv6-reboot", False, True)):
            case = work / name; case.mkdir()
            compile = ninja_command("out/login/login.o")
            compile[compile.index("-c") + 1] = str(ROOT / "tests/xnet_ipv6_runtime_probe.cpp")
            compile[compile.index("-o") + 1] = str(case / "probe.o")
            compile[compile.index("-MF") + 1] = str(case / "probe.d")
            run(*compile, f"-DIPV6_TCP_PORT={tcp.getsockname()[1]}", f"-DIPV6_UDP_PORT={udp.getsockname()[1]}",
                f"-DIPV6_WITH_IPV4={int(ipv4)}", f"-DIPV6_EXPECT_SAVED={int(reuse)}", "-I", work, cwd=ROOT)
            link = ninja_command("out/login.elf")
            link[link.index("-o") + 1] = str(case / "probe.elf")
            link[link.index("out/login/login.o")] = str(case / "probe.o")
            run(*link, cwd=ROOT)
            disk = case / "system.img"
            run("cp", "--reflink=auto", "--sparse=always", "--", previous_disk if reuse else ROOT / "XJ380.img", disk)
            for source, destination in ((ROOT / "out/kernel.krl", "::/system/kernel.krl"),
                                        (ROOT / "out/netserver.sys", "::/system/mod/netserver.sys"),
                                        (ROOT / "out/e1000.sys", "::/system/mod/e1000.sys"),
                                        (case / "probe.elf", "::/apps/system/login/login.elf")):
                run("mcopy", "-o", "-i", str(disk) + "@@1048576", source, destination)
            serial = case / "serial.log"
            network = ("user,id=net0,ipv6=on,ipv6-net=fd58:4a38::/64,ipv6-host=fd58:4a38::2,"
                       "ipv6-dns=fd58:4a38::3,ipv4=" + ("on" if ipv4 else "off"))
            command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
                       "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
                       "-serial", "file:" + str(serial), "-netdev", network, "-device", "e1000,netdev=net0",
                       "-object", f"filter-dump,id=capture,netdev=net0,file={case / 'network.pcap'}",
                       "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback", "-device", "ahci,id=ahci",
                       "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
            (case / "command.json").write_text(json.dumps(command, indent=2) + "\n")
            with (case / "qemu.log").open("w") as output:
                process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                           cwd=ROOT, env={**os.environ, "TMPDIR": str(case)})
                started, entered = time.monotonic(), False
                try:
                    while process.poll() is None and time.monotonic() - started < 180:
                        content = serial.read_text(errors="replace") if serial.exists() else ""
                        assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                        assert "Failed to load kernel module: netserver" not in content, content[-12000:]
                        if not entered and time.monotonic() - started > 8:
                            process.stdin.write("sendkey ret\n"); process.stdin.flush(); entered = True
                        if "XNET_IPV6 COMPLETE" in content:
                            assert "XNET_IPV6 COMPLETE failures=0" in content, content[-16000:]
                            assert not errors, errors
                            break
                        time.sleep(0.15)
                    else: raise AssertionError("IPv6 probe incomplete: " + str(serial))
                    time.sleep(2)
                    assert "Page fault virtual address (cr2)" not in serial.read_text(errors="replace")
                    process.stdin.write("quit\n"); process.stdin.flush(); process.wait(timeout=10)
                    assert process.returncode == 0
                finally:
                    if process.poll() is None: process.kill(); process.wait(timeout=5)
            previous_disk = disk
            cases.append({"network": case.name, "passes": content.count("XNET_IPV6 PASS"), "serial": str(serial)})
            print(cases[-1], flush=True)
        assert len(replies) == 12, replies
        assert ("v6.test", 28) in questions and ("fallback.test", 28) in questions, questions
        assert len(peers.requests) >= 12 and not peers.errors, peers.errors
        result = {"result": "PASS", "cases": cases, "host_replies": replies, "dns_questions": questions, "http_requests": len(peers.requests)}
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)
    finally:
        stopped.set(); dns.close(); tcp.close(); udp.close(); peers.close()


if __name__ == "__main__":
    # Check all three namespace transitions before touching a resolver mount or
    # loopback interface. An internal argument cannot bypass that isolation.
    key = "XNET_IPV6_TEST_PARENT_NS"
    current = {name: os.readlink(f"/proc/self/ns/{name}") for name in ("user", "net", "mnt")}
    parent = os.environ.pop(key, None)
    if parent is None:
        os.environ[key] = json.dumps(current)
        os.execvp("unshare", ["unshare", "--user", "--map-root-user", "--net", "--mount",
                              "--propagation", "private", sys.executable, str(Path(__file__).resolve())])
    parent = json.loads(parent)
    if set(parent) != set(current) or any(parent[name] == current[name] for name in current):
        raise RuntimeError("IPv6 test requires fresh private user, network and mount namespaces")
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    main()
