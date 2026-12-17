"""Observe actual native caption/theme pixels and system text in a disposable QEMU image.

Uses existing build outputs only. Probe objects, link-input snapshots, account
fixtures and images live in a temporary directory and are removed on exit.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import time

from run_browser_qemu import capture, read_ppm
from run_native_ext4_qemu import ROOT, ninja_command, run


CAPTION_PAGES = {"system-empty-captions", "system-captions", "system-refreshed-captions",
                 "system-leading-j", "system-leading-accent", "system-leading-bracket", "system-long-caption"}
PAGES = CAPTION_PAGES | {"system-selection", "system-menu", "system-ime", "system-notices",
                         "system-notice-long-title"}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build_probe(work, caption_size, captions_only):
    command = ninja_command("out/sigtest.elf.o")
    command[command.index("-c") + 1] = str(ROOT / "tests/system_text_runtime_probe.cpp")
    command[command.index("-o") + 1] = str(work / "probe.o")
    command[command.index("-MF") + 1] = str(work / "probe.d")
    command.append("-DSYSTEM_CAPTION_SIZE=" + str(caption_size))
    if captions_only: command.append("-DSYSTEM_CAPTIONS_ONLY")
    run(*command, cwd=ROOT)
    command = ninja_command("out/sigtest.elf")
    command[command.index("out/sigtest.elf.o")] = str(work / "probe.o")
    command[command.index("-o") + 1] = str(work / "probe.elf")
    for i, argument in enumerate(command):
        if argument.startswith("out/") and (ROOT / argument).is_file():
            target = work / "link-inputs" / argument
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / argument, target)
            command[i] = str(target)
    run(*command, cwd=ROOT)


def caption_pixels(output, samples, font):
    width, height, pixels = read_ppm(output / "system-captions.ppm")
    _, _, empty = read_ppm(output / "system-empty-captions.ppm")
    _, _, long = read_ppm(output / "system-long-caption.ppm")
    refreshed_path = output / "system-refreshed-captions.ppm"
    refreshed = read_ppm(refreshed_path)[2] if refreshed_path.exists() else None
    checked = []
    for sample in samples:
        bx, by = sample["x"], sample["y"]
        prefix = sample["h_advance"] if font == "dejavu" else sample["prefix_advance"]
        found = []
        for y in range(by + 6, by + 26):
            for x in range(bx + 12, bx + 12 + prefix):
                rgb = pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]
                if max(rgb) < 80:
                    found.append((x, y))
        assert found, (font, sample)
        top, bottom = min(y for _, y in found) - by, max(y for _, y in found) + 1 - by
        reference_height = sample["reference_bottom"] - sample["reference_top"]
        target_top = 6 + (20 - reference_height) // 2
        target_bottom = target_top + reference_height
        center_error_twice = top + bottom - target_top - target_bottom
        full_ink = []
        for y in range(by + 6, by + 26):
            for x in range(bx + 12, bx + min(12 + sample["advance"], sample["width"] - 78)):
                rgb = pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]
                if max(rgb) < 80: full_ink.append((x, y))
        ink_fits = target_top + sample["ink_top"] >= 6 and target_top + sample["ink_bottom"] <= 26
        changed_shadow = 0
        for y in range(by, by + 6):
            for x in range(bx + 5, bx + min(sample["width"] - 80, sample["advance"] + 24)):
                index = (y * width + x) * 3
                changed_shadow += pixels[index:index + 3] != empty[index:index + 3]
        changed_after_refresh = None
        if refreshed is not None:
            changed_after_refresh = 0
            for y in range(by, by + 27):
                for x in range(bx + 5, bx + min(sample["width"] - 80, sample["advance"] + 24)):
                    index = (y * width + x) * 3
                    changed_after_refresh += pixels[index:index + 3] != refreshed[index:index + 3]
        checked.append({**sample, "observed_strong_ink_top": top, "observed_strong_ink_bottom": bottom,
                        "caption_content": [6, 26], "target_reference_top": target_top,
                        "target_reference_bottom": target_bottom, "center_error_twice": center_error_twice,
                        "centered": abs(center_error_twice) <= 2, "changed_shadow_pixels": changed_shadow,
                        "ink_fits_content": ink_fits,
                        "observed_full_strong_top": min(y for _, y in full_ink) - by,
                        "observed_full_strong_bottom": max(y for _, y in full_ink) + 1 - by,
                        "changed_after_forced_refresh_pixels": changed_after_refresh})
    # Long text must leave the real close/minimize/maximize sprites unchanged.
    button_changed = 0
    for y in range(32 + 5, 32 + 23):
        for x in range(32 + 680 - 74, 32 + 680 + 20):
            index = (y * width + x) * 3
            button_changed += pixels[index:index + 3] != long[index:index + 3]
    assert button_changed == 0, button_changed
    return checked


def leading_pixels(output, content):
    lead = [json.loads(line.split("LEAD ", 1)[1]) for line in content.splitlines() if "SYSTEM_TEXT LEAD " in line]
    lead_rows = [json.loads(line.split("LEAD_ROW ", 1)[1]) for line in content.splitlines() if "SYSTEM_TEXT LEAD_ROW " in line]
    checked = []
    for sample in lead:
        screen_w, _, screen = read_ppm(output / (sample["case"] + ".ppm"))
        mismatch = opaque_pixels = coverage_pixels = coverage_mismatches = 0
        expected_rows = {row["row"]: bytes.fromhex(row["gray"]) for row in lead_rows if row["case"] == sample["case"]}
        assert len(expected_rows) == sample["height"], sample
        for y in range(sample["height"]):
            for x, gray in enumerate(expected_rows[y]):
                offset = ((sample["y"] + y) * screen_w + sample["x"] + x) * 3
                # Foxland recolors partial alpha pixels after composition.
                # Opaque black strokes survive that pass unchanged, so compare
                # their complete spatial mask rather than AA intensities.
                expected_opaque = gray == 0
                actual_opaque = screen[offset:offset + 3] == bytes(3)
                opaque_pixels += expected_opaque
                mismatch += expected_opaque != actual_opaque
                coverage_pixels += gray < 224
                coverage_mismatches += (gray < 224) != (max(screen[offset:offset + 3]) < 224)
        checked.append({**sample, "opaque_pixels": opaque_pixels,
                        "opaque_mask_mismatches": mismatch,
                        "coverage_threshold": 224, "coverage_pixels": coverage_pixels,
                        "coverage_mask_mismatches": coverage_mismatches})
    return checked


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--base-image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--graphics", type=Path, default=ROOT / "out/graphics.sys")
    parser.add_argument("--kernel", type=Path, default=ROOT / "out/kernel.krl")
    parser.add_argument("--font", choices=["original", "dejavu", "xiaolai"], default="original")
    parser.add_argument("--expect-centered", action="store_true")
    parser.add_argument("--caption-size", type=int, default=10)
    parser.add_argument("--captions-only", action="store_true")
    parser.add_argument("--expect-selection", action="store_true")
    parser.add_argument("--expect-mask", action="store_true")
    parser.add_argument("--expect-leading", action="store_true")
    parser.add_argument("--expect-toast-title", action="store_true")
    args = parser.parse_args()
    if args.captions_only and (args.expect_mask or args.expect_selection or args.expect_toast_title):
        parser.error("Input/notification assertions require the complete system run")
    pages = CAPTION_PAGES if args.captions_only else PAGES
    output = args.artifact_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    result = {"status": "FAIL", "font": args.font, "caption_native_size": args.caption_size,
              "scope": "captions" if args.captions_only else "captions/native menu/IME/notifications",
              "graphics_sha256": sha(args.graphics),
              "kernel_sha256": sha(args.kernel), "source_sha256": sha(ROOT / "tests/system_text_runtime_probe.cpp")}
    with tempfile.TemporaryDirectory(prefix="xj380-system-text-") as directory:
        work = Path(directory)
        process = None
        try:
            build_probe(work, args.caption_size, args.captions_only)
            disk = work / "system.img"
            run("cp", "--reflink=auto", "--sparse=always", "--", args.base_image, disk)
            image = str(disk) + "@@1048576"
            for module in sorted((ROOT / "out").glob("*.sys")):
                run("mcopy", "-o", "-i", image, module, "::/system/mod/" + module.name)
            def account(name, kind, password):
                return struct.pack("<64si7?5xQQi64s4x", name.encode(), kind, *([True] * 7), 0, 0, 0, password.encode())
            registry = work / "usereg.dat"
            registry.write_bytes(struct.pack("<i4x", 2) + account("Root", 0, "") +
                                 account("systemprobe", 2, "SystemProbe123") + bytes(126 * 168))
            for source, target in ((args.kernel, "::/system/kernel.krl"),
                                   (args.graphics, "::/system/mod/graphics.sys"),
                                   (registry, "::/system/config/usereg.dat"),
                                   (work / "probe.elf", "::/apps/system/login/login.elf"),
                                   (ROOT / "out/desktop.elf", "::/apps/system/desktop/desktop.elf"),
                                   (ROOT / "out/dock.elf", "::/apps/system/dock/dock.elf")):
                run("mcopy", "-o", "-i", image, source, target)
            families = {"original": [ROOT / "font/ttf/XJ380F.ttf", ROOT / "font/ttf/XJ380C.ttf"],
                        "dejavu": [Path("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"),
                                   Path("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf")],
                        "xiaolai": [ROOT / "frameworks/StardustUI/fonts/xiaolai.ttf"] * 2}
            for font, name in zip(families[args.font], ["XJ380F.ttf", "XJ380C.ttf"]):
                run("mcopy", "-o", "-i", image, font, "::/system/resources/font/" + name)
            command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-accel", "tcg", "-m", "1024", "-smp", "4",
                       "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot", "-snapshot",
                       "-serial", "file:" + str(output / "serial.log"), "-nic", "none",
                       "-drive", f"if=none,id=system,format=raw,file={disk}",
                       "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
            (output / "command.json").write_text(json.dumps(command, indent=2))
            with (output / "qemu.log").open("w") as log:
                process = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.PIPE, stdout=log, stderr=log, text=True,
                                           env={**os.environ, "TMPDIR": str(work)})
                def hmp(text):
                    process.stdin.write(text + "\n")
                    process.stdin.flush()
                pointer_scale_x = pointer_scale_y = 1.0
                def pointer(x, y, button):
                    x, y = round(x * pointer_scale_x), round(y * pointer_scale_y)
                    for _ in range(32):
                        hmp("mouse_move -100 -100"); time.sleep(.04)
                    time.sleep(.6)
                    steps = max(1, (max(x, y) + 79) // 80)
                    previous_x = previous_y = 0
                    for step in range(1, steps + 1):
                        next_x, next_y = x * step // steps, y * step // steps
                        hmp(f"mouse_move {next_x - previous_x} {next_y - previous_y}")
                        previous_x, previous_y = next_x, next_y
                        time.sleep(.1)
                    time.sleep(.3)
                    hmp(f"mouse_button {button}"); time.sleep(.15); hmp("mouse_button 0"); time.sleep(.2)
                snapshots, entered, menu, ime = set(), False, False, False
                started = time.monotonic()
                while process.poll() is None and time.monotonic() - started < 180:
                    content = (output / "serial.log").read_text(errors="replace") if (output / "serial.log").exists() else ""
                    assert "Page fault virtual address (cr2)" not in content, "Guest page fault"
                    if not entered and time.monotonic() - started > 8:
                        hmp("sendkey ret"); entered = True
                    if "SYSTEM_TEXT MENU_READY" in content and not menu:
                        # Both 1:1 and 1:2 device scales land in harmless client
                        # space. Infer the scale from the real window callback.
                        pointer(600, 350, 1)
                        deadline = time.monotonic() + 2
                        match = None
                        while time.monotonic() < deadline:
                            latest = (output / "serial.log").read_text(errors="replace")
                            clicks = re.findall(r"SYSTEM_TEXT POINTER type=2 x=(\d+) y=(\d+)", latest)
                            if clicks:
                                match = clicks[-1]; break
                            time.sleep(.05)
                        assert match, "No real client callback for pointer calibration"
                        actual_x, actual_y = int(match[0]) + 140, int(match[1]) + 155
                        pointer_scale_x, pointer_scale_y = 600 / actual_x, 350 / actual_y
                        result["estimated_pointer_scale"] = [pointer_scale_x, pointer_scale_y]
                        for attempt in range(3):
                            pointer(400, 325, 2)
                            deadline = time.monotonic() + 1
                            observed = None
                            while time.monotonic() < deadline:
                                latest = (output / "serial.log").read_text(errors="replace")
                                right = re.findall(r"SYSTEM_TEXT POINTER type=3 x=(\d+) y=(\d+)", latest)
                                if right:
                                    observed = [int(value) for value in right[-1]]; break
                                time.sleep(.05)
                            if observed: break
                        assert observed, "Native window did not receive the context-menu click"
                        result["actual_menu_client_click"] = observed
                        menu = True
                    if "SYSTEM_TEXT IME_READY" in content and not ime:
                        match = re.search(r"SYSTEM_TEXT IME_READY mode=(\d+)", content)
                        if match and match.group(1) == "0":
                            hmp("sendkey ctrl-spc"); time.sleep(.3); capture(process, output, "system-ime-mode")
                        for key in "nihao": hmp("sendkey " + key); time.sleep(.12)
                        ime = True
                    for name in pages:
                        if name not in snapshots and "SYSTEM_TEXT SNAPSHOT " + name in content:
                            time.sleep(.3)
                            hmp("mouse_move 1200 800")
                            capture(process, output, name)
                            snapshots.add(name)
                    if "SYSTEM_TEXT COMPLETE" in content: break
                    time.sleep(.05)
                assert "SYSTEM_TEXT COMPLETE failures=0" in content, content[-10000:]
                assert pages <= snapshots, snapshots
                hmp("quit")
                process.wait(timeout=10)
                assert process.returncode == 0, process.returncode
            samples = [json.loads(line.split("CAPTION ", 1)[1]) for line in content.splitlines() if "SYSTEM_TEXT CAPTION " in line]
            result["captions"] = caption_pixels(output, samples, args.font)
            result["leading_masks"] = leading_pixels(output, content)
            if args.expect_leading: assert all(row["coverage_pixels"] > 0 and row["coverage_mask_mismatches"] == 0 and row["opaque_mask_mismatches"] == 0 for row in result["leading_masks"]), result["leading_masks"]
            if "system-notice-long-title" in snapshots:
                screen_w, screen_h, before = read_ppm(output / "system-notices.ppm")
                _, _, after = read_ppm(output / "system-notice-long-title.ppm")
                # The action card is above the later actionless card. Locate its
                # real full-width blue top stroke rather than assuming font height.
                card_x = screen_w - 336 - 12
                tops = [y for y in range(28, screen_h - 87)
                        if before[(y * screen_w + card_x + 20) * 3:(y * screen_w + card_x + 20) * 3 + 3] == bytes((40, 120, 240))]
                assert tops, "No actual notification top stroke"
                card_y = min(tops)
                title_changes = 0
                for y in range(card_y + 5, card_y + 43):
                    for x in range(card_x + 56, card_x + 300):
                        offset = (y * screen_w + x) * 3
                        title_changes += before[offset:offset + 3] != after[offset:offset + 3]
                assert title_changes > 0, "Long title was not actually presented"
                changes = 0
                for y in range(card_y + 10, card_y + 29):
                    for x in range(card_x + 308, card_x + 327):
                        offset = (y * screen_w + x) * 3
                        changes += before[offset:offset + 3] != after[offset:offset + 3]
                result["notification_title"] = {"card_x": card_x, "card_y": card_y,
                                                  "title_changed_pixels": title_changes,
                                                  "close_button_changed_pixels": changes}
                if args.expect_toast_title: assert changes == 0, result["notification_title"]
            mask_lines = [line.split("MASK ", 1)[1] for line in content.splitlines() if "SYSTEM_TEXT MASK " in line]
            if mask_lines:
                result["input_mask"] = json.loads(mask_lines[-1])
                mask = result["input_mask"]
                result["input_mask_status"] = "PASS" if mask["ink_pixels"] > 0 and not mask["mismatched_pixels"] and not mask["outside_field_pixels"] else "FAIL"
            if args.expect_mask: assert result.get("input_mask_status") == "PASS", result.get("input_mask")
            selection_lines = [line.split("SELECTION ", 1)[1] for line in content.splitlines() if "SYSTEM_TEXT SELECTION " in line]
            if selection_lines:
                result["selection"] = json.loads(selection_lines[-1])
                result["selection_status"] = "PASS" if result["selection"]["black_pixels_outside"] == 0 else "FAIL"
            if args.expect_selection:
                assert result.get("selection_status") == "PASS", result.get("selection")
            result["screenshots"] = sorted(snapshots)
            aligned = all(row["centered"] and row["changed_shadow_pixels"] == 0 and row["ink_fits_content"] and
                          row["changed_after_forced_refresh_pixels"] == 0
                          for row in result["captions"])
            result["alignment_status"] = "PASS" if aligned else "FAIL"
            if args.expect_centered: assert aligned, result["captions"]
            result["status"] = "PASS"
        except Exception as error:
            result["error"] = str(error)
            raise
        finally:
            if process is not None and process.poll() is None:
                process.terminate()
                try: process.wait(timeout=5)
                except subprocess.TimeoutExpired: process.kill(); process.wait()
            result["temporary_files_cleaned"] = True
            (output / "result.json").write_text(json.dumps(result, ensure_ascii=False, indent=2))
    print(json.dumps(result, ensure_ascii=False), flush=True)


if __name__ == "__main__": main()
