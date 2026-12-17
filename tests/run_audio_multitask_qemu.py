"""Exercise stock GUI apps during a complete MP3 through ./ninja justrun.

The production QEMU command, apps and audio backend are used. An explicit
--codec override supports diagnostic comparisons; its default is unchanged.
A disposable FAT image receives current production artifacts and
a test login. The default display is GTK; --display none is an explicit host
fallback. QEMU's production stdio monitor is carried through Ninja's console
pool. The original root serial.log is backed up before the wrapper replaces it.
"""
import argparse
import errno
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time

from run_browser_launch_qemu import StockVM
from run_browser_qemu import read_ppm
from audio_latency_probe import AudioLatencyProbe, parse_gva2gpa, parse_xp
from gui_window_probe import GuiWindowProbe

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools.ninja_build import (DEFAULT_AUDIO_BACKEND, DEFAULT_HDA_CODEC, copy_modules, copy_stardust_examples,
                               copy_system_apps)


def run(command, **kwargs):
    return subprocess.run([str(value) for value in command], cwd=ROOT, check=True, **kwargs)


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def launched_pid(name, content):
    matches = re.findall(r"build_user_stack proc=" + re.escape(name) + r" pid=(\d+)\b", content)
    pids = {int(value) for value in matches}
    assert len(pids) == 1, "Expected one new process identity for " + name + ": " + repr(sorted(pids))
    return pids.pop()


