#!/usr/bin/env python3
"""Run unchanged Node.js with default JIT and a host-accessible HTTP server in XJ380."""
import argparse
import concurrent.futures
import http.client
import importlib.util
import json
import mmap
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import sys
import time
import uuid

from run_busyterm_qemu import TerminalVM, partition, read_result
from run_browser_qemu import read_ppm
from run_native_ext4_qemu import ROOT
import qemu_http_client

sys.path.insert(0, str(ROOT))
from tools import node_runtime, ninja_build as build
from tools.build_guard import require_unlocked


class NodeVM(TerminalVM):
    def monitor(self, command):
        response = super().monitor(command)
        # QEMU acknowledges injected PS/2 events before the guest drains them.
        # Pace mouse packets under single-CPU TCG as we already pace keyboard
        # input; queued deltas otherwise coalesce and a menu click lands short.
        if command.startswith(("mouse_move ", "mouse_button ")):
            time.sleep(.10)
        return response


def prepare(stage, run_id, reuse, before_http=""):
    if not reuse:
        build.stage_full_system(stage, include_linux_compat=False)
    shutil.copy2(ROOT / "out/kernel.krl", stage / "system/kernel.krl")
    lock = node_runtime.load_lock()
    node_runtime.stage(stage, node_runtime.cache_path(), node_runtime.package_cache(), lock)
    node_runtime.validate(stage, lock)
    build.verify_terminal_runtime(stage)
    home = stage / "users/runtimeprobe"
    (home / "desktop").mkdir(parents=True, exist_ok=True)
    shutil.copy2(ROOT / "out/busyterm.elf", home / "desktop/busyterm.elf")
    (home / "desktop_icons.dat").write_bytes(struct.pack("<III256si", 0x49434f4e, 1, 1, b"busyterm.elf", 62))
    def account(name, kind, password):
        return struct.pack("<64si7?5xQQi64s4x", name.encode(), kind, *([True] * 7), 0, 0, 0, password.encode())
    (stage / "system/config/usereg.dat").write_bytes(
        struct.pack("<i4x", 2) + account("Root", 0, "") + account("runtimeprobe", 2, "node123") + bytes(168 * 126))
    settings = stage / "settings.json"
    preferences = json.loads(settings.read_text()) if settings.exists() else {"input_method": {}}
    preferences.setdefault("input_method", {})["mode"] = "en"
    settings.write_text(json.dumps(preferences, ensure_ascii=False) + "\n")
    # Only this owned image receives credentials and the probe startup script.
    # There are no JIT-disabling flags, preloads, or replacement Node binaries.
    (home / ".bashrc").write_text(
        "if [ ! -f /users/runtimeprobe/.node-started ]; then\n"
        "  : > /users/runtimeprobe/.node-started\n"
        "  unset NODE_OPTIONS LD_PRELOAD LD_LIBRARY_PATH\n"
        "  export LC_ALL=C.UTF-8\n"
        "  node --version > /users/runtimeprobe/version.txt 2>&1\n"
        "  printf '%s\\n' $? > /users/runtimeprobe/version.status\n"
        "  node /apps/nodejs24/smoke.js /users/runtimeprobe > /users/runtimeprobe/script.txt 2> /users/runtimeprobe/script.stderr\n"
        "  node_script_status=$?\n"
        "  printf '%s\\n' $node_script_status > /users/runtimeprobe/script.status\n"
        "  if [ $node_script_status = 0 ]; then\n"
        "    node --trace-opt --trace-deopt /apps/nodejs24/smoke.js /users/runtimeprobe "
        "> /users/runtimeprobe/jit.txt 2> /users/runtimeprobe/jit.stderr\n"
        "    printf '%s\\n' $? > /users/runtimeprobe/jit.status\n"
        + before_http +
        f"    node /apps/nodejs24/http.js /users/runtimeprobe {run_id} "
        "> /users/runtimeprobe/http.txt 2> /users/runtimeprobe/http.stderr\n"
        "    printf '%s\\n' $? > /users/runtimeprobe/http.status\n"
        "  fi\n"
        f"  printf 'NODE_%s %s\\n' DONE {run_id} > /users/runtimeprobe/done.txt\n"
        "fi\n")


def request(port, path, token, source_ports=None):
    connection = qemu_http_client.connection(port, 20, source_ports)
    try:
        connection.request("GET", path)
        response = connection.getresponse()
        value = json.loads(response.read())
        if (response.status != 200 or value.get("token") != token or value.get("path") != path or
                value.get("runtime") != "v24.22.3"):
            raise AssertionError("unexpected guest HTTP response: " + repr(value))
        return value
    finally:
        connection.close()


