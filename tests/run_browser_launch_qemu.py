"""Boot the ordinary login/desktop and double-click an unchanged stock browser.

No application is rebuilt, wrapped or substituted. Only the disposable clone
receives test accounts and a byte-identical desktop copy of the selected ELF.
The same desktop icon launches two processes, loads visible CJK/module pages,
then operates the first window again. --interaction additionally requires exact
typed GET values, the module submit listener and cookies; its failures are kept
separate from startup coverage. Original images and shared out/ remain untouched.
"""
import argparse
import hashlib
import http.server
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time
import urllib.parse

from run_browser_qemu import ppm_to_png, read_ppm
from run_native_ext4_qemu import ROOT


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


class StockPeer(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def do_GET(self):
        parsed = urllib.parse.urlsplit(self.path)
        query = urllib.parse.parse_qs(parsed.query)
        row = {"path": self.path, "query": query, "cookie": self.headers.get("Cookie", ""),
               "received_ns": time.monotonic_ns()}
        content_type, status = "text/html; charset=utf-8", 200
        response_delay = 0
        if parsed.path == "/stock":
            instance = query.get("instance", ["1"])[0]
            body = f'''<!doctype html><html><head><meta charset="utf-8"><title>Stock Browser {instance}</title>
<style>body{{margin:32px;background:white;color:#123456;font-size:20px}}h1{{font-size:28px}}
form{{position:absolute;left:32px;top:120px}}input{{width:300px;height:40px;font-size:20px}}
button{{width:140px;height:40px}}</style><script type="module" src="/stock-main.mjs"></script></head>
<body><h1>普通浏览器启动验证 {instance}</h1><p id="module-state">模块等待</p>
<form id="stock-form" action="/submitted"><input type="hidden" name="instance" value="{instance}">
<input id="word" name="word" value="中文"><input id="proof" type="hidden" name="proof" value="missing">
<button>提交 GET</button></form><button id="io-start" type="button"
style="position:absolute;left:32px;top:184px;width:250px">启动资源加载</button>
<img id="io-image" width="8" height="8" style="position:absolute;left:32px;top:240px"></body></html>'''
        elif parsed.path == "/stock-main.mjs":
            content_type = "application/javascript"
            body = '''import {stamp} from "/stock-dep.mjs";
document.getElementById("module-state").textContent="真实 ES 模块已运行";
document.getElementById("stock-form").addEventListener("submit",()=>{
document.getElementById("proof").value=stamp;});'''
            body += '''
document.getElementById("io-start").addEventListener("click",()=>{
document.getElementById("io-image").src="/slow.svg?instance="+
document.querySelector("input[name=instance]").value;});
'''
            if self.server.focus_diagnostics:
                body += '''
const field=document.getElementById("word");
for(const type of ["focus","blur","input","change","keydown","keyup"]){
field.addEventListener(type,event=>{
const url="/event?instance="+document.querySelector("input[name=instance]").value+
"&type="+type+"&value="+encodeURIComponent(field.value)+"&key="+encodeURIComponent(event.key||"")+
"&active="+encodeURIComponent(document.activeElement&&document.activeElement.id||"");
console.log("STOCK-EVENT",type,field.value,event.key||"",performance.now());
if(TRACE_EVENT_REQUESTS){const request=new XMLHttpRequest();request.open("GET",url,true);request.send();}});}
'''
                body = body.replace("TRACE_EVENT_REQUESTS", "true" if self.server.trace_event_requests else "false")
        elif parsed.path == "/stock-dep.mjs":
            content_type, body = "text/javascript", 'export const stamp="module-live";'
        elif parsed.path == "/event":
            content_type, body = "text/plain", "recorded"
        elif parsed.path == "/slow.svg":
            content_type = "image/svg+xml"
            body = '<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8"><path fill="green" d="M0 0h8v8H0z"/></svg>'
            response_delay = 3
            row["body_pending_ns"] = time.monotonic_ns()
        elif parsed.path == "/submitted":
            instance = query.get("instance", [""])[0]
            row["verified"] = (query.get("word") == ["中文stock" + instance] and
                               query.get("proof") == ["module-live"] and "stock-session=ready" in row["cookie"])
            status = 200 if row["verified"] else 400
            heading = "原生输入、GET、Cookie 与 ES 模块已验证" if row["verified"] else "输入验证失败"
            body = ('<html><meta charset="utf-8"><title>Stock submit</title><body>'
                    '<h1>' + heading + '</h1><p>' + str(query) + '</p></body></html>')
        else:
            status, body = 404, "missing"
        with self.server.request_lock:
            self.server.requests.append(row)
        encoded = body.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(encoded)))
        self.send_header("Connection", "close")
        self.close_connection = True
        if parsed.path == "/stock":
            self.send_header("Set-Cookie", "stock-session=ready; Path=/")
        self.end_headers()
        try:
            if response_delay:
                time.sleep(response_delay)
            self.wfile.write(encoded)
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass
        finally:
            row["completed_ns"] = time.monotonic_ns()


