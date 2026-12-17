"""Exercise the real Control Center dropdown in a disposable four-CPU QEMU image.

Temporary native observation wrappers forward to the production handlers and
record publication, messages and key releases through QEMU's debug console.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

from run_app_text_audit import ROOT, Guest, compile_object, ninja_command, run, snapshot_link, stage


def build_graphics_probe(work):
    symbols = subprocess.check_output(["nm", str(ROOT / "out/graphics.sys")], text=True).splitlines()
    publish = next(line.split()[-1] for line in symbols if "publish_paint_controls" in line)
    message = next(line.split()[-1] for line in symbols if "_Z10do_message" in line)
    key_symbol = next(line.split()[-1] for line in symbols if "dropdown_key" in line)
    source = work / "observe.cpp"
    code = r'''
#include <graphics/window/paint_controls.h>
#include <krlibc.h>
#include <proto.hpp>
#include <syscall/pxapi.h>
#include <user/ui_language.h>
static void output(const char *text)
{
    while (*text) { asm volatile("outb %0, $0xe9" : : "a"((unsigned char)*text)); ++text; }
}
static void number(uint64_t value)
{
    char digits[24]; unsigned count = 0;
    do { digits[count++] = '0' + value % 10; value /= 10; } while (value);
    while (count) { char one[] = {digits[--count], 0}; output(one); }
}
static void field(const char *name, int value)
{
    output(name);
    if (value < 0) { output("-"); number((uint64_t)-(int64_t)value); }
    else number(value);
}
extern void real_publish(SHEET *, PaintControls *) asm("__REAL_PUBLISH__")
    __attribute__((visibility("default")));
void observe_publish(SHEET *, PaintControls *) asm("__WRAP_PUBLISH__");
void observe_publish(SHEET *sheet, PaintControls *controls)
{
    WINDOWLS *window = sht_found_win(xwmii, sht_img, sheet);
    bool observe = window && window->w_task && window->w_task->parent_group &&
                   !strcmp(window->w_task->parent_group->name, "ctrlmenu");
    int kind = controls->bars ? 1 : 0, selected = -1, count = 0, x = 0, y = 0, width = 0;
    if (controls->dropdowns)
    {
        dropdown_regt *item = controls->dropdowns;
        kind = 2; selected = item->selected; count = item->count;
        x = item->x; y = item->y; width = item->width;
    }
    real_publish(sheet, controls);
    if (observe)
    {
        field("DROPDOWN_FRAME {\"kind\":", kind);
        field(",\"selected\":", selected); field(",\"count\":", count);
        field(",\"x\":", x); field(",\"y\":", y); field(",\"width\":", width);
        field(",\"language\":", ui_language_snapshot());
        output("}\n");
    }
}
typedef void (*ObserverCallback)(uint64_t, uint64_t, uint64_t);
extern void real_message(uint64_t, uint64_t, uint64_t, ObserverCallback, tcb_t) asm("__REAL_MESSAGE__")
    __attribute__((visibility("default")));
void observe_message(uint64_t, uint64_t, uint64_t, ObserverCallback, tcb_t) asm("__WRAP_MESSAGE__");
void observe_message(uint64_t type, uint64_t high, uint64_t low, ObserverCallback callback, tcb_t task)
{
    real_message(type, high, low, callback, task);
    if (!task || !task->parent_group || strcmp(task->parent_group->name, "ctrlmenu")) return;
    if (type == MSG_LBUTTON)
    {
        output("DROPDOWN_CLICK {\"x\":"); number(high);
        output(",\"y\":"); number(low); output("}\n");
    }
    if (type == MSG_CRL && high >= 1600000 && high < 1600256)
    {
        output("APP_TEXT_CONTROL {\"id\":"); number(high);
        output(",\"value\":"); number(low); output("}\n");
    }
}
extern bool real_key(uint64_t, uint64_t) asm("__REAL_KEY__") __attribute__((visibility("default")));
bool observe_key(uint64_t, uint64_t) asm("__WRAP_KEY__");
bool observe_key(uint64_t type, uint64_t value)
{
    bool result = real_key(type, value);
    output("DROPDOWN_KEY {\"type\":"); number(type);
    output(",\"value\":"); number(value); output("}\n");
    return result;
}
'''
    code = (code.replace("__REAL_PUBLISH__", "__real_" + publish).replace("__WRAP_PUBLISH__", "__wrap_" + publish)
            .replace("__REAL_MESSAGE__", "__real_" + message).replace("__WRAP_MESSAGE__", "__wrap_" + message)
            .replace("__REAL_KEY__", "__real_" + key_symbol).replace("__WRAP_KEY__", "__wrap_" + key_symbol))
    source.write_text(code)
    command = ninja_command("out/kmod/graphics/graphics/components/dropdown.o")
    command[command.index("-c") + 1] = str(source)
    command[command.index("-o") + 1] = str(work / "observe.o")
    command[command.index("-MF") + 1] = str(work / "observe.d")
    run(*command)
    command = snapshot_link(ninja_command("out/graphics.sys"), work)
    command[command.index("-o") + 1] = str(work / "graphics.sys")
    run(*command, work / "observe.o", "-Wl,--wrap=" + publish, "-Wl,--wrap=" + message, "-Wl,--wrap=" + key_symbol)
    return work / "graphics.sys"


def records(text, marker):
    result = []
    for line in text.split("\n")[:-1]:
        if marker in line:
            try:
                result.append(json.loads(line.split(marker, 1)[1]))
            except json.JSONDecodeError:
                # A bounded UART queue can drop a fragment amid startup logs.
                # Never accept a partial record as a completed UI handshake.
                continue
    return result


def controls(text):
    return [event for event in records(text, "APP_TEXT_CONTROL ") if 1600000 <= event["id"] < 1600256]


class DropdownGuest(Guest):
    def __init__(self, image, work, evidence):
        self.work, self.evidence = work, evidence
        self.mouse_scale_x = self.mouse_scale_y = 1.0
        self.serial_path = evidence / "serial.log"
        self.debug_path = evidence / "dropdown-events.log"
        self.serial_path.unlink(missing_ok=True)
        self.debug_path.unlink(missing_ok=True)
        self.output = (evidence / "qemu.log").open("w")
        command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
                   "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
                   "-serial", "file:" + str(self.serial_path), "-nic", "none",
                   "-debugcon", "file:" + str(self.debug_path), "-global", "isa-debugcon.iobase=0xe9",
                   "-drive", f"if=none,id=system,format=raw,file={image},cache=writeback",
                   "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
        (evidence / "command.json").write_text(json.dumps(command, indent=2))
        self.process = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.PIPE, stdout=self.output,
                                        stderr=self.output, text=True, env={**os.environ, "TMPDIR": str(work)})

    def serial(self):
        normal = self.serial_path.read_text(errors="replace") if self.serial_path.exists() else ""
        events = self.debug_path.read_text(errors="replace") if self.debug_path.exists() else ""
        return normal + "\n" + events

    @staticmethod
    def draws(text):
        return []

    def calibrate_mouse(self, normal):
        assert not normal
        before = len(records(self.serial(), "DROPDOWN_CLICK "))
        self.click(100, 100)
        text = self.wait(lambda text: len(records(text, "DROPDOWN_CLICK ")) > before)
        click = records(text, "DROPDOWN_CLICK ")[before]
        self.mouse_scale_x = 100 / click["x"]
        self.mouse_scale_y = 100 / click["y"]
        assert .2 <= self.mouse_scale_x <= 5 and .2 <= self.mouse_scale_y <= 5
        (self.evidence / "mouse-calibration.json").write_text(json.dumps(click))

    def navigate(self, x, y, kind):
        before = len(records(self.serial(), "DROPDOWN_FRAME "))
        self.click(x, y)
        text = self.wait(lambda text: any(frame["kind"] == kind
                         for frame in records(text, "DROPDOWN_FRAME ")[before:]))
        return [frame for frame in records(text, "DROPDOWN_FRAME ")[before:] if frame["kind"] == kind][-1]

    def key(self, name):
        before = len([event for event in records(self.serial(), "DROPDOWN_KEY ") if event["type"] == 9])
        # Use a short physical press and wait for its real release. Monitor
        # command latency must not turn five distinct arrows into typematic repeats.
        self.hmp("sendkey " + name + " 10")
        self.wait(lambda text: len([event for event in records(text, "DROPDOWN_KEY ")
                                   if event["type"] == 9]) > before, timeout=15)


def completion(guest, before, selected):
    text = guest.wait(lambda text: len(controls(text)) > before, timeout=25)
    event = controls(text)[before]
    assert event["value"] == selected, event
    time.sleep(.5)
    return event


def main():
    # Shared audit helpers resolve `ninja` through PATH; retain the repository's
    # build guard for their read-only command snapshots as well as image builds.
    os.environ["PATH"] = str(ROOT) + os.pathsep + os.environ.get("PATH", "")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--image", type=Path, help="existing FAT32 image; otherwise build an isolated FAT32 fixture")
    parser.add_argument("--skip-build", action="store_true", help="use already verified artifacts with --image")
    args = parser.parse_args()
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="xj380-dropdown-qemu-") as temporary:
        work = Path(temporary)
        image = work / "system.img"
        if args.image:
            if not args.skip_build:
                run(ROOT / "ninja", "-f", "build.ninja", "all", "-j6")
            run("cp", "--reflink=auto", "--sparse=always", args.image, image)
        else:
            run(ROOT / "ninja", "-f", "build.ninja", "vdisk", "-j6", env={
                **os.environ, "VDISK_ROOT": str(work / "stage"), "VDISK_IMAGE": str(image), "VDISK_FS": "fat32",
            })
        application = ROOT / "out/ctrlmenu.elf"
        graphics = build_graphics_probe(work)
        stage(image, work, application, "ctrlmenu", "zh", ROOT / "out/kernel.krl",
              graphics, "original", "/users/audituser/desktop/Dropdown audit")
        run("mcopy", "-o", "-i", str(image) + "@@1048576", ROOT / "resources/ctrlmenu.settings",
            "::/system/resources/ctrlmenu.settings", stdout=subprocess.DEVNULL)
        guest = DropdownGuest(image, work, evidence)
        report = {"events": []}
        try:
            guest.wait(lambda text: records(text, "DROPDOWN_FRAME "), timeout=300)
            guest.calibrate_mouse(False)
            guest.navigate(600, 88, 1)
            field = guest.navigate(110, 413, 2)
            assert field["count"] == 7 and field["selected"] == 0, field
            report["field"] = field
            field_x, field_y = field["x"] + field["width"] // 2, field["y"] + 12
            guest.click(field_x, field_y)
            guest.capture("dropdown-open")
            before = len(controls(guest.serial()))
            guest.click(420, 600)
            report["events"].append(completion(guest, before, 0))
            # Select the second row with the mouse; all rows are in the popup
            # below the 24px field. Follow with keyboard selection of all seven.
            guest.click(field_x, field_y)
            before = len(controls(guest.serial()))
            guest.click(field_x, field_y + 55)
            report["events"].append(completion(guest, before, 1))
            # Ordinary desktop launches are Visitor. The first settings edit
            # must request CS; deny once and prove the persisted value returns.
            guest.capture("language-consent")
            frames_before_denial = len(records(guest.serial(), "DROPDOWN_FRAME "))
            guest.click(875, 646)
            guest.wait(lambda text: any(frame.get("selected") == 0 and frame.get("language") == 0
                                       for frame in records(text, "DROPDOWN_FRAME ")[frames_before_denial:]))
            guest.click(field_x, field_y)
            before = len(controls(guest.serial()))
            guest.click(field_x, field_y + 55)
            report["events"].append(completion(guest, before, 1))
            guest.click(400, 646)
            guest.wait(lambda text: any(frame.get("selected") == 1 and frame.get("language") == 1
                                       for frame in records(text, "DROPDOWN_FRAME ")))
            report["denied_save_preserved_language"] = True
            report["approved_save_published_language"] = True
            for selected in range(7):
                guest.click(field_x, field_y)
                before = len(controls(guest.serial()))
                guest.key("home")
                for _ in range(selected):
                    guest.key("down")
                guest.key("ret")
                report["events"].append(completion(guest, before, selected))
            guest.click(field_x, field_y)
            before = len(controls(guest.serial()))
            guest.key("esc")
            report["events"].append(completion(guest, before, 6))
            guest.capture("dropdown-selected-de")
            guest.wait(lambda text: any(frame.get("selected") == 6 and frame.get("language") == 6
                                       for frame in records(text, "DROPDOWN_FRAME ")))
            assert "Page fault virtual address (cr2)" not in guest.serial()
        except Exception:
            snapshot = work / "failure.ppm"
            guest.hmp("screendump " + str(snapshot))
            for _ in range(100):
                if snapshot.exists():
                    from run_browser_qemu import ppm_to_png
                    try:
                        ppm_to_png(snapshot, evidence / "failure.png")
                        break
                    except (OSError, ValueError):
                        pass
                time.sleep(.05)
            raise
        finally:
            guest.close()
        saved = {}
        for user in ("Root", "audituser"):
            output = subprocess.check_output(["mtype", "-i", str(image) + "@@1048576",
                                              "::/users/" + user + "/settings.json"], text=True)
            saved[user] = json.loads(output)["language"]
        assert saved == {"Root": 0, "audituser": 6}, saved
        report["saved_languages"] = saved
        report["status"] = "PASS"
        (evidence / "verification.json").write_text(json.dumps(report, ensure_ascii=False, indent=2))
        print("PASS: outside cancellation, mouse selection, seven keyboard selections, Escape and persisted language", flush=True)


if __name__ == "__main__":
    main()