def boot(image, folder, run_id, cpus, timeout, gui, service_probe=None):
    folder.mkdir()
    vm = NodeVM(folder)
    vm.http_source_ports = qemu_http_client.SourcePorts()
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "2048", "-smp", str(cpus),
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor",
               f"unix:{folder}/hmp.sock,server=on,wait=off", "-no-reboot", "-serial", "file:" + str(folder / "serial.log"),
               "-gdb", f"unix:{folder}/gdb.sock,server=on,wait=off",
               "-object", "rng-builtin,id=rng0", "-device", "virtio-rng-pci,rng=rng0",
               "-netdev", f"user,id=net0,hostfwd=tcp:127.0.0.1:{port}-:18080", "-device", "e1000,netdev=net0",
               "-drive", f"if=none,id=system,format=raw,file={image},cache=writeback",
               "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    (folder / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    replies = []
    with image.open("rb") as backing, mmap.mmap(backing.fileno(), 0, access=mmap.ACCESS_READ) as disk, \
            (folder / "qemu.log").open("wb") as output:
        vm.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                      cwd=ROOT, env={**os.environ, "TMPDIR": str(folder)})
        try:
            vm.wait(lambda: "XJ380 Boot Manager" in vm.serial(), 60, "boot-menu")
            if "Root Dir Open Success." not in vm.serial():
                vm.key("ret")
            vm.wait(lambda: "Process Name: login" in vm.serial(), 120, "login")
            next_login_check = 0.0
            def login_ready():
                nonlocal next_login_check
                if time.monotonic() < next_login_check:
                    return False
                next_login_check = time.monotonic() + 2
                width, height, pixels = read_ppm(vm.screenshot("login-ready"))
                if (width, height) != (1280, 768):
                    return False
                # Wait for the real password control to be drawn. Process
                # publication can precede window creation on a busy TCG guest.
                return all(min(pixels[(182 * width + x) * 3:(182 * width + x) * 3 + 3]) > 220
                           for x in (155, 380))
            vm.wait(login_ready, 120, "login-password-control")
            vm.click(210, 180)
            time.sleep(2)
            for character in "node123":
                vm.key(character)
                time.sleep(.8)
            vm.key("ret")
            vm.wait(lambda: "Process login exit" in vm.serial(), 90, "password-login")
            time.sleep(3)
            vm.click(1175, 287, double=True)
            vm.wait_shell("busyterm: bash ready", 1, False)
            if service_probe:
                service_probe(vm, disk, port, run_id, timeout)
            done = f"NODE_DONE {run_id}\n".encode()
            ready = f"NODE_HTTP_READY {run_id}\n".encode()
            vm.wait(lambda: disk.find(ready) >= 0 or disk.find(done) >= 0, timeout, "node-script-and-http-start")
            if disk.find(ready) >= 0:
                # Separate TCP connections include concurrent accepts and make
                # responses carry a nonce supplied only to the guest process.
                with concurrent.futures.ThreadPoolExecutor(max_workers=4) as workers:
                    replies = list(workers.map(lambda i: request(port, "/probe/" + str(i), run_id,
                                                               vm.http_source_ports), range(8)))
                if gui:
                    # Use the ordinary terminal menu and type a launch in that
                    # terminal. This also exercises keyboard dispatch while
                    # HTTP is active, without relying on a TCG double-click.
                    vm.click(363, 10)
                    vm.wait(lambda: "Process Name: shell" in vm.serial(), 60, "native-terminal")
                    time.sleep(2)
                    vm.line("/apps/busyterm/busyterm.elf")
                    vm.wait_shell("busyterm: bash ready", 2, False)
                    vm.screenshot("second-terminal-with-http-active")
                    vm.click(335, 10)
                    vm.wait(lambda: "Process Name: ctrlmenu" in vm.serial(), 40, "control-center")
                    next_control_check = 0.0
                    def control_ready():
                        nonlocal next_control_check
                        if time.monotonic() < next_control_check:
                            return False
                        next_control_check = time.monotonic() + 2
                        width, height, pixels = read_ppm(vm.screenshot("control-center-ready"))
                        if (width, height) != (1280, 768):
                            return False
                        def pixel(x, y):
                            return pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]
                        # The fullscreen app first publishes a white surface.
                        # Require its header glyphs and settings sidebar to be
                        # painted before treating process publication as usable UI.
                        header = [pixel(x, y) for y in range(24, 80, 2) for x in range(20, 245, 2)]
                        text = sum(min(color) > 220 for color in header)
                        background = sum(max(color) < 80 for color in header)
                        sidebar = [pixel(395, y) for y in (200, 400, 600)]
                        return (text > 50 and background > 100 and
                                all(c[0] < 80 and c[1] > 100 and c[2] > 150 for c in sidebar))
                    vm.wait(control_ready, 120, "control-center-render")
                    vm.click(110, 456)
                    time.sleep(1)
                    vm.wait(control_ready, 120, "control-center-after-input")
                    vm.screenshot("control-center-with-http-active")
                replies.append(request(port, "/shutdown", run_id, vm.http_source_ports))
                (folder / "http-responses.json").write_text(json.dumps(replies, indent=2) + "\n")
            vm.wait(lambda: disk.find(done) >= 0, timeout, "node-exit")
            vm.screenshot("node-complete")
            vm.healthy()
        except Exception:
            if vm.process.poll() is None:
                time.sleep(1)
                vm.screenshot("node-failure")
                vm.monitor("stop")
                diagnostic = ""
                for cpu in range(cpus):
                    diagnostic += vm.monitor("cpu " + str(cpu))
                    registers = vm.monitor("info registers")
                    diagnostic += registers
                    stack = re.search(r"RSP=([0-9a-fA-F]+)", registers)
                    if stack:
                        diagnostic += vm.monitor("x/64gx 0x" + stack[1])
                (folder / "failure-stacks.log").write_text(diagnostic)
            raise
        finally:
            (folder / "http-source-ports.json").write_text(json.dumps(vm.http_source_ports.snapshot()) + "\n")
            if vm.process.poll() is None:
                vm.monitor("quit")
                vm.process.wait(timeout=15)
    assert vm.process.returncode == 0, "QEMU did not exit normally"
    return replies


