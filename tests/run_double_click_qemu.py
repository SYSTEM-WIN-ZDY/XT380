#!/usr/bin/env python3
"""Check real PS/2 clicks, timed/legacy callbacks and caption maximize/restore."""

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import time

from run_browser_launch_qemu import StockVM
from run_busyterm_qemu import partition
from run_bound_root_qemu import gpt, ESP_TYPE

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools.build_guard import require_unlocked


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


class PipeVM(StockVM):
    """Use the same PS/2 driver without a local network/control socket."""

    def __init__(self, work):
        super().__init__(work)
        self.monitor_buffer = b""
        self.monitor_ready = False

    def monitor(self, command):
        def prompt():
            deadline = time.monotonic() + 10
            while b"(qemu)" not in self.monitor_buffer:
                if time.monotonic() >= deadline:
                    raise TimeoutError("HMP response timeout: " + command)
                if not select.select([self.process.stdout], [], [], .1)[0]:
                    continue
                block = os.read(self.process.stdout.fileno(), 8192)
                if not block:
                    raise RuntimeError("HMP exited before response: " + command)
                self.monitor_buffer += block
            end = self.monitor_buffer.index(b"(qemu)") + len(b"(qemu)")
            response, self.monitor_buffer = self.monitor_buffer[:end], self.monitor_buffer[end:]
            with (self.work / "hmp.log").open("ab") as log:
                log.write(response)
            return response.decode(errors="replace")
        if not self.monitor_ready:
            prompt()
            self.monitor_ready = True
        self.timeline.append({"command": command, "host_ns": time.monotonic_ns()})
        self.process.stdin.write(command.encode() + b"\n")
        self.process.stdin.flush()
        return prompt()


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--base-image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--kernel", type=Path, default=ROOT / "out/kernel.krl")
    parser.add_argument("--graphics-module", type=Path, default=ROOT / "out/graphics.sys")
    args = parser.parse_args()
    work = args.artifact_dir.resolve()
    work.mkdir(parents=True, exist_ok=False)
    base = args.base_image.resolve(strict=True)
    result = {"status": "RUNNING", "scope": "native input regression", "base_sha256": digest(base),
              "kernel_sha256": digest(args.kernel), "graphics_sha256": digest(args.graphics_module)}
    subprocess.run(["clang++", "-O2", "-std=c++17", "-ffreestanding", "-fno-builtin", "-fno-pie",
                    "-fno-stack-protector", "-fno-exceptions", "-fno-rtti", "-mno-red-zone", "-nostdinc",
                    "-I", str(ROOT / "user/xapi/include"), "-I", str(ROOT / "include"), "-c",
                    str(ROOT / "tests/double_click_guest.cpp"), "-o", str(work / "probe.o")], check=True)
    subprocess.run(["ld", "-Ttext=0x400000", "-e", "_start", "--build-id=none", "-z", "noexecstack",
                    str(work / "probe.o"), "-o", str(work / "probe.elf")], check=True)
    disk, root = work / "system.img", work / "root.img"
    subprocess.run(["cp", "--reflink=auto", "--sparse=always", "--", str(base), str(disk)], check=True)
    offset = partition(disk, root)
    for source, destination in ((args.kernel, "/system/kernel.krl"),
                                (args.graphics_module, "/system/mod/graphics.sys"),
                                (work / "probe.elf", "/apps/system/login/login.elf")):
        for command in ("rm " + destination, f"write {source.resolve()} {destination}",
                        f"set_inode_field {destination} mode 0100755"):
            output = subprocess.run(["debugfs", "-w", "-R", command, str(root)], check=True,
                                    capture_output=True, text=True)
            if command.startswith("write ") and "Allocated inode:" not in output.stdout:
                raise RuntimeError(output.stdout + output.stderr)
    with disk.open("r+b") as target, root.open("rb") as source:
        target.seek(offset)
        shutil.copyfileobj(source, target)
    # A bound root verifies its kernel against the ESP copy and descriptor.
    # Keep all three synchronized, using the production descriptor encoder.
    spec = importlib.util.spec_from_file_location("click_disk_image", ROOT / "OpenXJ380/tools/make_disk_image.py")
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    _, partitions = gpt(disk)
    esp = next(entry for entry in partitions if entry["type"] == ESP_TYPE)
    volume = str(disk) + "@@" + str(esp["offset"])
    binding_path = work / "root.bin"
    subprocess.run(["mcopy", "-i", volume, "::/EFI/XJ380/root.bin", str(binding_path)], check=True)
    binding = builder.parse_root_binding(binding_path.read_bytes())
    size, checksum = builder.file_fingerprint(args.kernel)
    binding_path.write_bytes(builder.root_binding(binding["disk_guid"], binding["root_guid"],
                             binding["esp_guid"], binding["filesystem_uuid"], size, checksum))
    for source, destination in ((args.kernel, "::/system/kernel.krl"),
                                (ROOT / "out/BOOTX64.efi", "::/EFI/BOOT/BOOTX64.EFI"),
                                (binding_path, "::/EFI/XJ380/root.bin")):
        subprocess.run(["mcopy", "-o", "-i", volume, str(source), destination], check=True)
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-vga", "std", "-no-reboot",
               "-monitor", "stdio",
               "-serial", "file:" + str(work / "serial.log"), "-nic", "none", "-drive",
               f"if=none,id=system,format=raw,file={disk},cache=writeback", "-device", "ahci,id=ahci",
               "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    vm = PipeVM(work)
    vm.mouse_settle_pause = .1
    started = time.monotonic()
    try:
        with (work / "qemu.log").open("w") as log:
            vm.process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, cwd=ROOT,
                                          env={**os.environ, "TMPDIR": str(work)})
            try:
                def ready(phase):
                    vm.wait(lambda: "DOUBLE_CLICK_READY " + phase in vm.serial() or
                            "DOUBLE_CLICK_FAIL" in vm.serial(), 60, phase)
                    if "DOUBLE_CLICK_FAIL" in vm.serial():
                        raise AssertionError("Guest rejected input in phase " + phase)
                time.sleep(5)
                if "Root Dir Open Success." not in vm.serial():
                    vm.key("ret")
                ready("legacy")
                vm.screenshot("initial-window")
                vm.click(132, 122)
                ready("delayed-fast")
                vm.click(132, 122, double=True, relative=True)
                ready("delayed-slow")
                vm.click(132, 122, relative=True)
                time.sleep(1.25)
                vm.click(132, 122, relative=True)
                ready("caption-single")
                vm.click(112, 44, relative=True)
                vm.key("f1")
                ready("caption-double")
                vm.click(132, 122, relative=True)  # Clear the preceding caption candidate.
                vm.click(112, 44, double=True, relative=True)
                vm.screenshot("maximized-window")
                vm.key("f1")
                ready("caption-restore")
                vm.click(80, 36, double=True, relative=True)
                vm.screenshot("restored-window")
                vm.key("f1")
                vm.process.wait(timeout=30)
                result["qemu_exit_status"] = vm.process.returncode
                result["status"] = ("PASS" if vm.process.returncode == 0 and
                                    "DOUBLE_CLICK_PASS all" in vm.serial() else "FAIL")
            finally:
                if vm.process.poll() is None:
                    vm.process.kill()
                    vm.process.wait(timeout=5)
    except Exception as error:
        result.update(status="FAIL", error=str(error))
        raise
    finally:
        result["base_unchanged"] = digest(base) == result["base_sha256"]
        result["observed_seconds"] = round(time.monotonic() - started, 3)
        (work / "timeline.json").write_text(json.dumps(vm.timeline, indent=2) + "\n")
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)
    if result["status"] != "PASS" or not result["base_unchanged"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
