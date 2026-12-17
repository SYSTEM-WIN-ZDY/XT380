#!/usr/bin/env python3
"""Boot production login/desktop/busyterm and exercise real shell sessions.

Only disposable images are used. The second boot deliberately removes libc
after validation to exercise recovery from damage to an installed root.
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

from run_browser_launch_qemu import StockVM
from run_browser_qemu import read_ppm
from run_native_ext4_qemu import ROOT, run

sys.path.insert(0, str(ROOT))
from tools import ninja_build as build
from tools import terminal_runtime
from tools.build_guard import require_unlocked


class TerminalVM(StockVM):
    def healthy(self):
        content = self.serial()
        assert self.process.poll() is None, "QEMU exited before terminal verification completed"
        assert "Page fault virtual address (cr2)" not in content, "terminal guest page fault"
        assert "Kernel Panic" not in content, "terminal guest kernel panic"
        for failure in ("Undefined symbol:", "Failed to process relocations:", "Failed to load kernel module:",
                        "ROOT_KERNEL_MISMATCH", "ROOT_BINDING_INVALID"):
            assert failure not in content, failure
        assert "[stderr bash]" not in content, "ordinary shell output was mirrored into diagnostics"
        return content

    def approve_permission(self):
        # Exercise the same ordinary NV request that a GUI user sees when the
        # terminal first opens its PTY; do not bypass application permissions.
        width, height, pixels = read_ppm(self.screenshot("permission-check"))
        if (width, height) != (1280, 768):
            return False
        def pixel(x, y):
            return pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]
        green, red = pixel(300, 640), pixel(800, 640)
        visible = green[1] > green[0] + 30 and green[1] > green[2] + 15 and red[0] > red[1] + 30
        if visible:
            self.click(400, 646)
            time.sleep(.5)
        return visible

    def wait_shell(self, marker, instance, rescue):
        next_check = 0.0
        def ready():
            nonlocal next_check
            content = self.serial()
            # Recovery creates another child and may need its own ordinary
            # PTY permission approval before exec. A parent's "starting"
            # message alone does not mean that child is ready for keyboard IO.
            if content.count(marker) >= instance and (not rescue or "execve process name :busybox " in content):
                return True
            if time.monotonic() >= next_check:
                self.approve_permission()
                next_check = time.monotonic() + 2
            return False
        self.wait(ready, 90, "shell-ready-" + str(instance))

    def text(self, value, **_):
        mapping = {"/": "slash", ".": "dot", "-": "minus", "_": "shift-minus", " ": "spc",
                   "$": "shift-4", ">": "shift-dot", "=": "equal"}
        for character in value:
            self.key("shift-" + character.lower() if character.isupper() else mapping.get(character, character))

    def line(self, value):
        self.text(value)
        self.key("ret")
        time.sleep(1)


def prepare_stage(stage, work):
    build.stage_full_system(stage, include_linux_compat=False)
    desktop = stage / "users/runtimeprobe/desktop"
    desktop.mkdir(parents=True)
    (desktop / "busyterm.jlo").write_text(json.dumps({
        "Path": "/apps/busyterm/busyterm.elf", "Icon": "/system/resources/icon/terminal.png"}) + "\n")
    # Launch the installed application through an ordinary desktop shortcut.
    # Icon layout belongs to the user home, rather than to the desktop directory.
    (desktop.parent / "desktop_icons.dat").write_bytes(
        struct.pack("<III256si", 0x49434f4e, 1, 1, b"busyterm.jlo", 62))
    (desktop.parent / ".bashrc").write_text(
        "if [ ! -f /users/runtimeprobe/.latency-tested ]; then\n"
        "  /apps/glibc-host/latency\n"
        "  : > /users/runtimeprobe/.latency-tested\n"
        "fi\n")
    def account(name, kind, password):
        return struct.pack("<64si7?5xQQi64s4x", name.encode(), kind, *([True] * 7), 0, 0, 0, password.encode())
    (stage / "system/config/usereg.dat").write_bytes(
        struct.pack("<i4x", 2) + account("Root", 0, "") + account("runtimeprobe", 2, "shell123") + bytes(168 * 126))
    settings = stage / "settings.json"
    preferences = json.loads(settings.read_text()) if settings.exists() else {"input_method": {}}
    preferences["input_method"]["mode"] = "en"
    settings.write_text(json.dumps(preferences, ensure_ascii=False, indent=2) + "\n")
    # Exercise the current host's libc as well as the locked image runtime. On
    # Ubuntu 22.04 its loader makes the formerly broken AT_EMPTY_PATH syscall.
    probe = stage / "apps/glibc-host"
    probe.mkdir()
    source = work / "host-stat.c"
    source.write_text(r'''#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
int main(void)
{
    struct stat info;
    int fd = open("/usr/bin/bash", O_RDONLY);
    if (fd < 0 || fstatat(fd, "", &info, AT_EMPTY_PATH)) return 1;
    printf("fstatat-host-ok %lld\n", (long long)info.st_size);
    close(fd);
    return 0;
}
''')
    run("cc", source, "-Wl,--dynamic-linker,/apps/glibc-host/ld-linux-x86-64.so.2",
        "-Wl,-rpath,$ORIGIN", "-o", probe / "probe")
    loader = Path("/lib64/ld-linux-x86-64.so.2").resolve()
    libc = Path(subprocess.check_output(["cc", "-print-file-name=libc.so.6"], text=True).strip()).resolve()
    shutil.copy2(loader, probe / "ld-linux-x86-64.so.2")
    shutil.copy2(libc, probe / "libc.so.6")
    serial_number = re.search(r"^#define XAPI_OUTPUT_SERIAL\s+(\d+)$",
                             (ROOT / "user/xapi/include/libsys.h").read_text(), re.M).group(1)
    run("cc", ROOT / "tests/terminal_latency_probe.c", "-O2", "-Wall", "-Wextra", "-Werror",
        "-DXAPI_OUTPUT_SERIAL=" + serial_number,
        "-Wl,--dynamic-linker,/apps/glibc-host/ld-linux-x86-64.so.2",
        "-Wl,-rpath,/apps/glibc-host", "-o", probe / "latency")
    terminal_runtime.validate(stage, terminal_runtime.load_lock())


def partition(image, output):
    with image.open("rb") as source:
        source.seek(512)
        header = source.read(512)
        if header[:8] != b"EFI PART":
            raise ValueError("expected a GPT ext4 image")
        table = struct.unpack_from("<Q", header, 72)[0]
        source.seek(table * 512)
        entry = source.read(128)
        if entry[:16] != bytes.fromhex("af3dc60f838472478e793d69d8477de4"):
            raise ValueError("the boot regression requires an ext4 root in partition 1")
        first, last = struct.unpack_from("<QQ", entry, 32)
        source.seek(first * 512)
        with output.open("wb") as target:
            remaining = (last - first + 1) * 512
            while remaining:
                chunk = source.read(min(4 * 1024 * 1024, remaining))
                if not chunk:
                    raise ValueError("short root partition")
                if chunk.count(0) == len(chunk):
                    target.seek(len(chunk), 1)
                else:
                    target.write(chunk)
                remaining -= len(chunk)
            target.truncate()
    return first * 512


def seed_existing_image(image, stage, work):
    """Add test accounts/data to a clone without replacing its system files."""
    root = work / "seed-root.img"
    offset = partition(image, root)
    def debug(command):
        return subprocess.run(["debugfs", "-w", "-R", command, str(root)],
                              check=True, capture_output=True)
    for guest, built in (("/apps/busyterm/busyterm.elf", "out/busyterm.elf"),
                         ("/system/kernel.krl", "out/kernel.krl")):
        if debug("cat " + guest).stdout != (ROOT / built).read_bytes():
            raise ValueError("base-image does not match the current production build: " + guest)
    # The authentication journal is one transaction. An existing committed
    # snapshot would recover the original accounts over our legacy fixture.
    # These removals apply only to this disposable clone, never the base image.
    for name in ("usereg.dat.pending", "usereg.dat.commit"):
        debug("rm /system/config/" + name)
    for name in ("settings.json.ime-new", "settings.json.ime-backup"):
        debug("rm /" + name)
    def directory(relative):
        if relative == Path("."):
            return
        directory(relative.parent)
        name = "/" + relative.as_posix()
        metadata = debug("stat " + name)
        if b"Type: directory" not in metadata.stdout:
            debug("mkdir " + name)
            metadata = debug("stat " + name)
            if b"Type: directory" not in metadata.stdout:
                raise ValueError("cannot create fixture directory " + name)
            for field, value in (("mode", "040755"), ("uid", os.getuid()), ("gid", os.getgid())):
                debug(f"set_inode_field {name} {field} {value}")
    for prefix in ("users/runtimeprobe", "apps/glibc-host", "system/config/usereg.dat", "settings.json"):
        selected = stage / prefix
        files = sorted(p for p in selected.rglob("*") if p.is_file()) if selected.is_dir() else [selected]
        for source in files:
            relative = source.relative_to(stage)
            directory(relative.parent)
            name = "/" + relative.as_posix()
            debug("rm " + name)
            result = debug(f"write {source} {name}")
            if b"Allocated inode:" not in result.stdout:
                raise ValueError("cannot write fixture file " + name + ": " + result.stderr.decode(errors="replace"))
            mode = "0" + format(0o100000 | (source.stat().st_mode & 0o777), "o")
            for field, value in (("mode", mode), ("uid", os.getuid()), ("gid", os.getgid())):
                debug(f"set_inode_field {name} {field} {value}")
    with image.open("r+b") as target, root.open("rb") as source:
        target.seek(offset)
        shutil.copyfileobj(source, target)


def read_result(root, name):
    result = subprocess.run(["debugfs", "-R", "cat /users/runtimeprobe/" + name, str(root)],
                            check=True, capture_output=True, text=True)
    if "File not found" in result.stderr:
        raise AssertionError("guest command did not produce " + name)
    return result.stdout.strip()


def boot_case(image, folder, rescue, latency_only=False):
    folder.mkdir()
    vm = TerminalVM(folder)
    # Images and screenshots may live on /mnt/c when /tmp has little space;
    # only the Unix socket needs a Linux filesystem under WSL.
    with tempfile.TemporaryDirectory(prefix="xj380-busyterm-monitor-", dir="/tmp") as monitor_directory, \
            (folder / "qemu.log").open("wb") as output:
        monitor = Path(monitor_directory) / "hmp.sock"
        (folder / "hmp.sock").symlink_to(monitor)
        command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "2048", "-smp", "4",
                   "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor",
                   f"unix:{monitor},server=on,wait=off", "-no-reboot", "-serial", "file:" + str(folder / "serial.log"),
                   "-nic", "none", "-drive", f"if=none,id=system,format=raw,file={image},cache=writeback",
                   "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
        (folder / "command.json").write_text(json.dumps(command, indent=2) + "\n")
        vm.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                      cwd=ROOT, env={**os.environ, "TMPDIR": str(folder)})
        try:
            vm.wait(lambda: "XJ380 Boot Manager" in vm.serial(), 60, "boot-menu")
            if "Root Dir Open Success." not in vm.serial():
                vm.key("ret")
            vm.wait(lambda: "Process Name: login" in vm.serial(), 120, "login")
            next_login_check = 0.0
            def login_form_visible():
                nonlocal next_login_check
                if time.monotonic() < next_login_check:
                    return False
                next_login_check = time.monotonic() + 2
                width, height, pixels = read_ppm(vm.screenshot("login-ready"))
                if (width, height) != (1280, 768):
                    return False
                # Wait for the password control before sending input.
                return all(min(pixels[(182 * width + x) * 3:(182 * width + x) * 3 + 3]) > 220
                           for x in (155, 380))
            vm.wait(login_form_visible, 120, "login-password-control")
            vm.screenshot("ordinary-login")
            vm.click(210, 180)
            time.sleep(1)
            for character in "shell123":
                vm.key(character)
                time.sleep(.8)
            vm.key("ret")
            vm.wait(lambda: "Process login exit" in vm.serial(), 90, "password-login")
            next_desktop_check = 0.0
            def desktop_shortcut_visible():
                nonlocal next_desktop_check
                if time.monotonic() < next_desktop_check:
                    return False
                next_desktop_check = time.monotonic() + 2
                width, height, pixels = read_ppm(vm.screenshot("desktop-ready"))
                if (width, height) != (1280, 768):
                    return False
                def pixel(x, y):
                    return pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]
                # The fixture's installed terminal icon has a gray interior
                # and black left border. Login exit alone does not prove the
                # desktop has published this shortcut yet.
                return (all(min(pixel(x, y)) > 180 for x, y in ((1162, 275), (1190, 305))) and
                        max(pixel(1145, 280)) < 80)
            vm.wait(desktop_shortcut_visible, 90, "desktop-shortcut")
            vm.screenshot("ordinary-desktop")
            for instance in range(1, 2 if rescue else 3):
                vm.click(1175, 287, double=True)
                marker = "busyterm: starting static BusyBox rescue shell" if rescue else "busyterm: bash ready"
                vm.wait_shell(marker, instance, rescue)
                time.sleep(2)
                if not rescue and instance == 1:
                    # UART diagnostics intentionally permit bounded loss at
                    # capacity. The fsynced guest file is the result channel;
                    # these logs only let an ordinary run finish waiting early.
                    deadline = time.monotonic() + 45
                    while time.monotonic() < deadline:
                        content = vm.healthy()
                        if "TERMINAL_LATENCY PASS" in content or "task: Freeing process latency " in content:
                            break
                        time.sleep(.1)
                    if latency_only:
                        vm.screenshot("latency-complete")
                        break
                if rescue:
                    vm.line("echo rescue-ok > /users/runtimeprobe/rescue.txt")
                else:
                    vm.line("echo $BASH_VERSION")
                    vm.line("echo $BASH_VERSION > /users/runtimeprobe/bash" + str(instance) + ".txt")
                    if instance == 1:
                        vm.line("/apps/glibc-host/probe > /users/runtimeprobe/stat.txt")
                        vm.line("/usr/lib/libc.so.6 > /users/runtimeprobe/glibc.txt")
                vm.screenshot("session-" + str(instance))
            if not latency_only:
                assert "busyterm: shell exited" not in vm.serial(), "a shell exited before the explicit exit command"
                vm.line("exit 127")
                vm.wait(lambda: "busyterm: shell exited" in vm.serial(), 30, "normal-exit-127")
                time.sleep(2)
                assert vm.serial().count("busyterm: shell exited") == 1
                assert vm.serial().count("busyterm: starting static BusyBox rescue shell") == int(rescue)
                assert vm.serial().count("busyterm: bash ready") == (0 if rescue else 2)
                vm.screenshot("after-exit-127")
            vm.healthy()
            assert "Loaded kernel module: virtio-net" in vm.serial(), "virtio-net was not loaded"
        except Exception:
            if vm.process.poll() is None:
                vm.screenshot("failure")
            raise
        finally:
            if vm.process.poll() is None:
                try:
                    vm.monitor("quit")
                    vm.process.wait(timeout=10)
                finally:
                    if vm.process.poll() is None:
                        vm.process.kill()
                        vm.process.wait(timeout=5)
        assert vm.process.returncode == 0, "QEMU did not exit normally"


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--base-image", type=Path,
                        help="verify a copy of an existing GPT ext4 image; its system files and original remain unchanged")
    parser.add_argument("--latency-only", action="store_true",
                        help="measure the PTY probe in one ordinary GUI session without the recovery case")
    parser.add_argument("--work-dir", type=Path,
                        help="parent for disposable staging trees and images; only monitor sockets use /tmp")
    args = parser.parse_args()
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    result = {"status": "FAIL", "production_login": True, "production_busyterm": True,
              "terminal_executable": "/apps/busyterm/busyterm.elf", "replaced_kernel_or_application": False}
    try:
        if args.work_dir:
            args.work_dir = args.work_dir.resolve()
            args.work_dir.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix="xj380-busyterm-qemu-", dir=args.work_dir or "/tmp") as temporary:
            work = Path(temporary)
            stage = work / "root"
            prepare_stage(stage, work)
            spec = importlib.util.spec_from_file_location("busyterm_images", ROOT / "OpenXJ380/tools/make_disk_image.py")
            images = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(images)
            image = work / "normal.img"
            if args.base_image:
                before = terminal_runtime.digest(args.base_image)
                shutil.copyfile(args.base_image, image)
                seed_existing_image(image, stage, work)
                result["base_image_sha256"] = before
            else:
                images.build_image(stage, image, filesystem="ext4")
            def verify_boot(disk, label, rescue):
                try:
                    boot_case(disk, work / label, rescue, args.latency_only)
                finally:
                    destination = evidence / label
                    destination.mkdir(exist_ok=True)
                    for path in (work / label).glob("*"):
                        if path.suffix in (".png", ".json", ".log"):
                            shutil.copy2(path, destination / path.name)
            verify_boot(image, "normal", False)
            extracted = work / "normal-root.img"
            partition(image, extracted)
            latency_report = read_result(extracted, "latency.txt")
            latency = re.search(r"TERMINAL_LATENCY PASS echo_256_ms=(\d+) stderr_256_ms=(\d+) launch_8_ms=(\d+)",
                                latency_report)
            assert latency, "missing PTY latency measurements"
            result["latency_result_channel"] = "fsynced guest file"
            result["latency_ms"] = dict(zip(("echo_256", "stderr_256", "launch_8"), map(int, latency.groups())))
            budgets = {"echo_256": 2000, "stderr_256": 2000, "launch_8": 15000}
            for name, limit in budgets.items():
                assert result["latency_ms"][name] < limit, ("PTY latency regression", name, result["latency_ms"])
            if args.latency_only:
                if args.base_image:
                    assert terminal_runtime.digest(args.base_image) == before, "base image changed during regression"
                    result["base_image_unchanged"] = True
                result.update(status="PASS", latency_only=True)
                print(json.dumps(result, indent=2), flush=True)
                return
            versions = [read_result(extracted, "bash" + str(i) + ".txt") for i in (1, 2)]
            assert all(version.startswith("5.3") for version in versions), versions
            host_probe = read_result(extracted, "stat.txt")
            assert host_probe.startswith("fstatat-host-ok "), host_probe
            glibc_report = read_result(extracted, "glibc.txt")
            glibc_version = next(p["version"] for p in terminal_runtime.load_lock()["packages"] if p["name"] == "glibc")
            assert glibc_version.split("-")[0].split("_")[0] in glibc_report, glibc_report
            result.update(bash_versions=versions, concurrent_sessions=2, glibc_version=glibc_version,
                          glibc_report=glibc_report, host_libc_probe=host_probe)
            broken = work / "broken.img"
            # Recovery starts with the same prepared fixture, before test
            # output from normal login could change its startup conditions.
            if args.base_image:
                shutil.copyfile(args.base_image, broken)
                seed_existing_image(broken, stage, work)
            else:
                images.build_image(stage, broken, filesystem="ext4")
            damaged_root = work / "broken-root.img"
            offset = partition(broken, damaged_root)
            run("debugfs", "-w", "-R", "rm /usr/lib/libc.so.6", damaged_root)
            with broken.open("r+b") as target, damaged_root.open("rb") as source:
                target.seek(offset)
                shutil.copyfileobj(source, target)
            verify_boot(broken, "rescue", True)
            partition(broken, damaged_root)
            assert read_result(damaged_root, "rescue.txt") == "rescue-ok"
            if args.base_image:
                assert terminal_runtime.digest(args.base_image) == before, "base image changed during regression"
                result["base_image_unchanged"] = True
            result.update(status="PASS", loader_failure_rescue=True, exit_127_does_not_restart=True)
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        (evidence / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