def inspect(evidence, lock, replies):
    home = evidence / "runtimeprobe"
    def text(name):
        return (home / name).read_text(errors="replace").strip()
    report = {name: text(name + ".txt") for name in ("version", "script", "jit", "http")
              if (home / (name + ".txt")).exists()}
    report["exit_status"] = {name: text(name + ".status") for name in ("version", "script", "jit", "http")
                             if (home / (name + ".status")).exists()}
    report["stderr"] = {name: text(name + ".stderr") for name in ("script", "jit", "http")
                        if (home / (name + ".stderr")).exists()}
    (evidence / "guest-output.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n")
    assert all(report["exit_status"].get(name) == "0" for name in ("version", "script", "jit", "http")), report
    assert report["version"] == "v" + lock["version"], report
    assert len(report["stderr"]) == 3 and not any(report["stderr"].values()), report
    for name in ("script", "jit"):
        assert "NODE_SCRIPT_PASS" in report[name].splitlines(), report
        for case in ("script", "timers", "files", "crypto"):
            assert ("CASE_PASS " + case) in report[name].splitlines(), report
    report["jit_compilations"] = [line for line in report["jit"].splitlines()
                                  if "xj380HotLoop" in line and "completed optimizing" in line]
    assert report["jit_compilations"], "no completed optimization of the executed probe method"
    assert text("node-data.txt") == "Node.js on XJ380: 中文", report
    assert len(replies) == 9 and text("http-count.txt") == "9", report
    assert sorted(value["requests"] for value in replies) == list(range(1, 10)), replies
    report["http_responses"] = replies
    assert "NODE_HTTP_PASS requests=9" in report["http"].splitlines(), report
    return report


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", required=True, type=Path)
    parser.add_argument("--cpus", type=int, choices=(1, 4), default=4)
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--gui-regression", action="store_true")
    parser.add_argument("--reuse-stage", action="store_true")
    args = parser.parse_args()
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    stage, image = evidence / "stage", evidence / "node.img"
    if (stage.exists() and not args.reuse_stage) or (args.reuse_stage and not (evidence / "run-id").is_file()):
        parser.error("use an empty artifact directory, or --reuse-stage for this runner's owned stage")
    if (evidence / "boot").exists():
        parser.error("boot evidence already exists; preserve it and choose a fresh artifact directory")
    lock = node_runtime.load_lock()
    run_id = uuid.uuid4().hex
    result = {"status": "FAIL", "node": lock["version"], "cpus": args.cpus,
              "archive_sha256": lock["sha256"], "default_jit": True, "gui_regression": args.gui_regression}
    try:
        prepare(stage, run_id, args.reuse_stage)
        (evidence / "run-id").write_text(run_id + "\n")
        result["kernel_sha256"] = node_runtime.digest(stage / "system/kernel.krl")
        result["node_sha256"] = node_runtime.digest(stage / lock["home"] / "bin/node")
        spec = importlib.util.spec_from_file_location("node_images", ROOT / "OpenXJ380/tools/make_disk_image.py")
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem="ext4", size_mib=706, esp_mib=64)
        try:
            replies = boot(image, evidence / "boot", run_id, args.cpus, args.timeout, args.gui_regression)
        finally:
            root = evidence / "root.img"
            partition(image, root)
            subprocess.run(["debugfs", "-R", "rdump /users/runtimeprobe " + str(evidence), str(root)],
                           check=True, capture_output=True)
        result.update(inspect(evidence, lock, replies))
        result["status"] = "PASS"
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        (evidence / "result.json").write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n")
        print(json.dumps(result, ensure_ascii=False, indent=2), flush=True)


if __name__ == "__main__":
    main()
