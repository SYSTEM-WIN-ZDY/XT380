#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure signed-out QQ in fresh disposable guests. Contacts QQ, never submits a login."""
import argparse
from functools import partial
import json
import os
from pathlib import Path
from statistics import median
import struct
import subprocess
import tempfile
import time

import run_linux_ime_qemu as ime
from run_linux_ime_qemu import seed_copy
import run_qq_qemu as qq
from run_wine_startup_qemu import system_disk_stats


INTERACTION_LIMIT_SECONDS = 3.0
LOAD_PROGRAM = "/apps/glibc-host/qq-io-load"


def stage_load(stage, backend, writers):
    ime.stage_probe(stage, backend, "")
    home = stage / ime.HOME[1:]
    binary = stage / LOAD_PROGRAM[1:]
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                    qq.ROOT / "tests/qq_io_load.c", "-o", binary], check=True)
    elf = ime.Elf.read(binary)
    if (not elf or elf.interpreter != "/lib64/ld-linux-x86-64.so.2" or elf.rpath or elf.runpath
            or set(elf.needed) != {"libc.so.6"}):
        raise ValueError("unexpected writer linkage")
    # Only the new user's shortcut changes. Keep all arguments from the
    # packaged entry and leave the installed executable and shortcut intact.
    entry = (qq.qq_runtime.RESOURCES / "QQ.desktop").read_text()
    if entry.count("\nExec=/opt/QQ/qq ") != 1:
        raise ValueError("unexpected QQ desktop entry")
    (home / "LoadedQQ.desktop").write_text(entry.replace("\nExec=", f"\nExec={LOAD_PROGRAM} {writers} "))
    shortcut = json.loads((qq.qq_runtime.RESOURCES / "QQ.jlo").read_text())
    shortcut["Path"] = ime.HOME + "/LoadedQQ.desktop"
    (home / "desktop/QQ.jlo").write_text(json.dumps(shortcut))


def writer_counts(disk, writers):
    counts = []
    for index in range(writers):
        data = ime.live_file(disk, ime.HOME + f"/.qq-load-{index}")
        if len(data) != 256:
            return None
        count, mismatch, check = struct.unpack("<II244xI", data)
        if not count or count ^ check != 0xffffffff:
            return None
        if mismatch:
            problems = [name for bit, name in ((1, "CPUID"), (2, "/proc/cpuinfo"), (4, "missing SSE2 or CPU data"))
                        if mismatch & bit]
            raise AssertionError("guest CPU capability mismatch: " + ", ".join(problems))
        counts.append(count)
    return counts


def record_progress(disk, result, stage):
    progress = result.setdefault("writer_counts", {})
    previous = next(reversed(progress.values())) if progress else None
    deadline = time.monotonic() + 1
    while time.monotonic() < deadline:
        counts = writer_counts(disk, result["writers"])
        if counts:
            progress[stage] = counts
            if previous and any(b <= a for a, b in zip(previous, counts)):
                raise AssertionError("background writes did not advance through " + stage)
            return
        time.sleep(.02)
    raise AssertionError("missing writer progress at " + stage)


def check_interactions(result):
    # A median can hide a single long stall. Check all samples, including
    # the one transition between panels, separately from cold launch time.
    worst = max([result["switch_to_account_seconds"] * 1000] +
                [ms for values in result["samples_ms"].values() for ms in values] +
                [event["selection_ms"] for event in result.get("ime", [])])
    result["worst_interaction_ms"] = worst
    if worst >= INTERACTION_LIMIT_SECONDS * 1000:
        raise AssertionError(f"QQ interaction took {worst:g} ms, expected strictly below 3000 ms")


def sent(vm, command):
    # StockVM.click includes pointer motion before the press and a pause after release.
    return next(event["sent_ns"] for event in reversed(vm.timeline) if event.get("command") == command) / 1e9


def capture(vm):
    raw = vm.runtime / "panel.tmp"
    try:
        vm.monitor("screendump " + str(raw))
        return qq.read_ppm(raw)
    finally:
        raw.unlink(missing_ok=True)


def counters(vm):
    data = system_disk_stats(vm.monitor("info blockstats"))
    if not {"rd_bytes", "wr_bytes", "rd_operations", "wr_operations", "flush_operations"} <= data.keys():
        raise AssertionError("missing system disk counters")
    return data


def counter_delta(before, after):
    if after.keys() != before.keys() or any(after[k] < before[k] for k in before):
        raise AssertionError("system disk counters changed or reset")
    return {k: after[k] - before[k] for k in before}


def account_ink(frame):
    if not qq.panel_visible(frame, "account"):
        raise AssertionError("lost QQ account panel")
    # The pinned client centers six lowercase w's around x=192. Count occupied
    # columns, so even a full-height two-pixel caret cannot look like a letter.
    width, _, pixels = frame
    return sum(any(pixels[(width * y + x) * 3] < 125 for y in range(197, 213)) for x in range(135, 250))


def matches_count(frame, letters):
    # The pinned font occupies 11 columns per w. Allow a caret, but not an
    # additional letter. This also rejects a prefilled field before typing.
    return abs(account_ink(frame) - 11 * letters) <= 2


def key_latency(vm, key, letters):
    before = letters - 1 if key == "w" else letters + 1
    if not matches_count(capture(vm), before):
        raise AssertionError("unexpected QQ account text before " + key)
    command = "sendkey " + key + " 35"
    vm.monitor(command)
    start = sent(vm, command)
    deadline = start + 5
    while time.monotonic() < deadline:
        frame = capture(vm)
        now = time.monotonic()
        if now >= deadline:
            break
        if matches_count(frame, letters):
            return (now - start) * 1000
        time.sleep(.01)
    qq.check_serial(vm.healthy())
    raise AssertionError("timeout waiting for QQ to display " + key)


