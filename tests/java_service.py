"""Controlled host peers and strict readback for the guest's Java service project."""
import hashlib
import http.server
import json
from pathlib import Path
import socketserver
import ssl
import struct
import subprocess
import threading
import xml.etree.ElementTree as ET

from jdk_regression import inspect_jar

CASES = ("process_environment", "process_pipes", "process_redirect_pipeline", "process_timeout_reaping",
         "dns_tcp", "http_client", "tls_validation", "http_server")
MAIN = "xj380.service.ServiceRegression main ([Ljava/lang/String;)V"
SERVER_MAIN = "xj380.service.EchoServer main ([Ljava/lang/String;)V"


def computation():
    value = 7
    for index in range(20000):
        value ^= index
        for _ in range(128):
            value = (value * 1664525 + 1013904223) & ((1 << 64) - 1)
    return str(value)


def check_output(output, token):
    lines = output.splitlines()
    assert lines == [line for name in CASES for line in ("CASE_START " + name, "CASE_PASS " + name)] + [
        "JAVA_SERVICE_PASS " + token + " cases=8"], "missing, repeated, failed or unordered Java service case"
    return list(CASES)


def compiled_methods(log):
    records = []
    for entry in ET.fromstring(log).iter("nmethod"):
        if (entry.get("method", "").startswith("xj380.service.") and entry.get("compiler") in ("c1", "c2")
                and int(entry.get("entry", "0"), 16) and int(entry.get("size", "0"))):
            records.append({name: entry.get(name) for name in
                            ("compile_id", "compiler", "level", "entry", "size", "method")})
    for method in (MAIN, SERVER_MAIN):
        assert {record["compiler"] for record in records if record["method"] == method} == {"c1", "c2"}, \
            "service entry has no installed C1/C2 machine code: " + method
    return records


def inspect_outputs(home, token):
    work = home / "service-out"
    for step in ("compile", "jar", "run", "jit"):
        assert (work / (step + ".status")).read_text().strip() == "0", "failed guest service step: " + step
    cases = check_output((work / "run.txt").read_text(), token)
    for name in CASES:
        assert (work / "data" / (name + ".status")).read_text() == "0\n", name
    jar = inspect_jar(work / "service.jar", work / "classes")
    assert jar["manifest"].get("main-class") == "xj380.service.EchoServer"
    assert not jar["manifest"].get("class-path"), "service jar requires an external classpath"
    assert "xj380/service/EchoServer.class" in jar["classes"]
    assert (work / "data/jit-computation.txt").read_text() == computation() + "\n"
    assert (work / "jit.txt").read_text().strip() == "JAVA_SERVICE_JIT_PASS " + token + " " + computation()
    assert (work / "data/http-server.txt").read_text() == "token=" + token + "\nrequests=10\n"
    assert (work / "data/http-server.stderr").read_text() == "", "service stderr"
    tls = (work / "data/tls.txt").read_text()
    assert ("token=" + token + "\nprotocol=TLSv1.") in tls
    assert tls.endswith("trusted=true\nuntrusted-rejected=true\nhostname-rejected=true\n")
    assert (work / "data/redirect-output.txt").read_text() == (
        "out:重定向 " + token + "\nerr:重定向 " + token + "\nappend\n")
    assert len((work / "data/pipe-stdout.txt").read_text().splitlines()) == 1025
    assert len((work / "data/pipe-stderr.txt").read_text().splitlines()) == 1024
    return {"cases": cases, "jar": jar, "jit_records": compiled_methods((work / "jit.xml").read_text()),
            "computation": computation(),
            "data_sha256": {p.relative_to(work / "data").as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
                            for p in sorted((work / "data").rglob("*")) if p.is_file()}}


