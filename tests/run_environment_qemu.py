#!/usr/bin/env python3
"""Exercise environment files, native suffix lookup and Bash polling on an owned image."""
import argparse
import importlib.util
import json
import mmap
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import time
import uuid

from run_busyterm_qemu import TerminalVM, partition, read_result
from run_native_ext4_qemu import ROOT, ninja_command, run

import sys
sys.path.insert(0, str(ROOT))
from tools import ninja_build as build
from tools.build_guard import require_unlocked
from tools.elf_runtime import Elf


def compile_probe(work):
    command = ninja_command("out/netcfg.elf.o")
    command[command.index("-c") + 1] = str(ROOT / "tests/environment_runtime_probe.cpp")
    command[command.index("-o") + 1] = str(work / "probe.o")
    command[command.index("-MF") + 1] = str(work / "probe.d")
    run(*command, cwd=ROOT)
    command = ninja_command("out/netcfg.elf")
    command[command.index("-o") + 1] = str(work / "probe.elf")
    command = [str(work / "probe.o") if argument.endswith("/netcfg.elf.o") else argument for argument in command]
    run(*command, cwd=ROOT)
    run("objcopy", "--remove-section", ".note.xj380.environment", work / "probe.elf", work / "lprobe.elf")
    run("python3", ROOT / "OpenXJ380/tools/elf_to_epf.py", work / "probe.elf", "-o", work / "eprobe.epf")


def prepare(stage, work, loader_debug=False):
    build.stage_full_system(stage, include_linux_compat=False)
    compile_probe(work)
    app = stage / "apps/environment"
    app.mkdir()
    shutil.copy2(work / "probe.elf", app / "probe.elf")
    shutil.copy2(work / "eprobe.epf", app / "eprobe.epf")
    shutil.copy2(work / "lprobe.elf", app / "lprobe.elf")
    (app / "shebang.sh").write_text("#!/usr/bin/bash\n/apps/environment/probe.elf script shebang\n")
    (app / "plain.sh").write_text("/apps/environment/probe.elf script plain\n")
    system_environment = "SYSTEM_ONLY=yes\nBOTH=system\nPATH=/apps/environment:/bin:/usr/bin\n"
    if loader_debug:
        system_environment += "LD_DEBUG=libs,files\nLD_DEBUG_OUTPUT=/apps/environment/loader\n"
    (stage / "system/system.env").write_text(system_environment)
    home = stage / "users/runtimeprobe"
    (home / "desktop").mkdir(parents=True)
    for name in ("shell", "busyterm"):
        shutil.copy2(ROOT / "out" / (name + ".elf"), home / "desktop" / (name + ".elf"))
    positions = struct.pack("<III", 0x49434f4e, 1, 2)
    positions += struct.pack("<256si", b"shell.elf", 62) + struct.pack("<256si", b"busyterm.elf", 63)
    (home / "desktop_icons.dat").write_bytes(positions)
    run_id = uuid.uuid4().hex
    (home / "user.env").write_text("BOTH=account\nPOLL=before\nCONFLICT=native\nENV_TEST_RUN_ID=" + run_id + "\n")
    (home / "settings.json").write_text(json.dumps({"linux_env_sync_interval_seconds": 1, "language": 1}))
    (home / ".bashrc").write_text("export CONFLICT=linux\n")
    def account(name, kind, password):
        return struct.pack("<64si7?5xQQi64s4x", name.encode(), kind, *([True] * 7), 0, 0, 0, password.encode())
    (stage / "system/config/usereg.dat").write_bytes(
        struct.pack("<i4x", 2) + account("Root", 0, "") + account("runtimeprobe", 2, "shell123") + bytes(168 * 126))
    preferences = {"input_method": {"mode": "en"}}
    (stage / "settings.json").write_text(json.dumps(preferences))
    # Fail before boot if another workspace build was relinking an artifact
    # while it was copied into this disposable snapshot.
    for executable in (stage / "apps").rglob("*.elf"):
        try:
            Elf(executable.read_bytes())
        except ValueError as error:
            raise ValueError("invalid staged executable: " + str(executable)) from error
    return run_id


