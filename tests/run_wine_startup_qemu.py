#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Time Notepad on an empty prefix and again after a clean wineserver exit."""
import argparse
import json
from pathlib import Path
import re
import tempfile
import time

from run_wine_qemu import HOME, ROOT, boot, build, require_unlocked, seed_desktop
from tools import wine_runtime as wine

FRAME = r"WAYLAND_FRAME surface=(\d+) size=721x512 [^\n]*presented=1"
WINE_EXEC = re.compile(r"execve process name :(wine(?:server)?64) ")
PREFIX = HOME + "/wine-data/prefix/"


def startup_command(image, serial, read_mib_s):
    command = build.wine_qemu_command(image, serial)
    if read_mib_s:
        # Limit only system-disk reads. Keep the regular bus, write cache
        # and flush semantics so both kernels see the same device.
        drives = [i + 1 for i, arg in enumerate(command[:-1])
                  if arg == "-drive" and "id=system" in command[i + 1].split(",")]
        if len(drives) != 1:
            raise ValueError("expected one system drive for the Wine benchmark")
        command[drives[0]] += f",bps_rd={read_mib_s << 20}"
    return command


def system_disk_stats(report):
    # HMP also lists empty optical drives. Only the system disk belongs
    # to the benchmark, and missing counters must remain distinguishable from zero.
    for line in report.splitlines():
        drive, _, counters = line.partition(":")
        if drive.strip() == "system":
            pattern = r"\b((?:rd|wr|flush)_(?:operations|total_time_ns)|(?:rd|wr)_bytes)=(\d+)\b"
            return {key: int(value) for key, value in re.findall(pattern, counters)}
    return {}


def registered_system_fonts(registry):
    # Wine also lists vertical aliases and its own bundled fonts. Count a
    # staged font only once, under the external-fonts key and its actual path.
    key = br"[Software\\Wine\\Fonts\\External Fonts]"
    prefix = br'="Z:\\system\\resources\\font\\'
    fonts = set()
    external = False
    for line in registry.splitlines():
        if line.startswith(b"["):
            external = line.startswith(key)
        elif external and line.startswith(b'"') and line.endswith(b'"'):
            _, match, filename = line[:-1].partition(prefix)
            if match and re.fullmatch(rb"[A-Za-z0-9_.-]+\.ttf", filename):
                fonts.add(filename.decode("ascii"))
    return sorted(fonts)


