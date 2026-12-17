"""Capture production application rows and their real XAPI coordinates in QEMU.

All compilers/linkers write into a temporary directory. The original image and
shared out/ objects are read-only inputs. --app-build-dir selects an isolated
application build's saved link command for an after capture.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

from run_native_ext4_qemu import ROOT, ninja_command
from run_browser_qemu import ppm_to_png, read_ppm

WRAPS = ["xapi_DrawTextTop", "xapi_DrawMonoTextTop", "xapi_DrawTextInRect", "xapi_DrawTextEx",
         "xapi_EndPaint", "xapi_RefreshWindow", "xapi_RefreshPartWindow", "SetMsgPrcor", "xapi_UserLogin",
         "xapi_DrawPicture", "xapi_UserCreateFirst", "xapi_PutTextInputBox"]


def run(*args, **kwargs):
    return subprocess.run([str(arg) for arg in args], cwd=ROOT, check=True, **kwargs)


def compile_object(source, output, target="out/login/login.o"):
    command = ninja_command(target)
    command[command.index("-c") + 1] = str(source)
    command[command.index("-o") + 1] = str(output)
    command[command.index("-MF") + 1] = str(output) + ".d"
    run(*command)


def snapshot_link(command, work):
    command = list(command)
    for index, argument in enumerate(command):
        if argument.startswith("out/") and (ROOT / argument).is_file() and index != command.index("-o") + 1:
            target = work / "base" / argument
            target.parent.mkdir(parents=True, exist_ok=True)
            if not target.exists():
                shutil.copy2(ROOT / argument, target)
            command[index] = str(target)
    return command


def build_observed_app(case, work, app_build_dir):
    target = "out/" + ("login" if case in ("login", "oobe") else case) + ".elf"
    if app_build_dir:
        command = json.loads((app_build_dir / (Path(target).name + ".commands.json")).read_text())[-1]
    else:
        command = snapshot_link(ninja_command(target), work)
    compile_object(ROOT / "tests/app_text_audit_wrap.cpp", work / "observe.o")
    command = list(command)
    command[command.index("-o") + 1] = str(work / "application.elf")
    # Keep observer references in the archive group: sealed authentication
    # entry points can live in a runtime archive, rather than a direct object.
    position = command.index("--start-group") + 1 if "--start-group" in command else 1
    command.insert(position, str(work / "observe.o"))
    run(*command, *["--wrap=" + name for name in WRAPS])
    return work / "application.elf"


def build_driver(case, work, sample_path):
    path = "/apps/system/" + case + "/" + case + ".elf"
    source = work / "driver.cpp"
    argument = ", (char *)\"" + sample_path + "\"" if case == "fmanager" else ""
    source.write_text('''#include <x3api.h>
int main(int, char **, char **)
{
    INT64 auth = (INT64)xapi_UserLogin((char *)"audituser", (char *)"FontAudit123");
    char log[128];
    snprintf(log, sizeof(log), "APP_AUDIT_AUTH %lld\\n", (long long)auth);
    xapi_OutputSerial(log);
    xapi_Sleep(3500);
    char *arguments[] = {(char *)"''' + path + '"' + argument + ''', NULL};
    INT64 pid = (INT64)xapi_RunArgs((char *)"''' + path + '''", arguments);
    snprintf(log, sizeof(log), "APP_AUDIT_LAUNCH %lld\\n", (long long)pid);
    xapi_OutputSerial(log);
    while (true) xapi_Sleep(100);
}
''')
    compile_object(source, work / "driver.o")
    command = snapshot_link(ninja_command("out/login.elf"), work)
    for index, argument in enumerate(command):
        if argument.endswith("/out/login/login.o"):
            command[index] = str(work / "driver.o")
    command[command.index("-o") + 1] = str(work / "driver.elf")
    run(*command)
    return work / "driver.elf"


def analyze_pixels(pixels, width, height, traces, normal):
    """Compare actual framebuffer glyph pixels with each measured layout run.

    The development UART panel obscures lower-right pixels; those pixels are
    excluded and reported rather than mistaken for a missing application glyph.
    """
    origin_x, origin_y = (44, 59) if normal else (0, 0)
    results = []
    # Fields can be repainted for every key. Compare the final run at each
    # position rather than treating overwritten shorter strings as extra labels.
    latest = {}
    for row in traces:
        key = tuple(row["clip"]) if row["clip"] else (row["x"], row["y"], row["font"])
        latest[key] = row
    for row in sorted(latest.values(), key=lambda row: row["sequence"]):
        if not row["text"].strip():
            continue
        ink_left, ink_top, ink_right, ink_bottom = row["ink"]
        left = row["x"] + (0 if row["anchor"] == 0 else ink_left)
        top = row["y"] + ink_top
        right, bottom = left + ink_right - ink_left, row["y"] + ink_bottom
        clip = row["clip"]
        centered = None
        unclipped_ink = [left, top, right, bottom]
        if clip:
            if row["anchor"] == 0:
                reference_height = (row["reference"][1] - row["reference"][0] +
                                    row["text"].count("\n") * row["line_height"])
                centered = row["y"] - (clip[1] + (clip[3] - reference_height) // 2)
            left, top = max(left, clip[0]), max(top, clip[1])
            right, bottom = min(right, clip[0] + clip[2]), min(bottom, clip[1] + clip[3])
        rgb = [(row["color"] >> shift) & 255 for shift in (24, 16, 8)]
        found = []
        occluded = 0
        for y in range(max(0, top + origin_y), min(height, bottom + origin_y)):
            for x in range(max(0, left + origin_x), min(width, right + origin_x)):
                if x >= 876 and y >= 588:
                    occluded += 1
                    continue
                offset = (y * width + x) * 3
                pixel = pixels[offset:offset + 3]
                if max(abs(pixel[channel] - rgb[channel]) for channel in range(3)) <= 24:
                    found.append((x - origin_x, y - origin_y))
        observed = None
        if found:
            observed = [min(p[0] for p in found), min(p[1] for p in found),
                        max(p[0] for p in found) + 1, max(p[1] for p in found) + 1]
        results.append({"sequence": row["sequence"], "text": row["text"], "font_size": row["size"],
                        "reference_center_delta_y": centered, "clip": clip,
                        "measured_ink": unclipped_ink, "observed_foreground": observed,
                        "foreground_pixels": len(found), "overlay_pixels_excluded": occluded})
    return results


class Guest:
    def __init__(self, image, work, evidence):
        self.work, self.evidence = work, evidence
        self.mouse_scale_x = self.mouse_scale_y = 1.0
        self.serial_path = evidence / "serial.log"
        self.output = (evidence / "qemu.log").open("w")
        command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
                   "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
                   "-serial", "file:" + str(self.serial_path), "-nic", "none",
                   "-drive", f"if=none,id=system,format=raw,file={image},cache=writeback",
                   "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
        (evidence / "command.json").write_text(json.dumps(command, indent=2))
        self.process = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.PIPE, stdout=self.output,
                                        stderr=self.output, text=True, env={**os.environ, "TMPDIR": str(work)})

    def serial(self):
        text = self.serial_path.read_text(errors="replace") if self.serial_path.exists() else ""
        if getattr(self, "audit_logfile", None):
            result = subprocess.run(["mtype", "-i", self.audit_image_spec, self.audit_logfile], capture_output=True)
            if result.returncode == 0:
                text += "\n" + result.stdout.decode("utf-8", errors="replace")
        assert "APP_TEXT_AUDIT_DROPPED" not in text and "APP_TEXT_AUDIT_LOG_FAILED" not in text
        return text

    @staticmethod
    def draws(text):
        # A UART write can be in progress during the host poll. Only complete
        # lines are records; accepting the last partial line loses page handshakes.
        rows = []
        for line in text.split("\n")[:-1]:
            if "APP_TEXT_DRAW " not in line:
                continue
            try:
                rows.append(json.loads(line.split("APP_TEXT_DRAW ", 1)[1]))
            except json.JSONDecodeError:
                continue
        return rows

    def hmp(self, command):
        assert self.process.poll() is None, self.serial()[-4000:]
        self.process.stdin.write(command + "\n")
        self.process.stdin.flush()

    def wait(self, predicate, timeout=100):
        start = time.monotonic()
        while time.monotonic() - start < timeout:
            text = self.serial()
            if predicate(text):
                return text
            assert "Page fault virtual address (cr2)" not in text, text[-6000:]
            assert self.process.poll() is None, text[-6000:]
            time.sleep(.1)
        raise AssertionError("guest timeout\n" + self.serial()[-6000:])

    def key(self, name):
        self.hmp("sendkey " + name)
        time.sleep(.15)

    def type(self, text):
        names = {"/": "slash", ".": "dot", " ": "spc", "-": "minus", "_": "shift-minus"}
        for ch in text:
            self.key("shift-" + ch.lower() if ch.isupper() else names.get(ch, ch))

    def move(self, x, y):
        # Bounded PS/2 packets avoid overflow/coalescing after a large reset.
        for _ in range(32):
            self.hmp("mouse_move -100 -100")
            time.sleep(.04)
        time.sleep(.6)
        target_x, target_y = round(x * self.mouse_scale_x), round(y * self.mouse_scale_y)
        current_x = current_y = 0
        while current_x < target_x or current_y < target_y:
            dx, dy = min(100, target_x - current_x), min(100, target_y - current_y)
            self.hmp(f"mouse_move {dx} {dy}")
            current_x += dx
            current_y += dy
            time.sleep(.15)
        time.sleep(.4)

    def click(self, x, y, button=1):
        self.move(x, y)
        self.hmp("mouse_button " + str(button))
        time.sleep(.15)
        self.hmp("mouse_button 0")

    def screenshot(self, name):
        path = self.work / "capture.ppm"
        path.unlink(missing_ok=True)
        self.hmp("screendump " + str(path))
        for _ in range(150):
            if path.exists():
                try:
                    width, height, pixels = read_ppm(path)
                    ppm_to_png(path, self.evidence / (name + ".png"))
                    return width, height, pixels
                except (OSError, ValueError):
                    pass
            time.sleep(.04)
        raise AssertionError("incomplete screenshot")

    def permission(self):
        width, height, pixels = self.screenshot("latest")
        def pixel(x, y):
            return pixels[(y * width + x) * 3:(y * width + x) * 3 + 3]
        if width != 1280 or height != 768:
            return False
        green, red = pixel(300, 640), pixel(800, 640)
        visible = green[1] > green[0] + 30 and green[1] > green[2] + 15 and red[0] > red[1] + 30
        if visible:
            # Approve the real file access dialog in this disposable fixture.
            self.click(400, 646)
            time.sleep(.5)
        return visible

    def calibrate_mouse(self, normal):
        requested = (500, 200) if normal else (100, 100)
        previous = self.serial().count("APP_TEXT_CLICK")
        self.click(*requested)
        text = self.wait(lambda text: text.count("APP_TEXT_CLICK") > previous)
        line = [line for line in text.splitlines() if "APP_TEXT_CLICK " in line][-1]
        click = json.loads(line.split("APP_TEXT_CLICK ", 1)[1])
        origin = (44, 59) if normal else (0, 0)
        actual = (click["x"] + origin[0], click["y"] + origin[1])
        self.mouse_scale_x = requested[0] / actual[0]
        self.mouse_scale_y = requested[1] / actual[1]
        assert .2 <= self.mouse_scale_x <= 5 and .2 <= self.mouse_scale_y <= 5, (requested, actual)
        (self.evidence / "mouse-calibration.json").write_text(json.dumps({
            "requested": requested, "observed": actual,
            "scale": [self.mouse_scale_x, self.mouse_scale_y]}, indent=2))

    def click_and_present(self, x, y, expected_text=None):
        old = self.draws(self.serial())
        self.page_start_sequence = max((row["sequence"] for row in old), default=0)
        self.click(x, y)
        def presented(text):
            rows = self.draws(text)
            matches = [row for row in rows if row["sequence"] > self.page_start_sequence and
                       (expected_text is None or expected_text in row["text"]) ]
            completed = [int(value) for value in re.findall(r"APP_TEXT_PRESENT (?:endpaint|refresh) (\d+)", text)]
            if matches and completed and max(completed) >= min(row["sequence"] for row in matches):
                return True
            # Network and appearance pages can request native file access
            # before their first frame. Exercise that prompt rather than time out.
            self.permission()
            return False
        text = self.wait(presented)
        matches = [row for row in self.draws(text) if row["sequence"] > self.page_start_sequence and
                   (expected_text is None or expected_text in row["text"])]
        first = min(row["sequence"] for row in matches)
        completed = [int(value) for value in re.findall(r"APP_TEXT_PRESENT (?:endpaint|refresh) (\d+)", text)]
        # The preceding click (e.g. calibration) can still be draining its queue.
        # Only the completed frame that contains this page belongs to its trace.
        self.page_start_sequence = max((value for value in completed if value < first), default=0)

    def scroll_and_present(self):
        # Use the production native scrollbar: the QEMU basic PS/2 device does
        # not negotiate wheel packets, so HMP wheel events cannot test this path.
        self.page_start_sequence = max((row["sequence"] for row in self.draws(self.serial())), default=0)
        self.click(1264, 740)
        self.wait(lambda text: any(row["sequence"] > self.page_start_sequence and row["y"] >= 128
                                   for row in self.draws(text)), timeout=20)

    def capture(self, label, normal=False):
        previous = None
        stable = 0
        start = time.monotonic()
        path = self.work / "screen.ppm"
        while time.monotonic() - start < 60:
            path.unlink(missing_ok=True)
            self.hmp("screendump " + str(path))
            for _ in range(100):
                if path.exists():
                    try:
                        width, height, pixels = read_ppm(path)
                        break
                    except (OSError, ValueError):
                        pass
                time.sleep(.02)
            else:
                raise AssertionError("incomplete screenshot")
            # Exclude the development log and the changing Dock statistics.
            box = (38, 36, 850, min(height, 580)) if normal else (0, 26, width, min(height, 580))
            region = b"".join(pixels[(row * width + box[0]) * 3:(row * width + box[2]) * 3]
                              for row in range(box[1], box[3]))
            signature = hashlib.sha256(region).digest()
            stable = stable + 1 if signature == previous else 0
            previous = signature
            if stable >= 2:
                destination = self.evidence / (label + ".png")
                ppm_to_png(path, destination)
                traces = []
                for row in self.draws(self.serial()):
                    if row["sequence"] > getattr(self, "page_start_sequence", 0):
                        traces.append(row)
                (self.evidence / (label + ".json")).write_text(json.dumps(traces, ensure_ascii=False, indent=2))
                analysis = analyze_pixels(pixels, width, height, traces, normal)
                (self.evidence / (label + "-pixels.json")).write_text(
                    json.dumps(analysis, ensure_ascii=False, indent=2))
                print(destination, "draws", len(traces), flush=True)
                return traces
            time.sleep(.6)
        raise AssertionError("screen did not settle: " + label)

    def close(self):
        if self.process.poll() is None:
            self.hmp("quit")
            try:
                self.process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self.output.close()


def stage(image, work, application, case, language, kernel, graphics, font, sample_path):
    import struct
    spec = str(image) + "@@1048576"
    def copy(source, destination):
        run("mcopy", "-o", "-i", spec, source, "::" + destination,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    def directory(path):
        subprocess.run(["mmd", "-i", spec, "::" + path], stdin=subprocess.DEVNULL,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    copy(kernel, "/system/kernel.krl")
    for module in (ROOT / "out").glob("*.sys"):
        copy(module, "/system/mod/" + module.name)
    if graphics:
        copy(graphics, "/system/mod/graphics.sys")
    families = {"original": [ROOT / "font/ttf/XJ380F.ttf", ROOT / "font/ttf/XJ380C.ttf"],
                "dejavu": [Path("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"),
                           Path("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf")],
                "xiaolai": [ROOT / "frameworks/StardustUI/fonts/xiaolai.ttf"] * 2}
    for source, name in zip(families[font], ("XJ380F.ttf", "XJ380C.ttf")):
        copy(source, "/system/resources/font/" + name)
    for app in ("desktop", "dock"):
        copy(ROOT / ("out/" + app + ".elf"), "/apps/system/" + app + "/" + app + ".elf")
    registry = work / "registry.dat"
    def account(name, role, password):
        return struct.pack("<64si7?5xQQi64s4x", name.encode(), role, *([True] * 7), 0, 0, 0, password.encode())
    registry.write_bytes(struct.pack("<i4x", 3) + account("Root", 0, "") +
                         account("audituser", 2, "FontAudit123") + account("seconduser", 2, "FontAudit123") +
                         bytes(168 * 125))
    copy(registry, "/system/config/usereg.dat")
    settings = work / "settings.json"
    languages = {"zh": 0, "en": 1, "zh_CN": 0, "en_US": 1, "zh_MS": 2, "zh_TW": 3,
                 "ja_JP": 4, "fr": 5, "de": 6}
    settings.write_text(json.dumps({"language": languages[language],
                                    "mouse_pointer_speed": 100, "mouse_double_click": 500}))
    for user in ("Root", "audituser", "seconduser"):
        directory("/users/" + user)
        copy(settings, "/users/" + user + "/settings.json")
    directory("/users/audituser/desktop")
    directory(sample_path)
    directory(sample_path + "/Empty")
    (work / "Alpha.txt").write_text("Font audit\n")
    copy(work / "Alpha.txt", sample_path + "/Alpha.txt")
    copy(work / "Alpha.txt", sample_path + "/中文文件.txt")
    copy(work / "Alpha.txt", sample_path + "/Agyp ÁÉÅ 中文.txt")
    if case in ("login", "oobe"):
        seed = work / "language.dat"
        seed.write_text({"zh": "zh_CN", "en": "en_US"}.get(language, language))
        copy(seed, "/system/config/language.dat")
        copy(application, "/apps/system/login/login.elf")
        if case == "oobe":
            run("mdel", "-i", spec, "::/system/config/usereg.dat", stdout=subprocess.DEVNULL)
    else:
        copy(application, "/apps/system/" + case + "/" + case + ".elf")
        copy(build_driver(case, work, sample_path), "/apps/system/login/login.elf")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", choices=("fmanager", "ctrlmenu", "login", "oobe"), required=True)
    parser.add_argument("--language", choices=("zh", "en", "zh_CN", "en_US", "zh_MS", "zh_TW", "ja_JP", "fr", "de"), default="zh")
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img", help="FAT32 fixture copied before use")
    parser.add_argument("--app-build-dir", type=Path)
    parser.add_argument("--kernel", type=Path, default=ROOT / "out/kernel.krl")
    parser.add_argument("--graphics", type=Path)
    parser.add_argument("--font", choices=("original", "dejavu", "xiaolai"), default="original")
    parser.add_argument("--all-settings", action="store_true")
    parser.add_argument("--scroll-settings", action="store_true")
    parser.add_argument("--error-paths", action="store_true")
    parser.add_argument("--file-actions", action="store_true")
    parser.add_argument("--stress-path", action="store_true")
    args = parser.parse_args()
    language = {"zh": "zh_CN", "en": "en_US"}.get(args.language, args.language)
    catalog = {}
    for path in [ROOT / "translations" / (language + ".json"),
                 *sorted((ROOT / "translations" / language).glob("*.json"))]:
        catalog.update(json.loads(path.read_text(encoding="utf-8")))
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="xj380-app-layout-") as temporary:
        work = Path(temporary)
        application = build_observed_app(args.case, work, args.app_build_dir)
        image = work / "system.img"
        run("cp", "--reflink=auto", "--sparse=always", args.image, image)
        sample_path = "/users/audituser/desktop/" + ("Agyp ÁÉÅ 中文 audit" if args.stress_path else "Text audit")
        stage(image, work, application, args.case, args.language, args.kernel, args.graphics, args.font, sample_path)
        report = {"case": args.case, "language": args.language, "font": args.font,
                  "app_sha256": hashlib.sha256(application.read_bytes()).hexdigest(),
                  "kernel_sha256": hashlib.sha256(args.kernel.read_bytes()).hexdigest(),
                  "graphics_sha256": hashlib.sha256((args.graphics or ROOT / "out/graphics.sys").read_bytes()).hexdigest()}
        (evidence / "fixture.json").write_text(json.dumps(report, indent=2))
        guest = Guest(image, work, evidence)
        guest.audit_image_spec = str(image) + "@@1048576"
        app = "login" if args.case in ("login", "oobe") else args.case
        guest.audit_logfile = "::/apps/system/" + app + "/app-text-audit.log"
        try:
            guest.wait(lambda text: re.search(r"APP_TEXT_PRESENT (?:endpaint|refresh) [1-9]", text), timeout=300)
            guest.capture("initial", args.case == "fmanager")
            guest.calibrate_mouse(args.case == "fmanager")
            if args.case == "ctrlmenu":
                guest.click_and_present(460, 88, catalog["ctrlmenu.ui.app_showcase"])
                guest.capture("apps")
                guest.click_and_present(600, 88, catalog["ctrlmenu.config_system.system"])
                guest.capture("settings-0")
                if args.scroll_settings:
                    guest.scroll_and_present()
                    guest.capture("settings-0-scrolled")
                if args.all_settings:
                    pages = [line.split("|")[2][3:] for line in
                             (ROOT / "resources/ctrlmenu.settings").read_text().splitlines() if line.startswith("page|")]
                    for page in range(1, len(pages)):
                        guest.click_and_present(110, 149 + page * 44, catalog[pages[page]])
                        guest.capture("settings-" + str(page))
                        if args.scroll_settings and page in (2, 5, 7):
                            guest.scroll_and_present()
                            guest.capture("settings-" + str(page) + "-scrolled")
            elif args.case == "fmanager":
                rows = guest.draws(guest.serial())
                target = [row for row in rows if row["text"] == "Empty"][-1]
                local_x = target["x"] + 12
                local_y = target["clip"][1] + 1 if target["clip"] else target["y"] + 7
                guest.click(local_x + 44, local_y + 59)
                guest.capture("selected", True)
                if args.file_actions:
                    guest.click(local_x + 44, local_y + 59, button=2)
                    guest.capture("context-menu", True)
                    guest.click(local_x + 44 + 70, local_y + 59 + 45)
                    guest.wait(lambda text: "APP_TEXT_INPUT " in text)
                    guest.capture("inline-rename", True)
                    guest.key("ret")
                    time.sleep(.8)
                    guest.move(local_x + 44, local_y + 59)
                # The first click selected the row. Two paced complete clicks
                # dispatch the actual file manager's normal double-click path.
                guest.page_start_sequence = max(row["sequence"] for row in guest.draws(guest.serial()))
                # Context-menu dismissal consumes one click in the existing app
                # event path. Include that real dismissal before the double click.
                for _ in range(3 if args.file_actions else 2):
                    guest.hmp("mouse_button 1")
                    time.sleep(.12)
                    guest.hmp("mouse_button 0")
                    time.sleep(.12)
                expected = catalog["fmanager.ui.empty_folder"]
                guest.wait(lambda text: any(row["sequence"] > guest.page_start_sequence and expected in row["text"]
                                           for row in guest.draws(text)))
                guest.capture("empty-folder", True)
            elif args.case == "login":
                if args.error_paths:
                    guest.type("BadPass")
                    guest.key("ret")
                    guest.wait(lambda text: "APP_TEXT_AUTH -13" in text)
                    guest.capture("incorrect-password")
                    for _ in range(7):
                        guest.key("backspace")
                guest.type("FontAudit123")
                guest.capture("password")
                images = [json.loads(line.split("APP_TEXT_IMAGE ", 1)[1])
                          for line in guest.serial().split("\n")[:-1] if "APP_TEXT_IMAGE " in line]
                submit = [image for image in images if image["path"].endswith("nextstep.png")][-1]
                guest.click(submit["x"] + submit["width"] // 2, submit["y"] + 4)
                time.sleep(2)
                guest.capture("submit-top-half")
            elif args.case == "oobe":
                if args.error_paths:
                    guest.key("ret")
                    expected = catalog["login.ui.usernames_can_only_use_letters_numbers_spaces_underscores_and_hyp"][:12]
                    guest.wait(lambda text: any(expected in row["text"] for row in guest.draws(text)))
                    guest.capture("invalid-username")
                guest.type("auditfirst")
                guest.key("tab")
                guest.type("FontAudit123")
                guest.key("tab")
                guest.type("FontAudit123")
                guest.capture("filled")
                if args.error_paths:
                    guest.key("ret")
                    guest.wait(lambda text: "APP_TEXT_CREATE 0" in text)
                    time.sleep(2)
                    guest.capture("created")
        finally:
            guest.close()
        report["completed"] = True
        report["captures"] = [path.name for path in sorted(evidence.glob("*.png"))]
        (evidence / "fixture.json").write_text(json.dumps(report, indent=2))
    print("Scratch image and binaries removed; evidence:", evidence, flush=True)


if __name__ == "__main__":
    main()