def measure(vm, disk, online, timeout, *, result):
    start = sent(vm, "mouse_button 1")  # second press of the desktop double-click
    deadline = start + timeout
    previous = counters(vm)
    result["blockstats"] = {}
    result["permission_clicks_seconds"] = []

    def checkpoint(stage):
        nonlocal previous
        current = counters(vm)
        result["blockstats"][stage] = counter_delta(previous, current)
        previous = current

    panel = "scan"
    executed = None
    while time.monotonic() < deadline:
        serial = vm.healthy()
        qq.check_serial(serial)
        if executed is None:
            if qq.QQ_EXEC not in serial:
                if vm.approve_permission():
                    result["permission_clicks_seconds"].append(round(sent(vm, "mouse_button 1") - start, 3))
                time.sleep(.2)
                continue
            executed = time.monotonic()
            result["exec_seconds"] = round(executed - start, 3)
            checkpoint("launch_to_exec")
        if "WAYLAND_NATIVE_WINDOW" in serial:
            frame = capture(vm)
            now = time.monotonic()
            if now >= deadline:
                break
            if qq.panel_visible(frame, panel):
                result[panel + "_seconds"] = round(now - start, 3)
                if panel == "account":
                    result["switch_to_account_seconds"] = now - switched
                    checkpoint("scan_to_account")
                    break
                result["exec_to_scan_seconds"] = round(now - executed, 3)
                checkpoint("exec_to_scan")
                if result.get("writers"):
                    record_progress(disk, result, "scan")
                vm.click(150, 455)
                switched = sent(vm, "mouse_button 1")
                panel = "account"
                continue
        time.sleep(.15)
    if "account_seconds" not in result:
        raise AssertionError("timeout waiting for QQ " + panel + " panel")

    time.sleep(2)
    account_ink(capture(vm))  # confirm the panel is still present before clicking
    vm.click(110, 205)
    time.sleep(.9)
    if not matches_count(capture(vm), 0):
        raise AssertionError("expected an empty QQ account field")
    checkpoint("account_to_focus")
    if result.get("writers"):
        record_progress(disk, result, "focus")
    samples = result["samples_ms"] = {"w": [], "backspace": []}
    for key, values in samples.items():
        for letters in (range(1, 7) if key == "w" else range(5, -1, -1)):
            values.append(key_latency(vm, key, letters))
            time.sleep(.16)
        result[key + "_ms"] = median(values)
    if not matches_count(capture(vm), 0):
        raise AssertionError("QQ account field did not return to its initial state")
    checkpoint("input")
    if result.get("writers"):
        record_progress(disk, result, "input")
        result["ime"] = []
        ime.select_qq_words(vm, disk, result["ime"], save_frames=False)
        record_progress(disk, result, "selection")
        checkpoint("selection")
    qq.check_serial(vm.healthy())
    result["input_ms"] = median(samples["w"] + samples["backspace"])
    check_interactions(result)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--online", action="store_true", required=True, help="allow the login screen to contact QQ")
    parser.add_argument("--image", type=Path, required=True, help="fresh QQ image without any user accounts")
    parser.add_argument("--output", type=Path, required=True, help="new directory for metrics and logs")
    parser.add_argument("--timeout", type=int, default=240, help="seconds from double-click to account panel")
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--writers", type=int, choices=range(5), default=0,
                        help="run 1–4 background ext4 writers and verify Chinese input under load")
    args = parser.parse_args(argv)
    if args.runs < 1 or args.timeout < 1 or not args.image.is_file():
        parser.error("expected positive --runs and --timeout and a regular image file")
    os.environ["QQ_NETWORK"] = "user"
    qq.require_unlocked(qq.ROOT)
    args.output.mkdir(parents=True)
    report = {"status": "FAIL", "requested_runs": args.runs,
              "exclusive_limit_seconds": INTERACTION_LIMIT_SECONDS, "runs": []}
    for number in range(1, args.runs + 1):
        folder = args.output / f"run-{number:02d}"
        folder.mkdir()
        record = {"run": number, "status": "FAIL", "writers": args.writers}
        try:
            with tempfile.TemporaryDirectory(prefix="xj380-qq-perf-") as temporary:
                if args.writers:
                    image = seed_copy(args.image, Path(temporary), "qq-online", args.writers, provision=stage_load)
                else:
                    image = seed_copy(args.image, Path(temporary), "qq-online", "")
                qq.boot(image, folder, True, 4, args.timeout, desktop_test=partial(measure, result=record),
                        command_factory=qq.build.qq_qemu_command, icon_point=(1175, 305), keep_screenshots=set())
        except (Exception, SystemExit) as error:
            record["error"] = str(error) or type(error).__name__
        qq.finish_run(folder, record)
        report["runs"].append(record)
        if "worst_interaction_ms" in record:
            report["worst_interaction_ms"] = max(report.get("worst_interaction_ms", 0), record["worst_interaction_ms"])
        passed = [run for run in report["runs"] if run["status"] == "PASS"]
        if passed:
            fields = ("scan_seconds", "account_seconds", "exec_to_scan_seconds", "switch_to_account_seconds",
                      "w_ms", "backspace_ms", "input_ms")
            report["medians"] = {name: median(run[name] for run in passed) for name in fields}
        if len(passed) == args.runs:
            report["status"] = "PASS"
        (args.output / "result.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"QQ run {number}/{args.runs}", record.get("error", report.get("medians")), flush=True)
    if report["status"] != "PASS":
        raise SystemExit(f"QQ performance runs passed {len(passed)}/{args.runs}, see {args.output / 'result.json'}")


if __name__ == "__main__":
    main()
