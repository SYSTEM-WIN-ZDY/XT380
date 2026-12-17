#!/usr/bin/env python3
"""Compile/package the Java service in XJ380, check peers, processes, JIT and GUI."""
import argparse
import concurrent.futures
import hashlib
import http.client
import importlib.util
import json
from pathlib import Path
import shlex
import shutil
import socket
import subprocess
import time
import uuid

import java_service
import jdk_regression
import run_jdk_qemu as jdk


def response(port, token, path, method="GET", body=b""):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
    try:
        connection.request(method, path, body, {"X-Probe": token, "Content-Type": "text/plain; charset=utf-8"})
        reply = connection.getresponse()
        content = reply.read().decode()
        fields = content.split("\n", 4)
        assert reply.status == 200 and len(fields) == 5
        assert fields[:3] == [token, method, path] and fields[4] == body.decode(), content[:300]
        assert "mixed" in reply.getheader("X-Java-VM", ""), "HTTP server JIT disabled"
        assert reply.getheader("X-Java-Version") == "17.0.21", "wrong HTTP Java version"
        return {"path": path, "method": method, "count": int(fields[3]), "token": fields[0],
                "bytes": len(body), "sha256": hashlib.sha256(body).hexdigest(),
                "vm": reply.getheader("X-Java-VM"), "version": reply.getheader("X-Java-Version")}
    finally:
        connection.close()


def prepare(stage, work, token, fixture):
    jdk.prepare(stage, work, "mixed", False, False, False)
    home = stage / "users/runtimeprobe"
    assert not (home / "service-out").exists(), "service classes/JAR/data must not exist before boot"
    shutil.copy2(fixture.directory / "ca.pem", home / "fixture-ca.pem")
    jdk_regression.build_signal_probe(jdk.ROOT / "tests/linux_signal_async.S", home / "linux-signal-async")
    hosts = stage / "etc/hosts"
    hosts.parent.mkdir(exist_ok=True)
    original = hosts.read_text() if hosts.exists() else "127.0.0.1 localhost\n"
    hosts.write_text(original.rstrip() + "\n10.0.2.2 wrong.java.test\n")
    ports = fixture.ports
    command = ["/usr/bin/jdk17-service-regression", "/users/runtimeprobe/service-out", token, "10.0.2.2",
               *(str(ports[name]) for name in ("http", "https", "dns", "tcp")), "/users/runtimeprobe/fixture-ca.pem"]
    script = (
        "if [ ! -f /users/runtimeprobe/.jdk-started ]; then\n"
        "  : > /users/runtimeprobe/.jdk-started\n"
        "  printf 'Running Java network, processes and service checks...\\n'\n"
        "  export PATH=/usr/bin:/bin\n"
        "  unset JAVA_TOOL_OPTIONS JDK_JAVA_OPTIONS CLASSPATH\n"
        "  /users/runtimeprobe/linux-signal-async > /users/runtimeprobe/signal-async.txt 2>&1\n"
        "  printf '%s\\n' $? > /users/runtimeprobe/signal-async.status\n"
        f"  {shlex.join(command)} > /users/runtimeprobe/service.txt 2>&1\n"
        "  printf '%s\\n' $? > /users/runtimeprobe/service.status\n"
        f"  printf 'JDK_%s %s\\n' DONE {token} > /users/runtimeprobe/done.txt\n"
        "fi\n")
    (home / ".bashrc").write_text(script)
    (work / "guest-script.sh").write_text(script)
    return {"kernel_sha256": jdk.jdk_runtime.digest(stage / "system/kernel.krl"),
            "compat_sha256": jdk.jdk_runtime.digest(stage / "usr/lib/jvm/jdk-17/xj380/libxj380jdk17.so"),
            "profile_sha256": jdk.jdk_runtime.digest(stage / "usr/bin/java17"),
            "service_launcher_sha256": jdk.jdk_runtime.digest(stage / "usr/bin/jdk17-service-regression"),
            "sources_sha256": {p.relative_to(stage).as_posix(): jdk.jdk_runtime.digest(p)
                               for p in sorted((stage / "apps/java/service").rglob("*")) if p.is_file()},
            "async_signal_probe_sha256": jdk.jdk_runtime.digest(home / "linux-signal-async"),
            "output_empty_before_boot": True}