class Fixture:
    """All peers bind only to host loopback, with certificate verification intact."""
    def __init__(self, directory, token):
        self.directory, self.token = Path(directory), token
        self.directory.mkdir(parents=True, exist_ok=True)
        self.records, self.servers, self.threads = [], [], []
        self.lock = threading.Lock()
        self.http_timeout_cancelled = threading.Event()

    def record(self, value):
        with self.lock:
            self.records.append(value)
            (self.directory / "requests.json").write_text(json.dumps(self.records, indent=2) + "\n")

    def start(self):
        fixture = self
        config = self.directory / "certificate.cnf"
        config.write_text("[req]\ndistinguished_name=dn\nprompt=no\n"
                          "[dn]\nCN=XJ380 Java fixture\n[ext]\n"
                          "subjectAltName=IP:10.0.2.2,IP:127.0.0.1\n"
                          "basicConstraints=critical,CA:FALSE\n"
                          "keyUsage=critical,digitalSignature,keyEncipherment\n"
                          "extendedKeyUsage=serverAuth\n")
        commands = [
            ["req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "7",
             "-subj", "/CN=XJ380 Java Test CA", "-keyout", "ca.key", "-out", "ca.pem",
             "-addext", "basicConstraints=critical,CA:TRUE"],
            ["req", "-new", "-newkey", "rsa:2048", "-nodes", "-config", "certificate.cnf",
             "-keyout", "server.key", "-out", "server.csr"],
            ["x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key",
             "-CAcreateserial", "-days", "7", "-extfile", "certificate.cnf", "-extensions", "ext",
             "-out", "server.pem"],
        ]
        for command in commands:
            subprocess.run(["openssl", *command], cwd=self.directory, check=True, capture_output=True)

        class HttpPeer(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *_):
                pass

            def do_GET(self):
                self.respond()

            def do_POST(self):
                self.respond()

            def respond(self):
                body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                protocol = "https" if isinstance(self.connection, ssl.SSLSocket) else "http"
                valid = self.headers.get("X-Probe") == fixture.token
                fixture.record({"protocol": protocol, "path": self.path, "method": self.command,
                                "token_valid": valid, "bytes": len(body),
                                "sha256": hashlib.sha256(body).hexdigest()})
                status = 200 if valid else 403
                if self.path == "/slow" and valid:
                    # No response races the guest deadline. The original JDK
                    # must cancel this request; a bounded peer wait prevents a
                    # broken timeout from leaving a fixture thread alive.
                    self.close_connection = True
                    self.connection.settimeout(60)
                    cancelled = False
                    try:
                        cancelled = self.connection.recv(1) == b""
                    except ConnectionResetError:
                        cancelled = True
                    except socket.timeout:
                        pass
                    fixture.record({"protocol": "http_timeout", "token_valid": valid,
                                    "client_cancelled": cancelled})
                    if cancelled:
                        fixture.http_timeout_cancelled.set()
                    return
                if self.path == "/redirect":
                    self.send_response(302)
                    self.send_header("Location", "/ok")
                    result = b""
                else:
                    self.send_response(status)
                    result = body if self.path == "/echo" else (protocol + ":" + fixture.token + "\n").encode()
                self.send_header("Content-Length", str(len(result)))
                self.send_header("Content-Type", "text/plain; charset=utf-8")
                try:
                    self.end_headers()
                    self.wfile.write(result)
                except (BrokenPipeError, ConnectionResetError, ssl.SSLError):
                    pass  # The request-timeout case deliberately closes its peer.

        class HttpServer(http.server.ThreadingHTTPServer):
            daemon_threads = True
            block_on_close = False

        plain = HttpServer(("127.0.0.1", 0), HttpPeer)
        secure = HttpServer(("127.0.0.1", 0), HttpPeer)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.load_cert_chain(self.directory / "server.pem", self.directory / "server.key")
        tls.set_alpn_protocols(["http/1.1"])
        secure.socket = tls.wrap_socket(secure.socket, server_side=True)

        class TcpPeer(socketserver.BaseRequestHandler):
            def handle(self):
                body = bytearray()
                self.request.settimeout(20)
                while chunk := self.request.recv(4096):
                    body.extend(chunk)
                    self.request.sendall(chunk)
                fixture.record({"protocol": "tcp", "body": bytes(body).decode()})

        class TcpServer(socketserver.ThreadingTCPServer):
            daemon_threads = True
            block_on_close = False

        class DnsPeer(socketserver.BaseRequestHandler):
            def handle(self):
                packet, peer = self.request
                if len(packet) < 17:
                    return
                end, labels = 12, []
                try:
                    while packet[end]:
                        length = packet[end]
                        if length > 63:
                            return
                        labels.append(packet[end + 1:end + 1 + length].decode("ascii"))
                        end += 1 + length
                    end += 1
                    kind, family = struct.unpack_from("!HH", packet, end)
                except (IndexError, UnicodeDecodeError, struct.error):
                    return
                name = ".".join(labels)
                valid = name == fixture.token + ".java.test" and kind == 1 and family == 1
                question = packet[12:end + 4]
                header = packet[:2] + struct.pack("!HHHHH", 0x8180 if valid else 0x8183, 1, int(valid), 0, 0)
                answer = b"\xc0\x0c" + struct.pack("!HHIH", 1, 1, 0, 4) + b"\x0a\x00\x02\x02" if valid else b""
                peer.sendto(header + question + answer, self.client_address)
                fixture.record({"protocol": "dns", "name": name, "type": kind, "rcode": 0 if valid else 3})

        udp = socketserver.ThreadingUDPServer(("127.0.0.1", 0), DnsPeer)
        udp.daemon_threads = True
        tcp = TcpServer(("127.0.0.1", 0), TcpPeer)
        self.servers = [plain, secure, udp, tcp]
        for server in self.servers:
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            self.threads.append(thread)
        self.ports = {"http": plain.server_address[1], "https": secure.server_address[1],
                      "dns": udp.server_address[1], "tcp": tcp.server_address[1]}
        (self.directory / "ports.json").write_text(json.dumps(self.ports, indent=2) + "\n")
        return self

    def check(self):
        assert all(item.get("token_valid", True) for item in self.records), "unrelated fixture request"
        dns = [item for item in self.records if item["protocol"] == "dns"]
        assert any(item["name"] == self.token + ".java.test" and item["rcode"] == 0 for item in dns)
        assert any(item["name"] == "missing-" + self.token + ".java.test" and item["rcode"] == 3 for item in dns)
        assert any(item["protocol"] == "tcp" and item["body"] == "tcp:" + self.token + ":中文\n"
                   for item in self.records)
        http = [item for item in self.records if item["protocol"] == "http"]
        assert {"/redirect", "/ok", "/echo", "/slow", *("/async/" + str(i) for i in range(4))} == {
            item["path"] for item in http}
        expected = bytes((index * 17 + 3) & 255 for index in range(131071))
        assert any(item["path"] == "/echo" and item["bytes"] == len(expected)
                   and item["sha256"] == hashlib.sha256(expected).hexdigest() for item in http)
        cancelled = [item for item in self.records if item["protocol"] == "http_timeout"]
        assert len(cancelled) == 1 and cancelled[0]["client_cancelled"], "HTTP timeout did not cancel its connection"
        secure = [item for item in self.records if item["protocol"] == "https"]
        assert len(secure) == 1 and secure[0]["path"] == "/tls", "invalid TLS request reached application"
        return self.records

    def close(self):
        for server in self.servers:
            server.shutdown()
            server.server_close()
        for thread in self.threads:
            thread.join(3)

    def __enter__(self):
        return self.start()

    def __exit__(self, *_):
        self.close()
