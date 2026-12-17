"""Verify CSS font metrics, baseline placement and clipping in a disposable QEMU image."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import time

from run_browser_qemu import capture
from run_native_ext4_qemu import ROOT, ninja_command, run


SNAPSHOTS = {"browser-text-initial", "browser-text-scrolled", "browser-text-clip", "browser-text-caret"}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build_probe(work):
    command = ninja_command("out/browser/browser_app.o")
    command[command.index("-c") + 1] = str(ROOT / "tests/browser_text_runtime_probe.cpp")
    command[command.index("-o") + 1] = str(work / "probe.o")
    command[command.index("-MF") + 1] = str(work / "probe.d")
    run(*command, cwd=ROOT)
    command = ninja_command("out/browser.elf")
    command[command.index("-o") + 1] = str(work / "probe.elf")
    command[command.index("out/browser/browser_app.o")] = str(work / "probe.o")
    command += ["--wrap=xapi_DrawTextEx", "--wrap=xapi_ImeSetContext"]
    if "$(cat" in command:
        index = command.index("$(cat")
        assert command[index + 1] == "out/browser-builtins.path)"
        command[index:index + 2] = [(ROOT / "out/browser-builtins.path").read_text().strip()]
    run(*command, cwd=ROOT)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--artifact-dir", type=Path, default=ROOT / "out/text-verification/browser")
    parser.add_argument("--skip-build", action="store_true")
    parser.add_argument("--timeout", type=int, default=180)
    args = parser.parse_args()
    args.artifact_dir.mkdir(parents=True, exist_ok=True)
    result = {"result": "FAIL", "scope": "production browser; local CSS 8/16/24/36px, CJK/Latin/accents/descenders, clipping and scroll"}
    with tempfile.TemporaryDirectory(prefix="xj380-browser-text-qemu-") as temporary:
        work = Path(temporary)
        print("Browser text QEMU workspace:", work, flush=True)
        serial, snapshots, content = work / "serial.log", set(), ""
        process = None
        try:
            if not args.skip_build:
                run("ninja", "-f", "build.ninja", "out/browser.elf", "out/kernel.krl", "out/graphics.sys", "-j8", cwd=ROOT)
            build_probe(work)
            result["binaries"] = {name: sha(path) for name, path in (
                ("probe.elf", work / "probe.elf"), ("kernel.krl", ROOT / "out/kernel.krl"),
                ("graphics.sys", ROOT / "out/graphics.sys"), ("browser.elf", ROOT / "out/browser.elf"))}
            result["sources"] = {name: sha(ROOT / name) for name in (
                "tests/browser_text_runtime_probe.cpp", "tests/run_browser_text_qemu.py",
                "user/browser/browser_app.cpp", "user/browser/browser_ui.h", "user/xapi/xtext.cpp",
                "kernel/syscall/xapi/xgui.cpp", "font/ttf/text_layout.cpp", "include/xtext.h")}
            disk = work / "system.img"
            run("cp", "--reflink=auto", "--sparse=always", "--", args.base_image, disk)
            image = str(disk) + "@@1048576"

            def account(name, user_type, password):
                return struct.pack("<64si7?5xQQi64s4x", name.encode(), user_type, *([True] * 7),
                                   0, 0, 0, password.encode())

            registry = work / "usereg.dat"
            registry.write_bytes(struct.pack("<i4x", 2) + account("Root", 0, "") +
                                 account("browserprobe", 2, "FormsProbe123") + bytes(168 * 126))
            for source, destination in ((ROOT / "out/kernel.krl", "::/system/kernel.krl"),
                                        (work / "probe.elf", "::/apps/system/login/login.elf"),
                                        (registry, "::/system/config/usereg.dat")):
                run("mcopy", "-o", "-i", image, source, destination)
            for module in sorted((ROOT / "out").glob("*.sys")):
                run("mcopy", "-o", "-i", image, module, "::/system/mod/" + module.name)
            command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
                       "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
                       "-serial", "file:" + str(serial), "-nic", "user,model=e1000",
                       "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback",
                       "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
            (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
            with (work / "qemu.log").open("w") as output:
                process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                           cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})
                start, entered = time.monotonic(), False
                while process.poll() is None and time.monotonic() - start < args.timeout:
                    content = serial.read_text(errors="replace") if serial.exists() else ""
                    assert "Page fault virtual address (cr2)" not in content, "Guest page fault; see serial.log"
                    assert "Failed to load kernel module: graphics" not in content, "Graphics module failed"
                    if not entered and time.monotonic() - start > 8:
                        process.stdin.write("sendkey ret\n")
                        process.stdin.flush()
                        entered = True
                    for line in content.splitlines():
                        if "BROWSER_TEXT SNAPSHOT " in line:
                            name = line.split("BROWSER_TEXT SNAPSHOT ", 1)[1].strip()
                            if name not in snapshots:
                                time.sleep(1.0)
                                capture(process, work, name)
                                snapshots.add(name)
                    if "BROWSER_TEXT COMPLETE" in content:
                        break
                    time.sleep(0.1)
                else:
                    raise AssertionError("Browser text probe did not finish")
            assert "BROWSER_TEXT COMPLETE failures=0" in content, "Guest text checks failed; see serial.log"
            assert SNAPSHOTS <= snapshots, "Missing visual evidence: " + str(SNAPSHOTS - snapshots)
            result["result"] = "PASS"
        except Exception as error:
            result["error"] = str(error)
            raise
        finally:
            if process is not None and process.poll() is None:
                try:
                    process.stdin.write("quit\n")
                    process.stdin.flush()
                    process.wait(timeout=10)
                except (BrokenPipeError, OSError, subprocess.TimeoutExpired):
                    process.kill()
                    process.wait(timeout=5)
            result.update(passes=content.count("BROWSER_TEXT PASS"), failures=content.count("BROWSER_TEXT FAIL"),
                          snapshots=sorted(snapshots),
                          coordinates=[line.split("BROWSER_TEXT COORD ", 1)[1] for line in content.splitlines()
                                       if "BROWSER_TEXT COORD " in line],
                          caret_observations=[line.split("BROWSER_TEXT CARET ", 1)[1] for line in content.splitlines()
                                              if "BROWSER_TEXT CARET " in line],
                          pixel_observations=[line.split("BROWSER_TEXT PIXELS ", 1)[1] for line in content.splitlines()
                                              if "BROWSER_TEXT PIXELS " in line])
            (work / "result.json").write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n")
            for source in work.iterdir():
                if source.suffix in (".png", ".json", ".log"):
                    shutil.copy2(source, args.artifact_dir / source.name)
            print(json.dumps(result, ensure_ascii=False, indent=2), flush=True)


if __name__ == "__main__":
    main()