class StockVM:
    def __init__(self, work, runtime_dir=None):
        self.work = work
        self.runtime = work if runtime_dir is None else runtime_dir
        self.process = None
        self.timeline = []
        self.pointer = None

    def serial(self):
        path = self.runtime / "serial.log"
        return path.read_text(errors="replace") if path.exists() else ""

    def monitor(self, command):
        entry = {"command": command, "call_ns": time.monotonic_ns()}
        self.timeline.append(entry)
        with socket.socket(socket.AF_UNIX) as connection:
            connection.settimeout(8)
            connection.connect(str(self.runtime / "hmp.sock"))
            for outgoing in (None, command):
                if outgoing is not None:
                    connection.sendall(outgoing.encode() + b"\n")
                    entry["sent_ns"] = time.monotonic_ns()
                received = b""
                while b"(qemu)" not in received:
                    chunk = connection.recv(8192)
                    if not chunk:
                        if command == "quit":
                            entry["ack_ns"] = time.monotonic_ns()
                            return ""
                        raise AssertionError("Monitor disconnected: " + command)
                    received += chunk
            entry["ack_ns"] = time.monotonic_ns()
            return received.decode(errors="replace")

    def screenshot(self, name):
        raw = self.work / (name + ".ppm")
        self.monitor("screendump " + str(raw))
        ppm_to_png(raw, self.work / (name + ".png"))
        print("Screenshot:", self.work / (name + ".png"), flush=True)
        return raw

    def field_focus(self, instance, label):
        raw = self.screenshot(label)
        width, height, pixels = read_ppm(raw)
        origin = 32 * instance
        left, top = origin + 12 + 32, origin + 27 + 56 + 120
        blue = bytes((37, 95, 219))
        count = max(sum(pixels[(row * width + col) * 3:(row * width + col) * 3 + 3] == blue
                        for col in range(left + 5, left + 290))
                    for row in range(top - 3, top + 12))
        self.timeline.append({"focus_probe": label, "blue_border_pixels": count,
                              "focused": count >= 250, "time_ns": time.monotonic_ns()})
        return count >= 250

    def healthy(self):
        content = self.serial()
        if "Page fault virtual address (cr2)" in content:
            self.screenshot("stock-fault")
            registers = self.monitor("info cpus")
            for cpu in range(4):
                registers += self.monitor("cpu " + str(cpu)) + self.monitor("info registers")
            self.monitor("cpu 0")
            (self.work / "fault-registers.log").write_text(registers)
            raise AssertionError("Stock browser guest page fault")
        assert self.process.poll() is None, "QEMU exited before verification completed"
        assert "Process browser exit" not in content, "A stock browser process exited during verification"
        assert "sys_exit: Thread browser exit" not in content, "A stock browser thread exited during verification"
        return content

    def wait(self, predicate, seconds, label):
        started = time.monotonic()
        while time.monotonic() - started < seconds:
            self.healthy()
            if predicate():
                return
            time.sleep(.1)
        self.screenshot("timeout-" + label)
        registers = self.monitor("info cpus")
        for cpu in range(4):
            registers += self.monitor("cpu " + str(cpu)) + self.monitor("info registers")
        self.monitor("cpu 0")
        (self.work / ("timeout-" + label + "-registers.log")).write_text(registers)
        raise AssertionError("Timeout waiting for " + label)

    def key(self, value):
        response = self.monitor("sendkey " + value + " 40")
        with (self.work / "keyboard.log").open("a") as log:
            log.write(value + "\n" + response + "\n")
        assert "unknown key" not in response.lower(), response
        # The ordinary UI paints every edit. Pace real input so the guest
        # keyboard/message queues remain drained under TCG and font layout.
        time.sleep(.18)

    def text(self, value, inter_key_pause=0, snapshots=None):
        mapping = {":": "shift-semicolon", "/": "slash", ".": "dot", ",": "comma", "?": "shift-slash", "=": "equal",
                   "-": "minus", "_": "shift-minus", " ": "spc"}
        for index, character in enumerate(value):
            self.key("shift-" + character.lower() if character.isascii() and character.isupper()
                     else mapping.get(character, character))
            if snapshots:
                self.screenshot(snapshots + "-" + str(index) + "-" + character)
            if inter_key_pause:
                time.sleep(inter_key_pause)

    def click(self, x, y, double=False, relative=False):
        self.monitor("mouse_button 0")
        if not relative or self.pointer is None:
            for _ in range(32):
                self.monitor("mouse_move -100 -100")
                time.sleep(getattr(self, "mouse_event_pause", .01))
            # HMP acknowledgement precedes PS/2 consumption. Let the reset
            # reports drain before sending motion in the opposite direction.
            time.sleep(getattr(self, "mouse_settle_pause", 0))
            self.pointer = (0, 0)
        dx, dy = x - self.pointer[0], y - self.pointer[1]
        while dx or dy:
            ax, ay = max(-32, min(32, dx)), max(-32, min(32, dy))
            self.monitor(f"mouse_move {ax} {ay}")
            dx, dy = dx - ax, dy - ay
            time.sleep(getattr(self, "mouse_event_pause", .02))
        time.sleep(getattr(self, "mouse_settle_pause", 0))
        for _ in range(2 if double else 1):
            self.monitor("mouse_button 1")
            time.sleep(.06)
            self.monitor("mouse_button 0")
            time.sleep(.12)
        self.pointer = (x, y)


