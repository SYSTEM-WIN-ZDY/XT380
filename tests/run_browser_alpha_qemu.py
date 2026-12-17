"""Verify browser straight-alpha rendering using native XAPI in a cloned image.

The guest renders a data: HTML page and embedded PNG through the production
browser, then reads pixels from its real window. No network device is attached.
Only the disposable image receives the probe and current kernel/modules.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

from run_browser_qemu import capture
from run_native_ext4_qemu import ROOT, ninja_command, run


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--skip-build", action="store_true", help="use already built browser dependencies")
    args = parser.parse_args()
    work = Path(tempfile.mkdtemp(prefix="xj380-browser-alpha-qemu-"))
    print("Browser alpha QEMU workspace:", work, flush=True)
    if not args.skip_build:
        run("ninja", "-f", "build.ninja", "out/browser.elf", "out/kernel.krl", "out/graphics.sys", "-j8", cwd=ROOT)

    command = ninja_command("out/browser/browser_app.o")
    command[command.index("-c") + 1] = str(ROOT / "tests/browser_alpha_runtime_probe.cpp")
    command[command.index("-o") + 1] = str(work / "probe.o")
    command[command.index("-MF") + 1] = str(work / "probe.d")
    run(*command, cwd=ROOT)
    command = ninja_command("out/browser.elf")
    command[command.index("-o") + 1] = str(work / "probe.elf")
    command[command.index("out/browser/browser_app.o")] = str(work / "probe.o")
    if "$(cat" in command:
        index = command.index("$(cat")
        assert command[index + 1] == "out/browser-builtins.path)"
        command[index:index + 2] = [(ROOT / "out/browser-builtins.path").read_text().strip()]
    run(*command, cwd=ROOT)

    disk = work / "system.img"
    run("cp", "--reflink=auto", "--sparse=always", "--", ROOT / "XJ380.img", disk)
    image = str(disk) + "@@1048576"
    for source, target in ((ROOT / "out/kernel.krl", "::/system/kernel.krl"),
                           (work / "probe.elf", "::/apps/system/login/login.elf"),
                           (ROOT / "graphics/icon/browser.png", "::/system/resources/icon/browser.png")):
        run("mcopy", "-o", "-i", image, source, target)
    for module in sorted((ROOT / "out").glob("*.sys")):
        run("mcopy", "-o", "-i", image, module, "::/system/mod/" + module.name)

    serial = work / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
               "-serial", "file:" + str(serial), "-nic", "none",
               "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback",
               "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    result = {"result": "FAIL", "scope": "native browser PNG/CSS source-over, scaling and clipping",
              "failures": None, "serial": str(serial), "snapshots": [], "no_network": True,
              "stopped_via_host_quit": False}
    content = ""
    snapshots = set()
    try:
        with (work / "qemu.log").open("w") as output:
            process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                       cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})
            start, entered = time.monotonic(), False
            try:
                while process.poll() is None and time.monotonic() - start < 240:
                    content = serial.read_text(errors="replace") if serial.exists() else ""
                    assert "Page fault virtual address (cr2)" not in content, content[-14000:]
                    assert "sys_exit: Thread login exit with code 134." not in content, content[-14000:]
                    assert "Failed to load kernel module: graphics" not in content, content[-14000:]
                    if not entered and time.monotonic() - start > 8:
                        process.stdin.write("sendkey ret\n")
                        process.stdin.flush()
                        entered = True
                    for line in content.splitlines():
                        if "BROWSER_ALPHA SNAPSHOT " in line:
                            name = line.split("BROWSER_ALPHA SNAPSHOT ", 1)[1].strip()
                            assert name == "alpha-page", name
                            if name not in snapshots:
                                capture(process, work, name)
                                snapshots.add(name)
                    if "BROWSER_ALPHA COMPLETE" in content:
                        break
                    time.sleep(0.1)
                else:
                    raise AssertionError("Browser alpha probe did not finish: " + str(serial))
                assert "BROWSER_ALPHA COMPLETE failures=0" in content, content[-24000:]
                assert "BROWSER_ALPHA FAIL" not in content, content[-24000:]
                assert snapshots == {"alpha-page"}, snapshots
                process.stdin.write("quit\n")
                process.stdin.flush()
                process.wait(timeout=10)
                assert process.returncode == 0
                result.update(result="PASS", failures=0, stopped_via_host_quit=True)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=5)
        print("Browser alpha QEMU PASS", flush=True)
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        result["passes"] = content.count("BROWSER_ALPHA PASS")
        result["snapshots"] = [str(work / (name + ".png")) for name in sorted(snapshots)]
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