def main():
    jdk.require_unlocked(jdk.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--cpus", type=int, choices=(1, 4), default=4)
    parser.add_argument("--timeout", type=int, default=2400)
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--tcg-thread", choices=("multi", "single"), default="multi")
    parser.add_argument("--gui-regression", action="store_true")
    args = parser.parse_args()
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    assert not (evidence / "stage").exists() and not (evidence / "boot").exists(), "choose fresh artifacts"
    token = uuid.uuid4().hex
    result = {"status": "FAIL", "cpus": args.cpus, "token": token, "default_jit": True, "accel": args.accel, "tcg_thread": args.tcg_thread if args.accel == "tcg" else None,
              "tls_verification": True, "gui_regression": args.gui_regression}
    stage, image = evidence / "stage", evidence / "service.img"
    result["qemu_version"] = subprocess.check_output([args.qemu, "--version"], text=True).splitlines()[0]
    replies = []
    try:
        with java_service.Fixture(evidence / "fixture", token) as fixture:
            result.update(prepare(stage, evidence, token, fixture))
            spec = importlib.util.spec_from_file_location("java_service_images",
                jdk.ROOT / "OpenXJ380/tools/make_disk_image.py")
            images = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(images)
            images.build_image(stage, image, filesystem="ext4", size_mib=1090, esp_mib=64)
            with socket.socket() as reservation:
                reservation.bind(("127.0.0.1", 0))
                port = reservation.getsockname()[1]

            def probe(vm, disk):
                ready = ("JAVA_SERVICE_READY " + token + "\n").encode()
                done = ("JDK_DONE " + token + "\n").encode()
                next_scan = 0.0
                def started():
                    nonlocal next_scan
                    vm.healthy()
                    assert "WSOD HALTED" not in vm.serial(), "Java service kernel WSOD"
                    if time.monotonic() < next_scan:
                        return False
                    next_scan = time.monotonic() + 3
                    return (disk.contains("/users/runtimeprobe/service-out/data/http-server.log", ready) or
                            disk.contains("/users/runtimeprobe/done.txt", done))
                vm.wait(started, args.timeout, "java-network-processes-and-http-start")
                assert disk.contains("/users/runtimeprobe/service-out/data/http-server.log", ready), \
                    "guest failed before Java HTTP service start"
                with concurrent.futures.ThreadPoolExecutor(max_workers=4) as workers:
                    replies.extend(workers.map(lambda i: response(port, token, "/probe/" + str(i)), range(8)))
                if args.gui_regression:
                    shells = vm.serial().count("shell: input ready")
                    vm.click(363, 10)
                    vm.wait(lambda: "Process Name: shell" in vm.serial() and
                            vm.serial().count("shell: input ready") > shells, 60, "native-terminal-with-java")
                    vm.line("/apps/busyterm/busyterm.elf")
                    vm.wait_shell("busyterm: bash ready", 2, False)
                    vm.screenshot("second-terminal-with-java-active")
                    vm.click(335, 10)
                    vm.wait(lambda: "Process Name: ctrlmenu" in vm.serial(), 40, "control-center-with-java")
                    time.sleep(2)
                    vm.click(110, 456)
                    vm.screenshot("control-center-with-java-active")
                body = ("Java HTTP 中文\n" + token + "\n").encode() * 3000
                replies.append(response(port, token, "/echo", "POST", body))
                replies.append(response(port, token, "/shutdown"))
                assert {item["count"] for item in replies} == set(range(1, 11)), "lost/repeated HTTP request"
                (evidence / "http-responses.json").write_text(json.dumps(replies, indent=2) + "\n")

            network = ["-object", "rng-builtin,id=rng0", "-device", "virtio-rng-pci,rng=rng0",
                       "-netdev", f"user,id=net0,hostfwd=tcp:127.0.0.1:{port}-:18080",
                       "-device", "e1000,netdev=net0"]
            try:
                jdk.boot(image, evidence / "boot", token, args.cpus, args.timeout, False,
                         qemu=args.qemu, network_args=network, service_probe=probe, accel=args.accel, tcg_thread=args.tcg_thread)
            finally:
                partition = evidence / "root.img"
                jdk.partition(image, partition)
                subprocess.run(["debugfs", "-R", "rdump /users/runtimeprobe " + str(evidence), str(partition)],
                               check=True, capture_output=True)
            home = evidence / "runtimeprobe"
            assert (home / "service.status").read_text().strip() == "0", "guest service launcher failed"
            assert (home / "signal-async.status").read_text().strip() == "0", "asynchronous signal probe failed"
            assert (home / "signal-async.txt").read_text() == (
                "PASS: asynchronous signal preserves GPR x87 MXCSR XMM0-15\n"), "signal context corruption"
            result["async_signal_context"] = "PASS"
            result["service"] = java_service.inspect_outputs(home, token)
            result["fixture_requests"] = fixture.check()
            result["http_responses"] = replies
            result["status"] = "PASS"
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        (evidence / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
