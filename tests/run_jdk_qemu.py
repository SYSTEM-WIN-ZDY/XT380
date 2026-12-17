#!/usr/bin/env python3
"""Run the pinned Linux OpenJDK on the production desktop in an owned ext4 image."""
import argparse
import hashlib
import importlib.util
import json
import os
import re
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time
import uuid
import xml.etree.ElementTree as ET
import zipfile

from run_busyterm_qemu import TerminalVM, partition, read_result
from run_browser_qemu import read_ppm
from run_native_ext4_qemu import ROOT, run
import jdk_regression
import fd_offsets

sys.path.insert(0, str(ROOT))
from tools import jdk_runtime, ninja_build as build
from tools.build_guard import require_unlocked
from guest_ext4 import GuestExt4


class JdkVM(TerminalVM):
    # Heavy TCG JVMs can delay PS/2 consumption after HMP acknowledges input.
    mouse_event_pause = .06
    mouse_settle_pause = .5

    def click(self, x, y, double=False, relative=False):
        before = len(self.serial())
        super().click(x, y, double=double, relative=relative)
        if not getattr(self, "permission_click", False):
            marker = f"mouse: click release pos={x},{y} "
            self.wait(lambda: marker in self.serial()[before:], 15, "mouse-target-" + str(x) + "-" + str(y))

    def approve_permission(self):
        # The modal permission handler consumes input before the ordinary
        # window dispatcher emits its release-coordinate diagnostics.
        self.permission_click = True
        try:
            return super().approve_permission()
        finally:
            self.permission_click = False


def prepare(stage, work, execution_mode, jit_probe, javac_probe, jar_probe, regression_probe=False):
    build.stage_full_system(stage, include_linux_compat=False)
    lock = jdk_runtime.load_lock()
    jdk_runtime.stage(stage, jdk_runtime.cache_path(), lock)
    jdk_runtime.validate(stage, lock)
    home = stage / "users/runtimeprobe"
    (home / "desktop").mkdir(parents=True)
    shutil.copy2(ROOT / "out/busyterm.elf", home / "desktop/busyterm.elf")
    (home / "desktop_icons.dat").write_bytes(
        struct.pack("<III256si", 0x49434f4e, 1, 1, b"busyterm.elf", 62))
    def account(name, kind, password):
        return struct.pack("<64si7?5xQQi64s4x", name.encode(), kind, *([True] * 7), 0, 0, 0, password.encode())
    (stage / "system/config/usereg.dat").write_bytes(
        struct.pack("<i4x", 2) + account("Root", 0, "") + account("runtimeprobe", 2, "jdk123") + bytes(168 * 126))
    (stage / "settings.json").write_text(json.dumps({"input_method": {"mode": "en"}}))
    run_id = uuid.uuid4().hex
    prepare_compile_output(home, javac_probe)
    if jar_probe:
        prepare_empty_output(home, "jar-out")
    if regression_probe:
        prepare_empty_output(home, "regression-out")
        prepare_empty_output(home, "regression-jit-data")
        prepare_fd_offsets(home)
        jdk_regression.build_signal_probe(ROOT / "tests/linux_signal_roundtrip.S", home / "linux-signal-roundtrip")
    write_guest_script(home, run_id, execution_mode, jit_probe, javac_probe, jar_probe, regression_probe)
    return run_id


def prepare_compile_output(home, enabled):
    if enabled:
        prepare_empty_output(home, "javac-out")


def prepare_fd_offsets(home):
    prepare_empty_output(home, "fd-offset-out")
    (home / "fd-fragment.txt").write_text(fd_offsets.FRAGMENT)
    fd_offsets.build_probe(ROOT / "tests/linux_fd_offsets.c", home / "linux-fd-offsets")


def prepare_empty_output(home, name):
    destination = home / name
    destination.mkdir(exist_ok=True)
    if destination.is_symlink() or any(destination.iterdir()):
        raise ValueError("guest output must be an empty directory before boot: " + name)