def boot(image, folder, run_id):
    folder.mkdir()
    vm = TerminalVM(folder)
    backing = image.open("rb")
    disk = mmap.mmap(backing.fileno(), 0, access=mmap.ACCESS_READ)
    def result(label):
        # The per-run nonce comes from user.env, so no compiled string in the
        # staged ELF can satisfy this check. Guest results are fsynced first.
        for case in ("entered", "explicit", "empty", "legacy", "main-elf", "main-legacy-elf", "main-epf", "shebang", "plain"):
            failure = f"ENVIRONMENT_PROBE FAIL {case} RUN={run_id}\n".encode()
            assert disk.find(failure) < 0, "guest reported " + failure.decode().strip()
        return disk.find(f"ENVIRONMENT_PROBE PASS {label} RUN={run_id}\n".encode()) >= 0
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "2048", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor",
               f"unix:{folder}/hmp.sock,server=on,wait=off", "-no-reboot", "-serial", "file:" + str(folder / "serial.log"),
               "-gdb", f"unix:{folder}/gdb.sock,server=on,wait=off",
               "-nic", "none", "-drive", f"if=none,id=system,format=raw,file={image},cache=writeback",
               "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    with (folder / "qemu.log").open("wb") as output:
        vm.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                      cwd=ROOT, env={**os.environ, "TMPDIR": str(folder)})
        try:
            vm.wait(lambda: "XJ380 Boot Manager" in vm.serial(), 60, "boot-menu")
            if "Root Dir Open Success." not in vm.serial():
                vm.key("ret")
            vm.wait(lambda: "Process Name: login" in vm.serial(), 120, "login")
            time.sleep(3)
            vm.text("shell123")
            vm.key("ret")
            vm.wait(lambda: "Process login exit" in vm.serial(), 90, "password-login")
            time.sleep(3)
            vm.click(1175, 287, double=True)
            vm.wait(lambda: "Process Name: shell" in vm.serial(), 40, "native-shell")
            time.sleep(2)
            vm.line("export TOKEN=from-shell")
            vm.line("env")
            vm.screenshot("native-environment")
            vm.line("probe")
            def probe_ready():
                vm.approve_permission()
                return result("main-elf")
            vm.wait(probe_ready, 90, "native-envp-and-path")
            vm.line("lprobe old")
            vm.wait(lambda: result("main-legacy-elf"), 40, "legacy-native-elf")
            vm.line("eprobe epf")
            vm.wait(lambda: result("main-epf"), 40, "native-epf")
            for script in ("shebang", "plain"):
                vm.line(script)
                vm.wait(lambda: result(script), 40, script)
            vm.click(1175, 397, double=True)
            vm.wait_shell("busyterm: bash ready", 1, False)
            time.sleep(3)
            vm.line("echo $BOTH $POLL $CONFLICT > /users/runtimeprobe/before.txt")
            # A shell builtin changes user.env; the background service sees it
            # without a manual reload. Returning to the prompt applies the slot.
            vm.line("echo BOTH=account > /users/runtimeprobe/user.env")
            vm.line("echo POLL=after >> /users/runtimeprobe/user.env")
            vm.line("echo CONFLICT=changed >> /users/runtimeprobe/user.env")
            time.sleep(3)
            vm.line("echo $BOTH $POLL $CONFLICT > /users/runtimeprobe/after.txt")
            vm.screenshot("environment-complete")
            vm.click(335, 10)  # Desktop Settings opens the trusted Control Center.
            vm.wait(lambda: "Process Name: ctrlmenu" in vm.serial(), 40, "control-center")
            time.sleep(2)
            vm.click(110, 456)  # Console sidebar page.
            time.sleep(1)
            vm.screenshot("console-settings")
            vm.click(750, 260)
            vm.key("home")
            vm.key("delete")
            vm.text("2")
            vm.click(1190, 260)  # Apply.
            time.sleep(2)
            vm.screenshot("console-settings-saved")
            assert "ENVIRONMENT_PROBE FAIL" not in vm.serial(), vm.serial()[-6000:]
            vm.healthy()
        finally:
            if vm.process.poll() is None:
                vm.monitor("quit")
                vm.process.wait(timeout=15)
        assert vm.process.returncode == 0
    disk.close()
    backing.close()


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--loader-debug", action="store_true", help="retain Linux loader diagnostics")
    args = parser.parse_args()
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    result = {"status": "FAIL"}
    try:
        with tempfile.TemporaryDirectory(prefix="xj380-env-qemu-", dir="/tmp") as temporary:
            work = Path(temporary)
            stage = work / "root"
            run_id = prepare(stage, work, args.loader_debug)
            spec = importlib.util.spec_from_file_location("env_images", ROOT / "OpenXJ380/tools/make_disk_image.py")
            images = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(images)
            image = work / "environment.img"
            images.build_image(stage, image, filesystem="ext4")
            try:
                boot(image, work / "boot", run_id)
            finally:
                for path in (work / "boot").glob("*"):
                    if path.suffix in (".png", ".log", ".json"):
                        shutil.copy2(path, evidence / path.name)
                diagnostic_root = work / "diagnostic-root.img"
                partition(image, diagnostic_root)
                subprocess.run(["debugfs", "-R", "rdump /apps/environment " + str(evidence),
                                str(diagnostic_root)], check=True, capture_output=True)
            root = work / "root.img"
            partition(image, root)
            before = read_result(root, "before.txt")
            after = read_result(root, "after.txt")
            assert before == "account before linux", before
            assert after == "account after linux", after
            settings = json.loads(read_result(root, "settings.json"))
            assert settings["linux_env_sync_interval_seconds"] == 2, settings
            result.update(status="PASS", before=before, after=after,
                          native_elf=True, native_epf=True, shebang=True, shell_script=True,
                          explicit_environment=True, empty_environment=True, legacy_api=True,
                          control_center_interval_seconds=2)
    finally:
        (evidence / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