def measure(vm, disk, token, timeout):
    deadline = time.monotonic() + timeout

    def wait_for(pattern, offset, permissions=False, observations=None):
        next_check = time.monotonic() + 1.5
        while time.monotonic() < deadline:
            serial = vm.healthy()
            if "WSOD HALTED" in serial:
                raise AssertionError("kernel WSOD")
            match = re.search(pattern, serial[offset:])
            if observations is not None and (not observations or len(serial) > observations[-1][0]):
                observations.append((len(serial), time.monotonic()))
            if match:
                return time.monotonic(), match, offset + match.end()
            if permissions and time.monotonic() >= next_check:
                vm.approve_permission()
                next_check = time.monotonic() + 2
            time.sleep(.05)
        raise AssertionError("timeout waiting for " + pattern)

    exec_counts = {}
    exec_timeline = {}
    system_disk = {}

    def launch(offset, name):
        # Include prestarting the server in the first-run cost. Reopens and
        # older launchers may execute the loader before the server.
        observations = []
        start, _, first = wait_for(WINE_EXEC, offset, permissions=True, observations=observations)
        end, frame, after = wait_for(FRAME, first, observations=observations)
        # Match complete markers after timing ends. A serial poll can split
        # a marker or contain several execs, including some after the frame.
        log = vm.serial()[offset:after]
        counts = {"wine64": 0, "wineserver64": 0}
        timeline = []
        sample = 0
        for event in WINE_EXEC.finditer(log):
            while observations[sample][0] < offset + event.end():
                sample += 1
            counts[event[1]] += 1
            seconds = max(0, round(observations[sample][1] - start, 3))
            timeline.append({"exe": event[1], "seconds": seconds})
        if not all(counts.values()):
            raise AssertionError(f"missing Wine loader or new server during {name}: {counts}")
        exec_counts[name] = counts
        exec_timeline[name] = timeline
        elapsed = round(end - start, 3)
        print(name, elapsed, "seconds", flush=True)
        time.sleep(1.7)
        vm.screenshot(name)
        # Collect cumulative counts outside both launch intervals.
        system_disk[name] = system_disk_stats(vm.monitor("info blockstats"))
        return elapsed, frame[1], after

    fresh, surface, after = launch(0, "fresh-prefix")
    close_start = time.monotonic()
    vm.key("alt-f4")
    # Ignore earlier exits of the daemon's parent and helper processes.
    _, _, closed = wait_for("WAYLAND_WINDOW_FRAMES surface=" + surface + " ", after)
    exited, status, _ = wait_for(r"task: Process wineserver64 exit with code (-?\d+)\.", closed)
    if status[1] != "0":
        raise AssertionError("wineserver exit code " + status[1])
    # A periodic registry save can land on either side of the first frame.
    # Include the final save in a separate sample before the next launch.
    close_seconds = round(exited - close_start, 3)
    system_disk["server-exit"] = system_disk_stats(vm.monitor("info blockstats"))
    sizes = {}
    fonts = []
    for name in ("system.reg", "user.reg", ".update-timestamp", "drive_c/windows/system32/kernel32.dll"):
        data = disk.read_file(PREFIX + name, 32 << 20)
        if not data or (name.endswith(".reg") and not data.startswith(b"WINE REGISTRY Version 2")):
            raise AssertionError("invalid prefix file " + name)
        sizes[name] = len(data)
        if name == "user.reg":
            fonts = registered_system_fonts(data)

    time.sleep(1)
    offset = len(vm.serial())
    vm.click(1175, 287, double=True)
    existing, _, _ = launch(offset, "existing-prefix")
    return {"fresh_prefix_seconds": fresh, "close_to_server_exit_seconds": close_seconds,
            "existing_prefix_seconds": existing, "prefix_bytes": sizes,
            "exec_counts": exec_counts, "exec_timeline": exec_timeline, "system_disk": system_disk,
            "registered_system_fonts": fonts}


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--disk-dir", type=Path, help="temporary image directory, e.g. /dev/shm")
    parser.add_argument("--cpus", type=int, choices=(1, 4), default=1)
    parser.add_argument("--read-mib-s", type=int, default=0, help="system disk read limit in MiB/s (0 is unlimited)")
    parser.add_argument("--timeout", type=int, default=900, help="seconds for both launches after desktop login")
    args = parser.parse_args()
    if args.read_mib_s < 0:
        parser.error("--read-mib-s must be nonnegative")
    output = args.output.resolve()
    output.mkdir(parents=True)
    result = {"status": "FAIL", "cpus": args.cpus, "image_mib": 3650, "read_limit_mib_s": args.read_mib_s}
    try:
        with tempfile.TemporaryDirectory(prefix="wine-startup-", dir=args.disk_dir or output) as tmp:
            image = Path(tmp).resolve() / "desktop.img"
            with tempfile.TemporaryDirectory(prefix="wine-stage-") as work:
                root = Path(work) / "root"
                build.stage_full_system(root, include_linux_compat=True, filesystem="ext4")
                result["inputs"] = wine.stage_desktop(root)
                result["kernel_sha256"] = wine.terminal.digest(root / "system/kernel.krl")
                staged_fonts = {path.name for path in (root / "system/resources/font").glob("*.ttf")}
                home = seed_desktop(root, "Notepad.jlo")
                (home / "desktop/Notepad.jlo").write_text(json.dumps({
                    "Path": "/apps/Windows/Notepad.exe", "Icon": "/system/resources/icon/terminal.png"}))
                wine.build_disk(root, image, size_mib=result["image_mib"])
            result.update(boot(image, output, "", args.cpus, args.timeout, desktop_test=measure,
                               command_factory=lambda img, log: startup_command(img, log, args.read_mib_s)))
            missing = staged_fonts.difference(result["registered_system_fonts"])
            if missing or not staged_fonts:
                raise AssertionError(f"missing system fonts in Wine prefix: {sorted(missing) or 'none staged'}")
        result["status"] = "PASS"
    except Exception as exc:
        result["error"] = str(exc)
        raise
    finally:
        (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
