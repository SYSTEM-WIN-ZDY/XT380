"""Exercise the real browser with local HTTP fixtures in a disposable FAT clone.

The browser's production startup, renderer, decoder, HTTP SDK and window APIs
are linked unchanged. The guest probe only drives the app's own methods. Screen
captures come from QEMU's monitor; the original disk image is never modified.
"""
import http.server
import binascii
import json
import os
from pathlib import Path
import subprocess
import struct
import socket
import tempfile
import threading
import time
import zlib

from run_native_ext4_qemu import ROOT, ninja_command, run


class BrowserPeer(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def do_GET(self):
        self.server.requests.append({"path": self.path, "host": self.headers.get("Host"),
                                     "connection": self.client_address[1], "time": time.monotonic()})
        count = sum(item["path"] == self.path for item in self.server.requests)
        if self.path in ("/retry-once", "/retry-exhaust", "/retry-stop", "/retry-switch"):
            resets = 1 if self.path == "/retry-once" else 3 if self.path == "/retry-exhaust" else 100
            if count <= resets:
                # Abort before any HTTP headers: a retryable transport reset,
                # not a malformed or truncated application response.
                self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                self.close_connection = True
                self.connection.close()
                return
        headers = {}
        status = 200
        if self.path == "/ready":
            body, content_type = b"ready", "text/plain"
        elif self.path in ("/pool-first", "/pool-second"):
            body, content_type = b"pool body", "text/plain"
        elif self.path.startswith("/retry-controls?"):
            image = "/retry-switch" if "switch" in self.path else "/retry-stop"
            body = f'<html><body><h1>Retry resource controls</h1><img src="{image}"></body></html>'.encode()
            content_type = "text/html"
        elif self.path == "/progressive":
            images = ''.join(f'<img src="/progressive-image/{i}.svg">' for i in range(8))
            body = ('''<!doctype html><html><head>
<script type="module" src="/module-unneeded.js"></script>
<script src="/classic-write.js"></script><script defer src="/deferred-write.js"></script>
</head><body><h1>Progressive first paint</h1><p>Visible before images finish</p>
<img src="/progressive-image/intrinsic.svg"><p>After intrinsic image</p>
<div style="height:1000px"></div>''' + images + '</body></html>').encode()
            content_type = "text/html"
        elif self.path in ("/classic-write.js", "/deferred-write.js"):
            text = "Deferred literal write" if "deferred" in self.path else "Classic literal write"
            body = f'document.write("<p>{text}</p>");'.encode()
            content_type = "text/javascript"
        elif self.path == "/module-unneeded.js":
            body, content_type = b'document.write("module must not execute");', "text/javascript"
        elif self.path.startswith("/lazy-page?"):
            mode = "switch" if "switch" in self.path else "stop"
            body = f'<html><body><h1>Lazy {mode} controls</h1><img src="/slow-image/{mode}.svg"></body></html>'.encode()
            content_type = "text/html"
        elif self.path.startswith(("/progressive-image/", "/slow-image/")):
            progressive = self.path.startswith("/progressive-image/")
            if progressive:
                with self.server.image_lock:
                    self.server.active_images += 1
                    self.server.max_active_images = max(self.server.max_active_images, self.server.active_images)
            delay = (3.5 if "/7.svg" in self.path else 1.0) if progressive else 2
            time.sleep(delay)
            height = 120 if "intrinsic" in self.path else 32
            body = (f'<svg xmlns="http://www.w3.org/2000/svg" width="32" height="{height}">'
                    f'<rect width="32" height="{height}" fill="#00aa44"/></svg>').encode()
            try:
                self.send_response(200)
                self.send_header("Content-Type", "image/svg+xml")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                self.wfile.flush()
                self.server.image_completions.append(self.path)
            except (BrokenPipeError, ConnectionResetError):
                pass
            finally:
                if progressive:
                    with self.server.image_lock:
                        self.server.active_images -= 1
            return
        elif self.path == "/redirect":
            status = 302
            headers["Location"] = "/page?via=redirect"
            body, content_type = b"", "text/plain"
        elif self.path == "/partial":
            body = (b"<html><body><h1>Partial resource page</h1><p>The text remains usable.</p>"
                    b"<img src='/assets/picture.svg'><img src='/missing-image'></body></html>")
            content_type = "text/html"
        elif self.path.startswith("/page"):
            self.server.versions += 1
            body = ("""<!doctype html><html><head><meta charset="utf-8"><title>Browser regression</title>
<base href="/assets/"><link rel="stylesheet" href="style.css"></head><body>
<h1>浏览器回归 Browser regression</h1><p>version-%d</p><img src="picture.svg" width="16" height="16">
<p>needle one</p><div style="height:300px"></div><p>needle two</p>
<div style="height:300px"></div><p>needle three</p><div style="height:300px"></div><p>needle four</p>
<div id="tail" style="height:120px;background:#00aa44">Page bottom</div>
</body></html>""" % self.server.versions).encode()
            content_type = 'text/html; charset="UTF-8"; example=quoted'
        elif self.path in ("/retry-once", "/retry-exhaust", "/retry-target"):
            body = b"<html><body><h1>retry recovered page</h1></body></html>"
            content_type = "text/html"
        elif self.path == "/assets/style.css":
            body = b"body{margin:0;background:white;color:#123456}h1{font-size:24px}p{font-size:16px}"
            content_type = "text/css"
        elif self.path == "/assets/picture.svg":
            body = b'<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16"><rect width="16" height="16" fill="#1122cc"/></svg>'
            content_type = "image/svg+xml"
        elif self.path.startswith("/?query=one"):
            body, content_type = b"<html><body>root query</body></html>", "text/html"
        elif self.path == "/truncated":
            self.send_response(200)
            self.send_header("Content-Length", "100")
            self.send_header("Content-Type", "text/html")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(b"short")
            self.close_connection = True
            return
        elif self.path == "/slow":
            self.send_response(200)
            self.send_header("Content-Length", "100000")
            self.send_header("Content-Type", "text/html")
            self.end_headers()
            self.wfile.write(b"<html>")
            self.wfile.flush()
            time.sleep(8)
            self.close_connection = True
            return
        else:
            status, body, content_type = 404, b"missing", "text/plain"
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        for key, value in headers.items():
            self.send_header(key, value)
        self.end_headers()
        try:
            self.wfile.write(body)
            self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            pass


def read_ppm(source):
    # QEMU screendump emits binary P6 with this three-line header. Keep the
    # fixture self-contained; an optional image package must not silently
    # turn a requested screenshot into an unchecked or missing artifact.
    magic, dimensions, maximum, pixels = source.read_bytes().split(b"\n", 3)
    if magic != b"P6" or maximum != b"255":
        raise ValueError("Unexpected QEMU screenshot format")
    width, height = map(int, dimensions.split())
    if len(pixels) != width * height * 3:
        raise OSError("QEMU screenshot is not complete yet")
    return width, height, pixels


def theme_page_pixels(source):
    width, height, pixels = read_ppm(source)
    ink = 0
    # The real fixture has blue text in this region, away from toolbar,
    # menu, dock and the kernel debug overlay. A blank frame must fail.
    for y in range(160, min(height, 340)):
        for x in range(44, min(width, 700)):
            offset = (y * width + x) * 3
            red, green, blue = pixels[offset:offset + 3]
            ink += red < 100 and blue > red + 40 and blue > green + 20
    return ink


def header_notice_pixels(source):
    # Verify the actual composed warning text / native error-page action,
    # rather than just checking an offscreen client buffer.
    width, height, pixels = read_ppm(source)
    if source.stem == "retry-wait":
        background = bytes((255, 247, 231))
        rows = [row for row in range(height)
                if pixels[row * width * 3:(row + 1) * width * 3].count(background) > width // 3]
        assert rows, "Retry banner was not visible in " + str(source)
        count = 0
        for row in rows:
            line = pixels[row * width * 3:(row + 1) * width * 3]
            for offset in range(0, len(line), 3):
                red, green, blue = line[offset:offset + 3]
                count += 90 < red < 220 and 40 < green < 180 and blue < 100 and red > green
        return count
    # The dedicated error page has a blue primary retry button. Exclude the
    # desktop dock and serial overlay by measuring the central content area.
    count = 0
    for row in range(180, min(height - 100, 570)):
        line = pixels[row * width * 3:(row + 1) * width * 3]
        for col in range(180, min(width - 200, 850)):
            count += line[col * 3:col * 3 + 3] == bytes((37, 95, 219))
    return count

def ppm_to_png(source, destination):
    width, height, pixels = read_ppm(source)

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", binascii.crc32(kind + body) & 0xffffffff)

    rows = b"".join(b"\0" + pixels[row * width * 3:(row + 1) * width * 3] for row in range(height))
    destination.write_bytes(
        b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
        chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def capture(process, work, name):
    path = work / (name + ".ppm")
    process.stdin.write(f"screendump {path}\n")
    process.stdin.flush()
    for _ in range(40):
        if path.exists() and path.stat().st_size > 1000:
            try:
                ppm_to_png(path, work / (name + ".png"))
                return
            except OSError:
                pass
        time.sleep(0.05)
    raise AssertionError("QEMU did not produce a complete screenshot: " + str(path))


def main():
    work = Path(tempfile.mkdtemp(prefix="xj380-browser-qemu-"))
    print("Browser QEMU workspace:", work, flush=True)
    run("ninja", "-f", "build.ninja", "out/browser.elf", "-j8", cwd=ROOT)
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), BrowserPeer)
    server.daemon_threads = True
    server.requests = []
    server.versions = 0
    server.image_lock = threading.Lock()
    server.active_images = server.max_active_images = 0
    server.image_completions = []
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        compile_command = ninja_command("out/browser/browser_app.o")
        compile_command[compile_command.index("-c") + 1] = str(ROOT / "tests/browser_runtime_probe.cpp")
        compile_command[compile_command.index("-o") + 1] = str(work / "probe.o")
        compile_command[compile_command.index("-MF") + 1] = str(work / "probe.d")
        run(*compile_command, f"-DBROWSER_PROBE_PORT={server.server_port}", cwd=ROOT)
        link_command = ninja_command("out/browser.elf")
        link_command[link_command.index("-o") + 1] = str(work / "probe.elf")
        link_command[link_command.index("out/browser/browser_app.o")] = str(work / "probe.o")
        link_command.append("--wrap=abort")
        link_command.append("--wrap=__cxa_throw")
        # Ninja's command includes a shell substitution for the builtins path;
        # ninja_command returns it tokenized, so replace that exact expression.
        if "$(cat" in link_command:
            index = link_command.index("$(cat")
            assert link_command[index + 1] == "out/browser-builtins.path)"
            link_command[index:index + 2] = [(ROOT / "out/browser-builtins.path").read_text().strip()]
        run(*link_command, cwd=ROOT)
        disk = work / "system.img"
        run("cp", "--reflink=auto", "--sparse=always", "--", ROOT / "XJ380.img", disk)
        image = str(disk) + "@@1048576"
        run("mcopy", "-o", "-i", image, ROOT / "out/kernel.krl", "::/system/kernel.krl")
        for module in sorted((ROOT / "out").glob("*.sys")):
            run("mcopy", "-o", "-i", image, module, "::/system/mod/" + module.name)
        run("mcopy", "-o", "-i", image, work / "probe.elf", "::/apps/system/login/login.elf")
        run("mcopy", "-o", "-i", image, ROOT / "graphics/icon/browser.png", "::/system/resources/icon/browser.png")
        serial = work / "serial.log"
        command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "1024", "-smp", "4",
                   "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
                   "-serial", "file:" + str(serial), "-nic", "user,model=e1000",
                   "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback",
                   "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
        (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
        with (work / "qemu.log").open("w") as output:
            process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                       cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})
            started = time.monotonic()
            entered = False
            snapshots = set()
            shortcut_keys = set()
            try:
                while process.poll() is None and time.monotonic() - started < 240:
                    content = serial.read_text(errors="replace") if serial.exists() else ""
                    assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                    assert "sys_exit: Thread login exit with code 134." not in content, content[-12000:]
                    if not entered and time.monotonic() - started > 8:
                        process.stdin.write("sendkey ret\n")
                        process.stdin.flush()
                        entered = True
                    for key in ("ctrl-l", "ctrl-f"):
                        if key not in shortcut_keys and f"BROWSER_RUNTIME KEY {key}" in content:
                            process.stdin.write(f"sendkey {key}\n")
                            process.stdin.flush()
                            shortcut_keys.add(key)
                    for name in ("start-page", "chrome-find", "chrome-menu", "chrome-dark", "partial-page",
                                 "page-top", "page-bottom", "retry-wait", "retry-error", "progressive-first", "final-page"):
                        if name not in snapshots and f"BROWSER_RUNTIME SNAPSHOT {name}" in content:
                            if name == "progressive-first":
                                assert not any(item["path"].startswith("/progressive-image/")
                                               for item in server.requests), server.requests
                            time.sleep(0.2)  # Wait for the queued compositor damage to reach the screen.
                            capture(process, work, name)
                            snapshots.add(name)
                    if "BROWSER_RUNTIME COMPLETE" in content:
                        break
                    time.sleep(0.1)
                else:
                    raise AssertionError("Browser probe did not complete: " + str(serial))
                time.sleep(2)
                content = serial.read_text(errors="replace")
                (work / "requests.json").write_text(json.dumps(server.requests, indent=2) + "\n")
                assert "BROWSER_RUNTIME COMPLETE failures=0" in content, content[-20000:]
                assert "BROWSER_RUNTIME FAIL" not in content, content[-20000:]
                assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                assert len(snapshots) == 11, snapshots
                assert shortcut_keys == {"ctrl-l", "ctrl-f"}, shortcut_keys
                notice_pixels = {name: header_notice_pixels(work / (name + ".ppm"))
                                 for name in ("retry-wait", "retry-error")}
                assert all(count > 50 for count in notice_pixels.values()), notice_pixels
                theme_pixels = theme_page_pixels(work / "chrome-dark.ppm")
                assert theme_pixels > 1000, "Dark theme lost visible page text: " + str(theme_pixels)
                for path, expected in (("/retry-once", 2), ("/retry-exhaust", 4),
                                       ("/retry-stop", 1), ("/retry-switch", 1)):
                    assert sum(item["path"] == path for item in server.requests) == expected, server.requests
                assert all(any(item["path"] == f"/slow-image/{mode}.svg" for item in server.requests)
                           for mode in ("stop", "switch")), server.requests
                assert server.max_active_images == 4, server.max_active_images
                assert not any(item["path"] == "/module-unneeded.js" for item in server.requests), server.requests
                assert sum(item["path"] == "/deferred-write.js" for item in server.requests) == 1, server.requests
                pool_requests = [item for item in server.requests if item["path"] in ("/pool-first", "/pool-second")]
                assert len(pool_requests) == 2 and pool_requests[0]["connection"] == pool_requests[1]["connection"], pool_requests
                assert all("#" not in item["path"] for item in server.requests), server.requests
                assert all(item["host"] == f"10.0.2.2:{server.server_port}" for item in server.requests), server.requests
                process.stdin.write("quit\n")
                process.stdin.flush()
                process.wait(timeout=10)
                assert process.returncode == 0
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=5)
        result = {"result": "PASS", "passes": content.count("BROWSER_RUNTIME PASS"), "failures": 0,
                  "host_requests": len(server.requests), "serial": str(serial),
                  "snapshots": sorted(snapshots), "notice_pixels": notice_pixels, "theme_page_pixels": theme_pixels,
                  "stopped_via_host_quit": True}
        result["max_active_image_requests"] = server.max_active_images
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)
    finally:
        (work / "requests.json").write_text(json.dumps(server.requests, indent=2) + "\n")
        server.shutdown()
        server.server_close()


if __name__ == "__main__":
    main()