def write_guest_script(home, run_id, execution_mode, jit_probe, javac_probe, jar_probe=False, regression_probe=False):
    options = "-XX:ErrorFile=/users/runtimeprobe/hs_err_pid%p.log"
    if execution_mode == "int":
        options += " -Xint"
    script = (
        "if [ ! -f /users/runtimeprobe/.jdk-started ]; then\n"
        "  : > /users/runtimeprobe/.jdk-started\n"
        "printf 'Running OpenJDK 17 checks; results: /users/runtimeprobe\\n'\n"
        "export JAVA_HOME=/usr/lib/jvm/jdk-17\n"
        "export PATH=$JAVA_HOME/bin:/usr/bin:/bin\n"
        f"JDK_SMOKE_OPTIONS='{options}'\n"
        "java17 $JDK_SMOKE_OPTIONS -version > /users/runtimeprobe/version.txt 2>&1\n"
        "printf '%s\\n' $? > /users/runtimeprobe/version.status\n"
    )
    classpath = "/apps/java"
    if javac_probe:
        classpath = "/users/runtimeprobe/javac-out"
        compiler_options = " ".join("-J" + option for option in options.split())
        script += (
            f"javac17 {compiler_options} -J-XshowSettings:properties -version "
            "> /users/runtimeprobe/javac-version.txt 2>&1\n"
            "printf '%s\\n' $? > /users/runtimeprobe/javac-version.status\n"
            f"javac17 {compiler_options} -d {classpath} /apps/java/HelloWorld.java "
            "> /users/runtimeprobe/javac.txt 2>&1\n"
            "printf '%s\\n' $? > /users/runtimeprobe/javac.status\n"
        )
    launch = f"-cp {classpath} HelloWorld"
    if jar_probe:
        archive = "/users/runtimeprobe/jar-out/HelloWorld.jar"
        tool_options = " ".join("-J" + option for option in options.split())
        script += (
            f"jar17 {tool_options} --version > /users/runtimeprobe/jar-version.txt 2>&1\n"
            "printf '%s\\n' $? > /users/runtimeprobe/jar-version.status\n"
            f"jar17 {tool_options} --create --file {archive} --main-class HelloWorld "
            f"-C {classpath} HelloWorld.class > /users/runtimeprobe/jar.txt 2>&1\n"
            "printf '%s\\n' $? > /users/runtimeprobe/jar.status\n"
        )
        launch = f"-jar {archive}"
    script += (
        f"java17 $JDK_SMOKE_OPTIONS {launch} > /users/runtimeprobe/hello.txt 2>&1\n"
        "printf '%s\\n' $? > /users/runtimeprobe/hello.status\n"
    )
    if jit_probe:
        # Compile this same entry point synchronously, then execute it. XML
        # nmethod records prove code installation without the slow per-method
        # exclusion messages emitted by PrintCompilation under TCG.
        script += (
            "java17 $JDK_SMOKE_OPTIONS -Xcomp -Xbatch -XX:+UnlockDiagnosticVMOptions -XX:+LogCompilation "
            "-XX:LogFile=/users/runtimeprobe/compiled-hello.xml -XX:CompileCommand=quiet "
            f"-XX:CompileCommand=compileonly,HelloWorld::main {launch} "
            "> /users/runtimeprobe/compiled-hello.txt 2>&1\n"
            "printf '%s\\n' $? > /users/runtimeprobe/compiled-hello.status\n"
        )
    if regression_probe:
        script += fd_offsets.guest_checks()
        script += (
            "/users/runtimeprobe/linux-signal-roundtrip > /users/runtimeprobe/signal-roundtrip.txt 2>&1\n"
            "printf '%s\\n' $? > /users/runtimeprobe/signal-roundtrip.status\n"
            "jdk17-regression /users/runtimeprobe/regression-out $JDK_SMOKE_OPTIONS "
            "> /users/runtimeprobe/regression.txt 2>&1\n"
            "printf '%s\\n' $? > /users/runtimeprobe/regression.status\n"
        )
        if jit_probe:
            script += (
                "java17 $JDK_SMOKE_OPTIONS -Xcomp -Xbatch -XX:+UnlockDiagnosticVMOptions -XX:+LogCompilation "
                "-XX:LogFile=/users/runtimeprobe/regression-jit.xml -XX:CompileCommand=quiet "
                "'-XX:CompileCommand=compileonly,xj380.regression.*::*' "
                "-jar /users/runtimeprobe/regression-out/regression.jar /users/runtimeprobe/regression-jit-data "
                "> /users/runtimeprobe/regression-jit.txt 2>&1\n"
                "printf '%s\\n' $? > /users/runtimeprobe/regression-jit.status\n"
            )
    script += f"printf 'JDK_%s %s\\n' DONE {run_id} > /users/runtimeprobe/done.txt\nfi\n"
    (home / ".bashrc").write_text(script)