class NinjaVM(StockVM):
    def __init__(self, work):
        super().__init__(work)
        self.condition = threading.Condition()
        self.monitor_lock = threading.Lock()
        self.output = bytearray()
        self.eof = False
        self.close_template = None
        self.screen_size = None
        self.serial_snapshot = ""
        self.title_templates = {}
        self.caption_origins = set()
        self.audio_probe = None
        self.audio_timeline = []
        self.gui_probe = None
        self.gui_last_state = None
        self.quiet = False
        self.playback_active = False
        self.screenshots_during_playback = 0
        self.gui_windows = []
        self.focused_app = None
        self.next_normal_origin = None
        self.monitor_log = (work / "qemu.log").open("wb")

    def serial(self):
        path = ROOT / "serial.log"
        try:
            self.serial_snapshot = path.read_text(errors="replace")
        except OSError as error:
            # The default log lives on the Windows mount. Concurrent append
            # can transiently report ENODATA; keep the last complete snapshot
            # and retry on the next poll instead of aborting a healthy guest.
            if error.errno not in (errno.ENOENT, errno.ENODATA):
                raise
        return self.serial_snapshot

    def read_output(self):
        try:
            while True:
                chunk = os.read(self.process.stdout.fileno(), 8192)
                if not chunk:
                    break
                self.monitor_log.write(chunk)
                self.monitor_log.flush()
                with self.condition:
                    self.output.extend(chunk)
                    self.condition.notify_all()
        finally:
            with self.condition:
                self.eof = True
                self.condition.notify_all()

    def start(self, environment):
        command = ["./ninja", "justrun"]
        configuration = {"argv": command,
            "environment_overrides": {key: environment[key] for key in
                ("SUDO", "DEBUG", "KVM", "VDISK_IMAGE", "HDA_CODEC") if key in environment},
            "display": environment.get("DISPLAY_BACKEND", "gtk"),
            "sdl_driver": environment.get("SDL_AUDIODRIVER", "auto"),
            "audio_backend": environment.get("AUDIO_BACKEND", DEFAULT_AUDIO_BACKEND),
            "codec_override": environment.get("HDA_CODEC")}
        (self.work / "command.json").write_text(json.dumps(configuration, indent=2) + "\n")
        self.process = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, bufsize=0, start_new_session=True, env=environment)
        threading.Thread(target=self.read_output, daemon=True).start()
        deadline = time.monotonic() + 45
        with self.condition:
            while b"(qemu)" not in self.output:
                if self.eof or self.process.poll() is not None:
                    raise AssertionError("Default Ninja/QEMU startup failed: " + self.output.decode(errors="replace"))
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("No QEMU stdio monitor prompt from ./ninja justrun")
                self.condition.wait(min(remaining, .2))
            selected = re.search(rb"(?m)^QEMU audio: selected ([^\r\n]+)", self.output)
            self.audio_backend = selected.group(1).decode() if selected else configuration["audio_backend"]
        configuration["audio_backend"] = self.audio_backend
        (self.work / "command.json").write_text(json.dumps(configuration, indent=2) + "\n")

    def monitor(self, command):
        entry = {"command": command, "call_ns": time.monotonic_ns()}
        self.timeline.append(entry)
        with self.monitor_lock, self.condition:
            start = len(self.output)
            self.process.stdin.write(command.encode() + b"\n")
            self.process.stdin.flush()
            entry["sent_ns"] = time.monotonic_ns()
            deadline = time.monotonic() + 15
            while True:
                end = self.output.find(b"(qemu)", start)
                if end >= 0:
                    entry["ack_ns"] = time.monotonic_ns()
                    return bytes(self.output[start:end]).decode(errors="replace")
                if self.eof:
                    if command == "quit":
                        return ""
                    raise AssertionError("QEMU stdio monitor disconnected: " + command)
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("QEMU stdio monitor command: " + command)
                self.condition.wait(min(remaining, .2))

    def healthy(self):
        content = self.serial()
        bad = ("XAudio: FAIL", "audio: HDA loss", "audio: DMA", "AHCI: command completion timeout",
               "AHCI: device ready timeout", "Page fault virtual address (cr2)",
               "Failed to load kernel module: graphics", "message: pending queue full;",
               "message: asynchronous delivery failed:", "message: delivery worker creation failed:")
        for marker in bad:
            if marker in content:
                raise AssertionError("Guest failure: " + marker + "\n" + content[-6000:])
        if re.search(r"(?:kernel panic|panic:|assertion failed|general protection fault)", content, re.I):
            raise AssertionError("Guest kernel failure\n" + content[-6000:])
        assert self.process.poll() is None, "./ninja justrun exited before the regression completed"
        return content

    def screenshot(self, name):
        if self.playback_active:
            assert not self.quiet or name == "failure", "Quiet playback attempted a screenshot: " + name
            self.screenshots_during_playback += 1
        return super().screenshot(name)

    def wait(self, predicate, seconds, label):
        if not (self.quiet and self.playback_active):
            return super().wait(predicate, seconds, label)
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            self.healthy()
            if predicate():
                return
            time.sleep(.1)
        # The outer failure handler captures exactly one screenshot. Avoid
        # StockVM's extra timeout screendump while measuring quiet playback.
        raise AssertionError("Timeout waiting for " + label)

    def key(self, value):
        response = self.monitor("sendkey " + value + " 100")
        assert "unknown key" not in response.lower(), response
        time.sleep(.2)

    def observed_pointer(self):
        assert self.gui_probe is not None, "GUI pointer probe is not initialized"
        state = self.gui_probe.read_pointer(self)
        assert state["available"], "Cannot read actual pointer: " + repr(state.get("diagnostics"))
        return state

    def mouse_buttons(self, buttons, seconds=5):
        deadline, resend_at = time.monotonic() + seconds, 0
        while time.monotonic() < deadline:
            self.healthy()
            if time.monotonic() >= resend_at:
                self.monitor("mouse_button " + str(buttons))
                resend_at = time.monotonic() + .5
            state = self.observed_pointer()
            if state["btn"] == state["last_btn"] == buttons:
                self.timeline.append({"mouse_buttons_ack": buttons, "pointer": state})
                return state
            time.sleep(.03)
        raise AssertionError("Guest did not acknowledge mouse buttons " + str(buttons) + ": " + repr(state))

    def move(self, x, y, buttons=0, step=32):
        # HMP acknowledges injection, not guest consumption. Recompute every
        # bounded delta from the guest's absolute cursor, including lost or
        # coalesced reports; never accumulate a hypothetical host position.
        x, y = int(x), int(y)
        if self.screen_size:
            assert 0 <= x < self.screen_size[0] and 0 <= y < self.screen_size[1], "Pointer target is off screen"
        state = self.mouse_buttons(buttons)
        deadline = time.monotonic() + 20
        for attempt in range(256):
            self.healthy()
            assert state["btn"] == state["last_btn"] == buttons, "Mouse button state changed during movement"
            actual = state["x"], state["y"]
            if actual == (x, y):
                time.sleep(.03)
                state = self.observed_pointer()
                if (state["x"], state["y"]) == actual and state["btn"] == state["last_btn"] == buttons:
                    self.pointer = actual
                    self.timeline.append({"mouse_target_ack": [x, y], "attempts": attempt, "pointer": state})
                    return state
                continue
            if time.monotonic() >= deadline:
                break
            dx, dy = x - actual[0], y - actual[1]
            self.monitor(f"mouse_move {max(-step, min(step, dx))} {max(-step, min(step, dy))}")
            response_deadline = min(deadline, time.monotonic() + .5)
            while True:
                time.sleep(.03)
                state = self.observed_pointer()
                if (state["x"], state["y"]) != actual or time.monotonic() >= response_deadline:
                    break
        raise AssertionError("Actual pointer did not reach " + repr((x, y)) + ": " + repr(state))

    def click(self, x, y, double=False, relative=False):
        self.move(x, y)
        for _ in range(2 if double else 1):
            self.mouse_buttons(1)
            self.mouse_buttons(0)
            time.sleep(.18)

    def close_buttons(self, raw):
        width, height, pixels = read_ppm(raw)
        self.screen_size = (width, height)
        def classify(data):
            # Skyglass is translucent: identical theme pixels acquire
            # different RGB values over wallpaper and white app contents.
            # Match the white X and red body, rather than background RGB.
            return bytes(2 if min(r, g, b) >= 225 and max(r, g, b) - min(r, g, b) < 25 else
                         1 if r > g + 15 and r > b + 10 else 0
                         for r, g, b in zip(data[0::3], data[1::3], data[2::3]))
        if self.close_template is None:
            # Creation is logged before the first ordinary Run window has
            # finished painting. Never learn a wallpaper/blank template from
            # that early frame: require the red button and its white X first.
            if width < 572 or height < 55:
                return []
            candidate = [pixels[((37 + row) * width + 531) * 3:
                                ((37 + row) * width + 572) * 3] for row in range(18)]
            classified = [classify(row) for row in candidate]
            red = sum(row.count(1) for row in classified)
            white_x = sum(row[12:30].count(2) for row in classified[3:13])
            if red < 350 or white_x < 12 or min(classified[row].count(1) for row in (2, 13, 14)) < 30:
                return []
            self.close_template = candidate
        template = [classify(row) for row in self.close_template]
        classes = classify(pixels)
        matches, start, examined = [], 0, 0
        # Ignore the two translucent border columns. The central X glyph is
        # distinctive and permits a fast byte search in the classified image.
        while len(matches) < 64 and examined < 4096:
            position = classes.find(template[5][2:39], start)
            if position < 0:
                break
            start = position + 1
            examined += 1
            x, y = position % width - 2, position // width - 5
            if x < 0 or x + 41 > width or y < 0 or y + 18 > height:
                continue
            equal = sum(sum(a == b for a, b in zip(classes[(y + row) * width + x + 2:
                                                        (y + row) * width + x + 39], template[row][2:39]))
                        for row in (5, 7, 8, 9, 12, 14))
            if equal >= 216:  # Six 37-pixel rows, allowing six edge/blend differences.
                matches.append((x, y))
        return matches

    @staticmethod
    def describe_matches(matches):
        return f"matches={matches[:20]!r}; count={len(matches)}" + (" (capped at 64)" if len(matches) == 64 else "")

    def permission_approve_button(self, raw):
        width, height, pixels = read_ppm(raw)
        self.screen_size = (width, height)

        def rectangles(color):
            # Exact opaque button colors distinguish the trusted prompt from
            # the dimmed applications. Text makes holes inside the otherwise
            # connected rectangle, so detect components rather than one row.
            points, start = set(), width * (height // 2) * 3
            while True:
                offset = pixels.find(color, start)
                if offset < 0:
                    break
                start = offset + 3
                if offset % 3 == 0:
                    points.add(offset // 3)
            found = []
            while points:
                first = points.pop()
                pending = [first]
                left = right = first % width
                top = bottom = first // width
                count = 0
                while pending:
                    point = pending.pop()
                    x, y = point % width, point // width
                    left, right = min(left, x), max(right, x)
                    top, bottom = min(top, y), max(bottom, y)
                    count += 1
                    adjacent = [point - width, point + width]
                    if x:
                        adjacent.append(point - 1)
                    if x + 1 < width:
                        adjacent.append(point + 1)
                    for neighbor in adjacent:
                        if neighbor in points:
                            points.remove(neighbor)
                            pending.append(neighbor)
                w, h = right - left + 1, bottom - top + 1
                if w >= 80 and h >= 18 and count >= w * h * .7:
                    found.append((left, top, w, h))
            return found

        green = bytes((45, 112, 76))
        approvals, denials = rectangles(green), rectangles(bytes((132, 57, 64)))
        pairs = [(approve, deny) for approve in approvals for deny in denials
                 if 0 < deny[0] - approve[0] - approve[2] <= width // 4
                 and abs(approve[1] - deny[1]) <= 2 and abs(approve[3] - deny[3]) <= 2
                 and .8 <= approve[2] / deny[2] <= 1.25]
        if len(pairs) != 1:
            return None
        left, top, w, h = pairs[0][0]
        x, y = left + min(40, w // 4), top + h // 2
        if pixels[(y * width + x) * 3:(y * width + x + 1) * 3] != green:
            return None
        return {"approve": pairs[0][0], "deny": pairs[0][1], "click": (x, y)}

    def audio_snapshot(self, stage):
        if self.quiet and stage not in ("mp3-start", "full-mp3-complete", "final-live-state"):
            return
        if self.audio_probe:
            self.audio_timeline.append({"stage": stage, **self.audio_probe.snapshot(self)})

    def serial_drop_counters(self):
        # Read only after playback completes: the launch-log workload must
        # survive the regression, rather than disappear behind a full TX queue.
        kernel = self.work / "artifacts/system/kernel.krl"
        output = run(["nm", "-a", "-S", "-C", kernel], capture_output=True, text=True).stdout
        counters = {}
        for name in ("serial_tx_dropped_records", "serial_tx_dropped_bytes"):
            matches = re.findall(r"(?m)^([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+([bBdD])\s+" + name + r"$", output)
            assert len(matches) == 1, "Missing or ambiguous serial counter: " + name
            address, size, _kind = matches[0]
            address = int(address, 16)
            assert int(size, 16) == 8 and address % 8 == 0 and address >= 0xffff800000000000
            physical = parse_gva2gpa(self.monitor("gva2gpa 0x%x" % address))
            counters[name] = struct.unpack("<Q", parse_xp(self.monitor("xp /1gx 0x%x" % physical), physical, 1))[0]
        return counters

    def cascade_after(self, origin):
        return origin % (self.screen_size[1] // 2) + 32

    def track_window(self, app):
        self.gui_windows.append(app)
        self.timeline.append({"window_created": app["name"], "origin": app["origin"],
                              "window": app.get("window"), "sheet": app.get("sheet"),
                              "window_count": len(self.gui_windows), "time_ns": time.monotonic_ns()})

    def wait_gui(self, predicate, seconds, label):
        assert self.gui_probe is not None, "GUI observation probe is not initialized"
        deadline, last = time.monotonic() + seconds, None
        while time.monotonic() < deadline:
            self.healthy()
            last = self.gui_probe.snapshot(self)
            self.gui_last_state = last
            if last["available"] and predicate(last):
                self.timeline.append({"gui_snapshot": last, "label": label})
                return last
            time.sleep(.2)
        self.timeline.append({"gui_snapshot": last, "label": label, "timeout": True})
        raise AssertionError("No stable observed GUI state for " + label + ": " +
                             repr((last or {}).get("diagnostics", [])))

    def observed_focus(self, label):
        focus = self.gui_probe.read_focus(self)
        assert focus["available"], "Cannot read actual focus: " + repr(focus.get("diagnostics"))
        self.timeline.append({"gui_focus": focus, "label": label})
        return focus

    def cycle_windows(self, count, label):
        for _ in range(count):
            before = self.observed_focus(label + "-before")
            self.key("alt-tab")
            deadline = time.monotonic() + 5
            while True:
                after = self.observed_focus(label + "-after")
                if after["sheet"] != before["sheet"]:
                    break
                if time.monotonic() >= deadline:
                    raise AssertionError("AltTab did not change the observed focus: " + repr(after))
                self.healthy()
                time.sleep(.1)
        self.timeline.append({"quiet_alt_tab": count, "label": label, "time_ns": time.monotonic_ns()})

    def select_window(self, app, label):
        state = self.wait_gui(lambda state: any(window["window"] == app["window"] for window in state["windows"]),
                              10, label + "-present")
        target = next(window for window in state["windows"] if window["window"] == app["window"])
        assert target["app"] == app["name"] and target["sheet"] == app["sheet"], "Observed window identity changed"
        for attempt in range(min(36, len(state["windows"]) * 2 + 4)):
            if self.observed_focus(label + "-select")["sheet"] == target["sheet"]:
                selected = self.wait_gui(lambda state: state["focus_sheet"] == target["sheet"],
                                         10, label + "-actual-selected")
                return next(window for window in selected["windows"] if window["window"] == app["window"])
            self.cycle_windows(1, label + "-select-" + str(attempt))
        raise AssertionError("AltTab never selected the actual target window: " + app["name"])

    def launch_quiet(self, path, name, width):
        before = len(self.serial())
        initial = self.wait_gui(lambda state: True, 10, name + "-before-launch")
        old_windows = {window["window"] for window in initial["windows"]}
        run_count = self.serial().count("Process Name: elfrun")
        self.key("meta_l-r")
        self.wait(lambda: self.serial().count("Process Name: elfrun") > run_count, 30, name + "-quiet-run-created")
        self.wait_gui(lambda state: any(window["window"] not in old_windows and window["title"] in ("运行", "Run")
                                        for window in state["windows"]), 20, name + "-actual-run-window")
        # The normal Run window creates its one focused textbox last. Its
        # message handler explicitly accepts Enter, so no mouse/screendump is
        # needed while the song is running.
        time.sleep(.5)
        self.key("ctrl-a")
        self.key("backspace")
        self.text(path)
        self.key("ret")
        self.wait(lambda: "build_user_stack proc=" + name in self.serial()[before:], 40, name + "-quiet-started")
        self.wait(lambda: "Process elfrun exit with code 0." in self.serial()[before:], 30, name + "-quiet-run-exit")
        self.require_playing()
        def appeared(state):
            candidates = [window for window in state["windows"]
                          if window["window"] not in old_windows and window["app"] == name]
            return len(candidates) == 1 and not any(window["title"] in ("运行", "Run") for window in state["windows"])
        state = self.wait_gui(appeared, 30, name + "-actual-created-window")
        target = next(window for window in state["windows"]
                      if window["window"] not in old_windows and window["app"] == name)
        geometry = target["geometry"]
        app = {"name": name, "path": path, "width": target["content_width"],
               "origin": [geometry["bx"], geometry["by"]], "window": target["window"], "sheet": target["sheet"],
               "pid": launched_pid(name, self.serial()[before:]), "launch_host_ns": time.time_ns(), "quiet": True}
        self.track_window(app)
        return app

    def wait_process_reaped(self, apps, seconds=20):
        deadline = time.monotonic() + seconds
        while True:
            content = self.healthy()
            reaped = {(name, int(pid)) for name, pid in
                      re.findall(r"task: Freeing process (\S+) \(PID: (\d+)\)", content)}
            for app in apps:
                app["process_reaped"] = (app["name"], app["pid"]) in reaped
            if all(app["process_reaped"] for app in apps):
                return True
            if time.monotonic() >= deadline:
                return False
            time.sleep(.2)

    def drag_window(self, app, target, label):
        x, y = target["geometry"]["bx"], target["geometry"]["by"]
        self.move(x + 100, y + 14)
        self.mouse_buttons(1)
        try:
            for attempt in range(16):
                x, y = target["geometry"]["bx"], target["geometry"]["by"]
                if (x, y) == (32, 64):
                    return target
                pointer = self.observed_pointer()
                # Confirm both cursor consumption and actual window movement
                # between bounded drag segments. A delayed initial press may
                # establish its grab offset on a later report.
                self.move(pointer["x"] + max(-64, min(64, 32 - x)),
                          pointer["y"] + max(-64, min(64, 64 - y)), buttons=1, step=16)
                last_geometry = None
                def settled(state):
                    nonlocal last_geometry
                    if state["focus_sheet"] != app["sheet"]:
                        return False
                    window = next((window for window in state["windows"] if window["window"] == app["window"]), None)
                    if not window:
                        return False
                    geometry = window["geometry"]["bx"], window["geometry"]["by"]
                    stable = geometry != (x, y) and geometry == last_geometry
                    last_geometry = geometry
                    return stable
                state = self.wait_gui(settled, 5, label + "-drag-segment-" + str(attempt))
                target = next(window for window in state["windows"] if window["window"] == app["window"])
            raise AssertionError("Native drag did not reach the observed destination: " + repr(target))
        finally:
            self.mouse_buttons(0)

    def close_quiet(self, app, label):
        self.require_playing()
        target = self.select_window(app, label)
        before = len(self.serial())
        x, y = target["geometry"]["bx"], target["geometry"]["by"]
        content_width = target["content_width"]
        width, height = self.screen_size
        if x + content_width + 20 >= width or y + 24 >= height:
            self.drag_window(app, target, label)
            state = self.wait_gui(lambda state: state["focus_sheet"] == app["sheet"] and any(
                window["window"] == app["window"] and
                0 <= window["geometry"]["bx"] + window["content_width"] - 1 < width and
                0 <= window["geometry"]["by"] + 14 < height for window in state["windows"]),
                10, label + "-after-drag")
            target = next(window for window in state["windows"] if window["window"] == app["window"])
            x, y = target["geometry"]["bx"], target["geometry"]["by"]
            content_width = target["content_width"]
        app["origin"] = [x, y]
        app["width"] = content_width
        # create_window places the center of the native red close control at
        # content-width - 1, y + 14; its 24px frame is not part of that width.
        close_x, close_y = x + content_width - 1, y + 14
        assert 0 <= close_x < width and 0 <= close_y < height, "Observed close control is still off screen"
        self.move(close_x, close_y)
        assert self.observed_focus(label + "-before-click")["sheet"] == app["sheet"], "Focus changed before native close"
        self.mouse_buttons(1)
        self.mouse_buttons(0)
        time.sleep(.18)
        expected = "Process " + app["name"] + " exit with code 0."
        tracked_names = {tracked["name"] for tracked in self.gui_windows}
        self.wait_gui(lambda state: not any(window["window"] == app["window"] for window in state["windows"]),
                      20, label + "-actual-window-removed")
        exits = re.findall(r"Process (\S+) exit with code (-?\d+)\.", self.serial()[before:])
        unexpected = [(name, code) for name, code in exits if name in tracked_names and code != "0"]
        assert not unexpected, "An application exited abnormally: " + repr(unexpected)
        self.gui_windows.remove(app)
        app["exit_host_ns"] = time.time_ns()
        app["window_closed_observed"] = True
        app["process_exit_observed"] = expected in self.serial()[before:]
        app["concurrent_process_exits"] = exits
        self.timeline.append({"quiet_closed": app["name"], "origin": app["origin"],
                              "window_count": len(self.gui_windows), "time_ns": time.monotonic_ns()})

    def enable_audio_trace(self):
        self.monitor("help trace-event")
        # These are present in the host QEMU's -trace help. Avoid the high
        # frequency hda_audio_adjust event, which can perturb playback itself.
        for event in ("hda_audio_overrun", "audio_timer_delayed", "hda_audio_running",
                      "hda_audio_format", "audio_timer_start", "audio_timer_stop"):
            response = self.monitor("trace-event " + event + " on")
            assert not re.search(r"unknown|not found|does not exist", response, re.I), response[-600:]

    @staticmethod
    def caption_mask(pixels):
        # The theme's fogged caption keeps the black title glyphs readable
        # over either wallpaper or another application's white contents.
        return bytes(1 if max(r, g, b) < 110 and max(r, g, b) - min(r, g, b) < 35 else 0
                     for r, g, b in zip(pixels[0::3], pixels[1::3], pixels[2::3]))

    def remember_title(self, name, raw, origin):
        width, height, pixels = read_ppm(raw)
        x, y = origin
        if x < 0 or y < 0 or x + 82 > width or y + 25 > height:
            return False
        # Learn only the opaque cores of the first title glyphs. The caption
        # is translucent: background toolbar text may show through its spaces
        # or after the label, and antialias edge colors depend on that backdrop.
        rows = [pixels[((y + row) * width + x + 10) * 3:
                       ((y + row) * width + x + 82) * 3] for row in range(7, 25)]
        points = [(column, row) for row, data in enumerate(rows) for column in range(72)
                  if max(data[column * 3:column * 3 + 3]) < 60]
        negatives = [(column, row) for row, data in enumerate(rows) for column in range(72)
                     if max(data[column * 3:column * 3 + 3]) > 140]
        if len(points) < 20 or len(negatives) < 20:
            return False
        self.title_templates[name] = {"points": points, "negatives": negatives}
        if not hasattr(self, "caption_origins"):
            self.caption_origins = set()
        self.caption_origins.add((x, y))
        return True

    def find_titles(self, name, raw, origins=None):
        width, height, pixels = read_ppm(raw)
        mask = bytes(1 if max(r, g, b) < 140 else 0
                     for r, g, b in zip(pixels[0::3], pixels[1::3], pixels[2::3]))
        template = self.title_templates[name]
        points, negatives = template["points"], template["negatives"]
        matches = []
        probes = points[::max(1, len(points) // 8)]
        if origins is None:
            # A visible real close control supplies a caption row. Previously
            # verified origins also cover large windows whose right edge is
            # off screen. Every candidate must still match the title glyphs.
            rows = {y - 5 for x, y in self.close_buttons(raw)}
            rows.update(y for x, y in getattr(self, "caption_origins", set()))
            origins = ((x, y) for y in sorted(rows) for x in range(width - 81))
        for x, y in origins:
            if len(matches) >= 32:
                break
            if x < 0 or y < 0 or x + 82 > width or y + 25 > height:
                continue
            if not all(mask[(y + yy + 7) * width + x + xx + 10] for xx, yy in probes):
                continue
            hits = sum(mask[(y + row + 7) * width + x + column + 10] for column, row in points)
            clear = sum(not mask[(y + row + 7) * width + x + column + 10] for column, row in negatives)
            if hits >= len(points) * .97 and clear >= len(negatives) * .7:
                # Click an observed black title pixel rather than a guessed
                # point that may lie in a different overlapping window.
                draggable = [(column, row) for column, row in points if column + 10 >= 24 and row + 7 <= 24]
                column, row = draggable[len(draggable) // 2]
                matches.append({"origin": (x, y), "grab": (x + column + 10, y + row + 7)})
        return matches

    def run_dialog(self, label):
        before = self.serial().count("Process Name: elfrun")
        self.key("meta_l-r")
        self.wait(lambda: self.serial().count("Process Name: elfrun") > before, 30, label + "-created")
        deadline = time.monotonic() + 20
        attempt, matches = 0, []
        while time.monotonic() < deadline:
            self.healthy()
            raw = self.screenshot(label + "-dialog-" + str(attempt))
            matches = self.close_buttons(raw)
            candidates = [(x - 499, y - 5) for x, y in matches if abs(x - y - 494) <= 1]
            candidates = [(x, y) for x, y in candidates if 0 <= x <= self.screen_size[1] // 2 and abs(x - y) <= 1]
            if len(candidates) == 1:
                origin = candidates[0]
                self.timeline.append({"run_dialog_origin": origin, "label": label, "time_ns": time.monotonic_ns()})
                return origin
            attempt += 1
            time.sleep(min(.7, max(0, deadline - time.monotonic())))
        raise AssertionError("Could not uniquely locate the Run dialog close-button template: " + self.describe_matches(matches))

    def launch(self, path, name, width=None):
        self.require_playing(allow_not_started=name == "audio-demo")
        if self.quiet and self.playback_active:
            return self.launch_quiet(path, name, width)
        self.audio_snapshot("before-launch-" + name)
        before = len(self.serial())
        baseline = self.screenshot("before-launch-" + name + "-" + str(self.serial().count("Process Name: " + name)))
        previous_buttons = set(self.close_buttons(baseline)) if self.close_template is not None else set()
        x, y = self.run_dialog("launch-" + name + "-" + str(self.serial().count("Process Name: " + name)))
        # Coordinates are relative to the actual normal window origin.
        self.click(x + 268, y + 151)
        self.key("ctrl-a")
        self.key("backspace")
        self.text(path)
        self.click(x + 368, y + 199)
        self.wait(lambda: "build_user_stack proc=" + name in self.serial()[before:], 40, name + "-started")
        self.wait(lambda: "Process elfrun exit with code 0." in self.serial()[before:], 30, name + "-run-dialog-exit")
        time.sleep(.7)
        origin = x % (self.screen_size[1] // 2) + 32
        self.next_normal_origin = origin if name == "audio-demo" else self.cascade_after(origin)
        label = "started-" + name + "-" + str(self.serial().count("Process Name: " + name))
        if name != "audio-demo":
            deadline, attempt = time.monotonic() + 20, 0
            while time.monotonic() < deadline:
                self.healthy()
                raw = self.screenshot(label + ("-" + str(attempt) if attempt else ""))
                if name in self.title_templates:
                    ready = bool(self.find_titles(name, raw, [(origin, origin)]))
                else:
                    new_buttons = [button for button in self.close_buttons(raw)
                                   if button not in previous_buttons and abs(button[1] - origin - 5) <= 1]
                    ready = len(new_buttons) == 1 and self.remember_title(name, raw, (origin, origin))
                if ready:
                    self.caption_origins.add((origin, origin))
                    break
                attempt += 1
                time.sleep(.5)
            else:
                raise AssertionError("New application's painted title was not identified: " + name)
        else:
            self.screenshot(label)
        self.audio_snapshot("after-launch-" + name)
        return {"name": name, "path": path, "width": width, "origin": [origin, origin],
                "pid": launched_pid(name, self.serial()[before:]), "launch_host_ns": time.time_ns()}

    def require_playing(self, allow_not_started=False):
        content = self.healthy()
        if not allow_not_started:
            assert "XAudio: PASS player start" in content, "Stress operation started before MP3 playback"
            assert "XAudio: ALL PASS" not in content, "Track finished before the interactive stress workload"

    def close_app(self, app, label):
        if self.quiet:
            return self.close_quiet(app, label)
        self.require_playing()
        self.audio_snapshot("before-" + label)
        before = len(self.serial())
        # Dock layout and cascade origins are hints, not window identity.
        # Select the real caption learned while this app was first painted.
        for attempt in range(16):
            raw = self.screenshot(label + "-select-" + str(attempt))
            titles = self.find_titles(app["name"], raw)
            if titles:
                selected = min(titles, key=lambda item: item["origin"][1])
                break
            self.key("alt-tab")
            self.audio_snapshot(label + "-selection-alt-tab-" + str(attempt))
        else:
            raise AssertionError("Could not select the application's actual title: " + app["name"])
        self.click(*selected["grab"])
        time.sleep(.25)
        state = self.wait_gui(lambda state: state["focus_window"] and
                              state["focus_window"]["app"] == app["name"], 10, label + "-caption-selected")
        target = state["focus_window"]
        app.update(window=target["window"], sheet=target["sheet"])
        self.drag_window(app, target, label)
        time.sleep(.3)
        raw = self.screenshot(label + "-before-close")
        titles = [item for item in self.find_titles(app["name"], raw)
                  if abs(item["origin"][0] - 32) <= 12 and abs(item["origin"][1] - 64) <= 12]
        assert len(titles) == 1, "Dragged title did not retain the requested application identity: " + app["name"]
        actual_x, actual_y = titles[0]["origin"]
        matches = self.close_buttons(raw)
        candidates = [(x, y) for x, y in matches if x > actual_x + 170 and abs(y - actual_y - 5) <= 2]
        assert len(candidates) == 1, "Could not locate the dragged app's close button: " + repr(app) + "; " + self.describe_matches(matches)
        x, y = candidates[0]
        self.click(x + 20, y + 9)
        freed = "task: Freeing process " + app["name"] + " (PID: " + str(app["pid"]) + ")"
        self.wait(lambda: freed in self.serial()[before:], 30, label + "-process-reaped")
        self.audio_snapshot("after-" + label)
        app["exit_host_ns"] = time.time_ns()
        self.screenshot(label + "-closed")


def prepare_image(work, args, environment):
    disk = work / "system.img"
    if args.build_image:
        stage_env = {**environment, "VDISK_ROOT": str(work / "vdisk-root"), "VDISK_IMAGE": str(disk), "VDISK_FS": "fat32"}
        run(["./ninja", "vdisk"], env=stage_env)
    else:
        run(["cp", "--reflink=auto", "--sparse=always", "--", args.image.resolve(strict=True), disk])
    image = str(disk) + "@@1048576"
    staged = work / "artifacts"
    staged.mkdir()
    (staged / "system/mod").mkdir(parents=True)
    copy_system_apps(staged)
    copy_stardust_examples(staged)
    copy_modules(staged)
    (staged / "system").mkdir(exist_ok=True)
    shutil.copy2(ROOT / "out/kernel.krl", staged / "system/kernel.krl")
    shutil.copy2(ROOT / "resources/星星点灯.mp3", staged / "xaudio-test.mp3")
    manifest = {}
    for path in sorted(staged.rglob("*")):
        relative = path.relative_to(staged).as_posix()
        if path.is_dir():
            command = ["mmd", "-i", image, "::/" + relative]
            made = subprocess.run(command, capture_output=True)
            if made.returncode:
                run(["mdir", "-i", image, "::/" + relative], stdout=subprocess.DEVNULL)
        else:
            run(["mcopy", "-o", "-i", image, path, "::/" + relative])
            manifest[relative] = sha256(path)
    def account(name, kind, password):
        return struct.pack("<64si7?5xQQi64s4x", name.encode(), kind, *([True] * 7), 0, 0, 0, password.encode())
    registry = work / "usereg.dat"
    registry.write_bytes(struct.pack("<i4x", 2) + account("Root", 0, "") +
                         account("audioprobe", 2, "launch123") + bytes(168 * 126))
    run(["mcopy", "-o", "-i", image, registry, "::/system/config/usereg.dat"])
    for guest, filename in (("/settings.json", "settings.json"), ("/users/1/settings.json", "user-settings.json")):
        local = work / filename
        read = subprocess.run(["mcopy", "-o", "-i", image, "::" + guest, str(local)], capture_output=True)
        if read.returncode == 0:
            settings = json.loads(local.read_text())
            settings.setdefault("input_method", {})["mode"] = "en"
            local.write_text(json.dumps(settings, ensure_ascii=False, indent=2) + "\n")
            run(["mcopy", "-o", "-i", image, local, "::" + guest])
    (work / "artifact-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    return disk


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--build-image", action="store_true")
    parser.add_argument("--display", choices=("gtk", "none"), default="gtk")
    parser.add_argument("--timeout", type=float, default=1200)
    parser.add_argument("--trace", action="store_true", help="Enable low-frequency QEMU HDA/audio timer traces through HMP")
    parser.add_argument("--quiet", action="store_true", help="Use tracked native keyboard/mouse UI; no playback screenshots or QEMU trace")
    parser.add_argument("--caption-ui", action="store_false", dest="quiet",
                        help="Explicit diagnostic mode with screenshot/caption matching during playback")
    parser.set_defaults(quiet=True)
    parser.add_argument("--codec", help="Explicit diagnostic HDA_CODEC override, e.g. hda-output,use-timer=off")
    parser.add_argument("--allow-underruns", action="store_true", help="Record underruns without accepting a zero-underrun claim")
    args = parser.parse_args()
    assert not (ROOT / ".dontclean").exists(), "Workspace has .dontclean; stop new operations"
    work = Path(tempfile.mkdtemp(prefix="xj380-audio-multitask-"))
    print("Audio multitask workspace:", work, flush=True)
    original = ROOT / "serial.log"
    if original.exists():
        shutil.copy2(original, work / "original-serial.log")
    environment = dict(os.environ)
    for key in ("AUDIO_BACKEND", "HDA_CODEC", "SMP", "USB_BOOT", "USB_XHCI_DEVICES", "DISPLAY_BACKEND"):
        environment.pop(key, None)
    environment.update(SUDO="0", DEBUG="0", PYTHONDONTWRITEBYTECODE="1")
    if environment.get("KVM") != "0":
        try:
            descriptor = os.open("/dev/kvm", os.O_RDWR | os.O_CLOEXEC)
        except OSError:
            environment["KVM"] = "0"
        else:
            os.close(descriptor)
            environment.pop("KVM", None)
    if args.display != "gtk":
        environment["DISPLAY_BACKEND"] = args.display
    if args.codec is not None:
        environment["HDA_CODEC"] = args.codec
    assert environment.get("SDL_AUDIODRIVER") != "dummy", "Real audio validation cannot use SDL dummy"
    result = {"passed": False, "entrypoint": ["./ninja", "justrun"], "backend": DEFAULT_AUDIO_BACKEND,
              "audio_backend": DEFAULT_AUDIO_BACKEND,
              "codec": args.codec if args.codec is not None else DEFAULT_HDA_CODEC, "codec_override": args.codec,
              "display": args.display, "cpus": 4, "memory_mib": 8192, "debugger_attached": False,
              "quiet": args.quiet, "trace_requested": args.trace,
              "launches": [], "closed": [], "alt_tab_switches": 0, "work": str(work),
              "all_process_reaped": False,
              "require_zero_underruns": not args.allow_underruns}
    vm = NinjaVM(work)
    vm.quiet = args.quiet
    vm.audio_probe = AudioLatencyProbe(ROOT / "out/kernel.krl")
    try:
        environment["VDISK_IMAGE"] = str(prepare_image(work, args, environment))
        environment["TMPDIR"] = str(work)
        vm.start(environment)
        result["audio_backend"] = vm.audio_backend
        result["backend"] = vm.audio_backend.split(",", 1)[0]
        if args.trace and not args.quiet:
            vm.enable_audio_trace()
        result["qemu_audio_trace"] = args.trace and not args.quiet
        vm.wait(lambda: "XJ380 Boot Manager" in vm.serial(), 45, "boot-menu")
        vm.key("ret")
        vm.wait(lambda: "Process Name: login" in vm.serial(), 90, "login")
        time.sleep(3)
        vm.screenshot("login")
        vm.text("launch123")
        vm.key("ret")
        vm.wait(lambda: "Process login exit" in vm.serial(), 60, "desktop")
        time.sleep(3)
        vm.screenshot("desktop")
        vm.gui_probe = GuiWindowProbe(module=ROOT / "out/graphics.sys", serial=vm.serial())
        vm.observed_pointer()
        if args.quiet:
            vm.wait_gui(lambda state: True, 10, "initial-desktop")
        vm.launch("/apps/audio-demo/audio-demo.elf /xaudio-test.mp3", "audio-demo")
        vm.wait(lambda: "XAudio: PASS close mono" in vm.serial(), 40, "audio-file-consent")
        assert "XAudio: PASS player start" not in vm.serial(), "The Visitor launch did not wait for MP3 file consent"
        deadline, attempt, approval = time.monotonic() + 10, 0, None
        while time.monotonic() < deadline:
            vm.healthy()
            raw = vm.screenshot("audio-file-consent" + ("-" + str(attempt) if attempt else ""))
            approval = vm.permission_approve_button(raw)
            if approval:
                vm.timeline.append({"file_permission_buttons": approval, "time_ns": time.monotonic_ns()})
                vm.click(*approval["click"])
                break
            attempt += 1
            time.sleep(min(.5, max(0, deadline - time.monotonic())))
        assert approval, "Could not identify the painted permission approval/denial button pair within 10 seconds"
        width, height = vm.screen_size
        vm.wait(lambda: "XAudio: PASS player start" in vm.serial(), 40, "mp3-start")
        vm.playback_active = True
        vm.audio_snapshot("mp3-start")
        # The demo deliberately starts its short PCM checks with only 256
        # frames queued. Measure uninterrupted playback for the fully buffered
        # file player, while retaining those separate smoke-test diagnostics.
        player_log_start = vm.serial().index("XAudio: PASS player start")
        started = time.monotonic()
        apps = []
        for number in range(6):
            app = vm.launch("/apps/builtin/xphoton/xphoton.elf", "xphoton", min(1024, width - 100))
            apps.append(app)
            result["launches"].append(app)
            print("Playing with", number + 1, "xPhoton instances", flush=True)
        for name, path, size in (("fmanager", "/apps/system/fmanager/fmanager.elf", 800),
                                 ("calc", "/apps/builtin/calc/calc.elf", 380),
                                 ("taskmgr", "/apps/system/taskmgr/taskmgr.elf", 860)):
            app = vm.launch(path, name, size)
            apps.append(app)
            result["launches"].append(app)
        for number in range(len(apps) * 2 if args.quiet else 12):
            vm.require_playing()
            vm.audio_snapshot("before-alt-tab-" + str(number + 1))
            if args.quiet:
                vm.cycle_windows(1, "stress-first-" + str(number + 1))
            else:
                vm.key("alt-tab")
            vm.audio_snapshot("after-alt-tab-" + str(number + 1))
            result["alt_tab_switches"] += 1
            if not args.quiet and number in (0, 5, 11):
                vm.screenshot("alt-tab-" + str(number + 1))
        for number in range(3):
            app = apps[-1]
            vm.close_app(app, "close-" + app["name"])
            result["closed"].append(app["name"])
            apps.pop()
        # Repeat the image-heavy cold launch while all six xPhoton windows
        # remain alive; native close and final per-PID collection stay required.
        for number in range(2):
            app = vm.launch("/apps/system/fmanager/fmanager.elf", "fmanager", 800)
            result["launches"].append(app)
            vm.close_app(app, "close-fmanager-repeat-" + str(number + 1))
            result["closed"].append(app["name"])
        for number in range(2):
            app = apps.pop(0)
            vm.close_app(app, "close-xphoton-initial-" + str(number))
            result["closed"].append("xphoton")
        for number in range(2):
            app = vm.launch("/apps/builtin/xphoton/xphoton.elf", "xphoton", min(1024, width - 100))
            apps.append(app)
            result["launches"].append(app)
        for number in range(len(apps) * 2 if args.quiet else 8):
            vm.require_playing()
            vm.audio_snapshot("before-final-alt-tab-" + str(number + 1))
            if args.quiet:
                vm.cycle_windows(1, "stress-second-" + str(number + 1))
            else:
                vm.key("alt-tab")
            vm.audio_snapshot("after-final-alt-tab-" + str(number + 1))
            result["alt_tab_switches"] += 1
        while apps:
            app = apps.pop(0)
            vm.close_app(app, "close-xphoton-final-" + str(len(apps)))
            result["closed"].append("xphoton")
        result["interactive_media_ms"] = [int(value) for value in re.findall(r"XAudio: playing (\d+) ms", vm.serial())][-1]
        result["interactive_host_seconds"] = time.monotonic() - started
        vm.wait(lambda: "XAudio: ALL PASS" in vm.serial() and "Process audio-demo exit with code 0." in vm.serial(),
                max(1, args.timeout - (time.monotonic() - started)), "full-mp3-completion-seek-and-close")
        vm.playback_active = False
        vm.audio_snapshot("full-mp3-complete")
        result["all_process_reaped"] = vm.wait_process_reaped(result["launches"], 20)
        result["unreaped_processes"] = [{"name": app["name"], "pid": app["pid"]}
                                       for app in result["launches"] if not app["process_reaped"]]
        assert result["all_process_reaped"], "Application processes were not freed: " + repr(result["unreaped_processes"])
        result["serial_drop_counters"] = vm.serial_drop_counters()
        assert not any(result["serial_drop_counters"].values()), "Serial regression workload lost log records"
        vm.screenshot("full-track-complete")
        content = vm.healthy()
        result["msi_routes"] = re.findall(r"audio: HDA MSI routed[^\n]*", content)
        def drain_statistics(text):
            return [dict((key, int(value)) for key, value in re.findall(r"(\w+)=(\d+)", line))
                    for line in text.splitlines() if "audio: playback drained " in line]
        result["all_backend_drains"] = drain_statistics(content)
        result["playback_drains"] = drain_statistics(content[player_log_start:])
        assert result["msi_routes"], "Default HDA device did not enable MSI"
        assert result["playback_drains"], "No audio backend drain/service statistics"
        assert max(row.get("irqs", 0) for row in result["playback_drains"]) > 0, "No real HDA interrupts were observed"
        result["underrun_periods"] = sum(row.get("underrun_periods", 0) for row in result["playback_drains"])
        result["max_service_gap_ns"] = max(row.get("max_service_gap_ns", 0) for row in result["playback_drains"])
        assert result["max_service_gap_ns"] < 8192 * 1000000000 // 48000, "Audio service exceeded its hardware ring budget"
        if not args.allow_underruns:
            assert result["underrun_periods"] == 0, "Audio queue underruns occurred during the regression"
        result["normal_process_exit_counts"] = {name: content.count("Process " + name + " exit with code 0.")
                                               for name in ("xphoton", "fmanager", "calc", "taskmgr")}
        if args.quiet:
            assert all(app.get("window_closed_observed") for app in result["launches"]), "A tracked GUI window remained open"
            result["expected_process_exit_counts"] = {name: sum(app["name"] == name for app in result["launches"])
                                                       for name in result["normal_process_exit_counts"]}
            result["all_process_exits_observed"] = all(result["normal_process_exit_counts"][name] >= count
                                                        for name, count in result["expected_process_exit_counts"].items())
        result["passed"] = True
        vm.monitor("quit")
        vm.process.wait(timeout=20)
        assert vm.process.returncode == 0, "./ninja justrun did not exit normally"
    except Exception as error:
        result["passed"] = False
        result["error"] = repr(error)
        if vm.process and vm.process.poll() is None:
            try:
                # Runtime serial output is asynchronous. Preserve the failed
                # verdict while allowing its complete diagnostics, including
                # the five-second HDA no-progress timeout, to reach the log.
                time.sleep(6)
                result["failure_serial_drop_counters"] = vm.serial_drop_counters()
                vm.screenshot("failure")
                registers = vm.monitor("info cpus")
                for cpu in range(4):
                    registers += vm.monitor("cpu " + str(cpu)) + vm.monitor("info registers")
                (work / "failure-registers.log").write_text(registers)
            except Exception as diagnostic_error:
                result["failure_capture_error"] = repr(diagnostic_error)
        raise
    finally:
        if vm.process and vm.process.poll() is None:
            try:
                vm.audio_snapshot("final-live-state")
            except Exception as error:
                vm.audio_timeline.append({"stage": "final-live-state", "error": str(error)[-500:]})
            try:
                vm.monitor("quit")
                vm.process.wait(timeout=10)
            except Exception:
                os.killpg(vm.process.pid, signal.SIGTERM)
                try:
                    vm.process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(vm.process.pid, signal.SIGKILL)
                    vm.process.wait(timeout=5)
        if original.exists():
            shutil.copy2(original, work / "serial.log")
        result["serial"] = str(work / "serial.log")
        result["screenshots_during_playback"] = vm.screenshots_during_playback
        result["audio_timeline"] = str(work / "audio-timeline.json")
        (work / "audio-timeline.json").write_text(json.dumps(vm.audio_timeline, indent=2) + "\n")
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        (work / "timeline.json").write_text(json.dumps(vm.timeline, indent=2) + "\n")
        vm.monitor_log.close()
        print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