def clone_inputs(work, image_source, browser, kernel=None, graphics=None):
    subprocess.run(["cp", "--reflink=auto", "--sparse=always", "--", image_source, work / "system.img"], check=True)
    shutil.copy2(browser, work / "stock-browser.elf")
    image = str(work / "system.img") + "@@1048576"

    def copy(source, destination):
        subprocess.run(["mcopy", "-o", "-i", image, source, destination], check=True)

    for selected, name, destination in ((kernel, "selected-kernel.krl", "::/system/kernel.krl"),
                                        (graphics, "selected-graphics.sys", "::/system/mod/graphics.sys")):
        if selected is not None:
            shutil.copy2(selected, work / name)
            copy(work / name, destination)

    subprocess.run(["mcopy", "-i", image, "::/apps/system/login/login.elf", work / "original-login.elf"], check=True)
    login_sha = digest(work / "original-login.elf")

    def account(name, kind, password):
        return struct.pack("<64si7?5xQQi64s4x", name.encode(), kind, *([True] * 7), 0, 0, 0, password.encode())

    registry = work / "usereg.dat"
    registry.write_bytes(struct.pack("<i4x", 2) + account("Root", 0, "") +
                         account("browserprobe", 2, "launch123") + bytes(168 * 126))
    copy(registry, "::/system/config/usereg.dat")
    settings = work / "settings-before.json"
    subprocess.run(["mcopy", "-i", image, "::/settings.json", settings], check=True)
    preferences = json.loads(settings.read_text())
    # Select the ordinary persisted English mode for URL/ASCII entry. The
    # installed Chinese input method and all other image settings are kept.
    preferences["input_method"]["mode"] = "en"
    configured_settings = work / "settings-test.json"
    configured_settings.write_text(json.dumps(preferences, ensure_ascii=False, indent=2) + "\n")
    copy(configured_settings, "::/settings.json")
    for directory in ("::/users/browserprobe", "::/users/browserprobe/desktop"):
        subprocess.run(["mmd", "-i", image, directory], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    copy(work / "stock-browser.elf", "::/apps/builtin/browser/browser.elf")
    copy(work / "stock-browser.elf", "::/users/browserprobe/desktop/browser.elf")
    layout = work / "desktop_icons.dat"
    # The 1280x800 desktop has six rows. Slot 62 lies in the rightmost
    # column, outside both ordinary 1024px browser windows.
    layout.write_bytes(struct.pack("<III256si", 0x49434f4e, 1, 1, b"browser.elf", 62))
    copy(layout, "::/users/browserprobe/desktop_icons.dat")
    return login_sha


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--browser", type=Path, default=ROOT / "out/browser.elf")
    parser.add_argument("--kernel", type=Path, help="Optionally stage this kernel into the disposable clone")
    parser.add_argument("--graphics", type=Path, help="Optionally stage this graphics module into the disposable clone")
    parser.add_argument("--artifact-dir", type=Path, default=ROOT / "out/browser-verification/launch")
    parser.add_argument("--require-zero-tdata", action="store_true")
    parser.add_argument("--interaction", action="store_true", help="Also require exact native form/IME GET interactions")
    parser.add_argument("--focus-diagnostics", action="store_true", help="Gate baseline input on visible native focus and capture each key")
    parser.add_argument("--io-focus-stress", action="store_true", help="Instance 2 clicks/types during a real slow resource response, without focus waiting")
    parser.add_argument("--trace-event-requests", action="store_true", help="Also send fixture DOM event traces over XHR (adds independent IO)")
    args = parser.parse_args()
    if args.focus_diagnostics or args.io_focus_stress:
        assert args.interaction, "Focus diagnostics and IO stress require --interaction"
    assert not args.trace_event_requests or args.focus_diagnostics, "XHR traces require --focus-diagnostics"
    work = Path(tempfile.mkdtemp(prefix="xj380-stock-browser-launch-"))
    print("Stock browser GUI workspace:", work, flush=True)
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), StockPeer)
    server.daemon_threads = True
    server.request_lock = threading.Lock()
    server.requests = []
    server.focus_diagnostics = args.focus_diagnostics
    server.trace_event_requests = args.trace_event_requests
    threading.Thread(target=server.serve_forever, daemon=True).start()
    vm = StockVM(work)
    login_sha = None
    shutil.copy2(Path(__file__), work / "runner-source.py")
    source_paths = [ROOT / "user/browser" / name for name in
                    ("browser_start.cpp", "browser_tls_runtime.h", "browser_eh_frame.ld", "browser_app.cpp",
                     "browser_events.h", "browser_form_controls.h", "browser_scripting.h", "browser_platform.h")]
    source_paths += [ROOT / name for name in
                     ("kmod/graphics/graphics.cpp", "graphics/ime.cpp", "include/graphics/ime.h",
                      "graphics/raw_input.cpp", "include/graphics/raw_input.h", "driver/ps2/keyboard.cpp",
                      "driver/ps2/mouse.cpp", "graphics/permissions.cpp", "tools/gen_ninja.py")]
    source_hashes = {str(path.relative_to(ROOT)): digest(path) for path in source_paths}
    (work / "source-sha256.json").write_text(json.dumps(source_hashes, indent=2) + "\n")
    result = {"result": "FAIL", "target_complete": False, "stock_main_unchanged": True,
              "ordinary_login": True, "workspace": str(work), "runner_sha256": digest(Path(__file__)),
              "input_method_mode": "en (disposable clone preference)",
              "scope": "stock-input-during-resource-io" if args.io_focus_stress else
                       "startup-and-form-interaction" if args.interaction else "stock-startup-and-module-pages",
              "focus_gating_instances": [],
              "arguments": {key: str(value) if isinstance(value, Path) else value
                            for key, value in vars(args).items()}}
    try:
        login_sha = clone_inputs(work, args.image.resolve(), args.browser.resolve(),
                                 args.kernel.resolve() if args.kernel else None,
                                 args.graphics.resolve() if args.graphics else None)
        elf = work / "stock-browser.elf"
        result["browser_sha256"] = digest(elf)
        image = str(work / "system.img") + "@@1048576"
        image_binaries = {}
        for source, name in (("::/system/kernel.krl", "kernel.krl"),
                             ("::/system/mod/graphics.sys", "graphics.sys")):
            subprocess.run(["mcopy", "-i", image, source, work / name], check=True)
            image_binaries[name] = digest(work / name)
        (work / "binary-sha256.json").write_text(json.dumps(
            {"browser.elf": result["browser_sha256"], **image_binaries}, indent=2) + "\n")
        program_headers = subprocess.check_output(["readelf", "-lW", elf], text=True)
        (work / "stock-readelf.log").write_text(program_headers)
        tls = next(line.split() for line in program_headers.splitlines() if line.strip().startswith("TLS "))
        result["tls"] = {"file_bytes": int(tls[4], 16), "memory_bytes": int(tls[5], 16), "alignment": int(tls[-1], 16)}
        if args.require_zero_tdata:
            assert result["tls"]["file_bytes"] == 0, "This regression must exercise the stock zero-tdata ELF"
        command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
                   "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor",
                   f"unix:{work}/hmp.sock,server=on,wait=off", "-no-reboot", "-serial", "file:" + str(work / "serial.log"),
                   "-nic", "user,model=e1000", "-drive", f"if=none,id=system,format=raw,file={work}/system.img,cache=writeback",
                   "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
        (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
        with (work / "qemu.log").open("wb") as output:
            vm.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                          cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})
            vm.wait(lambda: "XJ380 Boot Manager" in vm.serial(), 30, "boot-menu")
            if "Root Dir Open Success." not in vm.serial():
                vm.key("ret")
            vm.wait(lambda: "Process Name: login" in vm.serial(), 60, "ordinary-login")
            time.sleep(3)
            vm.screenshot("ordinary-login")
            vm.text("launch123")
            vm.key("ret")
            vm.wait(lambda: "Process login exit" in vm.serial(), 45, "desktop-login")
            time.sleep(3)
            vm.screenshot("ordinary-desktop")
            for instance in (1, 2):
                vm.click(1175, 287, double=True)
                vm.wait(lambda: vm.serial().count("Creating User Process. Process Name: browser") >= instance,
                        30, "stock-launch-" + str(instance))
                time.sleep(3)
                vm.healthy()
                vm.screenshot("stock-window-" + str(instance))
                vm.key("ctrl-l")
                time.sleep(1)
                vm.screenshot("stock-url-english-" + str(instance))
                vm.text(f"http://10.0.2.2:{server.server_port}/stock?instance={instance}")
                vm.key("ret")
                vm.wait(lambda: any(row["path"] == "/stock?instance=" + str(instance)
                                    for row in server.requests), 40, "local-page-" + str(instance))
                vm.wait(lambda: sum(row["path"] == "/stock-dep.mjs" for row in server.requests) >= instance,
                        20, "native-module-" + str(instance))
                time.sleep(3)
                vm.screenshot("stock-local-page-" + str(instance))
                if args.interaction:
                    origin = 32 * instance
                    stress = args.io_focus_stress and instance == 2
                    if stress:
                        vm.click(origin + 12 + 32 + 100, origin + 27 + 56 + 184 + 20)
                        vm.wait(lambda: any(row["path"] == "/slow.svg?instance=2" for row in server.requests),
                                15, "slow-resource-started")
                    vm.click(origin + 12 + 32 + 100, origin + 27 + 56 + 120 + 20, relative=stress)
                    if args.focus_diagnostics and not stress:
                        result["focus_gating_instances"].append(instance)
                        attempt = [0]
                        def focus_ready():
                            attempt[0] += 1
                            return vm.field_focus(instance, f"stock-focus-{instance}-{attempt[0]}")
                        vm.wait(focus_ready, 15, "visible-native-focus-" + str(instance))
                    elif not stress:
                        time.sleep(1)
                    if not stress:
                        vm.screenshot("stock-input-english-" + str(instance))
                    text_start = time.monotonic_ns()
                    timeline_start = len(vm.timeline)
                    vm.text("stock" + str(instance), inter_key_pause=0 if (args.focus_diagnostics or stress) else .82,
                            snapshots="stock-key-" + str(instance) if args.focus_diagnostics else None)
                    if stress:
                        response = next(row for row in server.requests if row["path"] == "/slow.svg?instance=2")
                        first_key = next(row["sent_ns"] for row in vm.timeline[timeline_start:]
                                         if row.get("command", "").startswith("sendkey "))
                        assert response["body_pending_ns"] <= first_key < response.get("completed_ns", time.monotonic_ns()), \
                            "Stress keys must actually start while the resource body is pending"
                        result["typed_during_resource_io"] = True
                        result["io_overlap"] = {"text_started_ns": text_start, "first_key_sent_ns": first_key,
                                                "response": response}
                    vm.screenshot("stock-local-input-" + str(instance))
                    vm.key("ret")
                    if stress:
                        key_commands = [row for row in vm.timeline[timeline_start:]
                                        if row.get("command", "").startswith("sendkey ")]
                        completed = response.get("completed_ns", time.monotonic_ns())
                        assert len(key_commands) == 7 and all(response["body_pending_ns"] <= row["sent_ns"] < completed
                                                             for row in key_commands), \
                            "All six characters and Enter must actually be sent while the resource body is pending"
                        result["io_overlap"]["key_commands"] = key_commands
                    vm.wait(lambda: any(row.get("verified") and row["query"].get("instance") == [str(instance)]
                                        for row in server.requests), 20, "get-module-submit-" + str(instance))
                    time.sleep(1)
                    vm.screenshot("stock-local-result-" + str(instance))
            # Both instances remain alive: activate the still-visible first
            # title bar, then make that original window perform another GET.
            vm.click(200, 45)
            vm.key("ctrl-l")
            time.sleep(1)
            vm.text(f"http://10.0.2.2:{server.server_port}/stock?instance=first-resumed")
            vm.key("ret")
            vm.wait(lambda: any(row["path"] == "/stock?instance=first-resumed" for row in server.requests),
                    30, "first-instance-still-interactive")
            time.sleep(1)
            vm.screenshot("two-stock-instances")
            vm.healthy()
            result.update(result="PASS", target_complete=True, instances=2,
                          local_module_get_submissions=2 if args.interaction else 0,
                          form_flow_complete=True if args.interaction else "not-requested",
                          first_instance_resumed=True)
    except Exception as error:
        result["error"] = str(error)
        if vm.process and vm.process.poll() is None:
            try:
                vm.screenshot("failure")
            except Exception:
                pass
        raise
    finally:
        if vm.process and vm.process.poll() is None:
            try:
                vm.monitor("quit")
                vm.process.wait(timeout=10)
                result["normal_host_quit"] = vm.process.returncode == 0
            except Exception:
                vm.process.kill()
                vm.process.wait(timeout=5)
                result["normal_host_quit"] = False
        server.shutdown()
        server.server_close()
        (work / "requests.json").write_text(json.dumps(server.requests, ensure_ascii=False, indent=2) + "\n")
        (work / "input-timeline.json").write_text(json.dumps(vm.timeline, ensure_ascii=False, indent=2) + "\n")
        if login_sha is not None and (work / "system.img").exists():
            image = str(work / "system.img") + "@@1048576"
            for source, name in (("::/apps/system/login/login.elf", "login-after.elf"),
                                 ("::/users/browserprobe/desktop/browser.elf", "desktop-browser-after.elf")):
                subprocess.run(["mcopy", "-o", "-i", image, source, work / name], check=True)
            result["login_elf_unchanged"] = digest(work / "login-after.elf") == login_sha
            result["stock_browser_unchanged"] = digest(work / "desktop-browser-after.elf") == result["browser_sha256"]
        result["runner_source_unchanged"] = digest(Path(__file__)) == result["runner_sha256"]
        source_after = {str(path.relative_to(ROOT)): digest(path) for path in source_paths}
        (work / "source-sha256-after.json").write_text(json.dumps(source_after, indent=2) + "\n")
        result["startup_sources_unchanged"] = source_after == source_hashes
        integrity_checks = ("normal_host_quit", "login_elf_unchanged", "stock_browser_unchanged",
                            "runner_source_unchanged", "startup_sources_unchanged")
        if not all(result.get(check, False) for check in integrity_checks):
            result.update(result="FAIL", target_complete=False)
        (work / "result.json").write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n")
        destination = args.artifact_dir / "runs" / work.name
        destination.mkdir(parents=True, exist_ok=False)
        archive_errors = []
        # Finish collecting evidence even if an external log is renamed during
        # export. A second enumeration preserves the replacement file too.
        for attempt in range(2):
            for path in list(work.iterdir()):
                if path.suffix not in (".json", ".log", ".png") and path.name != "runner-source.py":
                    continue
                target = destination / path.name
                if attempt and target.exists():
                    continue
                try:
                    shutil.copy2(path, target)
                except OSError as error:
                    archive_errors.append({"source": str(path), "error": str(error)})
        result["archive_complete"] = not archive_errors
        if archive_errors:
            result["native_feature_result"] = result["result"]
            result.update(result="FAIL", target_complete=False, archive_errors=archive_errors)
        (work / "result.json").write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n")
        shutil.copy2(work / "result.json", destination / "result.json")
        manifest = {path.name: digest(path) for path in destination.iterdir() if path.is_file()}
        (destination / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
        print(json.dumps(result, ensure_ascii=False, indent=2), flush=True)
    assert result["result"] == "PASS", result


if __name__ == "__main__":
    main()