def compiled_hello_methods(log):
    records = []
    for method in ET.fromstring(log).iter("nmethod"):
        if (method.get("method") != "HelloWorld main ([Ljava/lang/String;)V" or
                method.get("compiler") not in ("c1", "c2")):
            continue
        if not int(method.get("entry", "0"), 16) or not int(method.get("size", "0")):
            continue
        fields = ("compile_id", "compiler", "level", "entry", "size", "method")
        records.append({name: method.get(name) for name in fields})
    return records


def runtime_properties(log):
    return {name.strip(): value.strip() for name, value in
            (line.split(" = ", 1) for line in log.splitlines() if " = " in line)}


def inspect_guest_jar(path, expected_class):
    with zipfile.ZipFile(path) as archive:
        names = archive.namelist()
        assert names.count("META-INF/MANIFEST.MF") == names.count("HelloWorld.class") == 1, "missing or duplicate JAR entry"
        assert archive.testzip() is None, "corrupt guest JAR"
        manifest = archive.read("META-INF/MANIFEST.MF").decode("utf-8").replace("\r\n", "\n")
        main_section = manifest.split("\n\n", 1)[0].replace("\n ", "")
        attributes = {name.lower(): value.strip() for name, value in
                      (line.split(":", 1) for line in main_section.splitlines() if ":" in line)}
        assert attributes.get("main-class") == "HelloWorld", "JAR has no HelloWorld main entry"
        assert not attributes.get("class-path"), "guest JAR must run without an external classpath"
        payload = archive.read("HelloWorld.class")
        assert payload == expected_class, "JAR does not contain the guest-compiled class"
        return {"main_class": attributes["main-class"], "entries": names,
                "class_sha256": hashlib.sha256(payload).hexdigest(),
                "class_compression": archive.getinfo("HelloWorld.class").compress_type}


