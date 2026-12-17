"""Boot production graphics + user ABI against three trusted font families.

All mutations target a disposable image. Fonts/probe/images are removed on exit;
JSON, logs and screenshots remain as reviewable evidence.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
from run_native_ext4_qemu import ROOT, ninja_command, run
from run_browser_qemu import capture, read_ppm


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--skip-build", action="store_true")
    parser.add_argument("--font", choices=["original", "dejavu", "xiaolai", "all"], default="all")
    args = parser.parse_args()
    work = Path(tempfile.mkdtemp(prefix="xj380-text-fixed-qemu-"))
    print(work, flush=True)
    disk = work / "system.img"
    try:
        if not args.skip_build: run("ninja", "-f", "build.ninja", "all", "-j6", cwd=ROOT)
        compile_command = ninja_command("out/sigtest.elf.o")
        compile_command[compile_command.index("-c") + 1] = str(ROOT / "tests/text_runtime_probe.cpp")
        compile_command[compile_command.index("-o") + 1] = str(work / "probe.o")
        compile_command[compile_command.index("-MF") + 1] = str(work / "probe.d")
        run(*compile_command, cwd=ROOT)
        link_command = ninja_command("out/sigtest.elf")
        link_command[link_command.index("out/sigtest.elf.o")] = str(work / "probe.o")
        link_command[link_command.index("-o") + 1] = str(work / "probe.elf")
        run(*link_command, cwd=ROOT)
        run("cp", "--sparse=always", ROOT / "XJ380.img", disk)
        image = str(disk) + "@@1048576"
        run("mcopy", "-o", "-i", image, ROOT / "out/kernel.krl", "::/system/kernel.krl")
        for module in (ROOT / "out").glob("*.sys"):
            run("mcopy", "-o", "-i", image, module, "::/system/mod/" + module.name)
        run("mcopy", "-o", "-i", image, work / "probe.elf", "::/apps/system/login/login.elf")
        fonts = {"original": [ROOT / "font/ttf/XJ380F.ttf", ROOT / "font/ttf/XJ380C.ttf"],
                 "dejavu": [Path("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"), Path("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf")],
                 "xiaolai": [ROOT / "frameworks/StardustUI/fonts/xiaolai.ttf"] * 2}
        results = {}
        for name, paths in fonts.items():
            if args.font != "all" and name != args.font: continue
            output = work / name
            output.mkdir()
            for font, target in zip(paths, ["XJ380F.ttf", "XJ380C.ttf"]):
                run("mcopy", "-o", "-i", image, font, "::/system/resources/font/" + target)
            serial = output / "serial.log"
            command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-accel", "tcg", "-m", "2048", "-smp", "4",
                       "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot", "-snapshot",
                       "-serial", "file:" + str(serial), "-nic", "none", "-drive", f"if=none,id=system,format=raw,file={disk}",
                       "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
            with (output / "qemu.log").open("w") as log:
                process = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.PIPE, stdout=log, stderr=log, text=True,
                                           env={**os.environ, "TMPDIR": str(output)})
                snapshots = set(); entered = False; moved = False; started = time.monotonic()
                try:
                    while time.monotonic() - started < 180 and process.poll() is None:
                        content = serial.read_text(errors="replace") if serial.exists() else ""
                        assert "Page fault virtual address (cr2)" not in content, content[-8000:]
                        if not entered and time.monotonic() - started > 8:
                            process.stdin.write("sendkey ret\n"); process.stdin.flush(); entered = True
                        if not moved and "TEXT_RUNTIME" in content:
                            process.stdin.write("mouse_move -1000 -1000\n"); process.stdin.flush(); moved = True
                        for page in ["native-login", "em-login", "native-window", "legacy-clip", "native-controls"]:
                            if page not in snapshots and f"TEXT_RUNTIME SNAPSHOT {page}" in content:
                                time.sleep(.3)
                                capture(process, output, page)
                                snapshots.add(page)
                        if "TEXT_RUNTIME DONE" in content:
                            assert "TEXT_RUNTIME DONE PASS" in content, content[-8000:]
                            break
                        time.sleep(.05)
                    else: raise AssertionError("probe timeout: " + str(serial))
                finally:
                    process.terminate()
                    try: process.wait(timeout=5)
                    except subprocess.TimeoutExpired: process.kill(); process.wait()
            assert len(snapshots) == 5, snapshots
            samples = [json.loads(line.split("SAMPLE ", 1)[1]) for line in content.splitlines() if "TEXT_RUNTIME SAMPLE " in line]
            checks = []
            for sample in samples:
                page = sample["page"]
                width, height, pixels = read_ppm(output / (page + ".ppm"))
                bx, by = (44, 59) if page == "native-window" else (0, 0)
                x0, y0 = bx + sample["x"], by + sample["y"]
                found = []
                for y in range(max(0, y0 - 12), min(height, y0 + 78)):
                    for x in range(x0, min(width, x0 + 198)):
                        r, g, b = pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]
                        if (r == g == b and r < 255) or (g == b and r < 153 and g < 221):
                            found.append((x, y))
                assert found, sample
                ink_top = min(y for x, y in found) - y0
                # Coverage measurement can be one row tighter than contour boxes.
                assert sample["ink_top"] <= ink_top <= sample["ink_top"] + 1, (name, sample, ink_top)
                if sample["col"] in (0, 3) and (sample["col"] == 3 or name == "dejavu"):
                    assert ink_top == 0, (name, sample, ink_top)
                checks.append({**sample, "observed_top": ink_top})
            results[name] = {"screenshots": sorted(snapshots), "samples": checks, "status": "PASS"}
            (work / "results.json").write_text(json.dumps(results, ensure_ascii=False, indent=2))
            print(name, "PASS", len(checks), "position samples", flush=True)
        print("Evidence:", work, flush=True)
    finally:
        disk.unlink(missing_ok=True)
        for extension in ("*.o", "*.elf", "*.d"):
            for path in work.glob(extension): path.unlink()

if __name__ == "__main__": main()