def boot(image, folder, run_id, cpus, timeout, gui_regression=False, *, qemu="qemu-system-x86_64", tcg_thread="multi",
         network_args=None, service_probe=None, accel="tcg", memory_mib=2048):
    folder.mkdir(exist_ok=True)
    for name in ("serial.log", "hmp.sock", "gdb.sock"):
        (folder / name).unlink(missing_ok=True)
    vm = JdkVM(folder)
    assert accel in ("tcg", "kvm")
    assert isinstance(memory_mib, int) and 512 <= memory_mib <= 32768
    command = [qemu, "-accel", "tcg,thread=" + tcg_thread if accel == "tcg" else "kvm",
               "-machine", "q35", "-cpu", "max" if accel == "tcg" else "host", "-m", str(memory_mib), "-smp", str(cpus),
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor",
               f"unix:{folder}/hmp.sock,server=on,wait=off", "-no-reboot", "-serial", "file:" + str(folder / "serial.log"),
               "-gdb", f"unix:{folder}/gdb.sock,server=on,wait=off", *(network_args or ["-nic", "none"]),
               "-drive", f"if=none,id=system,format=raw,file={image},cache=writeback",
               "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    (folder / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    with GuestExt4(image) as disk, (folder / "qemu.log").open("wb") as output:
        vm.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                      cwd=ROOT, env={**os.environ, "TMPDIR": str(folder)})
        try:
            vm.wait(lambda: "XJ380 Boot Manager" in vm.serial(), 60, "boot-menu")
            acceleration = vm.monitor("info kvm")
            (folder / "acceleration.txt").write_text(acceleration)
            if accel == "kvm":
                assert "kvm support: enabled" in acceleration.lower(), "QEMU did not enable KVM"

            if "Root Dir Open Success." not in vm.serial():
                vm.key("ret")
            vm.wait(lambda: "Process Name: login" in vm.serial(), 120, "login")
            def login_form_visible():
                width, height, pixels = read_ppm(vm.screenshot("login-ready"))
                if (width, height) != (1280, 768):
                    return False
                def pixel(x, y):
                    return pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]
                # Process creation precedes window publication and painting.
                # Wait for the password field before sending real UI input.
                return (pixel(132, 168) == bytes((0, 162, 232)) and
                        all(pixel(x, y) == b"\xff\xff\xff" for x, y in
                            ((160, 175), (400, 175), (400, 190))))
            vm.wait(login_form_visible, 60, "login-form")
            before_click = len(vm.serial())
            vm.click(210, 180)
            vm.wait(lambda: "mouse: click release pos=210,180 handled=1" in vm.serial()[before_click:],
                    15, "password-focus")
            vm.screenshot("password-focused")
            # Allow each emulated PS/2 key and release to reach the GUI even
            # when four TCG CPUs are competing with other host builds.
            for character in "jdk123":
                vm.key(character)
                time.sleep(.8)
            vm.screenshot("password-entered")
            vm.key("ret")
            vm.wait(lambda: "Process login exit" in vm.serial(), 90, "password-login")
            def desktop_shortcut_visible():
                width, height, pixels = read_ppm(vm.screenshot("desktop-ready"))
                if (width, height) != (1280, 768):
                    return False
                # Login exit precedes desktop painting. Wait for the staged
                # ELF shortcut's white document icon before sending clicks.
                return all(min(pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]) > 200
                           for x, y in ((1162, 275), (1190, 305)))
            vm.wait(desktop_shortcut_visible, 90, "desktop-shortcut")
            vm.click(1175, 287, double=True)
            vm.wait_shell("busyterm: bash ready", 1, False)
            if service_probe is not None:
                service_probe(vm, disk)
            next_permission = 0.0
            next_disk_scan = 0.0
            def complete():
                nonlocal next_permission, next_disk_scan
                vm.healthy()
                assert "WSOD HALTED" not in vm.serial(), "JDK guest kernel WSOD"
                if time.monotonic() >= next_permission:
                    vm.approve_permission()
                    next_permission = time.monotonic() + 2
                # Read only the current completion file, leaving the large
                # JDK/repository pages out of the host observer's working set.
                if time.monotonic() < next_disk_scan:
                    return False
                next_disk_scan = time.monotonic() + 3
                # The exact completion token does not occur in a staged file:
                # Bash assembles it from separate printf arguments at runtime.
                return disk.contains("/users/runtimeprobe/done.txt", f"JDK_DONE {run_id}\n".encode())
            vm.wait(complete, timeout, "jdk-complete")
            vm.screenshot("jdk-complete")
            if gui_regression:
                # A second unchanged terminal must still launch after both
                # JVMs exit. Only the first session owns the result files.
                vm.click(1175, 287, double=True)
                vm.wait_shell("busyterm: bash ready", 2, False)
                vm.screenshot("second-terminal")
                vm.click(335, 10)
                vm.wait(lambda: "Process Name: ctrlmenu" in vm.serial(), 40, "control-center")
                time.sleep(2)
                vm.click(110, 456)
                time.sleep(1)
                vm.screenshot("control-center-after-java")
            vm.healthy()
        except Exception:
            if vm.process.poll() is None:
                time.sleep(2)  # Drain asynchronous fault diagnostics before stopping QEMU.
                vm.screenshot("jdk-failure")
                try:
                    vm.monitor("stop")
                    try:
                        diagnostic = ""
                        for cpu in range(cpus):
                            diagnostic += vm.monitor("cpu " + str(cpu))
                            registers = vm.monitor("info registers")
                            diagnostic += registers
                            stack = re.search(r"\bRSP=([0-9a-fA-F]+)", registers)
                            if stack:
                                diagnostic += vm.monitor("x/80gx 0x" + stack.group(1))
                        (folder / "failure-stacks.log").write_text(diagnostic)
                    finally:
                        vm.monitor("cpu 0")
                        vm.monitor("cont")
                except Exception as error:
                    (folder / "diagnostic-error.txt").write_text(str(error))
            raise
        finally:
            if vm.process.poll() is None:
                vm.monitor("quit")
                vm.process.wait(timeout=15)
        assert vm.process.returncode == 0, "QEMU did not exit normally"


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--cpus", type=int, choices=(1, 4), default=4)
    parser.add_argument("--qemu", default="qemu-system-x86_64", help="QEMU system emulator executable")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--tcg-thread", choices=("multi", "single"), default="multi", help="TCG host threading mode")
    parser.add_argument("--timeout", type=int, help="guest timeout in seconds (180; javac 600; jar 900; regression 1800)")
    parser.add_argument("--execution-mode", choices=("mixed", "int"), default="mixed")
    parser.add_argument("--jit-probe", action="store_true", help="compile and execute HelloWorld.main synchronously")
    parser.add_argument("--javac-probe", action="store_true", help="compile HelloWorld.java inside the guest before executing")
    parser.add_argument("--jar-probe", action="store_true", help="create and run a guest executable JAR; implies --javac-probe")
    parser.add_argument("--regression-probe", action="store_true", help="compile and run the multi-file Java regression suite")
    parser.add_argument("--gui-regression", action="store_true", help="launch another terminal and use Control Center")
    parser.add_argument("--reuse-stage", action="store_true", help="rebuild the owned image from its existing stage")
    args = parser.parse_args()
    args.javac_probe = args.javac_probe or args.jar_probe
    if args.timeout is None:
        args.timeout = 1800 if args.regression_probe else 900 if args.jar_probe else 600 if args.javac_probe else 180
    if args.jit_probe and args.execution_mode != "mixed":
        parser.error("--jit-probe requires --execution-mode mixed")
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    stage, image = evidence / "stage", evidence / "jdk.img"
    lock = jdk_runtime.load_lock()
    result = {"status": "FAIL", "cpus": args.cpus, "jdk": lock["version"], "profile": "/usr/bin/java17",
              "accel": args.accel, "execution_mode": args.execution_mode, "jit_probe_requested": args.jit_probe,
              "javac_probe_requested": args.javac_probe,
              "jar_probe_requested": args.jar_probe,
              "regression_probe_requested": args.regression_probe,
              "archive_sha256": lock["sha256"]}
    try:
        result["qemu_version"] = subprocess.check_output([args.qemu, "--version"], text=True).splitlines()[0]
        result["tcg_thread"] = args.tcg_thread
        if args.reuse_stage:
            shutil.copy2(ROOT / "out/kernel.krl", stage / "system/kernel.krl")
            run_id = (evidence / "run-id").read_text().strip()
            jdk_runtime.stage(stage, jdk_runtime.cache_path(), jdk_runtime.load_lock())
            jdk_runtime.validate(stage, jdk_runtime.load_lock())
            prepare_compile_output(stage / "users/runtimeprobe", args.javac_probe)
            if args.jar_probe:
                prepare_empty_output(stage / "users/runtimeprobe", "jar-out")
            if args.regression_probe:
                prepare_empty_output(stage / "users/runtimeprobe", "regression-out")
                prepare_empty_output(stage / "users/runtimeprobe", "regression-jit-data")
                prepare_fd_offsets(stage / "users/runtimeprobe")
                jdk_regression.build_signal_probe(ROOT / "tests/linux_signal_roundtrip.S",
                                                  stage / "users/runtimeprobe/linux-signal-roundtrip")
            write_guest_script(stage / "users/runtimeprobe", run_id, args.execution_mode,
                               args.jit_probe, args.javac_probe, args.jar_probe, args.regression_probe)
        else:
            run_id = prepare(stage, evidence, args.execution_mode, args.jit_probe,
                             args.javac_probe, args.jar_probe, args.regression_probe)
            (evidence / "run-id").write_text(run_id + "\n")
        result["kernel_sha256"] = jdk_runtime.digest(stage / "system/kernel.krl")
        result["compat_sha256"] = jdk_runtime.digest(stage / lock["home"] / "xj380/libxj380jdk17.so")
        result["profile_sha256"] = jdk_runtime.digest(stage / "usr/bin/java17")
        if args.javac_probe:
            result["javac_profile_sha256"] = jdk_runtime.digest(stage / "usr/bin/javac17")
            result["javac_output_empty_before_boot"] = True
            result["hello_source_sha256"] = jdk_runtime.digest(stage / "apps/java/HelloWorld.java")
        result["hello_launch_mode"] = "jar" if args.jar_probe else "classpath"
        if args.jar_probe:
            result["jar_profile_sha256"] = jdk_runtime.digest(stage / "usr/bin/jar17")
            result["jar_output_empty_before_boot"] = True
        if args.regression_probe:
            result["regression_output_empty_before_boot"] = True
            result["fd_output_empty_before_boot"] = True
            result["fd_probe_sha256"] = jdk_runtime.digest(stage / "users/runtimeprobe/linux-fd-offsets")
            result["fd_probe_source_sha256"] = jdk_runtime.digest(ROOT / "tests/linux_fd_offsets.c")
            result["regression_sources_sha256"] = {
                path.relative_to(stage).as_posix(): jdk_runtime.digest(path)
                for path in sorted((stage / "apps/java/regression").rglob("*")) if path.is_file()}
            result["regression_launcher_sha256"] = jdk_runtime.digest(stage / "usr/bin/jdk17-regression")
        spec = importlib.util.spec_from_file_location("jdk_images", ROOT / "OpenXJ380/tools/make_disk_image.py")
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        # A whole 128 MiB ext4 block-group boundary keeps host mke2fs from
        # trimming a tiny final group. Leave ample room for the complete JDK.
        images.build_image(stage, image, filesystem="ext4", size_mib=1090, esp_mib=64)
        try:
            boot(image, evidence / "boot", run_id, args.cpus, args.timeout, args.gui_regression,
                 qemu=args.qemu, tcg_thread=args.tcg_thread, accel=args.accel)
        finally:
            root = evidence / "root.img"
            partition(image, root)
            subprocess.run(["debugfs", "-R", "rdump /users/runtimeprobe " + str(evidence), str(root)],
                           check=True, capture_output=True)
        result["version"] = read_result(root, "version.txt")
        result["hello"] = read_result(root, "hello.txt")
        result["version_status"] = read_result(root, "version.status")
        result["hello_status"] = read_result(root, "hello.status")
        if args.javac_probe:
            compiler_settings = read_result(root, "javac-version.txt")
            result["javac_version"] = next(
                (line for line in compiler_settings.splitlines() if line.startswith("javac 17.")), "")
            properties = runtime_properties(compiler_settings)
            result["filename_encoding"] = properties.get("sun.jnu.encoding")
            result["javac_version_status"] = read_result(root, "javac-version.status")
            result["javac_status"] = read_result(root, "javac.status")
            result["javac_output"] = read_result(root, "javac.txt")
            assert result["javac_version_status"] == result["javac_status"] == "0", result
            assert result["javac_version"].startswith("javac 17."), result
            assert result["filename_encoding"] == "UTF-8", result
            generated = evidence / "runtimeprobe/javac-out/HelloWorld.class"
            bytecode = generated.read_bytes()
            assert len(bytecode) >= 10 and bytecode[:4] == b"\xca\xfe\xba\xbe", "invalid guest-produced class file"
            result["guest_class_major"] = struct.unpack_from(">H", bytecode, 6)[0]
            assert result["guest_class_major"] == 61, "guest javac did not produce Java 17 bytecode"
            result["guest_class_sha256"] = jdk_runtime.digest(generated)
            result["guest_classpath"] = "/users/runtimeprobe/javac-out"
        if args.jar_probe:
            result["jar_version"] = read_result(root, "jar-version.txt")
            result["jar_version_status"] = read_result(root, "jar-version.status")
            result["jar_status"] = read_result(root, "jar.status")
            result["jar_output"] = read_result(root, "jar.txt")
            assert result["jar_version_status"] == result["jar_status"] == "0", result
            assert result["jar_version"].startswith("jar 17."), result
            guest_jar = evidence / "runtimeprobe/jar-out/HelloWorld.jar"
            result["jar_content"] = inspect_guest_jar(guest_jar, bytecode)
            result["guest_jar_sha256"] = jdk_runtime.digest(guest_jar)
            result["guest_jar_path"] = "/users/runtimeprobe/jar-out/HelloWorld.jar"
        assert result["version_status"] == result["hello_status"] == "0", result
        assert 'openjdk version "17.' in result["version"], result
        assert ("mixed mode" if args.execution_mode == "mixed" else "interpreted mode") in result["version"], result
        assert result["hello"] == "HelloWorld on XJ380", result
        if args.jit_probe:
            compiled_hello = read_result(root, "compiled-hello.txt")
            result["compiled_hello_output"] = compiled_hello
            result["compiled_hello_log"] = "runtimeprobe/compiled-hello.xml"
            result["compiled_hello_status"] = read_result(root, "compiled-hello.status")
            result["hello_compilations"] = compiled_hello_methods(read_result(root, "compiled-hello.xml"))
            assert result["compiled_hello_status"] == "0", result
            assert "HelloWorld on XJ380" in compiled_hello.splitlines(), result
            assert result["hello_compilations"], "HelloWorld.main did not produce JIT compilation evidence"
        if args.regression_probe:
            result["fd_offsets"] = fd_offsets.inspect_outputs(evidence / "runtimeprobe")
            result["signal_roundtrip_status"] = read_result(root, "signal-roundtrip.status")
            result["signal_roundtrip_output"] = read_result(root, "signal-roundtrip.txt")
            assert result["signal_roundtrip_status"] == "0", result["signal_roundtrip_output"]
            result["regression_status"] = read_result(root, "regression.status")
            result["regression_output"] = read_result(root, "regression.txt")
            assert result["regression_status"] == "0", \
                "Java regression exit " + result["regression_status"] + ": " + result["regression_output"]
            jdk_regression.check_steps(result["regression_output"])
            result["regression"] = jdk_regression.inspect_outputs(evidence / "runtimeprobe/regression-out")
            if args.jit_probe:
                result["regression_jit_status"] = read_result(root, "regression-jit.status")
                assert result["regression_jit_status"] == "0", result
                result["regression_jit_cases"] = jdk_regression.check_output(read_result(root, "regression-jit.txt"))
                result["regression_compilations"] = jdk_regression.compiled_methods(read_result(root, "regression-jit.xml"))
        result["status"] = "PASS"
        result["terminal_sessions"] = 2 if args.gui_regression else 1
        result["control_center"] = args.gui_regression
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        (evidence / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
